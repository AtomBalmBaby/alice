# Mission 12 — Capability Presentation Efficiency and Retained Output

**Subproject:** `engine/` (native engine, Alice)
**Branch:** `main`, revision `61f974dfa99f221d9876655a150da44f9aee8708`
**Nature of this document:** implementation record. Every correction is implemented in native C++ over the existing capability, retention, presentation and delivery infrastructure. No second execution engine, no secondary evidence store, no parallel search engine, no automatic summarization and no arbitrary resource ceiling were introduced. All changes are held **uncommitted** for operator acceptance.

---

## 1. Original design authority

- `docs/DESIGN-PRINCIPLES.md` §3: *Constraints exist to implement chosen policy, not to impose arbitrary product ceilings*, and §11: *observable, explainable, recoverable* — requested operations, authorization decisions, executed operations and observed outcomes stay distinct.
- `docs/ARCHITECTURE.md`: one execution authority per capability, independent registered state machines, no synchronous blocking of scheduler progression, no duplicate lifecycle flags.
- `docs/native-engine/Mission_7_Managed_Bash_Rework.md` §4 is the retained-output authority. It states the design intent explicitly:
  - stdout and stderr are **captured separately** from the dispatch;
  - each stream has its own **retained bound** with a truthful discarded-byte count;
  - **delivery and retention limits are separated** — "the durable output retention bound (`maximumOutputBytes` per stream) is separate from the model-facing delivery page bound";
  - retrieval and search happen **by execution identity** through the existing `SessionStore`, with byte-offset pages, continuation by position, complete matching lines with byte offsets and line numbers, and **never re-executing a command**;
  - the authoritative structured result is **never altered** by the concise model-facing presentation.
- `docs/native-engine/Mission_11_Native_Capability_Preference_Intervention.md` §3.2: the native-preference classifier has three dispositions (`Off`, `Advisory`, `Redirect`), claims equivalence only for enabled native operations, never rewrites or substitutes an operation, and reads real shell syntax rather than raw text.
- `docs/native-engine/Mission_4_Native_File_Search.md`: `file.search` is the one authoritative native source-discovery implementation, with no search database, no indexing subsystem and no external shell command.

The design intent of Mission 7 is therefore: **retain durably, present concisely, retrieve on demand.** The defect this mission corrects is that the last two of those were conflated.

---

## 2. Established defects and causal paths

### 2.1 The observed defect

During Alice's native source decomposition mission a broadly scoped `clang-query` invocation produced:

| Fact | Value |
|---|---|
| stdout produced | 36,919,937 bytes |
| stdout retained | 1,048,576 bytes |
| stdout discarded | 35,871,361 bytes |
| retained lines | 28,105 |
| retained AST matches | 3,359 |
| matches concerning the selected source file | 0 |
| exit status | 1 |
| associated inference context | ≈ 340,000 tokens |

The model-facing presentation reproduced the **entire retained stdout**.

### 2.2 Whether the duplication is in inference or only in evidence

This was traced through the actual production delivery path, and the answer is: **the duplication is in persisted evidence and presentation records only, not in the inference request.**

- `engine/src/session.cpp` `SessionStore::recordToolResult` commits `content` = the authoritative serialized result and `payload` = `{"status":…,"data":<metadata>}` where the metadata carries `presentation`. Both therefore contain the retained stdout.
- `engine/src/session_context.cpp` `canonicalMessageFor` renders a tool result as `MessageRole::Tool` with `content = item.content`.
- Both `ContextBuilder::build` and the incremental construction path set `item.content` to the **committed presentation** when the capability supplied one, and only otherwise to the authoritative serialization.
- `engine/src/openai_compatible_provider.cpp` writes exactly `message.content` into the request body.

So the provider receives **one** representation per tool result. This is independently proven through the actual request body by the pre-existing `agent-loop-universal-result-presentation` check, which asserts that the request body never carries `match_count` or `"matches"` alongside the presentation.

