# Mission 7 — Managed Bash Execution Rework

**Subproject:** `engine/` (native engine, Alice)
**Authority:** `docs/native-engine/Mission_6_Bash_Parity_Investigation.md`, `docs/Moriarty_Managed_Bash_Implementation_Reference.md`, `docs/Moriarty_Managed_Run_Command_Design.md`, the native coding conventions and the architectural specification.
**Nature of this document:** implementation record. Every correction below is implemented in native C++ over Alice's independent state-machine architecture; Moriarty's TypeScript transport is not reproduced literally. All changes are held **uncommitted** for operator acceptance.

---

## 0. What this mission changed

Mission 6 established that Alice's bash subsystem was structurally sound but behaviourally incomplete, and that a catalog collision silently removed `file.read`. Mission 7 implements the corrections across six stages. The governing acceptance standard is the working behaviour of Moriarty's managed Bash implementation, corrected for its known defects and integrated into Alice's native architecture.

The implementation introduced one new component — the persistent shell session — and reworked the capability registry, the native bash capability, the Bash session worker, the agentic loop's dispatch, the tool worker, the session store and NOW. No second process-execution implementation, no second evidence database, no scheduler, no dispatch table, no Boolean-flag lifecycle duplication and no operator approval prompts were introduced.

---

## 1. Stage 1 — Capability registration correctness (defect D1)

**Correction.** `CapabilityRegistry::registerLocal` (`engine/src/protocol_capabilities.cpp`) no longer replaces a same-namespace entry. Capabilities of one namespace now **coexist**: registering a second capability in an established namespace adds it beside the first. A registration carrying an operation address that is already registered is a **duplicate** and is refused explicitly with an error naming the operation and its existing participant, `executed:false`. The silent replacement that removed `file.read` when `file.search` registered no longer occurs.

**Verified production catalog.** `file.read` and `file.search` both survive registration under participant `native-engine`, both appear in `catalog()`, both resolve through `hasOperation`/`findOperation`, and each invocation routes to its own implementation. No obsolete tool name was restored: the catalog names remain the sanitized dotted addresses (`file_read`, `file_search`, `bash_run`, …). Regression `capability-file-namespace-catalog` (T9) demonstrates this and fails against the previous replacement semantics.

---

## 2. Stage 2 — Unified Bash execution authority

### 2.1 One execution authority

The competing paths identified by Mission 6 (M1: `AgentLoop::dispatchNext` intercepting `bash.*` and routing to `BashSessionWorker` while `NativeBashCapability` was registered but unreachable) are eliminated. `AgentLoop::dispatchNext` no longer intercepts `bash.*`: every invocation, including bash, is dispatched through a `ToolWorker` into the universal capability registry, exactly like every other capability. `NativeBashCapability` is now the declared front for bash and owns the session lifecycle. There is one execution authority for bash and one publication path.

### 2.2 The genuine persistent shell process

A new component, `PersistentShellSession` (`engine/include/alice/engine/persistent_shell.h`, `engine/src/persistent_shell.cpp`), owns one long-lived shell child per session. This is a genuine persistent Bash process, not a persistent worker object launching a disposable shell:

- The shell is spawned once as `/bin/bash --noprofile --norc -s` (falling back to `/bin/bash` when the configured program is absent), in its own process group.
- Each command is dispatched into the shell as one stdin line carrying the command **base64-encoded**, so the command text is never re-quoted through the shell and ordinary output can never settle an execution.
- **Shell state, the working directory and the environment survive between invocations**: a command's `cd`, `export` and variables are retained for the session.
- Completion and the **actual exit status** arrive through an **independent control channel** (descriptor 3), never through spoofable command output. The command's stdout and stderr are captured on their own descriptors (4 and 5) by the dispatch line's own redirections.
- A dispatch settles only after its `DONE` and `READY` control lines are observed **for its own nonce** — the **verified reuse boundary** — and only then is another command admitted. A line whose nonce does not match the pending dispatch is ignored, so protocol-spoofed output cannot settle an execution.
- Cancellation reaches the command's **descendants** (via a bounded `/proc` parentage walk, SIGTERM then SIGKILL after the cancel grace) and **spares the shell** wherever the command ends; if the reuse boundary is never re-established within the boundary grace, the shell is ended and the dispatch is reported as what actually happened.
- The dispatch deadline is self-enforced from the one authoritative deadline policy; a timeout or cancellation claims **no exit status**, because none was earned.

