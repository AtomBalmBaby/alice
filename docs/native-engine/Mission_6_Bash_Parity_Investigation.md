# Mission 6 — Managed Bash Parity Investigation

**Subproject:** `engine/` (native engine, Alice)
**Reference point:** HEAD `87f25e44254e411161302d3b36076a73ed03f16b`, branch `main`. `git.status()` at the start of this mission observed an empty staged, unstaged and untracked set (observation `e65c3a87-50fd-484a-a263-236aa3cd3d47`); the only working-tree change it now carries is this document (observation `4a498947-477d-4048-8d83-41f4b91c3b77`), uncommitted as required.
**Date:** 2026-12-26
**Nature of this document:** investigation and specification only. **No production code was changed.** This document is held **uncommitted** for operator acceptance.

**Objective:** behavioural parity between Alice's native `bash.run` subsystem and Moriarty's managed run-command behaviour, achieved **through Alice's own independent state-machine architecture** — not literal implementation parity with Moriarty's TypeScript execution architecture.

---

## 0. Evidence basis and its limits

### 0.1 What was read

Alice-side sources, read directly at the reference point above:

| Component | Files |
|---|---|
| Consolidated child execution | `engine/include/alice/engine/process_execution.h`, `engine/src/process_execution.cpp` |
| Deadline policy | `engine/include/alice/engine/execution_deadlines.h`, `engine/src/execution_deadlines.cpp` |
| Independent deadline monitor | `engine/include/alice/engine/execution_monitor.h`, `engine/src/execution_monitor.cpp` |
| Bash capability | `engine/include/alice/engine/native_capabilities.h` (lines 274–452), `engine/src/native_capabilities.cpp` (lines 1060–1668) |
| Tool workers | `engine/include/alice/engine/tool_workers.h`, `engine/src/tool_workers.cpp` |
| Agent loop dispatch | `engine/src/agent_loop.cpp` (lines 516–620, 951–1038, 1258–1354) |
| Registration | `engine/src/production_startup.cpp` (lines 300–491) |
| Capability registry semantics | `engine/src/protocol_capabilities.cpp` (lines 225–300, 381–480) |
| Model-facing adapter | `engine/include/alice/engine/model_tool_adapter.h`, `engine/src/model_tool_adapter.cpp` |
| Repetition guard | `engine/include/alice/engine/tool_repetition.h` |
| Session records, NOW | `engine/include/alice/engine/session.h` (lines 100–200, 936–1100), `engine/src/session.cpp` (lines 1185–1200) |
| Existing regression inventory | `engine/CMakeLists.txt` (lines 485–547, 673–715) |

Documentation-side authorities:

- `docs/Moriarty_Managed_Run_Command_Design.md` (534 lines) — the design agreement, including its own §0.1 reconciliation against Moriarty HEAD `68daae7dce94424894c0f11b5215f6389f1bdd0e`.
- `docs/native-engine/Native_Coding_Conventions.md` — mandatory, including §10 boundary discipline and the in-force command restrictions.
- `docs/Moriarty_0.2.0_Native_Engine_Specification.md` §4, §5, §6, §7.2 (lines 125–208).
- `docs/native-engine/pre-alice/Mission_16_Consolidated_Execution_Subsystem.md`, `Mission_11_Native_Agentic_Loop_Closeout.md`, `Mission_17_Compact_Tool_Invocation_Transactions.md`, `Mission_18_Compact_Tool_Result_Transactions.md`.
- `docs/native-engine/Mission_3_Native_File_Reading.md`, `Mission_4_Native_File_Search.md`.
- `docs/bug-reports/2026-12-24-mission16-bash-worker-reuse-defect.md`, `2026-12-26-mission5-inference-scheduling-delivery-defect.md`.

### 0.2 A limitation that must be stated, not papered over

**Moriarty's Week 51 managed Bash implementation source is not present in this repository.** `src/` in this workspace is Alice's own `src/` (`core`, `runtime`, `daemon`, `mcp`, `cli`, `security`); a search for `run_command` or `TerminalShellIntegration` under `src/` returned no matches, and no TypeScript extension tree exists here. Every Moriarty-side claim in this document therefore comes from `docs/Moriarty_Managed_Run_Command_Design.md`, which is itself a **design agreement and a reconciliation record**, and §15 of that document states plainly that it is not a claim that the current tool passes its own gates.

Consequence for this investigation: the Moriarty column of the parity matrix states the **required behaviour**, sourced to a design clause. Where the design and a subsequently established operator requirement disagree, §2 below resolves it. Where a Moriarty implementation fact is needed as evidence rather than as a requirement, it is marked **unverified** rather than asserted.

### 0.3 Confirmed findings versus hypotheses

Every finding below is labelled:

- **[C] Confirmed** — established by direct reading of the Alice source at the reference point, with the file and line named.
- **[H] Hypothesis** — a reasoned expectation from the architecture that has **not** been exercised. It is never presented as an observed result and must be confirmed by the regression checks §8 requires before it is acted upon.

No test or build was run for this mission. That is deliberate: this mission changes no code, and the mission constraints exclude unnecessary full-suite verification. Where a **[C]** finding rests on an inference about *runtime* behaviour rather than on the code text itself, it is demoted to **[H]**.

---

## 1. Reconciliation: original design versus established operator requirements

Four places where the design document differs from requirements established afterwards. The **established requirement** column governs.

| # | Design clause | Subsequently established requirement | Governing authority | Resolution for Mission 7 |
|---|---|---|---|---|
| R1 | §8 line 89 and §8 rule 1: "Do not try to intercept every possible shell spelling using regex"; keep an escape hatch for legitimate complex shell work. §8 table treats `2>&1` as *guidance*, warn or soft-refuse only when merging is "demonstrably redundant". | "no `sleep`, no output redirection, no command chaining in a single managed invocation, and no circumvention through shell wrappers or artificial waiting." | `Native_Coding_Conventions.md` §10 (Status: **Mandatory**), plus §2's rule that a reviewer treats a violation as a correctness defect | **The operator restriction is stricter and governs.** Output redirection, chaining within one managed invocation, and `sleep`-based waiting are prohibited outright, not merely discouraged. The design's regex caution constrains *how* detection is implemented (a real shell-syntax classification with conservative fallback, never a naive substring gate), **not whether the restriction applies**. The escape hatch survives only for legitimate shell composition that is neither a chain, a redirection, nor artificial waiting. |
| R2 | §5 lines 225–229: support **both** persistent-shell mode and managed per-command mode, "prefer persistent-shell reuse for interactive multi-step workflows". | `Native_Coding_Conventions.md` §10 and the specification's "no synchronous blocking work" rule; Alice's consolidated execution launches one `/bin/sh -c` child per command and has no interactive shell state. | Alice's own established execution subsystem (Mission 16) | Alice's current mode is **managed per-command execution inside a persistent session container**. That is accepted as the operative mode. Persistent interactive shell state (`cd`, `export`, aliases) is **not** implemented and must not be pretended. Any future persistent-shell mode is a distinct, explicitly declared capability, never an implicit claim. |
| R3 | §8 rule 6: native-preference mode configurable `off` / `suggest` / `soft-refuse`, "clear default informed by tests". | Mission 4 states its origin as replacing `grep`, `find`, `sed` and shell pipelines with the native capability; Mission 3 states native file reading is "the preferred mechanism for source inspection"; those declarations already assert preference to the model. | Missions 3 and 4, already shipped | Native preference for **file reading and file searching is the operative default**, not an opt-in. The configurable modes remain an operator decision (§10 Q2) but the default must not weaken the established preference. |
| R4 | §9 line 384 and §4.3: validate scope at each invocation; approvals; ordered batches with `stop_on_error`. | **Operator direction, 26 December 2026:** interactive command approval is explicitly **out of scope for Mission 7**. Alice's future authorization and permission architecture will be designed separately. Do not introduce operator approval prompts or approval-dependent execution. | Operator disposition | Alice's absence of command approval is a **known architectural difference, not a defect requiring correction**. Mission 7 introduces no approval prompt and no approval-dependent execution; the design's per-invocation scope validation is answered by the operating-system boundary plus the capability's explicit resource boundaries, and that is recorded rather than treated as a gap. Ordered batches remain deferred (Q1). |