**Conclusion:** evidence duplication is not inference duplication. The defect is not duplication — it is that the single delivered presentation was unbounded.

### 2.3 The causal path

`engine/src/tool_workers.cpp` `presentCommandOutcome` appended the entire `outcome.stdoutData` and `outcome.stderrData` into the model-facing presentation. Durable retention is `maximumOutputBytes` per stream, compiled default 1 MiB, applied per stream in `PersistentShellSession::readStream`, and **not wired to any configuration key**. Retention and presentation were therefore not independent boundaries: increasing retention increased model-facing output one-for-one. That is the whole defect.

### 2.4 Secondary defects found and corrected

1. **Unbounded retained-output search presentation.** `bash.execution.output.grep` supplied no presentation, so the compatible fallback delivered the full structured serialization — up to 1,000 complete matching lines with byte offsets — with no bound and no continuation.
2. **Hardcoded retrieval page bound.** `outputRead` used `constexpr std::int64_t maximumPageBytes = 64 * 1024`, an undocumented hardcoded limit.
3. **No truthful total.** The search stopped at the match limit and reported that count as `matchCount`, so a bounded page could be read as the total.
4. **No continuation.** The search had no cursor, so a bounded result could not be continued.
5. **Discarded bytes not reported on retrieval.** Neither `output.read` nor `output.grep` reported how many bytes were drained beyond retention, so the model could not tell what is retrievable.
6. **Native search verbosity and no counting.** `file.search` had no presentation mode selection and no count-only operation; frequency analysis required retrieving and counting individual matches.

---

## 3. Managed Bash retention and presentation contracts

Three boundaries are now distinct, each separately configured:

| Boundary | Owner | Configured by | Effect |
|---|---|---|---|
| Execution capture | `PersistentShellSession::readStream` | `bash` transfer chunk | Reads stdout and stderr independently, drains rather than obstructing |
| Durable retention | `ShellSessionSettings::maximumOutputBytes` | `bash.retainedOutputBytes` | Per stream; `0` states unbounded retention |
| Model-facing presentation | `BashPresentationSettings` in `BashSessionWorker` | `bash.presentation.*` | Per-stream preview; omission is reported, never deletion |

**Increasing durable retention never increases model-facing output.** Preview omission is not durable deletion, and no retained content is discarded to satisfy a presentation budget. Further output is never retrieved automatically simply because it exists.

The ordinary `bash.run` model-facing presentation now states:

- execution identity;
- disposition;
- the actual exit status where it was established (`no exit status was reported; none was earned for it` otherwise);
- elapsed execution time;
- concise stdout and stderr previews, cut at a UTF-8 character boundary;
- **produced, retained, presented and discarded** byte counts for each stream;
- an explicit `stdout omitted: N retained bytes were not presented.` indication;
- the durable retention bound statement, with the truthful note that **discarded bytes are not retained and are not retrievable**;
- the applicable retained-stream retrieval and search operations with their arguments.

Small outputs remain directly readable: when a stream fits its preview bound the whole stream is presented and no omission statement is emitted, so no additional tool invocation is required. stderr is always previewed, including when a command exits unsuccessfully.

`ShellSessionSettings::maximumOutputBytes` now accepts `0` as unbounded retention. The pre-existing rejection of zero was removed; a bound that cannot be satisfied is a configuration error, and zero is an explicit operator choice, not one.

### Retained-stream retrieval and search usage

```text
bash.execution.output.read   executionId, stream, offset, limit
bash.execution.output.grep   executionId, stream, regex|literal, limit, after_line
```

Both read the **committed** result by execution identity. Neither re-executes the command. A result that was never committed stays missing. Zero matches is a success, never a failure.

`output.read` reports `position`, `bytesRead`, `text`, `availableBytes` (retained), `discardedBytes`, and `pageCapped` when the configured page bound cut it.

`output.grep` reports `matchCount` (what this page presents), `totalMatches` (the truthful total over the whole retained stream), `scannedLines`, `complete`, `bounded`, `afterLine` and `discardedBytes`, plus a concise presentation carrying the accounting, the bounded matching lines and the actionable continuation.

