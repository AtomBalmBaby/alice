# Native File Search — Result Bounding and Search Scope: root cause, corrections and verification

**Subproject:** `engine/` (native engine)
**Date:** 2026-12-27
**Status:** implemented and verified. All changes are held **uncommitted** for operator acceptance.
**Governing contract:** `engine/include/alice/engine/native_capabilities.h` (Mission 4 native file-search capability)

---

## 1. Observed failure

A single native search against the Alice repository:

```json
{"path":"engine","pattern":"native_capabilities_test"}
```

produced a **1.2 MB serialized result**, consumed approximately **460,000 context tokens**, and
reported **`truncated:false`**. Of its 172 matches:

- 167 originated from the build directory (`engine/build/`);
- only 5 originated from relevant source files;
- two compiled binary files contributed 528 KB of matching content;
- one matching line contained 468,007 characters.

The result also duplicated the matching content in its structured (`matches[].content`) and
rendered (`text`) representations, and the tool worker commits the whole serialized result
(`tool_workers.cpp`: `outcome.result.serialize()`), so the provider received both copies.

---

## 2. Established root cause

Investigation was scoped to the file-search implementation (`FileSearchWorker`, `NativeFileSearchCapability`)
and the provider-facing delivery path.

### 2.1 `.gitignore` handling was broken in three ways

- `enumerate()` read only the **search root's own** `.gitignore`, never the **ancestor** ignore files.
  Searching `engine` therefore never consulted the repository root's `build/` rule, so the ignored
  `engine/build/` directory was recursively traversed and contributed 167 matches.
- Each `.gitignore` was consumed with a **single `std::getline`** — only its first line was compiled;
  every remaining rule line was silently dropped.
- Descended rules were merged into a **global** `ignoreRules_` during the walk, so sibling subtrees
  inherited unrelated rules from an earlier sibling's `.gitignore`.

### 2.2 Binary files were not excluded

`searchFile()` opened every candidate in `"rb"` and matched it as text. Compiled binaries matched the
pattern and their bytes (528 KB from two files) entered the result. There was no NUL-byte heuristic and
no operator opt-in.

### 2.3 No per-line byte bound

A 468,007-character matching line was embedded whole. No configurable bound existed.

### 2.4 No aggregate serialized bound, and untruthful truncation reporting

Only the match-count `limit` bounded the result, and `truncated`/`complete` reflected **only** that
limit. A 1.2 MB result therefore reported `truncated:false`. Scan-bound cuts (files beyond the 8 MB
scan bound) were also silently unreported.

### 2.5 Duplicated content in the provider-facing representation

`assemble()` carried the matching content in both `matches[].content` and `text`. The tool worker
serializes the entire result as the committed tool result and delivers it verbatim to the provider,
so the content reached the model twice.

### 2.6 Continuation was broken and could stall

`after_line` was applied to **every** candidate file, and the reported cursor was the **maximum line
across files**. A continuation therefore skipped lines in files sorted before the last file and
re-searched later files from the top, repeating matches. An oversized line that hit a bound could be
re-encountered at the same cursor forever — continuation stalled on one line.

### 2.7 Latent compile errors in the dirty working tree

The working tree carried uncommitted Mission 8 file-editing changes under which
`engine/src/native_capabilities.cpp` **did not compile**: `FileManipulationSettings` lacked the
`maximumConcurrentWorkers` member the implementation reads in four places, and
`std::filesystem::rename(path, destination, error)` was assigned to a `bool`. The file-search tests
could not be built or run against the current code at all. Two minimal compile repairs were required
to unblock verification (see §5); no unrelated behaviour was redesigned.

---

## 3. Corrections

### 3.1 Search scope

- **Binary exclusion by default.** A NUL byte within the first 8,192 sampled bytes marks the file
  binary; binary files contribute nothing to text searches. `include_binary` is explicit operator
  control that searches them anyway.
- **Correct `.gitignore` handling.** Every line of every applicable `.gitignore` is compiled
  (`readWholeTextFile`). Rules are compiled into `GitignoreScope` records **bound to the directory
  whose `.gitignore` produced them** and evaluated against paths relative to that base: a descended
  directory's own rules apply to its contents and descendants, and sibling subtrees never inherit
  unrelated rules (each pending directory carries its own scope list).
- **Ancestor ignore rules.** The search root's own `.gitignore` plus the `.gitignore` of every
  directory from the root's parent up to and including the **nearest ancestor holding VCS metadata
  (`.git`)** apply to the search. Without such an ancestor the directory is not inside a repository
  and only the search root's own `.gitignore` applies. This is why an ignored `build/` below a
  searched subdirectory is excluded.