### 2.3 Retained infrastructure

The existing consolidated lifecycle is preserved where applicable: the one authoritative `DeadlinePolicy`, the independent `ExecutionDeadlineMonitor`, the truthful terminal-settlement contract, the deterministic result identity (`invocationRecordId + ":result"`), per-session serialization, and the RAII reaping of an unreaped child. `ProcessExecution` remains the documented per-command child execution with its own green regression checks; the persistent shell is the bash execution authority and does not duplicate it.

### 2.4 Concurrency and serialization

Independent sessions run concurrently (each owns its own persistent shell and state machine); execution within each session is serialized (one dispatch at a time, queued behind it). The session path now has the bounds the capability path previously had: `maximumConcurrentSessions` (default 8) and `maximumQueueDepth` (default 64), both reported explicitly rather than silently exceeded (regression `bash-session-concurrency-bound`, T14).

### 2.5 Verified behaviour (observed Moriarty behaviours, native architecture)

Regression `bash-session-persistent-state` demonstrates, through the real capability: explicit `cwd` control establishing the session directory; `cd` then `pwd` reporting the persisted directory; `export` then reading the variable by a later command; a failing command reporting its **actual exit status 2** with independent stderr and empty stdout; a succeeding command with exact stdout and **empty, unmerged** stderr. Regression `bash-session-concurrent-independent` demonstrates two independent sessions with no cross-session output contamination.

---

## 3. Stage 3 — Execution policy

**One authoritative structural classifier.** `engine/include/alice/engine/command_policy.h` and `engine/src/command_policy.cpp` provide `evaluateCommand`, applied at the single admission stage preceding `bash::EXECUTE` (in `NativeBashCapability::runCommand`). It is a refusal classification, not an approval gate: nothing asks an operator to approve anything and no execution depends on approval.

**Structural, not naive.** Classification reads real shell syntax: single and double quotes, backslash escapes and `$(...)`/`${...}` substitutions are tokenized as shell syntax, so a **quoted literal character is never mistaken for a shell operator**. `echo "a && b"`, `printf '%s' '>'` and `echo $?` are allowed. A raw-text regex gate is deliberately absent.

**Refused structures** (the mandatory operator restrictions): command chaining (`&&`, `;`, `||`), pipelines (`|`, `|&`), shell redirection (`>`, `>>`, `<`, `2>&1`, any fd redirection), `sleep`-based waiting, unmanaged background (trailing `&`, `nohup`, `disown`), and circumvention through shell wrappers (`sh`, `bash`, `zsh`, `ksh`, `dash`, `eval`). A command whose syntax cannot be classified is refused **conservatively** rather than accommodated on a guess.

**Native preference enforcement (default).** High-confidence, single-command, redirection-free, plain-argument equivalents are refused with an **actionable** report naming the actual registered capability and its usable arguments:

| Command | Registered alternative | Usable arguments |
|---|---|---|
| `cat <file>` | `file.read` | `{path}` |
| `head -n <n> <file>` | `file.read` | `{path, end_line}` |
| `tail -n <n> <file>` | `file.read` | `{path, start_line}` |
| `sed -n '<a>,<b>p' <file>` | `file.read` | `{path, start_line, end_line}` |
| `grep <pattern> <target>` / `rg …` | `file.search` | `{pattern, path}` |

Nothing outside these shapes is claimed equivalent (a flag-shaped search such as `grep -r` is allowed, never rewritten). The classifier **never rewrites the command and never substitutes an operation**.

**Explicit working-directory control.** The `cwd` parameter of `bash.run`/`bash.session.run` is engine-issued shell syntax (`builtin cd -- …`), validated as an existing directory, resolved absolute or relative to the session's current working directory. A model-authored `cd` prefix inside the command is not required.