**The scan position is deliberately independent of the continuation cursor.** Continuing to scan in order to account for the aggregate total must never advance the pagination cursor beyond unpresented matches: the cursor is the last *presented* match, so continuation resumes exactly after the page and no matching line is skipped past it. The single exception is a byte-bound cut, where the cursor advances past the cut line so continuation cannot stall on an oversized line. A terminal newline is not counted as an extra scanned line.

No retained output is copied into a temporary file or anywhere else to search it.

### Durable retention policy investigation

- **Origin:** the compiled default `1u * 1024u * 1024u` in `NativeBashSettings::maximumOutputBytes` and `ShellSessionSettings::maximumOutputBytes`, forwarded to the shell in `NativeBashCapability::ensureSession`. It was not a configuration value.
- **Configurable now:** yes, through `bash.retainedOutputBytes`, resolved through the existing configuration vocabulary with the compiled default preserved when absent.
- **Per stream:** yes — applied independently to stdout and stderr in `readStream`, with independent discarded counts.
- **Recoverability of omitted output:** output **beyond** the retention bound was drained and is **not** retained; it is never claimed as retrievable. `discardedBytes` states that count on both retrieval operations and in the search presentation. Output **within** the bound but omitted from the presentation **is** fully retrievable.
- **Match against design authority:** Mission 7 §4 already required the separation. It was implemented for retrieval pages but not for the settled-command presentation, which is what this mission corrected. No new ceiling was introduced.

---

## 4. Native search presentation modes

All three modes are served by the **one authoritative native search implementation** (`FileSearchWorker`). No second search engine, no parallel filesystem traversal and no separate counting engine exist. Search semantics are unchanged: literal and regular-expression matching, case sensitivity, scope and filename filtering, `.gitignore` behaviour, binary-file exclusion, canonical source identity, requested context lines, bounded results, continuation and cancellation.

A `presentation` argument selects the mode; `file.searchPresentation` sets the default.

### Detailed

Preserves the structured match presentation and metadata. Each row carries canonical path, line number and — newly — **byte offset and byte length** in the scanned text, so detailed coordinates are retrievable independently of the compact presentation. The compact presentation does not carry them; the structured WAS evidence does.

```text
<canonical path>
  line 1, byte 0, 14 bytes: void example()
  line 2, byte 15, 22 bytes: void reconcile() const
```

### Compact (preferred default)

Matching source lines presented efficiently, grouped under their canonical file identities. Each identity appears exactly once; no complete path, JSON framing or unrelated metadata is repeated per match. Requested context lines are preserved as rows carrying their own line numbers, so their relationship to matching lines is explicit.

```text
engine/src/example.cpp
1188: void example()
1251: void reconcile()
2 matches returned.
```

The summary wording `N matches returned.` is preserved verbatim from the pre-existing presentation so the established regression assertion is unchanged.

### Count

Counts without returning every matching source line:

- `match_lines` — total matching lines;
- `match_occurrences` — total individual match occurrences (regex occurrences for a regular expression, left-to-right needle occurrences for a literal, honouring case sensitivity), explicitly distinguished from matching lines;
- `files_scanned`;
- `per_file` — per-file matching-line and occurrence counts for multi-file searches;
- `complete` versus incomplete status.

Count mode constructs **no** readable text and **no** structured match rows: `text` is empty and `matches` is empty. It never builds a massive detailed presentation merely to count it, and it never applies the match-count limit to counting, so the reported counts cover the whole scanned set. When the scan was bounded, cancelled or cut, the presentation states that the counts cover only what was actually scanned and **are not the total number of matches**. A count derived from a truncated result page is never described as the total.

One existing behaviour was aligned for equivalence: the recursive traversal now skips symlinks, matching `grep -r`, which ignores symlinks in a recursive search. A symlink supplied directly as the target is still searched, resolved exactly as supplied.