- **Ignored directories are not recursively traversed.** An ignored build or generated-output
  directory is pruned at traversal, so its contents never become candidates.
- **Operator control preserved.** `include_ignored` explicitly searches `.gitignore`-ignored files
  and descends ignored directories.

### 3.2 Result bounding

- **Per-line byte bound.** `FileSearchSettings::maximumLineBytes` (default 4096). A matching line
  beyond it is presented truncated at a **UTF-8 character boundary** (`text::truncateAtCharacterBoundary`,
  never through a multibyte character), and the cut is reported.
- **Aggregate serialized bound.** `FileSearchSettings::maximumResultBytes` (default 64 KiB), enforced
  **independently of the match-count limit**. The estimate accounts for JSON serialization overhead
  **exactly**: each presented match contributes its rendered plain-text line escaped through the
  common `escapeJsonString` mechanism (the newline pair becoming `\\n`) plus its serialized structured
  metadata entry; the fixed result members contribute an envelope base measured by actual serialization
  at validation, with slack covering integer growth and the continuation cursor path.
- **Truthful reporting.** `truncated` is true whenever any bound actually cut the result — match-count
  limit, aggregate serialized bound, per-line bound, or scan bound. `complete` is the exact complement.
- **Continuation across files and line ranges.** The result reports `after_file` and `after_line`: the
  **last match position considered**, whether or not it was presented. A continuation resumes at that
  candidate in the sorted candidate set: every earlier candidate was already searched, the cursor file
  resumes after its own line, and later candidates — never searched — resume from their top. No
  previously returned match is repeated.
- **An oversized line cannot stall continuation.** The cursor advances past every considered position,
  and when the aggregate bound is reached with budget remaining, the match is still presented with its
  content cut to fit (the cut reported), so the search always makes progress and no match is silently
  lost at ordinary page boundaries.

### 3.3 Model-facing presentation

- The result's `text` member carries the concise plain-text presentation: one
  `<path>:<line>: <content>` line per match, e.g.

  ```text
  engine/CMakeLists.txt:483: add_executable(engine_native_capabilities_test tests/native_capabilities_test.cpp)
  ```

- The structured `matches` array retains **path-and-line metadata only** — directly queryable WAS
  evidence without a second copy of the content. The matching content is delivered to the model
  **exactly once**.
- The capability declaration is concise and focused on normal source discovery: bounded native source
  discovery, `.gitignore` respect, binary exclusion, plain-text presentation, truthful truncation and
  a continuation cursor. The new parameters `after_file`, `include_binary` and `include_ignored` are
  declared; the duplicated section header comment was removed.

---

## 4. Verification

Build: out-of-source tree (`engine/build`), full build under `-Wall -Wextra -Wpedantic -Werror`
completed with no warnings.

### 4.1 Focused regression checks

Five new checks registered in `NATIVE_CAPABILITY_CHECKS` and dispatched by check name:

| Check | Demonstrates | Result |
|---|---|---|
| `native-file-search-binary-exclusion` | A recursive source search containing a compiled binary: the binary is excluded by default, contributes nothing, and `include_binary` searches it explicitly | PASS |
| `native-file-search-ignored-build-directories` | An ignored `build/` directory is not recursively traversed; an ancestor `.gitignore` rule applies when a subdirectory of a repository is searched; `include_ignored` opts in explicitly | PASS |
| `native-file-search-oversized-line` | A matching line of several hundred kilobytes (multibyte content) is presented within the configured per-line bound, ending at a complete character; truncation reported truthfully; continuation advances past the oversized line without repeating it | PASS |
| `native-file-search-aggregate-bound-and-continuation` | The aggregate serialized bound stops the search independently of the match count; every page's actual serialized representation stays within its bound; continuation across files and line ranges repeats no match and reaches completion | PASS |
| `native-file-search-provider-representation` | The actual provider-facing representation (the serialized result the tool worker commits and delivers) carries the matching content exactly once; structured rows carry path/line metadata and no `content` member | PASS |

The pre-existing search checks were updated to the new contract (structured rows carry path/line
metadata, never content) and all eleven `native-file-search*` checks pass:

```text
ctest --test-dir engine/build -R native-file-search
```

**11 tests, 100% passed, 0 failed.**

### 4.2 Reproduction of the original search against the Alice repository

