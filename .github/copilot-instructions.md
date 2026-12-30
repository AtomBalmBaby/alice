# build and test

this system has 32 hardware threads.
##  run ctest

`ctest --test-dir engine/build -j16`

## run cmake 

`cmake --build engine/build -j16`

## Investigation

the alice database is located in `~/.alice/engine` 

## self-help

### use this section here for important notes/recipes/skill about developing alice.  Feel free to add or revise whatever you see fit. It's a note for Future You

### Mission 12 — capability presentation and retained output (recipe for Future You)

Managed Bash has three separate boundaries. Do not conflate them:

- execution capture (`PersistentShellSession::readStream`) drains rather than obstructs;
- durable retention (`bash.retainedOutputBytes`, per stream, `0` = unbounded);
- model-facing presentation (`bash.presentation.stdoutBytes` / `stderrBytes`, default 4096 each).

Increasing durable retention must never increase what reaches the inference context, and preview omission is not durable deletion. Discarded bytes are not retained and must never be reported as retrievable.

The provider receives exactly one representation per tool result: the committed `presentation`, never the structured serialization. Verify that through `server.requestBodies()` in an agent-loop check, not through widget accounting or projection summaries.

Retained-output pagination: the scan position is independent of the continuation cursor. Scanning on for the aggregate total must never advance the cursor beyond unpresented matches; the cursor is the last presented match. Use small deterministic fixtures for matching, counting and pagination, and reserve large-output fixtures for retention, presentation and performance boundaries.

`file.search` presentation modes: `compact` (default), `detailed` (line, byte offset, byte length) and `count` (matching lines and occurrences, per file). Prefer native `file.search` over shell grep for source searching, structural enumeration, recursive searching and counting — but never claim regex search is compiler-level semantic analysis.

Engine-wide configuration lives in `~/.alice/alice.json`. New settings take compiled defaults when absent; the operator's file is never overwritten. A wrong-typed or out-of-bound value fails startup resolution rather than being silently defaulted.

### Managed Bash session lifecycle — a dead shell must never be a dead end (note for Future You)

A bash session's shell can end without the operator closing the session: `exit`, a
cancellation whose reuse boundary is never re-established (`endShell()`), or an
observed stream/control-channel closure. When that happens the session instance
reaches `bash::SHUTDOWN` and then `system::FINISHED`, and its execution thread
terminates.

Never admit work into a finished instance. `BashSessionWorker::submitWork` refuses
a finished instance, and `NativeBashCapability::ensureSession` retires one and
establishes its replacement, so the next command settles instead of sitting
outstanding forever. An explicitly closed session (`shutdownRequested()`) stays
closed and its next command is refused truthfully — that refusal is not a hang.

Diagnosing an outstanding invocation: read the session's committed records in
`~/.alice/engine/engine.db` (`session_records`, ordered by `seq`). A result reading
"the persistent shell is no longer alive" followed by an invocation that never
commits is this defect, not a slow command. The deadline monitor only resolves it
after the operation deadline (30 minutes by default), so it is not a safety net a
model can rely on.