### Tool guidance

The registered `file.search` description and its `presentation` parameter now state the three modes and when each is appropriate, literal versus regex semantics, that alternation in one pattern matches any of its alternatives, that a directory path searches recursively across files, counting semantics, the bounded-result and continuation behaviour, and the explicit caution that **a regex search finds matching text and is not compiler-level semantic analysis**. Concise examples are given for structural-anchor enumeration and frequency analysis.

---

## 5. Native capability preference integration

`policy::recognizeSearchEquivalent` in `engine/src/command_policy.cpp` reads the command segment's own literal words through the existing authoritative shell-syntax tokenizer. It recognizes only shapes the improved native capability actually serves:

| Command shape | Recognised as | Equivalent arguments |
|---|---|---|
| `grep <pattern> <path>` | `file.search` | `path`, `pattern`, `presentation: compact` |
| `grep -n …` / `--line-number` | `file.search` | compact (already line-numbered) |
| `grep -c …` / `--count` | `file.search` | `presentation: count` |
| `grep -r` / `-R` / `--recursive` | `file.search` | directory path |
| `grep -E` / `--extended-regexp` | `file.search` | `regex: true` |
| `grep -F` / `--fixed-strings` | `file.search` | literal, no regex |
| `grep -i` / `--ignore-case` | `file.search` | `case_sensitive: false` |
| `grep -e <pattern> <path>` | `file.search` | pattern taken from `-e` |
| `rg` with the same shapes | `file.search` | as above |

Established mechanism guidance now names compact presentation for line-numbered source enumeration, count presentation for frequency analysis, and directory paths for recursive cross-file searching that additionally respects `.gitignore`.

**Not redirected** — shapes the native capability does not serve, so equivalence is not claimed rather than guessed: `grep -v` (inversion), context flags (`-A`, `-B`, `-C`), colour, `--include`/`--exclude`, occurrence limits (`-m`), a pattern file (`-f`), and more than one positional target. A missing target searches standard input, which the capability does not serve.

Preserved unchanged:

- `Off`, `Advisory` and `Redirect` dispositions;
- the enabled-capability gate — a disabled native search capability is never claimed equivalent;
- no silent substitution and no execution of another operation: the classifier refuses or advises only;
- real shell-syntax tokenization, so quoting, escaping and argument recognition are unchanged and a quoted alternation such as `grep "TODO|FIXME" dir` is one literal word, not a pipeline;
- no crude substring matching: a command merely naming a native-equivalent utility (`printf 'grep TODO engine/src'`) is not prohibited;
- legitimate bash-only operations in every disposition.

**The one existing assertion this mission supersedes:** `bash-policy-refusals` previously asserted that `grep -r TODO engine/src` is *allowed* (Mission 11 §3.2: "a flag-shaped search such as `grep -r` is allowed, never rewritten"). Mission 12 Stage 4 mandates recognizing recursive source searching, which the improved capability now serves directly, so that shape is redirected with the recommended capability and its arguments. The assertion is not weakened; its identity and check name are preserved, and every shape the capability does not serve stays usable. The new recognition is covered by a separate check (`bash-native-search-preference-recognition`) so the original check's other assertions remain intact.

---

## 6. Configuration

All keys resolve from the engine-wide configuration `~/.alice/alice.json` through the existing configuration vocabulary (`configuration::Configuration::optionalString` / `optionalInteger`), with the compiled defaults preserved when absent and an existing operator file never overwritten. A present value of the wrong kind, an unknown mode, or a value outside its documented bound is reported and fails startup resolution; it is never silently defaulted over.

```json
{
  "file": {
    "allowStaleFingerprintRecovery": true,
    "searchPresentation": "compact",
    "searchResultBytes": 65536,
    "searchLineBytes": 4096
  },
  "bash": {
    "nativePreference": "redirect",
    "nativeFileReadEnabled": true,
    "nativeFileSearchEnabled": true,
    "retainedOutputBytes": 1048576,
    "presentation": {
      "stdoutBytes": 4096,
      "stderrBytes": 4096
    },
    "outputPresentationBytes": 65536,
    "outputSearchMatches": 1000
  }
}
```