**Truthful refusal recording.** A refused attempt is committed through the ordinary tool-result path with status `refused`, `executed:false`, and the original command text preserved; **no execution record** is committed for it (`ToolWorker` skips the execution record when the capability's refusal states nothing was executed). Regression `bash-policy-refusals` (T5/T6 equivalent) demonstrates chaining, pipeline, redirection, sleep, background, wrapper and native-equivalent refusals plus quoted-literal passage.

**Model informed.** The provider-facing `bash_run` declaration states the execution policy and names the native alternatives before the model attempts prohibited operations (regression `model-catalog-policy-guidance`, T10). The restrictions are stated in the declaration the adapter encodes, exactly once per tool.

Interactive command approval is **explicitly excluded** and was not introduced.

---

## 4. Stage 4 — Output and execution evidence

- **Independent streams.** stdout and stderr are captured separately from the dispatch (descriptors 4 and 5), with per-stream retained bounds, discarded-byte counts and chunk accounting. Where capture is genuinely merged it is never presented as separation; the persistent shell uses pipes, so separation is real.
- **Real exit codes.** `WIFEXITED`/`WEXITSTATUS` and signal handling are preserved from the consolidated lifecycle. Cancellation, timeout, loss and launch failure are **distinct** reported facts and are never collapsed; cancellation, timeout and loss claim no exit status.
- **Live output through NOW.** `NowTracker` gained `commandOutput(sessionId, invocationId, stream, text)` and `SessionNow::commandOutputs`; `BashSessionWorker::RUNNING` publishes each bounded increment it reads, non-blocking. Increments dropped at the bound are reported truthfully. Regression `bash-now-live-output-increments` (T12).
- **Durable evidence through the existing WAS infrastructure.** No second evidence database: the invocation's tool worker commits the result and its execution record through the existing `SessionStore` boundary. The settled result carries exit status, per-stream output, bounded/discarded counts, chunk count, capture completeness and the shell's process identity where alive (D15).
- **Delivery vs retention limits separated.** The durable output retention bound (`maximumOutputBytes` per stream) is separate from the model-facing delivery page bound (the reading operation caps its page at 64 KiB and reports when it did).
- **Retrieval without re-execution.** `bash.execution.output.read` and `bash.execution.output.grep` read the **committed** result by execution identity through `SessionStore::fetchToolResult` (a new bounded indexed read over the existing records), with byte-offset pages, continuation by position, complete matching lines with byte offsets and line numbers, and an invalid-regex refusal at the boundary (correcting Moriarty limitation §14.7). Zero matches is a success, never a failure. A command is **never re-executed** to retrieve its output. Regression `agent-loop-bash-output-retrieval` (T11) demonstrates exact retrieval, exact search, zero-match success and `commandsExecuted == 1` throughout.

---

## 5. Stage 5 — Session control and lifecycle

- **Universal capability contract.** The `bash` namespace declares the `session` resource (`sessionId` selector: `run`, `status`, `close`) and the `execution` resource (`executionId` selector: `status`, `cancel`, `output.read`, `output.grep`), plus the `sessions` listing operation. The adapter already encodes `namespace.resource.operation` with a required receiver selector; no adapter change was needed.
- **Event-driven delivery retained.** Alice's outstanding-invocation delivery gate already waits without re-executing, so Moriarty's synchronous polling and claim-ticket delivery were **not** imported. Managed completion waiting is unnecessary in Alice's architecture and is recorded as such (Mission 6 §5.3).
- **Blocking publish path corrected (D12).** The Bash session worker no longer publishes results itself; the command settles into the deferred invocation that produced it, and the tool worker publishes through the established non-blocking `Submitted<...>` + `takeCompletedFor` pattern. The 30 s blocking poll loop is gone.
- **Queued-command deadline defect (D14/M11) — investigated and corrected.** A command still queued behind a running command is now settled **truthfully before it executes**: `cancelExecution` removes it from the queue and settles its deferred identity with a cancelled settlement stating it never executed (`executed:false`). It is never later executed against a settlement that already committed, and its real output is never lost to a duplicate-record refusal. Regression `bash-queued-command-cancel` (T7) demonstrates this.
- **Stop settles active and queued work truthfully (D13).** `AgentLoop::loop::SHUTDOWN` now requests cancellation of every dispatched worker, so a running command is terminated and a queued command is settled truthfully. Engine shutdown requests every persistent session to close (`NativeBashCapability::requestShutdown`), and the session worker's `SHUTDOWN` settles the running dispatch and every queued command truthfully and ends the shell — nothing is orphaned silently. Regression `bash-session-close-settles-queued` (T13).
- **Pause preserved.** Pause gates automatic inference delivery only; tool workers and bash executions continue, with the established delivery-gate semantics (`agent-loop-pause-preserves-outstanding` stays green).

---

## 6. Stage 6 — Acceptance

### Regressions added

| Check | Demonstrates |
|---|---|
| `capability-file-namespace-catalog` | T9 — `file.read` and `file.search` coexist and resolve; duplicate registration refused |
| `bash-policy-refusals` | T5/T6 — structural refusals, quoted literals pass, native-equivalent actionable refusals |
| `bash-session-persistent-state` | persistent cwd/env/shell state, independent streams, actual exit status, no contamination |
| `bash-session-concurrent-independent` | independent concurrent sessions, no cross-session contamination |
| `bash-queued-command-cancel` | T7 — queued command settled truthfully before execution |
| `bash-session-close-settles-queued` | T13 — session close settles active and queued work truthfully |
| `model-catalog-policy-guidance` | T10 — provider-facing declaration carries policy and native alternatives |
| `bash-now-live-output-increments` | T12 — live bounded output increments to NOW |
| `bash-session-concurrency-bound` | T14 — session and queue bounds reported, not silently exceeded |
| `agent-loop-bash-output-retrieval` | T11 — retrieval and search by execution identity without re-execution |

### Existing checks retained green (not rewritten)

`native-bash-run`, `agent-loop-bash-run`, `agent-loop-bash-project-workspace`, `project-bash-working-directory`, `registry-persistent-worker-identity`, the `execution-*` checks, the `monitor-*` checks, the repetition checks, and the full agent-loop, session, project, inference, protocol, web and source-edit suites.

### Verification results

The native engine builds clean under the established warning flags (`-Wall -Wextra -Wpedantic -Werror`). The complete CTest suite was run: **360 of 360 tests passed** (exit code 0), covering the native engine and the web checks (`engine_web_test`). No test failed and none was rewritten; the ten Mission-7 regressions above are part of the 360. The web presentation was not touched, so `npm run test:web` is unchanged; the web regression coverage is the CTest `web-*` checks within the suite.

### Known limitations and remaining decisions

- **Persistent interactive shell mode.** Alice implements managed per-command execution inside a persistent session container (established operative mode, Mission 6 R2). Persistent interactive shell state is implemented here as genuine shell persistence across dispatches; a separately declared interactive mode remains an operator scope decision (Q7).
- **Ordered batches** with `stop_on_error` (Q1) and **secret redaction/retention/favourites** (Q5, D18) remain operator decisions and were not introduced.
- **Command output as untrusted data** (Q4, D19) crosses the context subsystem and was not enforced here; output is committed verbatim and delivered as a tool message.
- **Live NOW consumption.** NOW publishes bounded live increments; the web widget consumption of `commandOutputs` is presentation work not wired in this mission. The publisher and its bound are implemented and regression-tested.
- **Retrieval addressing.** `bash.execution.*` retrieval addresses executions tracked by this engine since startup (bounded, evicted with reported absence). A result that was never committed stays missing; durable retrieval reads the existing committed records.
- **`ProcessExecution`** remains the documented per-command child execution with its own green checks; it has no bash production consumer after the persistent shell became the authority, and its single-pipe contract is retained rather than extended, since stream separation is implemented where bash actually executes.

---

## 7. Architectural constraints honoured

- One execution authority for bash (the capability's persistent session).
- No second evidence database (the existing `SessionStore` boundary, extended not replaced).
- Independent registered state machines (the session worker and the shell own their own lifecycle and progression).
- No synchronous blocking of scheduler progression (the worker's wait is non-blocking; publication uses the established non-blocking submission pattern).
- No duplicate lifecycle flags.
- No fabricated settlement (cancellation, timeout and loss claim no exit status; refusals state nothing was executed).
- No operator approval prompts and no approval-dependent execution.
- No general architectural redesign; Rule 0 (user requests never become stale) is not weakened.

All changes are held **uncommitted** for operator acceptance.