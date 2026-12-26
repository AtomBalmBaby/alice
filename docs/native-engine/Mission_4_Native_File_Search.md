# Mission 4 — Native File Search: the `file.search` capability

**Subproject:** `engine/` (native engine)
**Branch:** `main`
**Status:** implemented and verified; held for operator acceptance before commit.

## Origin: the discovery this capability replaces

Routine source discovery ran through external shell pipelines: `grep`, `find`,
`sed` and their combinations. Those invocations shell out to the operating
system, produce unbounded output, carry no structured evidence, and cannot be
cancelled, bounded or continued through the engine's own execution mechanisms.
This mission replaces them with one native capability: `file.search`, performed
by the engine itself against the filesystem of the machine hosting it.

No search database or indexing subsystem is introduced. No external shell
command is ever invoked. Search performs real filesystem work only.

## 1. The capability

`engine/include/alice/engine/native_capabilities.h`, `engine/src/native_capabilities.cpp`.

`NativeFileSearchCapability` is one registration through the universal
capability contract with a single `search` operation, served by
`FileSearchWorker` — an ordinary independently registered state machine that
owns its own identity, state, timing, result and cleanup, following the
architecture established by `FileReadWorker`. Blocking search work is
progressed in bounded increments across ordinary scheduling opportunities, so
it never obstructs unrelated state machines and never blocks the processing
context.

States (implementation-specific, decided by ordinary switch statements):

```text
fileSearch::VALIDATE → fileSearch::ENUMERATE → fileSearch::PROGRESS → fileSearch::ASSEMBLE → fileSearch::SETTLE
```

- **VALIDATE** resolves the target path, the pattern and the operation's
  preconditions (empty path, empty pattern, negative bounds, invalid regular
  expression are each reported truthfully).
- **ENUMERATE** builds the candidate set: the single file, or a recursive
  directory walk. Directory traversal respects `.gitignore` rules by default.
  VCS metadata and engine-internal storage (`.git`, `.alice`, `.moriarty`,
  `node_modules`) are never traversed. The walk is itself bounded.
- **PROGRESS** continues bounded increments of blocking file work across
  candidates; one candidate file per opportunity, with cancellation and the
  execution's own timeout checked at every opportunity.
- **ASSEMBLE** builds the readable plain text and the structured evidence.
- **SETTLE** releases the owned descriptor, reports the outcome through the
  correlated emitter and accounts the execution.

### Arguments and result

| Argument | Type | Required | Meaning |
|----------|------|----------|---------|
| `path` | string | yes | The file to search, or the directory to search recursively. Absolute, or relative to the session's project workspace. |
| `pattern` | string | yes | The text to find, or the regular expression when `regex` is true. Unicode preserved exactly. |
| `regex` | boolean | no | Match the pattern as a regular expression instead of literal text. |
| `case_sensitive` | boolean | no | Match case-sensitively (default true). When false, ASCII letters match case-insensitively. |
| `glob` | string | no | Filename filter for directory traversal, e.g. `*.cpp`. Empty matches every filename. |
| `context_lines` | integer | no | Surrounding context lines captured with each match. 0 captures none (default). |
| `limit` | integer | no | Maximum number of matches to return. 0 or omitted returns every match within the scan bound. |
| `after_line` | integer | no | Continue a previous result: only matches after this line number are returned. 0 searches from the top. |

The settled result carries:

- `path` — the canonical resolved target.
- `pattern`, `regex`, `case_sensitive` — the matching configuration actually used.
- `match_count` — how many matching rows were found.
- `matches` — structured, directly queryable evidence: an array of
  `{path, line, content}` objects, each row a canonical file path, line number
  and matching content. SQLite can query these members directly through
  `json_extract`.
- `text` — **human-readable plain text**: every match as
  `"<path>:<line>: <content>"`. The content is never presented to the model as
  a JSON-escaped string.
- `complete` / `truncated` — truthful reporting of whether the search reached
  its bound.
- `after_line` — the continuation cursor: the highest line number reached, so a
  follow-up search with `after_line` continues without repeating the whole search.

### Truthful failure reporting

- **Missing path** → `NOT_FOUND`, not retryable, with guidance to confirm the
  path through `filesystem.stat` or `filesystem.list`.
- **Empty pattern** → `INVALID_ARGUMENT`.
- **Invalid regular expression** → `INVALID_ARGUMENT`, stating the compile error.
- **Negative bounds** → `INVALID_ARGUMENT`.
- **Cancellation** → `CANCELLED`; the execution reports what actually happened.
- **Timeout** → `INTERNAL`, stating the execution's own elapsed timeout.

## 2. Bounded results, truncation and continuation

A bounded result stops the search at the requested limit and reports
`truncated: true` with `complete: false`. The `after_line` cursor lets a
follow-up search continue from where the previous result stopped: only matches
after that line number are returned, so continuation never requires repeating
the entire search. The limit is capped at the configured maximum rather than
silently accommodated beyond it.

## 3. Model-facing catalog

`ModelToolAdapter` encodes the catalog into the conventional OpenAI-compatible
representation. The `file.search` operation is offered as the function
`file_search` with the `path`, `pattern`, `regex`, `case_sensitive`, `glob`,
`context_lines`, `limit` and `after_line` schema, plus the universal `purpose`
common parameter. A model-originated `file_search` call resolves to the
canonical `file.search` operation and is dispatched to the engine's own
capability through the registered collection.

## 4. Registration

`production_startup.cpp` registers `NativeFileSearchCapability` alongside the
filesystem, file-reading, bash and source-editing capabilities. Workspace-relative
paths resolve through the originating session's project association. A
registration failure is reported, never accommodated; the engine continues
without the capability.

## 5. Regression coverage

`engine/tests/native_capabilities_test.cpp` — six checks, each with its own
CTest entry and real exit code:

- **`native-file-search-literal-and-regex`** — the actual registered capability
  (`file.search` resolves through `CapabilityRegistry`); literal matching with
  exact content and line numbers; regular-expression matching; structured
  evidence members; invalid regex refused; empty pattern refused; missing path
  reported as `NOT_FOUND`.
- **`native-file-search-recursive-traversal-and-filtering`** — recursive
  traversal across a project tree; glob filtering excludes non-matching
  filenames; context lines captured; case-sensitive and case-insensitive
  literal matching.
- **`native-file-search-gitignore-and-utf8`** — `.gitignore` rules respected by
  default during traversal; UTF-8 content matched and presented exactly.
- **`native-file-search-result-bounds-and-continuation`** — bounded results
  report truthful truncation; continuation through `after_line` does not repeat
  earlier matches.
- **`native-file-search-cancellation`** — cancellation reaches the execution
  through the request it was invoked by; the settlement reports the
  cancellation that actually happened.
- **`native-file-search-provider-presentation`** — dispatch through the real
  capability registry answers with readable plain text carrying path and line
  number.

## 6. Verification

- `cmake --build engine/build -j16` — exit 0.
- `ctest -j32` — 100% passed, 0 failed (344 tests).
- `node --test tests/*.mjs` (web suite) — 145 passed, 0 failed.