| Key | Type | Default | Accepted values and semantics |
|---|---|---|---|
| `bash.retainedOutputBytes` | integer | `1048576` | Non-negative. Durable retention **per stream**, applied independently to stdout and stderr. `0` states unbounded retention. |
| `bash.presentation.stdoutBytes` | integer | `4096` | Non-negative. Model-facing stdout preview bound in bytes. `0` presents no stdout; the whole retained stdout stays retrievable by identity. |
| `bash.presentation.stderrBytes` | integer | `4096` | Non-negative. Model-facing stderr preview bound in bytes. |
| `bash.outputPresentationBytes` | integer | `65536` | ≥ 1. Model-facing page bound of the retained-output retrieval operations (reading page and search presented text). Reports when it cut a page. |
| `bash.outputSearchMatches` | integer | `1000` | ≥ 1. Matching lines a retained-output search presents. The search still reports the truthful total over the whole stream. |
| `file.searchPresentation` | string | `"compact"` | One of `detailed`, `compact`, `count`. Compact is the preferred model-facing default for source searches. |
| `file.searchResultBytes` | integer | `65536` | ≥ 1. Aggregate byte bound of the serialized search result. |
| `file.searchLineBytes` | integer | `4096` | ≥ 1. Byte bound of one presented matching line. |

No undocumented hardcoded limit remains in the corrected paths: the `output.read` page bound is now read from configuration, and the search bounds are configured. No new arbitrary ceiling was introduced.

---

## 7. Before-and-after model-facing output measurements

### Managed Bash

The observed defect class, reproduced with a reproducible fixture `seq 1 200000` (produced ≈ 1,248,895 bytes):

| Quantity | Before | After |
|---|---|---|
| stdout produced | ≈ 1.25 MB | ≈ 1.25 MB |
| stdout durably retained | 1,048,576 bytes | 1,048,576 bytes (unchanged) |
| stdout discarded | ≈ 200,319 bytes | ≈ 200,319 bytes (unchanged, reported) |
| retained lines | 165,668 | 165,668 (unchanged) |
| **model-facing presentation** | the entire retained stdout | **4,914 bytes measured** |
| nonzero-exit presentation | full stderr serialization | **691 bytes measured** |

At an approximate 4 bytes per token this is ≈ 1,230 tokens of delivered context instead of the ≈ 260,000 tokens the retained stdout alone would represent; the originally observed figure was ≈ 340,000 tokens. The token figure is an estimate; the **byte** figures are measured and are the authoritative comparison.

Durable retention is unchanged by the presentation correction, and the discarded count is still reported. The raw retained output is **not** duplicated in the provider-bound presentation.

### Native search

Measured model-facing presentation bytes (`native-file-search-presentation-modes`):

| Fixture | compact | detailed | count |
|---|---|---|---|
| 3 matches | 149 | 226 | 204 |
| 300 matches | 6,470 | 14,798 | 211 |

Count presentation is constant-size regardless of match volume and is the cheapest for a large search; compact scales with matches; detailed is ≈ 2.3× compact. At an approximate 4 bytes per token, the 300-match comparison is ≈ 1,618 tokens (compact), ≈ 3,699 (detailed) and ≈ 53 (count). For very small searches count is not cheaper, because its fixed accounting framing dominates — this is reported rather than assumed away.

---

## 8. Provider-bound verification

The delivery path was verified through the **actual request body**, not widget accounting or persisted projection summaries:

- `server.requestBodies()` records every inference request the fixture provider receives.
- `agent-loop-bash-presentation-bounded` extracts the `role: tool` message content for each call identity from the second request body and asserts that it is bounded, carries the preview and the omission statement, and **never** carries `"output"` or `stdoutDiscarded` — the structured serialization is not transmitted alongside the presentation.
- The same check asserts that the committed WAS record *does* keep the whole retained stream and the discarded count, so preview omission is not durable deletion.
- The pre-existing `agent-loop-universal-result-presentation` independently proves, through the request body, that no capability transmits its structured serialization alongside its presentation.