A verification harness (`engine/build/alice_search_repro.cpp`, in the gitignored build tree) drives
the real production capability with the original arguments `{"path":"engine","pattern":"native_capabilities_test"}`
against the repository. Result after the correction:

```text
match_count=17 truncated=false serialized_bytes=4427
```

All 17 matches originate from relevant source files (`engine/CMakeLists.txt`,
`engine/tests/native_capabilities_test.cpp`); the ignored `engine/build/` directory contributes
nothing, no binary content is presented, and the presented text begins exactly with the required
concise form:

```text
/home/stark/source/alice/engine/CMakeLists.txt:483: add_executable(engine_native_capabilities_test tests/native_capabilities_test.cpp)
```

The result is complete (nothing bounded it) and well within the configured 64 KiB aggregate bound —
compared with the original 1.2 MB / ~460,000 tokens / `truncated:false` defect.

### 4.3 Full suite

```text
cmake --build engine/build -j4
ctest --test-dir engine/build --output-on-failure
```

Full build succeeded; **368 tests, 364 passed, 4 failed**. The four failures are itemized, not
suppressed, and are **pre-existing defects of the uncommitted Mission 8 working tree in unrelated
capabilities** — none touches the search subsystem:

| Test | Assertion | Relation to this correction |
|---|---|---|
| `state_machine_coherent-snapshot` | "the fixture published more than one distinct state and timestamp pair" | state-machine fixture; untouched by this change |
| `native-file-write-and-read` | "the append reports the whole file after appending exactly the appended bytes" | file-manipulation append; untouched by this change |
| `file-edit-write-and-replace` | "replacing a nonexistent file does not report success" / NOT_FOUND reporting | file-editing capability; untouched |
| `file-edit-delete-list-and-stat` | "the stat reports the exact size" | file-manipulation stat; untouched |

These were latent: before the two compile repairs (§2.7) the translation unit could not compile at
all, so no test could run against the current code. They are held for the operator alongside the
Mission 8 work and are outside this hotfix's scope.

---

## 5. Changed files

| Path | Change |
|---|---|
| `engine/include/alice/engine/native_capabilities.h` | `FileSearchSettings::maximumLineBytes` / `maximumResultBytes`; `GitignoreScope`; worker state for operator control, bounding, cursor and resume position; `presentMatch` declaration; dead `accumulated_` member removed; section comment updated |
| `engine/src/native_capabilities.cpp` | Scope helpers (`readWholeTextFile`, `sampleIsBinary`, `matchSerializedCost`, `isIgnoredByScopes`, `collectAncestorIgnoreScopes`); rewritten `enumerate` (ancestor/per-branch scopes, ignored-directory pruning, continuation resume); rewritten `searchFile` (binary exclusion, reported scan cut), new `presentMatch` (per-line and aggregate bounds, cursor advance, fit-to-budget presentation), rewritten `appendContext`; resume-aware `progress`; rewritten `assemble` (metadata-only structured rows, truthful `complete`/`truncated`, `after_file` cursor); concise declaration with `after_file`/`include_binary`/`include_ignored`; duplicated section comment removed. Compile repairs: `FileManipulationSettings::maximumConcurrentWorkers` restored in the header; `std::filesystem::rename` misuse in `executeMove` corrected |
| `engine/tests/native_capabilities_test.cpp` | Five new regression checks and their dispatch entries; `writeFile` fixture helper; the existing structured-evidence assertions updated to the metadata-only contract |
| `engine/CMakeLists.txt` | The five new check names registered in `NATIVE_CAPABILITY_CHECKS` |
| `engine/build/alice_search_repro.cpp` | Verification harness for the reproduction (gitignored build tree; not part of the engine) |

---

## 6. Notes and limitations

- The aggregate-bound estimate is conservative: the envelope base is measured by actual serialization
  at validation with slack for integer growth and the cursor path, and each match's cost is exact
  through the common JSON escaping mechanism. A presented result therefore stays within its bound.
- When the remaining budget cannot fit even the minimal metadata form of a match, that match is not
  presented; the cursor still advances past it and `truncated` reports the cut truthfully, so
  continuation never stalls. At ordinary page boundaries the match is instead presented with its
  content cut to fit, so no match is lost.
- Context lines advance the continuation cursor as presented rows; a continuation resumes after them.
- No search database, indexing subsystem or external shell command was introduced; the state-machine
  architecture, bounded traversal, scan bound and concurrency boundary are unchanged.
- No sanitizer verification was performed; `ALICE_ENGINE_SANITIZER` was not exercised on this host.