**Rule 0 of the design (line 37) — "user requests never become stale" — is honoured by Alice already** and must not be weakened by any Mission 7 change: no shell state, log, deadline or execution status may supersede an operator direction.

---

## 2. Parity matrix

Source references are given for both sides. Alice references are file:line at the reference point; Moriarty references are design clauses.

### 2.1 Execution policy (§ Investigation scope 1)

| Feature | Moriarty requirement | Alice current implementation | Parity | Class |
|---|---|---|---|---|
| Single-command invocation | §4.2: one `{"command": ...}` per invocation; §4.3: ordered batches as an explicit array, never model-authored `&&`/`;` | No constraint at all. `NativeBashCapability::invoke` validates only that `command` is non-empty (`native_capabilities.cpp:1563-1571`); `BashExecutionWorker::validate` only rejects empty (`native_capabilities.cpp:1208-1216`); `ProcessExecution::start` only rejects empty (`process_execution.cpp:87-91`) | **Absent** | Missing capability **[C]** |
| Prohibition of chaining | Design §4.3 + established operator restriction R1 | Nothing detects or refuses `&&`, `;`, `\|`, `&`. The capability declaration states outright: "No editor command policy is applied" (`native_capabilities.cpp:1480`) | **Absent** | Missing capability **[C]** |
| Prohibition of output redirection | Design §6 line 274 ("Do not require `2>&1`, `1>&2`, `tee`…") + operator restriction R1 | Nothing detects `2>&1`. Worse: Alice **itself merges the streams**, so redirection is not merely permitted but structurally meaningless (§2.3) | **Absent, and inverted** | Defect **[C]** |
| Prohibition of `sleep` | Operator restriction R1; design §8 row "`sleep 10; cat /tmp/log` as polling" | Nothing detects `sleep`. Note separately: the engine's **own** code contains a blocking `sleep_for` poll loop (`tool_workers.cpp:916-925`) — a violation of the specification's no-blocking rule in Alice's own implementation, not a policy gap | **Absent** | Missing capability **[C]**; secondary defect **[C]** |
| Discouraging shell-based file read/search | Design §1.4, §8 rows for `sed`/`cat`/`grep`/`rg`/`awk`; native alternatives exist (`file.read`, `file.search`) | No classifier, no refusal. Native alternatives exist but are **not offered by the production catalog** (§5.1 defect D1) | **Absent** | Missing capability **[C]** |
| Actionable refusal naming a valid native alternative | Design §4.5 `{"executed":false,"error":{"code":"prefer_native_tool","tool":...,"args":...}}`; §8 rule 3 | No such refusal exists for any command class. The refusal vocabulary does exist generically (`protocol::ProtocolError` carries `failure`, `executed`, `retryable` — `native_capabilities.cpp:80-91`), so the shape is available; no producer uses it for policy | **Absent** | Missing capability **[C]** |
| Shell syntax parsing / classification | Design §8 rule 1: tokenizer/AST for the chosen dialect, conservative fallback; never a naive substring gate | No parser of any kind exists in the engine | **Absent** | Missing capability **[C]** |
| Intra-invocation repetition | Design §8 row "repeated `npm test` merely to obtain omitted output" | `ToolRepetitionGuard` intercepts the same operation + canonical arguments with unchanged results, threshold 3, bounded lookback (default 20), consulted at both workers' `ADMIT` state (`tool_workers.cpp:213-285`, `715-777`) | **Partial** | Gap **[C]**: identical-command repetition is caught; **circumvention is not** — `cd x && same`, an added `2>&1`, or a whitespace/quoting variant produces a different canonical argument identity and is never intercepted |
| Policy validation positioned before shell execution | Design §3 diagram: policy/preflight sits above the execution coordinator; §8 rule 5: a refusal is itself a durable attempted-invocation event | No policy stage exists, so the question of ordering is moot. The nearest existing correct precedent is the repetition admission, which refuses **before** `EXECUTE` and commits the refusal as the correlated result with `intervention` metadata and **no execution record** (`tool_workers.cpp:265-281`, `452-455`) | **Absent** | The precedent to extend is confirmed present **[C]**. The policy stage is a refusal classification, not an approval gate: no approval-dependent execution is introduced. |
| Approval / preflight scope validation per invocation | Design §9 line 384 | No command approval subsystem exists in Alice **[C]** | **Known architectural difference** | **Not a defect and not corrected.** Out of scope for Mission 7 by operator direction; Alice's authorization and permission architecture will be designed separately. No operator approval prompts and no approval-dependent execution are introduced. |

### 2.2 Persistent and concurrent Bash sessions (§ Investigation scope 2)