Therefore exactly one representation per tool result reaches the provider, and for managed Bash that representation is now bounded.

---

## 9. Regression results

### Build

`cmake --build engine/build -j16` — **exit 0**, clean under `-Wall -Wextra -Wpedantic -Werror` plus `-Wimplicit-fallthrough=3`.

### Complete native regression suite

`ctest --test-dir engine/build -j16` — **474 entries, 100% passed, 0 failed, exit 0**, 13.55 s.

Baseline before this mission: **468 entries, 100% passed, exit 0**. Delta: +6 new checks. **Every pre-existing regression identity is preserved**; one pre-existing *assertion* was superseded and is documented in §5. The 14 `web-*` regression entries are included in that suite and pass.

### Complete web regression suite

`node --test engine/web/tests/*.mjs` — **177 tests, 177 pass, 0 fail, exit 0**. The web presentation was not touched.

### New checks

| Check | Demonstrates |
|---|---|
| `agent-loop-bash-presentation-bounded` | bounded preview for multi-megabyte stdout and stderr; produced/retained/presented/discarded counts; explicit omission; actual exit status; preserved nonzero exit status with accessible stderr diagnostic; durable retention independent of presentation; raw retained output not duplicated in the provider-bound request |
| `agent-loop-bash-retained-search` | retained-output search on a large stream by execution identity: bounded page, truthful total, `after_line` continuation, discarded reporting, bounded search presentation, no re-execution |
| `agent-loop-bash-retained-pagination` | small deterministic fixture (`seq 1 12`, literal `1` matching lines 1, 10, 11, 12): page one presents 2 of 4 matching lines, scans 12 lines, **cursor = 10** (the last presented match), continuation resumes at line 11 and presents the two lines that scanning alone would have skipped |
| `native-file-search-presentation-modes` | compact default, detailed coordinates and byte offsets, count accounting, count constructs no presentation, unknown mode refused, measured byte cost of all three modes |
| `native-file-search-count-accounting` | recursive multi-file counting, per-file counts, matching-line versus occurrence counts, preserved context lines, cancelled search claiming no counts |
| `bash-native-search-preference-recognition` | recognition of ordinary, line-numbered, recursive, count-only, regex, case-insensitive and fixed-string searches with equivalent arguments; non-equivalent shapes stay usable; Off/Advisory preserved; disabled capability never claimed |

Existing checks retained green and unmodified: the eleven pre-existing `native-file-search-*` checks, `bash-policy-refusals`, `bash-native-preference-policy`, `bash-session-persistent-state`, `bash-session-concurrent-independent`, `bash-queued-command-cancel`, `bash-session-close-settles-queued`, `bash-session-concurrency-bound`, `bash-now-live-output-increments`, `model-catalog-policy-guidance`, `native-bash-run`, `agent-loop-bash-run`, `agent-loop-bash-project-workspace`, `agent-loop-bash-output-retrieval`, `agent-loop-universal-result-presentation`, `agent-loop-external-capability-presentation`, the `execution-*`, `monitor-*`, `web-*`, session, project, inference, protocol and source-edit suites.

### Git diff review

The diff touches only the managed-Bash and native-search presentation paths and their configuration, tests and build registration. No unrelated hotfix, no source decomposition, no parallel subsystem. `~/.alice/alice.json` was not modified: the operator's engine-wide configuration is never overwritten, and the new settings take their compiled defaults when absent.

---

## 10. Files changed