| Feature | Moriarty requirement | Alice current implementation | Parity | Class |
|---|---|---|---|---|
| Session creation, selection, reuse, retirement | §4.0–§4.1: `bash(sessionId)`, `bash.sessions()`, `bash(sessionId).close()`; stable identities; health | One `BashSessionWorker` per session, created lazily in `AgentLoop::ensureBashWorker` and held as a `weak_ptr` in `bashWorkers_` (`agent_loop.cpp:1003-1038`). Reuse across inference turns is real: `submitWork` delivers to the existing instance (`tool_workers.cpp:584-597`). **No model-facing session address at all**: the `bash` namespace declares only `run` (`native_capabilities.cpp:1483-1491`) | **Partial** | Reuse confirmed **[C]**; addressing absent **[C]** |
| Working-directory persistence | §5 lines 215–221: default cwd from project/session, passed separately from the command; `set_shell_cwd` | Working directory resolved **once at construction** from the session's project association (`agent_loop.cpp:1017-1032`) and handed to `ProcessExecution`, whose child `chdir`s before exec (`process_execution.cpp:186-187`). The engine's process-wide cwd is never changed — correct. But it is **fixed for the session's lifetime**; no per-invocation `cwd`, no `set_shell_cwd` | **Partial** | No-`cd`-prefix behaviour is satisfied **[C]**; mutability absent **[C]** |
| Environment persistence | §5 lines 220, 231–238: session environment overrides, fingerprints recorded, secrets excluded | **No environment support whatsoever.** `ProcessSettings` has no environment member; the child inherits the engine's environment through `execlp` (`process_execution.cpp:189`). Nothing is recorded about the environment in evidence | **Absent** | Missing capability **[C]** |
| Per-session command serialization | §11.1: "Per-session serialization is mandatory: one foreground command at a time" | Real: one `currentWork_` and one `process_` per instance; `RUNNING` pumps until settled before the next item is dequeued (`tool_workers.cpp:680-864`). Matches specification §6 line 174 ("a persistent Bash session … queues access to its serialized stream") | **Parity** | Confirmed **[C]** |
| Queue boundedness | Design implies bounded, observable sessions | `workQueue_` is an unbounded `std::vector` (`tool_workers.h:327`); no queue limit, no queue-depth reporting | **Absent** | Gap **[C]** |
| Cross-session concurrency | §11.1: allowed across independently identified sessions, with configurable limits | Real: each session owns its own loop, its own bash worker and its own `ProcessExecution` instance. Capability-side bound exists (`maximumConcurrentWorkers = 32`, enforced at `native_capabilities.cpp:1607-1615`); the session-worker path has **no** bound. `execution-independent-concurrent` and `agent-loop-multiple-sessions` cover it | **Parity (with a gap)** | Confirmed **[C]**; no bound on the session path **[C]** |
| Process identity and ownership | §5.1 line 264: PID, process group "where permitted" | `ProcessExecution` holds `childPid_` and `childGroup_` and exposes them (`process_execution.cpp:372-380`), but **neither is recorded in committed evidence**. The committed metadata is `executionOrigin`, `executionProject`, `termination`, `incompleteOutput`, `outputBounded` (`tool_workers.cpp:876-908`) | **Partial** | Identity exists in the execution, absent in evidence **[C]** |
| Cancellation | §7 lines 296: explicit, idempotent, group kill, reaping, orphan detection | Confirmed and strong: `requestCancellation` → `pump` applies `kill(-group)` and a direct child signal, then reaps (`process_execution.cpp:288-315`, `397-412`). `BashSessionWorker::cancelExecution` refuses an identity that is not executing (`tool_workers.cpp:615-647`); `AgentLoop::cancelInvocation` refuses an unknown identity (`agent_loop.cpp:516-581`); `session.agent.cancel_invocation` is model/operator-facing (`session_capabilities.cpp:1412-1416`). Measured termination 5 ms per Mission 16 §7 | **Parity** | Confirmed **[C]** |
| Deadlines | §7 lines 291–294: three distinct timeout fields | One policy: `DeadlinePolicy` default 30 min, per-operation overrides, `settlementGrace` 15 s, loaded once and shared by the execution and the monitor (`execution_deadlines.h:35-68`, `production_startup.cpp:398-416`). Enforced by the execution itself (`process_execution.cpp:455-468`) and independently by the monitor (`execution_monitor.cpp:191-245`). **`toolCallWaitMs` / `hostWaitTimeoutMs` equivalents do not exist** — Alice has no synchronous tool-call wait concept | **Partial** | One-authority deadline is parity **[C]**; distinct wait semantics absent **[C]**, but Alice's event-driven delivery gate makes a synchronous wait unnecessary (see §4) |
| `timed_out` never masquerading as exit 0 | §7 line 292 | Confirmed: `timedOut` is a distinct reported fact and produces `succeeded=false` with its own message on both paths (`native_capabilities.cpp:1336-1343`; `tool_workers.cpp:842-849`, `900-902`) | **Parity** | Confirmed **[C]** |
| Cancellation distinct from ordinary outcome | §7 line 292; specification §4 line 144 | Confirmed: `cancelled` and `timedOut` are separate members and separate reported metadata (`tool_workers.cpp:895-902`) | **Parity** | Confirmed **[C]** |
| Descendant cleanup / orphan detection | §7 line 296 | Confirmed: bounded descendant grace then group termination, with `incompleteOutput` stated (`process_execution.cpp:440-453`); inherited descriptors closed before exec (`process_execution.cpp:177-181`, `513-524`) | **Parity** | Confirmed **[C]** |
| Shutdown reaping | §7 line 298: "Session close with active jobs requires a documented decision … never orphan silently" | Partially. `bash::SHUTDOWN` terminates a running command (`tool_workers.cpp:939-947`), and `ProcessExecution`'s destructor reaps an unreaped child (`process_execution.cpp:65-81`). **But nothing ever calls `requestShutdown()`**: `AgentLoop::loop::SHUTDOWN` goes straight to `FINISHED` (`agent_loop.cpp:1326-1331`) and never touches `bashWorkers_`. Cleanup happens only implicitly through destruction | **Partial** | Implicit RAII cleanup confirmed **[C]**; explicit session-close policy absent **[C]** |
| Pause behaviour | §7.2 "Paused: queue events and do not start inference" | Pause gates automatic inference delivery only; tool workers and bash executions continue (`agent_loop.cpp:1305-1322`, documented at `agent_loop.cpp:1313-1317`). `agent-loop-pause-preserves-outstanding` covers it | **Parity (for the execution half)** | Confirmed **[C]** |
| Stop behaviour | §7.2 "Stopped: cancel or retain executions according to the stop policy" | `stopped_` → `loop::SHUTDOWN` → `FINISHED`. **No stop policy for executions is stated or implemented** | **Absent** | Open decision D4 (§10) |
| Restart reconciliation | §7 line 299: reconcile persisted "running" with OS reality; mark `lost`/`unknown`, never infer success | Strong. Outstanding invocations are recovered from authoritative records (`agent_loop.cpp:933-949`); the monitor recovers and monitors them and **never re-executes** (`execution_monitor.h:23-27`); an uncaptured origin is not actioned (`execution_monitor.cpp:201-204`); two dispositions, never collapsed (`execution_monitor.cpp:234-243`); `recordToolResult` identity is deterministic so a late result cannot overwrite a settlement (`session.cpp:1192-1194`) | **Parity** | Confirmed **[C]** |
| Session health on shell loss | §5 line 238 | No session health concept. A failed `start` is committed truthfully as `failed` (`tool_workers.cpp:801-807`) and the instance persists | **Partial** | Gap **[C]** |

### 2.3 Execution evidence and output (§ Investigation scope 3)

| Feature | Moriarty requirement | Alice current implementation | Parity | Class |
|---|---|---|---|---|
| Actual exit-code capture | §6 line 279: from the host wait/exit event, not from parsing output | Confirmed: `WIFEXITED` → `WEXITSTATUS`, `WIFSIGNALED` → `WTERMSIG` (`process_execution.cpp:304-313`, `427-436`); signal deaths are not converted to integer exits | **Parity** | Confirmed **[C]** |
| **Independent stdout and stderr** | §1.5 line 78, §6 lines 274–275, §5.1 table: separate pipes from spawn; "`terminal`" only where genuinely merged | **Not implemented, and structurally impossible today.** `ProcessExecution::start` `dup2`s the *same* descriptor onto both `STDOUT_FILENO` and `STDERR_FILENO` (`process_execution.cpp:173-174`). One pipe, one `output_` string, no stream origin, no stderr member in `ProcessOutcome` (`process_execution.h:68-112`) | **Absent — and the current merge is the very thing §1.5 forbids presenting as separation** | Confirmed defect **[C]**, evidence `9118f525-e6a4-4420-b87e-4d70795c6d22` |
| Empty stderr versus stderr never captured | §6 line 281: different states | Not representable: there is no stderr capture, so neither state exists | **Absent** | Consequence of the above **[C]** |
| Raw bytes, binary, invalid UTF-8 | §6 line 275; §13 test 3 | Bytes are accumulated as `std::string` from `read()` without decoding — raw bytes preserved. But truncation deliberately cuts at a UTF-8 character boundary (`process_execution.cpp:234-248`, Mission 21), which is a **text-presentation policy applied to raw capture** | **Partial** | Confirmed **[C]**; the boundary rule is correct for presentation and must not become a claim about raw capture |
| Chunk ordering and timestamps | §6 line 276: timestamp and sequence each chunk | No chunk records at all. One accumulated buffer; no per-chunk sequence, no timestamps, no byte ranges | **Absent** | Missing capability **[C]** |
| Output bound and truncation reporting | §10 line 404: caps visible | Confirmed: `maximumOutputBytes` 1 MiB, `bounded` reported on both paths (`process_execution.cpp:228-260`; `native_capabilities.cpp:1360`; `tool_workers.cpp:907-908`) | **Parity** | Confirmed **[C]** |
| Continuation / range retrieval of bounded output | §10 line 402: read and filter by exact execution ID with bounded byte ranges | **Absent.** Overflow past the bound is drained and discarded (`process_execution.cpp:255-260`) — it is not retained, so no continuation is possible even in principle | **Absent** | Missing capability **[C]** |
| Live output presentation in NOW | Specification §7.2 line 195: "Bash — Live stdout/stderr and progress"; design §11.1 line 435 | **Absent.** `NowToolCall` carries `resultStatus`/`resultContent` only at settlement (`session.h:942-962`); `NowTracker` has no output-increment publisher (`session.h:1036-1096`); `BashSessionWorker` is not an `InvocationEmitter` and `ToolWorker::emit` is an explicit no-op (`tool_workers.cpp:130-135`). Mission 16 §8 already records this as outstanding work | **Absent** | Confirmed **[C]** — carried-forward outstanding work |
| Durable execution evidence in WAS | §10 lines 396–402: one object per command with invocation, execution, streams, status, completeness | Partial. Per invocation: a `tool_result` record with the actual output as content and a metadata payload (`tool_workers.cpp:866-926`); plus a `recordExecution` fingerprint record on the one-shot path (`tool_workers.cpp:460-502`). **The persistent bash path commits no execution record** — only the result | **Partial** | Confirmed **[C]** |
| One evidence object per command in a reused session | §5.0 lines 242–244, §13.1 | Satisfied in identity: every command carries its own `invocationRecordId` and its own `invocationRecordId + ":result"` record (`tool_workers.cpp:870`, `session.cpp:1194`). Session-level aggregation does not occur. The reuse defect that broke this was found and corrected (`docs/bug-reports/2026-12-24-mission16-bash-worker-reuse-defect.md`; regressions `execution-reuse-consecutive`, `execution-independent-concurrent`) | **Parity** | Confirmed **[C]** |
| Retrieval of previously captured output **without re-execution** | §1.3 line 66, §10 line 402, §13 test 17 | Partially available: `session.history` with `kind`, `afterSeq`, `offset`, `limit` (`session_capabilities.cpp:1469-1479`) can retrieve committed tool results. **No search, no byte range, no continuation, no evidence identity addressing.** And the output that was bounded away was never stored, so it is unrecoverable | **Partial** | Confirmed **[C]** |
| Refusal recorded as an attempted invocation with `executed:false` | §8 rule 5, §10 line 401, §13 test 16 | Present for repetition refusals only: committed as the correlated result, `status = "refused"`, `intervention` metadata, no execution record (`tool_workers.cpp:265-281`, `420-426`, `452-455`). The generic `executed` flag exists on `ProtocolError` but no policy refusal produces it | **Partial** | Confirmed **[C]** |
| Output treated as untrusted data, never an instruction | §9 line 388 | Not enforced anywhere on the bash path. The output is committed verbatim as tool-result content and delivered as a tool message | **Absent** | Open decision D5 (§10) |
| Secret redaction / retention policy on output | §9 line 389, §10 line 404 | **Absent.** No redaction, no retention policy, no favourites, no pruning on execution evidence | **Absent** | Open decision D6 (§10) |

### 2.4 Native execution architecture (§ Investigation scope 4)

See §4 below. Summary: Alice already has one authoritative process execution, one deadline authority, an independent monitor, a truthful terminal-settlement contract, a repetition admission boundary, a per-session persistent worker and a universal capability contract. Those are **retained**. What is missing is stream separation, session/execution addressing, chunk-level evidence, output retention, live NOW publication, explicit session-close policy, and any policy classification.

### 2.5 Model-facing contract (§ Investigation scope 5)

| Feature | Requirement | Alice current implementation | Parity | Class |
|---|---|---|---|---|
| Hierarchical addressing in the public contract | §4.0, §14 lines 497–521: `bash(sessionId).run(...)`, `bash(sessionId).output.read/grep/seek/tell`, `bash(sessionId).close()`, `bash.man()` | The adapter is **generic**: it encodes every registered operation as `sanitize(namespace + "." + operation)` and preserves the dotted address in the mapping (`model_tool_adapter.cpp:221-224`, `226-335`). Resource-scoped operations are encoded as `namespace.resource.operation` with the selector as a required parameter (`model_tool_adapter.cpp:290-331`) — **the mechanism exists**. The `bash` namespace declares **no resources** (`native_capabilities.h:419-452`) | **Mechanism present, resources absent** | Confirmed **[C]** |
| Flat legacy names hidden after migration | §14 line 526 | Alice has no legacy flat command names; the only names are the sanitized dotted addresses (`bash_run`, `file_read`, `file_search`, …). Nothing to migrate | **Parity** | Confirmed **[C]** |
| `man()` from the common implementation | §14 line 524 | **Absent.** No `man` operation anywhere | **Absent** | Missing capability **[C]** |
| Model informed of execution policy before attempting prohibited operations | Design intent; §8 rule 6 | **Not informed.** The only instruction the adapter leads the messages with is the universal `purpose` parameter section (`model_tool_adapter.cpp:165-197`, `450-458`). `bash.run`'s own description says only "Run one command and report its output and exit status… No editor command policy is applied" (`native_capabilities.cpp:1477-1491`) | **Absent** | Confirmed **[C]** |
| Model informed of native alternatives | §8 rules 2–3 | Partial and misplaced: the **native capabilities** state their own preference (`file.read`: "Native file reading is the preferred mechanism for source inspection", `native_capabilities.cpp:4293-4294`; `file.search`: "Native file searching is the preferred mechanism for source discovery", `5754-5755`). But nothing tells the model **not** to shell out for reading/searching, and — see D1 — `file_read` is not actually in the production catalog | **Absent in effect** | Confirmed **[C]** |
| Mission 5 tool catalog question (`file_read`, `file_search`, obsolete names) | Resolve it | **Resolved, with a confirmed defect.** See §5.1 | — | Confirmed **[C]** |

---

## 3. Established behavioural requirements

These are the requirements Mission 7 must satisfy. They are drawn from the mandatory conventions, the shipped mission contracts, and the design clauses that the operator has not overridden.

**Execution policy**

1. A single managed invocation runs **one command**. Chaining, redirection and `sleep`-based waiting are refused, not accommodated (`Native_Coding_Conventions.md` §10).
2. Classification uses real shell-syntax parsing with a conservative fallback. A naive substring or regex match is **not** an authorization gate (design §8 rule 1).
3. A refusal is **actionable**: it names the registered native alternative and usable arguments, states `executed:false`, and never silently rewrites or substitutes (design §8 rules 2–3, §4.5).
4. A refusal is itself a durable attempted-invocation record. Zero matches from a native search is a success; "not run" is not a successful zero-result command (design §8 rule 5).
5. The original command text is preserved exactly in evidence even when refused (design §8 rule 7).
6. Policy validation occurs **before** any process launch and **before** persistence of an execution outcome.
7. No circumvention through shell wrappers or artificial waiting (`Native_Coding_Conventions.md` §10).

**Sessions**

8. Per-session serialization is mandatory (design §11.1).
9. Cross-session concurrency remains available and independently attributed (design §11.1).
10. Default working directory comes from the project/session, never from a model-authored `cd` prefix (design §5, §8).
11. A session is a container for commands, never a single aggregated evidence object (design §5.0, §13.1).
12. Command boundaries and exit status come from host-owned control, never from spoofable stdout markers (design §13.1 item 3).
13. Session close with active work is an explicit, documented decision; never silent orphaning (design §7 line 298).

**Evidence**

14. stdout and stderr are captured **separately from process creation**, with per-chunk ordering, byte ranges and origin (design §1.5, §6). Where capture is genuinely merged, it is truthfully labelled `terminal` and never presented as separate streams (design §5.1, §6 line 275).
15. Exit status, timeout, cancellation, signal death and incomplete output are distinct reported facts, never collapsed (design §6, §7; Mission 16 §1).
16. Output beyond the bound is **retained and retrievable**, not discarded, and its completeness is stated (design §10).
17. Retrieval and search of previously captured output never re-executes the command (design §1.3, §10).
18. Every command in a reused session has its own immutable evidence identity (design §5.0, §13.1).