| File | Change |
|---|---|
| `engine/include/alice/engine/persistent_shell.h` | `maximumOutputBytes` documented as per-stream durable retention with `0` = unbounded, and explicitly separate from the model-facing presentation bound |
| `engine/src/persistent_shell.cpp` | zero retention accepted as unbounded; `readStream` retains every byte under unbounded retention and reports discarded bytes truthfully otherwise |
| `engine/include/alice/engine/tool_workers.h` | `BashPresentationSettings`; the session worker takes the presentation bound |
| `engine/src/tool_workers.cpp` | `boundedStreamPreview`; `presentCommandOutcome` rewritten to state identity, disposition, exit status, elapsed time, per-stream previews, produced/retained/presented/discarded counts, explicit omission, the not-retrievable statement and the retrieval/search operations |
| `engine/include/alice/engine/native_capabilities.h` | `NativeBashSettings::presentation`, `outputReadPageBytes`, `outputSearchMatches`; `CommittedExecutionEvidence`; `SearchPresentation`, `searchPresentationFromName`, `SearchMatch`, `FileMatchCount`; `FileSearchSettings::defaultPresentation`; worker match rows carry byte offsets |
| `engine/src/native_bash_capability.cpp` | configured page bound; committed evidence carries discarded counts; `output.read` reports `discardedBytes`; `output.grep` rewritten with a complete scan, truthful total, `after_line` continuation, scan position independent of the cursor, bounded presentation and a concise presentation; declaration guidance updated |
| `engine/src/native_file_search_capability.cpp` | occurrence counting; presentation-mode resolution; count-mode accounting; byte offsets on structured rows; three presentations; context rows carry their own coordinates; symlink exclusion in recursive traversal; capability description and `presentation` parameter |
| `engine/src/command_policy.cpp` | `recognizeSearchEquivalent` and the enabled-capability-gated search claim with regex, case-sensitivity and presentation arguments; established mechanism guidance |
| `engine/src/engine_settings.h` / `engine/src/engine_settings.cpp` | `BashOutputPolicy` and `FileSearchPolicy`; the `bash` and `file` sections of the default document; resolution and rejection |
| `engine/src/production_startup.cpp` | the resolved policies wired into the bash and file-search capabilities |
| `engine/CMakeLists.txt` | the six new checks registered alongside every existing entry |
| `engine/tests/native_capabilities_test.cpp` | `native-file-search-presentation-modes`, `native-file-search-count-accounting`, `bash-native-search-preference-recognition`; the one superseded `grep -r` assertion in `bash-policy-refusals` |
| `engine/tests/agent_loop_presentation_test.cpp` | `checkBashPresentationBounded`, `checkBashRetainedSearch`, `checkBashRetainedPagination` |
| `engine/tests/agent_loop_checks.h`, `engine/tests/agent_loop_test.cpp` | declarations and dispatch for the three new checks |

---

## 11. Remaining limitations

- **Retention of very large streams.** With unbounded retention the retained stream and its committed record grow without limit; the scan for a truthful total is linear over bytes already held in memory. The operator chooses that trade-off explicitly through `bash.retainedOutputBytes`.
- **Count-mode completeness.** Counts cover only what was actually scanned. A scan bounded by the per-file scan bound, the directory-entry bound, a timeout or a cancellation reports incomplete counting rather than a total, and a cancelled search claims no counts at all.
- **Compact summary wording.** The compact summary retains the established `N matches returned.` phrasing so the existing regression assertion is unchanged; it reports the number of matching lines returned.
- **Canonical identity in compact presentation.** Matching lines are grouped under the engine's absolute canonical path, which is the canonical identity every fingerprint verification compares against. It is not shortened to a workspace-relative form.
- **Regex is not semantic analysis.** Regular-expression searching finds matching text. It does not resolve symbols, scopes or types, and the tool guidance says so explicitly.
- **Native-preference equivalence is shape-based.** Only the documented plain shapes are recognized. Any other flag shape stays a legitimate bash operation, and no command is rewritten or substituted.
- **Unverified in this mission:** ordered batches, secret redaction and favourites (carried over from Mission 7), command output treated as untrusted data crossing the context subsystem, and the web widget consumption of live NOW output increments.