**Architecture**

19. Preserve Alice's independent state-machine architecture: each state machine owns its own lifecycle, timing and progression; no centralized transition controller, no dispatch tables, no Boolean-flag lifecycle duplication (`Native_Coding_Conventions.md` §§4–6, §4.1).
20. No synchronous blocking work on the scheduling or notification path (specification §5 line 166).
21. Do not import Moriarty's TypeScript execution architecture. Reuse Alice's existing single process execution, single deadline authority, independent monitor, settlement contract and repetition admission.

---

## 4. Existing Alice infrastructure to retain

All of the following is confirmed present and working. **None of it should be replaced.**

| Component | Location | Why retained |
|---|---|---|
| `ProcessExecution` — the one bounded, cancellable child execution | `process_execution.h`, `process_execution.cpp` | Exactly one implementation of process execution in the engine, used by both bash paths (Mission 16 §1). Own process group, `/dev/null` stdin, non-blocking bounded reads, self-enforced deadline, group termination, descendant grace, `WNOHANG` reaping, per-work-item reset on reuse, inherited-descriptor closure, RAII reaping in the destructor. **This is the only place that must change to satisfy requirement 14** — stream separation belongs here and nowhere else. |
| `DeadlinePolicy` — one authority | `execution_deadlines.h/.cpp` | Shared by the execution and the monitor; no consumer derives its own bound. Loaded once in `production_startup.cpp:404-416`. |
| `ExecutionDeadlineMonitor` — independent, per session | `execution_monitor.h/.cpp` | Exists precisely so a worker whose own deadline handling never runs is still bounded. Never executes anything. Recovers outstanding invocations from authoritative records. |
| `AgentLoop::settleOrphanedInvocation` + two dispositions | `agent_loop.cpp:583-620+`, Mission 16 §4 | Truthful terminal settlement through the ordinary persistence boundary; `cancellation-unsettled` versus `outcome-unknown` never collapsed; refuses a double settlement. |
| Deterministic result identity (`invocationRecordId + ":result"`) | `session.cpp:1192-1194` | Makes a late result unable to overwrite a settlement and unable to create another delivery obligation. |
| `BashSessionWorker` persistent lifecycle | `tool_workers.h/.cpp` | Real reuse across inference turns, real per-session serialization, honest `RUNNING` bounded pumping, truthful `cancelExecution`. |
| `ToolWorker` `ADMIT` → refusal-before-execution pattern | `tool_workers.cpp:213-285`, `420-455` | The **existing precedent** for a policy refusal: durable refusal record, no execution record, `intervention` metadata, delivered through the ordinary tool-result path. Extend, do not duplicate. |
| `ToolRepetitionGuard` | `tool_repetition.h/.cpp` | One indexed query, one deterministic decision, no second history store, no dedicated monitoring machine. Extends to circumvention detection; does not become a new subsystem. |
| Universal capability contract + `CapabilityRegistry` | `protocol.h`, `protocol_capabilities.cpp` | One registration path for native, remote and bridged capabilities. Any new bash resource operations must be declared here, not behind a private protocol. |
| `ModelToolAdapter` hierarchical encoding | `model_tool_adapter.cpp:290-331` | Already encodes `namespace.resource.operation` with a required receiver selector. Session/execution addressing needs **declarations**, not adapter changes. |
| `WorkspaceResolver` project association | `native_capabilities.cpp:1573-1603`, `agent_loop.cpp:1017-1032` | Establishes cwd without a model-authored `cd`; never changes the engine's process-wide cwd. |
| `NowTracker` bounded runtime observation | `session.h:936-1096` | The existing NOW authority. Live output publication extends it; no second live-observation store. |
| Compact WAS transactions (Missions 17, 18) | `engine/web/js/widgets/conversation.js` | Presentation-only; committed records untouched. Unaffected by stream separation. |

### Missing or duplicated responsibilities

| # | Finding | Evidence | Class |
|---|---|---|---|
| M1 | **Two execution paths for `bash.run`.** `AgentLoop::dispatchNext` intercepts any operation starting `bash.` and routes it to `BashSessionWorker`, bypassing the registered capability entirely (`agent_loop.cpp:956-985`). `NativeBashCapability` is registered and offered to the model (`production_startup.cpp:417-425`) but the agentic loop never dispatches through it. Mission 16 §1 already complained about three process-execution implementations; the *process* execution is now consolidated, but the **capability/session duplication remains** | Confirmed **[C]** |
| M2 | **No stream separation** in `ProcessExecution` (§2.3) | Confirmed **[C]** |
| M3 | **No chunk-level evidence**: one buffer, no sequence, timestamps or byte ranges | Confirmed **[C]** |
| M4 | **Bounded output is discarded, not retained** (`process_execution.cpp:255-260`), so continuation is impossible | Confirmed **[C]** |
| M5 | **No live NOW publication** for bash output (§2.3) | Confirmed **[C]** |
| M6 | **No session or execution addressing** in the `bash` declaration; no `output`, `status`, `close`, `wait`, `cancel` resource operations; no `man()` | Confirmed **[C]** |
| M7 | **No policy classification** of any kind (§2.1) | Confirmed **[C]** |
| M8 | **No environment support** and no cwd mutability (§2.2) | Confirmed **[C]** |
| M9 | **`bash::PUBLISH_RESULT` performs a blocking poll loop** — up to 30 s of `yield` + `sleep_for(5 ms)` waiting for the record's completion (`tool_workers.cpp:913-926`). Every other persistence site in the engine uses the non-blocking `Submitted<...>` + `takeCompletedFor` observation pattern (`tool_workers.cpp:395-450`, `execution_monitor.cpp`). This violates specification §5 line 166 and is inconsistent with the engine's own established pattern | Confirmed **[C]** |
| M10 | **`AgentLoop` never requests bash session shutdown**, and `loop::SHUTDOWN` claims to settle outstanding obligations while going straight to `FINISHED` (`agent_loop.cpp:1326-1331` vs its own description at `agent_loop.cpp:176-177`) | Confirmed **[C]** |
| M11 | **A queued command's deadline starts at dispatch, not at execution start.** `AgentLoop::dispatchNext` marks the invocation dispatched at submission (`agent_loop.cpp:979-983`) and the monitor measures `originAtMillis + deadlineFor(operation)` (`execution_monitor.cpp:207-211`). Combined with mandatory per-session serialization, a second command queued behind a long first command has its deadline expire **before it starts**. `BashSessionWorker::cancelExecution` then refuses it ("no command of this session is executing for that invocation", `tool_workers.cpp:630-636`), the monitor falls to `outcome-unknown` and settles the invocation (`execution_monitor.cpp:240-243`), and when the queued command later runs, its real result is committed against `invocationRecordId + ":result"` and reported as a **duplicate** (`session.cpp:1192-1194`) — the command executes, its output is lost, and the model was told its outcome was unknown | Confirmed by source reading **[C]**; the runtime sequence is **[H]** until `agent-loop` coverage confirms it (see §8 T7) |
| M12 | **No concurrency bound on the session-worker path** (the capability path has one at `native_capabilities.cpp:1607-1615`) | Confirmed **[C]** |
| M13 | **Unbounded work queue** per session (`tool_workers.h:327`) | Confirmed **[C]** |

---

## 5. Confirmed defects and missing capabilities

### 5.1 D1 — `file.read` is silently superseded by `file.search` in production

**This resolves the unresolved Mission 5 tool catalog question.**

`CapabilityRegistry::registerLocal` replaces an existing entry when a **same namespace** is registered for the **same participant** (`protocol_capabilities.cpp:266-275`). `production_startup.cpp` registers, under participant `"native-engine"`:

1. `NativeFilesystemCapability`, namespace `filesystem` (line 326)
2. `NativeFileReadCapability`, namespace **`file`** (line 351) — one `read` operation
3. `NativeFileSearchCapability`, namespace **`file`** (line 379) — one `search` operation
4. `NativeBashCapability`, namespace `bash` (line 420)
5. `NativeSourceEditCapability`, namespace `source` (line 454), and others

Both `file` capabilities share the namespace and the participant, so registration 3 **replaces** registration 2. `catalog()` (`protocol_capabilities.cpp:381-394`) then contains only the file-search declaration, and `findOperation("file.read", …)` (`440-463`) finds nothing.

Consequences, all confirmed from source **[C]**:

- `file_read` is **absent from the model-facing catalog**. The adapter offers only what `catalog()` yields (`model_tool_adapter.cpp:242-288`).
- A model-originated `file.read` call is reported as `UnknownOperation` — `ToolWorker` publishes `resultStatus_ = "unrecognized"` (`tool_workers.cpp:196-202`).
- `registerLocal` returns `true` on replacement, so **no failure is reported**; `production_startup.cpp:351-357` prints nothing. The loss is silent.
- Mission 3's stale-fingerprint recovery (`SessionStore::fingerprintPreviouslyIssued`) and read-to-edit interoperability are undermined, because the fingerprint `file.read` reports is no longer obtainable.
- **No test covers it**: every test registers `file.read` alone (`agent_loop_test.cpp:1044`, `1188`; `native_capabilities_test.cpp:1847`; `tool_repetition_test.cpp:739`) or `file.search` alone (`native_capabilities_test.cpp:2297`). Missions 3 and 4 were each verified against a registry that did not contain both.

Obsolete tool names: `filesystem.read` and `source.read` were genuinely removed (Mission 3 §3). The remaining catalog names are `filesystem_write`, `filesystem_delete`, `filesystem_list`, `filesystem_stat`, `file_search` (after the collision), `bash_run`, `source_create`, `source_append`, `source_replace`, `source_edit`, `git_status`, `projects_list`, `project_register`, the `session.*` family, `mission_disposition` and the `inference.*` family. **No obsolete name remains — the defect is an omission, not a survival.**

This is squarely inside Mission 6's scope: item 1 (native alternatives for shell-based reading/searching) and item 5 (model-facing contract) both depend on `file_read` being actually offered.

### 5.2 Confirmed defect list (Mission 6 scope)

| ID | Defect | Reference | Class |
|---|---|---|---|
| D1 | `file.read` superseded by `file.search`; silent, untested | §5.1 | Confirmed **[C]** |
| D2 | stdout and stderr merged into one descriptor; no independent streams; no `terminal` label | `process_execution.cpp:173-174` | Confirmed **[C]** |
| D3 | No execution policy: chaining, redirection and `sleep` neither detected nor refused; capability declares "No editor command policy is applied" | `native_capabilities.cpp:1480`, `1563-1571` | Confirmed **[C]** |
| D4 | No native-preference classifier and no actionable refusal | §2.1 | Confirmed **[C]** |
| D5 | Model is not informed of execution policy or native alternatives before attempting prohibited operations | `model_tool_adapter.cpp:165-197`; `native_capabilities.cpp:1477-1491` | Confirmed **[C]** |
| D6 | Two execution paths for `bash.run`; registered capability unreachable from the agentic loop | M1 | Confirmed **[C]** |
| D7 | Bounded output discarded rather than retained; no continuation possible | `process_execution.cpp:255-260` | Confirmed **[C]** |
| D8 | No chunk-level evidence: no sequence, timestamps or byte ranges | §2.3 | Confirmed **[C]** |
| D9 | No live stdout/stderr presentation in NOW (carried forward from Mission 16 §8) | §2.3 | Confirmed **[C]** |
| D10 | No session/execution addressing; no `output`/`status`/`close`/`wait`/`cancel`/`man` | `native_capabilities.h:419-452` | Confirmed **[C]** |
| D11 | No environment support; cwd fixed for the session's lifetime | §2.2 | Confirmed **[C]** |
| D12 | Blocking 30 s poll loop in `bash::PUBLISH_RESULT` | `tool_workers.cpp:913-926` | Confirmed **[C]** |
| D13 | `AgentLoop` never requests bash session shutdown; `loop::SHUTDOWN` settles nothing | `agent_loop.cpp:1326-1331` | Confirmed **[C]** |
| D14 | Queued command's deadline measured from dispatch; queued command is cancelled-then-settled and its late real result is dropped as a duplicate | M11 | Source-confirmed **[C]**; runtime sequence **[H]** pending T7 |
| D15 | No PID/process-group in committed evidence | §2.2 | Confirmed **[C]** |
| D16 | Repetition guard cannot detect circumvention (different canonical arguments) | §2.1 | Confirmed **[C]** |
| D17 | No concurrency bound or queue bound on the session-worker path | M12, M13 | Confirmed **[C]** |
| D18 | No redaction, retention, favourites or pruning on execution evidence | §2.3 | Confirmed **[C]** |
| D19 | Command output not treated as untrusted data | §2.3 | Confirmed **[C]** |

### 5.3 Missing capabilities that are explicitly **out of Mission 7 scope**

Recorded so they are not mistaken for oversights, and so no speculative expansion creeps in:

- Ordered batches with `stop_on_error` (design §4.3) — R4.
- Interactive command approval / preflight scope subsystem (design §9) — **out of scope for Mission 7 by operator direction.** Alice's absence of it is a known architectural difference, not a defect; Alice's authorization and permission architecture will be designed separately.
- `executionTimeoutMs` / `toolCallWaitMs` / `hostWaitTimeoutMs` triad (design §7) — Alice's event-driven delivery gate makes a synchronous wait unnecessary; the single policy already satisfies the substantive requirement.
- Typed host-event delivery queue with `queued/offered/delivered/acknowledged/expired` (design §7.1) — a separate feature, not execution parity.
- Native multi-execution `wait` with `any`/`all` conditions (design §7.3) — Alice's outstanding-invocation gate already waits without re-executing.
- Favourites and pruning of command observations (design §10) — retention policy, undecided (Q5).
- PTY/merged-terminal mode as a declared capability (design §5.1) — not needed while pipes are used.

---

## 6. Proposed implementation changes

Each change names affected components and files. Nothing introduces a new subsystem, a new execution path, a new database, a new scheduler or a new lifecycle authority.

### C1 — Separate stdout and stderr in the one process execution

**Files:** `engine/include/alice/engine/process_execution.h`, `engine/src/process_execution.cpp`.

- Create **two** pipes at spawn. `dup2(pipeOut[1], STDOUT_FILENO)` and `dup2(pipeErr[1], STDERR_FILENO)`; the parent keeps both read ends non-blocking and close-on-exec.
- `readOutput()` reads both ends in bounded increments and appends to two buffers.
- `ProcessOutcome` gains `stderr`, `stderrBounded`, and a capture-mode field. Keep `output` as the stdout buffer so existing consumers keep working; add the stderr members beside it.
- Per-chunk recording: sequence number, monotonic receive time, wall-clock origin, half-open byte range `[start,end)` and stream origin — appended to bounded per-stream chunk records rather than replacing the accumulated buffer.
- **`closeInheritedDescriptors()` must close the second pipe too**; it already closes fd 3+ generically, so verify no leak.
- Retain the descendant grace, group termination and RAII reaping unchanged.
- Do **not** split merged bytes post hoc. If a future transport is genuinely merged, it is labelled `terminal` and never presented as two streams (design §5.1).

### C2 — Retain bounded output and expose continuation

**Files:** `process_execution.h/.cpp`, `tool_workers.cpp`.

- The honest option within scope is: retain up to the bound, and record `discardedBytes` so the gap is visible rather than concealed (design §10 line 404). Full retention beyond the bound is an operator decision (§10 Q6).
- Report `bytesRetained`, `discardedBytes`, `bounded`, `complete`.

### C3 — One policy classification stage, before any launch

**Files:** new `engine/include/alice/engine/command_policy.h` + `engine/src/command_policy.cpp` (a small classifier, **not** a subsystem); `native_capabilities.cpp`, `tool_workers.cpp`.

- A `CommandPolicy` value type and one classifier function returning a classification, never a rewritten command.
- Classification covers: chaining within one invocation, output redirection, `sleep`-based artificial waiting, unmanaged backgrounding, and high-confidence read-only file read/search equivalence.
- Shell-syntax parsing for the chosen dialect with a conservative fallback; **never a naive substring gate** (design §8 rule 1).
- Refusal produces `ProtocolFailure::InvalidArgument` with `executed=false` and a message naming the registered native operation and its usable arguments.
- Consumed at **one** place: the admission stage preceding `bash::EXECUTE` (and preceding `bashExecution::VALIDATE`'s start), following the existing `ADMIT` refusal pattern exactly — durable refusal record, no execution record, `intervention` metadata, delivered through the ordinary tool-result path.

### C4 — Declare the bash session and execution resources

**Files:** `native_capabilities.h`, `native_capabilities.cpp`, `agent_loop.cpp`.

- Declare `bash` **resources**: `session(sessionId)` and `execution(executionId)`, with operations `run`, `status`, `output.read`, `output.grep`, `close`. The adapter already encodes `bash.session.run` / `bash.execution.output.read` and makes the selector a required parameter (`model_tool_adapter.cpp:290-331`) — **no adapter change is needed**.
- Route through the **existing** `BashSessionWorker` rather than a second implementation. This resolves D6 by making the persistent session the single owner of `bash.*` execution and removing the unreachable duplicate path, or by making the capability the declared front for that same worker.
- `man()` comes from the common implementation, not a namespace-specific manual (design §14 line 524).

### C5 — Per-chunk durable execution evidence

**Files:** `session.h`, `session.cpp`, `tool_workers.cpp`.

- Extend the existing committed record shape: the persistent bash path commits an **execution record** beside its result record (the one-shot path already does this at `tool_workers.cpp:460-502`), carrying exit status, signal, timeout/cancellation, pid and group, capture mode, per-stream byte counts, chunk sequence and completeness.
- **No second database.** Existing `SessionStore::recordExecution` and `recordToolResult` are extended, not replaced.
- Deterministic identities preserved so late results still cannot overwrite settlements.

### C6 — Retrieval and search of captured output without re-execution

**Files:** `session_capabilities.cpp`, `session.cpp`.

- Add range and search retrieval over committed execution evidence keyed by execution/invocation identity, with bounded line/byte ranges and continuation — mirroring the established `file.search` `after_line` cursor convention (Mission 4 §2).
- Zero matches is a success, never a failure.
- Never exposes temporary file paths; never re-executes.

### C7 — Live NOW publication of command output

**Files:** `session.h` (`NowTracker`, `NowToolCall`), `tool_workers.cpp`, `agent_loop.cpp`.

- `NowTracker` gains a bounded output-increment publisher keyed by invocation identity.
- `BashSessionWorker::RUNNING` publishes each bounded increment it reads.
- Bounded, snapshot-read, consumer-independent (design §11.1 line 435; specification §7.2 line 208). No per-command timing widget.

### C8 — Remove the blocking publish poll

**Files:** `tool_workers.cpp`.

- Replace `tool_workers.cpp:913-926` with the established non-blocking `Submitted<...>` + `takeCompletedFor` observation across scheduling opportunities, as `publishStep()` already does at `395-450`.

### C9 — Explicit session-close and stop policy

**Files:** `agent_loop.cpp`, `tool_workers.cpp/.h`.

- `AgentLoop::loop::SHUTDOWN` requests shutdown of each bash session worker and reports what actually happened, so the state's description matches its behaviour.
- Bound the work queue; report queue depth.
- Apply a concurrency bound on the session path consistent with the capability path.

### C10 — Deadline measured from execution start, not dispatch

**Files:** `agent_loop.cpp`, `execution_monitor.cpp`, `tool_workers.cpp`.

- Resolve D14: either measure a queued command's deadline from when its execution actually starts (recorded durably), or exclude queued-but-not-started invocations from deadline actioning. The chosen resolution must be **explicit and durable**, never a process-local monotonic guess (specification §5 line 164).
- A queued command must never be settled as `outcome-unknown` while it is still queued and will later run — that loses its real output to a duplicate-record refusal.

### C11 — Model-facing guidance

**Files:** `native_capabilities.cpp` (declaration descriptions), `model_tool_adapter.cpp` (common instruction section), `production_startup.cpp` (D1 fix).

- State the execution policy to the model **before** it attempts a prohibited operation: one command per invocation, no chaining, no redirection, no `sleep` polling, and the native alternatives for reading and searching.
- Extend the existing single-declaration-site common instruction mechanism (`model_tool_adapter.cpp:165-197`, `450-458`) rather than duplicating instructions per tool.
- **Fix D1 first**: guidance for native alternatives is worthless while `file_read` is absent from the catalog.

### C12 — PID and process group in evidence

**Files:** `tool_workers.cpp`, `native_capabilities.cpp`, `session.h`.

- Record `childProcessId()` and `childProcessGroup()` where permitted (design §5.1 line 264). Absence stays absence.

---

## 7. Focused regression test requirements

Focused, not a full-suite sweep. Each check gets its own real CTest exit code in the established `engine/CMakeLists.txt` pattern.

| ID | Check | Demonstrates |
|---|---|---|
| T1 | `execution-stdout-stderr-independent` | One command emitting distinct stdout and stderr yields two independently captured streams with exact per-stream ordering and distinct byte counts. Fails against the merged implementation. |
| T2 | `execution-exit-status-streams` | `exit 0` with non-empty stderr; `exit 7` with no stderr; stdout only; no output. Nonzero is a completed process with nonzero status, never a transport failure (design §6 line 287, §13 test 1). |
| T3 | `execution-output-boundary-retention` | Output beyond the bound reports truthful `bounded`, `bytesRetained` and `discardedBytes`; the gap is stated, not concealed (§13 test 4). |
| T4 | `execution-reuse-streams` | The existing `execution-reuse-consecutive` extended: three consecutive commands on one instance each carry **their own** stdout and stderr, with no cross-contamination. |
| T5 | `policy-chaining-refused` | `a && b` refused with `executed:false` and an actionable native alternative; nothing started; no fabricated exit code; durable refusal record with no execution record (§13 test 16). |
| T6 | `policy-redirection-and-sleep-refused` | `cmd 2>&1` and `sleep 5; cat …` refused; a legitimate non-chaining pipeline is **not** silently rewritten (§13 test 9). |
| T7 | `agent-loop-queued-command-deadline` | **Confirms D14 or refutes it.** A queued command behind a long first command is not settled as `outcome-unknown` while still queued, and its real result is not lost to a duplicate-record refusal. |
| T8 | `agent-loop-bash-policy-refusal-delivery` | A policy refusal reaches the model as the correlated tool result with `executed:false`, and no command ran. |
| T9 | `capability-file-namespace-catalog` | **Resolves D1.** Registering `file.read` and `file.search` under one participant yields a catalog containing **both** operations, and `file.read` resolves. Fails against the current replacement semantics. |
| T10 | `model-catalog-policy-guidance` | The provider-facing request carries the execution policy and the native alternatives, stated exactly once, ahead of every turn. |
| T11 | `session-output-retrieval-without-execution` | Previously captured output is retrieved and searched by identity with bounded ranges and continuation, with **no** command re-executed; zero matches is a success (§13 test 17). |
| T12 | `now-live-output-increments` | A running command publishes bounded output increments to NOW; a settled command's record is unaffected; live consumers do not govern production speed. |
| T13 | `agent-loop-bash-session-shutdown` | Session close terminates its active command and commits truthfully; nothing is orphaned silently (§13 test 14). |
| T14 | `bash-session-concurrency-bound` | The session path's bound and queue bound are reported, not silently exceeded. |
| T15 | `execution-pid-recorded` | PID and process group appear in committed evidence where permitted; absence stays absence. |

Existing checks that must stay green and are **not** rewritten: `execution-normal`, `execution-deadline`, `execution-cancellation`, `execution-descendant-grace`, `execution-stdin-blocking-removed`, `execution-empty-command`, `execution-independent-concurrent`, `execution-listening-socket-not-inherited`, `execution-shutdown-reaps-outstanding-child`, the four `monitor-*` checks, `native-bash-run`, `agent-loop-bash-run`, `agent-loop-bash-project-workspace`, and the repetition checks.

---

## 8. Ordered implementation-ready specification for Mission 7

Ordered so that each step is independently verifiable and no step depends on an undecided question.

**Step 1 — Resolve the catalog collision (D1).**
Fix the `file` namespace collision so both `file.read` and `file.search` survive registration under one participant, and make replacement reportable rather than silent. Add T9. *Rationale: every later guidance and refusal step names `file_read` and `file_search` as alternatives; they must exist first.*

**Step 2 — Separate stdout and stderr (D2).**
Implement C1 in `process_execution` only. Add T1, T2, T4. *Rationale: this is the single change with the widest evidence consequence and no policy dependency.*

**Step 3 — Retain and report output honestly (D7).**
Implement C2. Add T3.

**Step 4 — Remove the blocking publish poll (D12).**
Implement C8. Verify against the existing bash agent-loop checks. *Rationale: an independent, low-risk correction that must not be carried into a larger change.*

**Step 5 — Policy classification and actionable refusal (D3, D4, D5).**
Implement C3 and the guidance half of C11. Add T5, T6, T8, T10. *Rationale: depends on Step 1 for the named alternatives. The classifier is a refusal classification, **not** an approval gate: nothing here asks an operator to approve anything, and no execution depends on approval.*

**Step 6 — Declare bash session/execution resources and remove the duplicate path (D6, D10).**
Implement C4. Route `bash.*` through one owner. Add the addressing checks needed by Step 7.

**Step 7 — Chunk-level durable evidence and retrieval (D8, C5, C6, D15).**
Add T11, T15. *Rationale: depends on Step 2 for stream origin and on Step 6 for execution identity.*

**Step 8 — Live NOW publication (D9).**
Implement C7. Add T12. *Rationale: consumes the increments Step 2 produces.*

**Step 9 — Lifecycle completeness (D13, D17).**
Implement C9. Add T13, T14.

**Step 10 — Deadline correctness for queued commands (D14).**
Implement C10. Add T7. *Rationale: this is the one step whose runtime behaviour is still **[H]**; it must be confirmed by T7 before the resolution is fixed, not assumed.*

**Acceptance gates for Mission 7.**
`cmake --build engine/build` exit 0 under the established warning flags; the focused checks above each with their own exit code; the retained existing checks green; `npm run test:web` unchanged and green if any web presentation is touched. **A timed-out run is not a pass.** No full-suite sweep is required by this mission; the operator may run it at acceptance.

---

## 9. Retained architecture statement

Mission 7 must not:

- introduce a second process-execution implementation;
- introduce a second command-history database or a second evidence authority;
- introduce a scheduler, dispatch table, transition map or centralized transition controller;
- duplicate lifecycle through Boolean flags (`Native_Coding_Conventions.md` §4.1);
- import Moriarty's TypeScript execution architecture wholesale;
- place synchronous blocking work on the scheduling or notification path;
- re-execute a command merely to retrieve output;
- launch a second process for display;
- invent an approval framework where none exists, or introduce operator approval prompts and approval-dependent execution (out of scope for Mission 7 by operator direction);
- weaken Rule 0 (user requests never become stale).

---

## 10. Unresolved decisions requiring operator input

| ID | Decision | Why it cannot be settled here |
|---|---|---|
| **Q1** | **Ordered batches.** Design §4.3 requires explicit ordered batches with `stop_on_error`. Include in Mission 7, or defer? | Requires a batch identity and per-child evidence model; a new record shape, not a bash parity fix. |
| **Q2** | **Native-preference mode default.** `off` / `suggest` / `soft-refuse` (design §8 rule 6). Missions 3 and 4 already assert preference in declarations. | The default changes enforcement behaviour; the operator sets policy. |
| **Q3** | **Stop policy for active executions.** Design §7.2 leaves cancel-or-retain to policy. Alice currently neither states nor implements it (D13). | A lifecycle policy choice, not derivable from code. |
| **Q4** | **Command output as untrusted data.** Design §9 line 388 requires that output never become an instruction. Where is that enforced — at context projection, at delivery, or both? | Crosses the context subsystem; not a bash-only decision. |
| **Q5** | **Secret redaction, retention, favourites and pruning of execution evidence.** Design §9–§10. Currently absent (D18). | Retention policy is an operator/storage decision. |
| **Q6** | **Output retention beyond the bound.** Retain everything with visible caps, or retain to the bound with a stated discarded-byte count (C2)? | Storage policy; changes the evidence contract's completeness semantics. |
| **Q7** | **Persistent interactive shell mode.** Design §5 lines 225–229 supports both modes. Alice implements managed per-command execution only, with no shell state. Extend, or declare the single mode permanently? | R2 already resolves the operative mode; whether to add interactive state is a scope decision. |
| **Q8** | **Environment support.** Design §5 requires session environment and fingerprints. Alice has none (D11). Add, or declare the inherited-environment behaviour explicitly? | Secrets policy interacts with Q5. |
| **Q9** | **Moriarty reference source.** This investigation used the design document because Moriarty's Week 51 implementation is not in this repository (§0.2). Should the operator supply the implementation reference so the parity matrix can be verified against actual behaviour rather than against a design agreement? | Only the operator can supply it. |

**Settled by operator direction — no longer an open question:**

- **Interactive command approval.** Explicitly out of scope for Mission 7. Alice's absence of a command-approval subsystem is a **known architectural difference, not a defect requiring correction**. Alice's future authorization and permission architecture will be designed separately. Mission 7 introduces **no operator approval prompts** and **no approval-dependent execution**.

---

## 11. Summary

Alice's native bash subsystem is **structurally sound and behaviourally incomplete**. Its process execution, deadline authority, independent monitor, cancellation, reaping, restart reconciliation, per-session serialization and truthful evidence identities are genuine parity with the required behaviour and must be retained unchanged. What is missing is: stream separation, output retention and retrieval, chunk-level evidence, live NOW publication, session/execution addressing, execution policy with actionable refusals, environment and cwd mutability, explicit session-close and stop policy, and — independently of bash — a catalog collision that silently removes `file_read` from the model's offered tools.

Nine open questions (§10) remain; none of them blocks Step 1 through Step 10. Interactive command approval is settled: it is out of scope for Mission 7 and is recorded as a known architectural difference rather than a defect. This document is held **uncommitted** for operator acceptance.