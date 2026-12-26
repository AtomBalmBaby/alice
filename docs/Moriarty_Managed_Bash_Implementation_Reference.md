# Moriarty Managed Bash Implementation Reference

**Branch:** `feature/native-engine` · **Commit:** `8d46dbb24ab2366df345913f20279803fbc80a2f` · **Working tree:** clean
**Mission:** Alice Mission 7
**Status:** held for operator acceptance

This document records the **implemented** behaviour of Moriarty's TypeScript managed Bash execution. Every claim below is traceable to a source location or to a live observation on this revision. Where the design documents and the code disagree, the code is what is recorded here; the disagreement is listed in §14.

**Excluded by instruction:** the experimental C++ native engine (`engine/`, `src/extension/native-engine/`, `src/native-protocol/`). `src/extension/native-engine/capability-provider.ts` constructs a second `ManagedExecutionEngine` (`capability-provider.ts:129`) and belongs to that assessment, not this one.

**Not reviewed:** general architecture. This is a behaviour record, not an evaluation. No production code was modified.

---

## 1. The production execution path

There are **two** production entry points into the same engine, and they behave differently. Only one of them is the model-facing `bash` tool.

```
model tool call ──► bashTool.run (src/extension/bash/tool.ts:494)
                        │  parseChain / invokeChain (hierarchical/registry.ts:745, 921)
                        │  handlersFor (bash/tool.ts:29)
                        ▼
                   ManagedExecutionEngine.start (command/managed-execution.ts:76)
                        │  CommandPolicy.evaluate (command/command-policy.ts:242)
                        │  resolveSession (managed-execution.ts:384)
                        ▼
                   ManagedSessionManager (command/session-manager.ts:24)
                        ▼
                   LinuxPersistentShellTransport (command/child-process-transport.ts:82)
                        ▼  stdin dispatch line (command/transport-protocol.ts:46)
                   /bin/bash --noprofile --norc -s   (child-process-transport.ts:109)

native run_command sink ──► managedTerminalCommands (chat/tool-sinks.ts:1833)
                        ──► same engine, plus approval, evidence journaling and host delivery
```

### Registration

- `workspaceTools` adds the `bash` tool only when the host supplies managed commands: `if (extras.managedCommands) tools.push(bashTool(extras.managedCommands))` (`tools/workspace.ts:2176`).
- The chat host supplies it at `chat/index.ts:3805`, gated on `this._managedEngine` being present at tool-construction time:

  ```ts
  managedCommands: this._managedEngine ? { engine, config: managedConfig, scope, authorization, onWait, onWaitSettled, onCancel } : undefined
  ```
- `chat/index.ts:3850-3865` narrows the produced toolset to `managedNames = new Set(["bash"])` and dispatches `bash` calls to it.
- The `bash` tool is **not** gated by `moriarty.hierarchicalToolsEnabled`. That setting selects the legacy or hierarchical `git` implementation only (`tools/workspace.ts:2030-2039`).

### Engine construction — a real discrepancy

- At activation the engine is built once with hard-coded defaults: `this._managedEngine = new ManagedExecutionEngine({ config: DEFAULT_COMMAND_CONFIG })` (`chat/index.ts:627`).
- The project configuration is read separately: `this._managedConfigSource = createCommandConfigSource(gitHome)` (`chat/index.ts:626`), resolved through `_managedCommandConfig()` (`chat/index.ts:2067-2071`).
- `_managedCommandEngine()` returns the already-built engine without reconfiguring it (`chat/index.ts:2073-2087`).

Consequence: **per-request** values (`toolCallWaitMs`, `executionTimeoutMs`) come from the config file, because `start()` honours them (`managed-execution.ts:160`, `258`), but **engine-internal** values do not — `maxConcurrentExecutionsPerProject` (`:125`), `maxOutputCaptureBytesPerExecution` (`:207`), `synchronousWait` (`:251-255`), `pollingBackoff` (`:651-673`), the `hostWaitTimeoutMs` default (`:626`) and the session-manager limits all remain `DEFAULT_COMMAND_CONFIG`. See §14.

---

## 2. Command parsing, classification and policy enforcement

There are **two independent, differently strict layers**. The tool layer refuses before the engine is reached.

### 2.1 Tool-layer refusal (regex on raw text)

`prohibited()` (`bash/tool.ts:285-291`) scans the raw command string:

| Pattern | Refusal message |
|---|---|
| `/\bsleep\b/` | `sleep is prohibited; use bash.wait() for managed completion` |
| `/[<>]/` | `output redirection is prohibited; stdout and stderr are returned separately` |
| `/[|]/` | `pipes are prohibited; use dependent bash.run() calls in one persistent session` |
| `/;|&&|\|\|/` | `chained commands are prohibited; use dependent bash.run() calls` |

Each returns `{ ok:false, error:{ code:"POLICY_REFUSAL", …, executed:false } }` (`bash/tool.ts:34`, `277-280`). This check is **substring/regex on the raw text, not structural**: a pipe or `>` inside quotes is still refused. Observed: `bash.run("ls | wc -l")` → `POLICY_REFUSAL` "pipes are prohibited" (observation `413f382f` session, exec refused).

Immediately afterwards `bash.run` also calls `parseSimpleCommands(command)` and refuses `parsed.chained || parsed.pipeline` and any `simple.redirections.length` (`bash/tool.ts:35-38`). Because `prohibited()` already refuses every operator that produces those structures, **lines 36-38 are unreachable in practice** — a redundant second gate. See §14.

`bash.run` additionally validates:
- `command` required (`MISSING_ARGUMENT`, `:32`)
- `temporary` must be boolean or `"invalid"` → `INVALID_ARGUMENT` (`:41-42`)
- `cwd` defaults to `scope().workspaceRoots[0]` (`:39`)
- `sessionId`/`session_id`, `mode` accepted (`:40`, `:52`)

### 2.2 Engine-layer policy (tokenizer, structural)

`CommandPolicy` (`command/command-policy.ts:232-386`) is documented as keeping enforceable rules, native-preference recommendations and ambiguous-shell guidance apart (`:1-14`). It uses a small tokenizer (`:76-157`) rather than substring matching, and `parseSimpleCommands` (`:172-195`) classifies separators, pipelines, background operators, redirections and shell structures (`subshell_or_grouping`, `command_substitution`, `process_substitution`, `pipeline`, `redirection`, `background_operator`).

Patterns detected per simple command (`evaluate`, `:249-282`):

| Pattern id | Action | Condition |
|---|---|---|
| `unmanaged_background` | `refuse` | trailing `&`, or program is `nohup`/`disown` (`:64`) |
| `merged_streams` | `advise` | a redirection contains `2>&1` |
| `printed_exit_code` | `advise` | `echo` with a word containing `$?` |
| `redundant_cd` | `advise` | `cd` target equals a root exactly |
| `cd_outside_roots` | `refuse` | `cd` target outside the caller's roots (`insideRoots`, `:206-215`) |
| `poll_by_sleeping` | `advise` | `sleep` plus a chain |
| `pipeline_filter_or_truncation` | `advise` | pipeline with `awk`/`perl`/`jq`/`tr`/`sort`/`uniq`/`cut`/`xargs` (`:65`) or a truncating `head`/`tail` |

Dispositions:
- `mode === "off"` → `allow`, `confidence:"none"`, no patterns reported (`:284`).
- High-confidence native equivalence found → `refuse` pattern; `soft_refuse` **only** at `enforce`, otherwise `allow` with the equivalence as guidance (`:286-304`).
- At `enforce`, any `refuse` pattern → `soft_refuse` with `confidence:"medium"`; for background work it suggests `bash.run({"command":…,"mode":"background"})` (`:306-320`).
- Otherwise `allow`, `confidence:"medium"` if shell structures were seen, else `"none"` (`:328`).

Mode mapping: `disabled`→`off`, `advisory`→`recommend`, `strict`→`enforce` (`:67-73`). The documented default is `nativeToolPreference: "recommend"` (`config.ts:42`), so **under the default no policy soft-refuse occurs**.

`ManagedExecutionEngine.start` throws `ManagedCommandPolicyRejection` only on `soft_refuse` (`managed-execution.ts:110-111`).

**How each entry point renders that rejection:**
- The native sink converts it into a structured refusal with `reason`, `suggestedTool`, `suggestedArgs` (`tool-sinks.ts:2005-2016`).
- The `bash` tool does **not** catch it: it re-throws (`bash/tool.ts:57-60` catches only `ManagedSessionBusyError`), and `invokeChain` does not catch handler exceptions (`registry.ts:918`, `933-947`). So a policy soft-refuse on the `bash` path surfaces as an untyped exception, not as a `POLICY_REFUSAL` envelope.

Observed divergence between the layers: `bash.run("echo $?")` was **allowed** and printed `0` (exec `exec-xmau-my4ryjdt-f38u5se9`, exit 0, stdout `0\n`). `echo $?` is not covered by `prohibited()`, and `CommandPolicy` treats it as `printed_exit_code` **guidance only** at the default `recommend` mode.

---

## 3. Persistent shell lifecycle and reuse

### Session creation

`ManagedSessionManager.create` (`session-manager.ts:47-115`):
1. **Serialized** behind a promise chain (`:49-55`) so concurrent creation cannot interleave.
2. Refuses experimental concurrency when the flag is off and the request is not temporary (`:59-62`).
3. **Reuses an existing implicit session** when one is `idle` or `running` and not experimental (`:63-66`).
4. Enforces `maxSessionsPerProject`, `maxSessionsPerConversation`, `maxConcurrentSessions` (`:67-78`).
5. Default cwd is `spec.cwd ?? spec.scope.workspaceRoots[0] ?? os.tmpdir()` (`:81`).
6. Creates a `LinuxPersistentShellTransport` (`:94-99`), defaulting to `new LinuxPersistentShellTransport(sessionId, cwd, env, shell)`.

`ManagedSessionManager.list` returns **only `idle` and `running`** sessions (`:122-130`), so `bash.sessions()` never shows `closed`, `failed`, `closing` or `resetting` records. Observed: one `idle`, non-temporary session reused across all probe commands in this investigation.

### The shell process

`LinuxPersistentShellTransport` constructor (`child-process-transport.ts:100-128`):
- **Linux only**: `if (process.platform !== "linux") throw new Error("Managed persistent shell transport supports Linux only")` (`:107`).
- Shell is `process.env.SHELL || "/bin/bash"`, falling back to `/bin/bash` when the path does not exist (`:104`, `:108`).
- Spawned as `spawn(resolvedShell, ["--noprofile", "--norc", "-s"], { cwd, env: {...process.env, ...env}, stdio: ["pipe","pipe","pipe","pipe"], detached: true })` (`:109-114`). `stdio[3]` is the **control channel** (`:125`).
- The shell root PID's `/proc/<pid>/stat` start ticks are recorded for PID-reuse detection (`:116-120`, `499-518`).
- Shell exit or `EPIPE` on stdin settles any pending dispatch as `lost` (`:121-124`, `130-156`).

### Dispatch and the reuse boundary

`buildBashDispatch` (`transport-protocol.ts:46-62`) writes one line to stdin:

```sh
printf 'MI1 START <nonce>\n' >&3
__mi_command=$(printf %s <b64> | base64 --decode)
__mi_stdout=$(printf %s <b64> | base64 --decode)
__mi_stderr=$(printf %s <b64> | base64 --decode)
eval "$__mi_command" > "$__mi_stdout" 2> "$__mi_stderr"
__mi_status=$?
__mi_cwd=$(printf %s "$PWD" | base64 -w0)
__mi_exports=$(export -p | base64 -w0)
__mi_jobs=$(jobs -pr | tr '\n' ' ')
if [ -n "$__mi_jobs" ]; then __mi_capture=partial; else __mi_capture=complete; fi
printf 'MI1 DONE <nonce> <status> <cwd> <exports> <capture>\n' >&3
```

Arguments are base64-encoded (`transport-protocol.ts:36-44`), so the command text is never re-quoted through the shell. The nonce is `${executionId}:${Date.now()}:${Math.random()}`, base64-encoded (`child-process-transport.ts:330`), and `parseControlLine` ignores lines whose nonce does not match the pending dispatch (`:174`).

`parseControlLine` (`child-process-transport.ts:168-223`):
- `READY` marks the reuse boundary established (`:175-189`, `225-230`).
- `DONE` records the exit status, the reported cwd and exports, writes a restore line back to stdin (`:196-201`) and marks `reuseEstablished: true` (`:206-217`).

A dispatch settles only after **both** `DONE` and `READY` (`:225-230`). `cancelActive` waits up to 2000 ms for that boundary (`:446`, `479-497`); if it is never established the root shell is `SIGKILL`ed (`:447-464`).

`dispatch` refuses a second command on a busy transport: `if (this.pending) return Promise.reject(new Error("Session … already has an active execution"))` (`:304`).

### Reset and close

- `reset` (`session-manager.ts:132-204`) closes the transport, demands `"verified"` cleanup, then builds a replacement transport with `env: undefined` (`:171`). Note `reset` preserves `cwd` (`:164`) but **drops the environment**.
- `close` (`:206-241`) ignores its `reason` argument entirely (`void reason`, `:208`), and on unresolved cleanup marks the session `failed` and throws.
- `isActiveSession` (`:271-276`) treats a `failed` session as still occupying capacity only when its id is in `failedLifecycleSessionIds`.

---

## 4. Working-directory and environment persistence

Two mechanisms cooperate.

1. **The shell process itself** is persistent, so `$PWD` and shell variables naturally survive between dispatches.
2. **Explicit replay and restore.** Before every dispatch, the transport prepends the recorded cwd and exported state:

   ```ts
   const replay = [
     this.cwdState ? `builtin cd -- "$(printf %s … | base64 --decode)" >/dev/null 2>&1` : "",
     this.exportsState ? `eval "$(printf %s … | base64 --decode)"` : ""
   ]                                       // child-process-transport.ts:365-370
   ```
   After `DONE`, it writes a restore line so the shell returns to the cwd and exports the command reported (`:196-201`).

`request.env` is handled separately: `shellCommandForRequest` prefixes `export NAME=<quoted>` for each name matching `/^[A-Za-z_][A-Za-z0-9_]*$/`, using single-quote escaping (`managed-execution.ts:370-382`, `904-907`). **The `bash` tool never sets `env`**, so this path is unused from the model-facing tool; environment persistence comes from the shell itself and the replay.

**Observed on this revision:**
- `bash.run("cd docs")` → exit 0, empty stdout (exec `exec-xmau-my4ryp8x-89st6raw`).
- `bash.run("pwd")` → exit 0, stdout `/home/stark/source/moriarty-two/docs` (exec `exec-xmau-my4ryqs6-pwx6tn3z`).
- `bash.run("cd ..")` → exit 0 (restored).
- `bash.run("export MI_ALICE7_PROBE=retained")` → exit 0, then `bash.run("printf %s $MI_ALICE7_PROBE")` → exit 0, stdout `retained` (exec `exec-xmau-my4ryx9o-tg95ougm`).
- Cleanup: `bash.run("unset MI_ALICE7_PROBE")` → exit 0.

### cwd authorization at start

`ManagedExecutionEngine.start` validates the requested cwd before any process is created (`managed-execution.ts:78-104`):
- Missing/blank cwd when starting a **new** session → error (`:78-81`).
- `fs.statSync` failure → "does not exist"; non-directory → "is not a directory" (`:86-94`).
- Realpath containment against `scope.workspaceRoots ∪ authorization.workspaceRoots` (`:95-103`).

For an **existing** session, `cwd` is `request.cwd ? path.resolve(request.cwd) : session.cwd` (`:130`) — but note the `:78-104` validation runs before session resolution, so an explicit cwd on an existing session is still validated against the roots.

---

## 5. Concurrent sessions and per-session serialization

- **One execution per session.** `start` reads the session record and throws `ManagedSessionBusyError(sessionId, activeExecutionId)` if `activeExecutionId` is set (`managed-execution.ts:145-149`); the transport rejects independently (`child-process-transport.ts:304`). `start` sets `activeExecutionId` and state `running` at `:151`.
- **Explicit vs implicit occupancy.** In `resolveSession` (`:384-445`):
  - explicit `sessionId`: scope must match exactly (`:394-400`), and closed/failed/closing/resetting sessions are refused (`:401-405`).
  - implicit, non-temporary: reuse an `idle` non-temporary session (`:410-421`); if a non-temporary session is **occupied**, create a **temporary experimental** session instead of refusing (`:422-435`).
  - otherwise create per `request.temporary` (`:437-443`).
- The tool maps `ManagedSessionBusyError` to `MORIARTY_SESSION_BUSY` naming both ids (`bash/tool.ts:58-59`); the native sink maps it to a `busy` object (`tool-sinks.ts:2017-2027`).
- **Project-wide concurrency limit:** non-terminal executions in the project must be `< maxConcurrentExecutionsPerProject`, else "Project concurrent execution limit reached" (`managed-execution.ts:122-128`).
- **Creation serialization:** `creationQueue` (`session-manager.ts:49-55`).
- **Distinct sessions run concurrently**; cancellation is isolated per session (`cancelSession`, `managed-execution.ts:753-784`, which only settles executions belonging to that session).

---

## 6. Separate stdout/stderr capture and actual exit codes

### Capture transport

Each dispatch creates two FIFOs and two output files under `managedSessionCaptureDir(sessionId)` = `os.tmpdir()/moriarty-managed-command/<sessionId>` (`session-manager.ts:287-288`; `managed-execution.ts:156-159`):
- output files are truncated to empty and stale `.truncated` sidecars removed (`child-process-transport.ts:305-316`);
- FIFOs are unlinked then `mkfifo`ed (`:317-329`, `57-61`);
- two Node capture-helper child processes copy FIFO→file with a hard `maxBytes` bound and write a `.truncated` sidecar when the bound is exceeded (`:63-80`, `358-361`);
- the shell redirection `> "$__mi_stdout" 2> "$__mi_stderr"` in the dispatch line keeps the streams separate (`transport-protocol.ts:54`).

Because the command is `eval`'d with redirections applied by the transport, **the command itself never needs `>`** — and the `bash` tool refuses `>` outright (§2.1), so a model cannot request merged streams from the tool path.

### Live pumping into the registry

`startOutputWatcher` polls both files every 10 ms and calls `onOutput(stream, bytes)` for newly available bytes, bounded by `maxBytes` (`child-process-transport.ts:262-299`). `drainPendingOutput` performs a final drain during settlement (`:232-260`).

`ManagedExecutionEngine.start`'s `onOutput` (`managed-execution.ts:208-232`) appends an `OutputChunk` with a per-execution-per-stream sequence (`nextChunkSequence`, `:888-896`), a computed `byteOffset`, the raw bytes and `receivedAt`, then updates `capturedBytes.stdout`/`.stderr` and emits an `output` lifecycle event.

### Exit code and terminal state

The exit status is the shell's `$?` reported on the `DONE` control line (`transport-protocol.ts:55`, `60`), parsed with `Number(fields[3])` and stored only when `Number.isInteger(status)` (`child-process-transport.ts:191`, `207`). Note `terminationReason` is `"exit"` for **both** zero and non-zero status (`:208`).

`settleExecution` maps the completion to state (`managed-execution.ts:282-286`):

| `terminationReason` | state |
|---|---|
| `timeout` | `timed_out` |
| `cancel` | `cancelled` |
| `lost` | `lost` |
| `spawn_error` | `failed_to_start` |
| anything else | `exited` |

The record then carries `exitCode`, `signal`, `terminationReason`, `capturedComplete`, `cleanupState`, `captureLimitReached` (`:287-302`).

**No exit code is invented where none was earned:**
- shell death by signal or missing code → `lost`, `exitCode: undefined` (`child-process-transport.ts:139-151`);
- cancellation/timeout → no `exitCode` field at all (`:465-475`);
- a command cancelled **before dispatch** → `settleBeforeDispatch` records `cancelled` with `capturedComplete:"not_captured"` and no exit code (`managed-execution.ts:177-190`, `336-348`).

`captureComplete` is downgraded to `partial` during settlement when capture helpers cannot be verified, when a live capture writer is still present, or when a `.truncated` sidecar exists (`child-process-transport.ts:406-417`), and the shell itself reports `partial` when `jobs -pr` is non-empty (`transport-protocol.ts:58-59`).

**Observed:** `bash.run("ls /nonexistent-alice7-probe-path")` → exit **2**; `stderr` = `ls: cannot access '/nonexistent-alice7-probe-path': No such file or directory` (78 bytes), `stdout` empty, both `captureComplete:"complete"` (exec `exec-xmau-my4rz1q0-0tckelk9`).

---

## 7. Live output, output retention and evidence retrieval

### Live output

Two publication channels exist for each chunk and each lifecycle transition (`managed-execution.ts:802-886`):
- `ExecutionRegistry.emit` to registered listeners (`execution-registry.ts:169-185`);
- `uiFrameworkPipeline.publish` with category `managed-command.output` / `managed-command.lifecycle`, `source:"live"`, keyed by `operationId = scope.conversationId`.

### Retention

Retention for the `bash` path is **in-memory** in `ExecutionRegistry`: `records`, `chunks` per execution per stream, and reader positions (`execution-registry.ts:31-37`). Bytes also exist on disk in the temp capture files. FIFOs are unlinked at settlement (`child-process-transport.ts:427`, `792-805`); **the stdout/stderr files are never deleted** (§14).

### Reader model

Per `(executionId, stream, readerId)` positions (`execution-registry.ts:39-41`):
- `seek(executionId, stream, offset, origin, readerId)` — signed integer offset, `SEEK_SET`/`SEEK_CUR`/`SEEK_END`, negative positions refused (`:60-73`).
- `tell(...)` — current position, default 0 (`:75-77`).
- `readPosition(...)` — advances the reader; **the limit is capped at 64 KiB** regardless of the requested value (`:97`); returns `text`, `bytesRead`, `position`, `captureComplete`, `deliveredComplete`, `availableBytes` (`:79-114`).
- Byte slicing trims to a valid UTF-8 prefix via `utf8Prefix` so a page never ends mid-code-point (`:11-27`, `132`).
- `terminal` is a **virtual** stream: stdout and stderr chunks sorted by `receivedAt` then `sequence`, with recomputed virtual offsets (`:43-57`). It has no chunks of its own.

Session-wide readers use `sessionId:stream:readerId` keys and walk the session's records in order, allocating a shared position across executions (`managed-execution.ts:486-558`).

`searchOutput` / `searchSessionOutput` (`execution-registry.ts:303-366`; `managed-execution.ts:560-609`) rebuild the stream bytes, split into lines, and return **complete matching lines** with `byteOffset`, `byteLength`, `text` and a `line` number. Matches are capped at 1000 (`execution-registry.ts:329`). `searchSessionOutput` renumbers lines across records and reaches into the registry's private `chunks` map by structural cast (`managed-execution.ts:593-596`).

The tool registers **six receivers × four methods**: `output`, `executions.output`, `execution.output`, `exec.stdout`, `exec.stderr`, `exec.output`, each with `seek`, `tell`, `read`, `grep` (`bash/tool.ts:120-240`). `exec.stdout`/`exec.stderr` fix the stream; `exec.output` fixes `terminal`; a bare `stream=` argument maps `output`→`terminal` and anything else→`stdout` (`:293-294`). `grep` accepts exactly one of `regex` or `literal` (`:225-227`).

### Evidence retrieval — two separate paths

**Path A — the native `run_command` sink journals to the managed evidence store.** `managedTerminalCommands` subscribes to engine lifecycle events (`tool-sinks.ts:1947-1968`), calls `evidence.recordStarted` (`:2036`, `:2056`) and finalizes on terminal events (`:1877-1945`, `:1965`, `:2060`, `:2084`). `CommandEvidenceAdapter` (`command/evidence-adapter.ts:163-474`) keeps arrival order, half-open byte ranges, duplicate suppression, and reports storage failures without inventing IDs. `storeEvidenceWriter` binds it to `ProjectEvidenceStore` (`evidence-writer.ts:272-290`); `memoryEvidenceWriter` is the test fixture (`:81-256`).

**Path B — the `bash` tool goes through the generic tool-evidence hook.** The `bash` tool never touches `CommandEvidenceAdapter`. Its result carries a **synthetic** execution object (`bash/tool.ts:516-524`):

```ts
{ command: "", exitCode: body.exit, output: "", captureMode: "pipes", streams: {} }
```

Because `execution` is defined, `isRecordableToolResult` (`chat/tool-evidence.ts:50-52`) returns true and the JSON result text is captured by the tool-evidence hook (`chat/index.ts:3379`). The captured record therefore has an **empty command and no streams**: the managed stream bytes of a `bash`-tool execution are not in the evidence store, and are retrievable only from the in-memory registry for the life of the process.

`CommandResultProjector` (`command/result-projector.ts:64-199`) exists and reports exit codes only for terminal statuses, marks non-executed results with a reason, and slices retained ranges from recorded coverage. It is **not wired to the `bash` tool**; it is exercised by `managed-command-results.standalone.ts`.

---

## 8. Cancellation, timeouts and shutdown

### Cancellation

- `bash.cancel(executionId)` calls `onCancel` first, then `engine.cancel` (`bash/tool.ts:88-94`).
- `engine.cancel` (`managed-execution.ts:732-751`) returns the record unchanged if already terminal, otherwise calls `transport.cancelActive("cancel")` and settles with the returned completion, or with a synthetic `cancel` completion carrying `capturedComplete:"partial"` when the transport reports nothing.
- `cancelActive` (`child-process-transport.ts:436-477`) begins settlement, kills owned descendants, waits for the reuse boundary, and — if the boundary is never established — `SIGKILL`s the root shell and verifies its disappearance.
- Descendant cleanup is identity-verified: `descendantPids` walks `/proc` parentage (`:724-763`), `SIGTERM` then `SIGKILL` (`:672-712`), and `verifyOwnedProcesses` compares `/proc/<pid>/stat` start ticks to detect PID reuse, returning `verified` / `unresolved` / `deadline` / `inaccessible` / `malformed` / `pid_reused` (`:499-551`).
- `cancelSession` (`managed-execution.ts:753-784`) settles only that session's non-terminal executions and restores `idle` only when the transport is still the same and the active execution is among the affected ones.

### Timeouts

Three independent durations, never derived from one another (`config.ts:12-16`, `305-310`):

| Key | Bounds | Default | Role |
|---|---|---|---|
| `executionTimeoutMs` | 1–3 600 000 | 120 000 | bounds the process |
| `toolCallWaitMs` | 1–600 000 | 30 000 | bounds the tool call's wait |
| `hostWaitTimeoutMs` | 1–3 600 000 | 60 000 | bounds a `wait` request |

Aliased duration keys (`timeoutMs`, `timeout`, `waitTimeoutMs`, `waitMs`, `maxRuntimeMs`) are **refused** rather than read (`config.ts:83`, `156-160`).

- The transport arms `setTimeout(() => this.onTimeout(pending), request.timeoutMs)` at dispatch (`child-process-transport.ts:344`); `onTimeout` sets `hostTerminationReason = "timeout"` and calls `cancelActive("timeout")` (`:383-388`). The engine maps it to state `timed_out`.
- **A timeout destroys the persistent shell** when the reuse boundary is not reached within 2000 ms (`:447-464`), and `settleExecution` then closes the session because `reuseEstablished === false` (`managed-execution.ts:313-316`). When the boundary *is* reached, the shell returns to `idle` with the updated cwd (`:321-324`).
- The engine's own synchronous wait must not be counted as polling backoff (`:686-705`, comment at `:690`).
- `wait` computes exponential per-execution backoff and takes `max(hostWaitTimeoutMs, backoffDelayMs)` as the effective timeout (`:611-675`).

### Shutdown and the claim ticket

`start` waits for a bounded synchronous allowance and, if the execution is still running, returns a **claim ticket** rather than a record (`managed-execution.ts:251-266`, `350-368`):

```ts
{ executionId, sessionId, command, cwd, startedAt, status: "running", deliveryRegistered: true, synchronousAllowanceExpired: true }
```

Observed: `bash.run("npx tsc --noEmit", mode="background")` returned `{ id, status:"running" }`; a subsequent `bash.wait(id, condition="all")` returned `{ id, exit: 0 }` with empty stdout/stderr.

`close()` on the transport is idempotent (`closeInProgress`, `:855-867`) and returns `"verified"` or `"unresolved"` after re-verifying unresolved descendants and capture helpers (`:812-851`, `869-943`). `settleExecution` closes a `temporary` session on completion (`managed-execution.ts:317-320`).

**Cancellation availability on the `bash` path:** `bash.run` does **not** pass `signal` to `engine.start` (`bash/tool.ts:45-56`), so the user's stop on a running step does not reach a `bash`-tool execution during its wait. The native sink does wire it: `callAbort` handed to `onStart`, the reply signal and the chat lifetime (`tool-sinks.ts:1974-1984`, `2000`), and the engine honours `request.signal` (`managed-execution.ts:177-190`). Only `bash.cancel()` cancels a `bash`-tool execution.

---

## 9. Native-tool preference and actionable refusals

`CommandPolicy.nativeEquivalence` (`command-policy.ts:332-380`) claims equivalence only for a single, unchained, un-pipelined, redirection-free command with plain arguments inside the caller's roots:

| Program | Suggested native tool | Arguments |
|---|---|---|
| `grep`, `rg` | `grep` | `{ pattern, path }`; refused if a `-`/stdin flag appears or the target is outside roots or there is not exactly one target |
| `cat` | `read_file` | `{ path }`; exactly one value |
| `sed` | `read_file` | `{ path, start_line, end_line }`; script must be a print-only `a,bp` range (`:218-226`) |
| `head` | `read_file` | `{ path, end_line }` |
| `tail` | `read_file` | `{ path, start_line }` |

Requires `enabledTools` to contain `grep` or `read_file` (`:340`, `:351`). **In production `enabledTools` is hard-coded**: `new Set(["read_file", "grep"])` (`managed-execution.ts:107`) — it does not reflect which tools the host actually exposes, contradicting the port's own comment ("The native tools this host actually exposes", `command-policy.ts:54`).

Refusals are actionable: `reason` names the native tool and its arguments and states that nothing ran and nothing changed (`:295`); the native sink passes `suggestedTool`/`suggestedArgs` through (`tool-sinks.ts:2012-2013`); `CommandResultProjector.projectRefusal` returns `state:"refused"`, `executed:false`, `actions:["read_evidence"]` and the reason (`result-projector.ts:135-151`).

The policy **never rewrites the command** (`command-policy.ts:10-13`, test at `managed-command-policy.standalone.ts:118`).

A separate, unrelated refusal exists for Git-via-Bash in the tool loop: `isGitBashCommand` (`tools/loop.ts:136-142`, with `bashGitCommand` at `:99-134`) plus `GIT_BASH_FIRST_REFUSAL = "Use the git tool, 4head."` (`:95`), consumed once per conversation via global state (`chat/index.ts:2479-2491`, applied at `tools/loop.ts:1997-2006`). It returns `failed:true, executed:false` and never reaches the engine.

---

## 10. Model-facing tool declarations and instructions

### The tool the provider sees

`bashTool` returns a single-parameter tool (`bash/tool.ts:533-550`):

- `name: "bash"`
- `readOnly: false`
- `parameters: [{ name: "expression", … }]`
- `schema`: `properties.expression`, `required: ["expression"]`, `additionalProperties: false`
- `description`: "Hierarchical managed Bash authority using signed byte seek/tell/read positions and whole-resource grep."
- `guidance`: sessions, selected sessions, dependent commands, stream grep, no cursors.

Verified by `hierarchical-tools.standalone.ts:222-248` ("Bash provider contract advertises only the hierarchical expression field").

### Provider instructions

`src/extension/tools/bundled-tool-instructions.json:345-362` supplies the `bash` entry: description, guidance, usage, six examples (`bash.sessions()`, `bash(sessId).run("ls -l")`, `bash(sessId).close()`, `bash.exec("exec-id").stdout.read(5000)`, `bash.exec("exec-id").stderr.grep(regex="error.*")`, `bash.exec("exec-id").output.grep("moriarty")`) and the `expression` parameter. `ToolInstructionCatalog` clones the bundled document (`tool-instructions.ts:40-66`) and `loop.ts:1001-1006` applies it to every outgoing tool.

### The namespace contract and manual

`bashNamespaceContract()` (`bash/tool.ts:304-418`) is the single description used by both the declaration-only path and the implementation binding, so no second description exists. It declares the `bash` namespace, selectors (`sessionId`), resources `output`, `executions`, `execution`, `exec`, and per-resource `stdout`/`stderr`/`output` with `seek`/`tell`/`read`/`grep`, plus methods `run`, `status`, `wait`, `cancel`, `sessions`, `close`, `man` — each with a `manual` string.

`declareBashCapabilities` (`:425-443`) registers the universal parameter vocabulary, parameters (`sessionId`, `executionId`, `executionIds`, `cwd`, `temporary`, `stream`, `offset`, `origin`, `readerId`, `command`, `condition`), the namespace, and result contracts `bash_output_position`, `bash_output_page`, `bash_output_search`. `bindBashHandlers` (`:447-451`) binds the same contract to handlers. `bash.man()` returns the scoped manual through `moriartyHierarchy.man()` (`:117`); `tool-activity.ts:177` names it "Bash instructions".

### Result envelopes and summaries

- `failure()` → `{ ok:false, error:{ code, message, recovery, executed } }` (`bash/tool.ts:277-280`).
- `envelope(resultType, result)` → `{ ok:true, resultType, result }` (`:282-283`).
- `sparseExecution` reduces a record to `{ id, exit }` when an exit code exists, else `{ id, status, reason? }`, mapping `running|accepted|queued|starting` to `"running"` and defaulting to `"running"` (`:260-268`).
- `sparseWait` unwraps a single entry (`:270-274`).
- `bashTool.run` serialises the envelope for execution/status/wait results and the full delivered object otherwise, appending `exit N` or a matching-line count to the summary (`:526-530`).
- Agent profiles can select the `bash` tool through the groups `execute`, `run`, `terminal` (`agents/tool-selection.ts:19-27`).

---

## 11. Interactive approval is separate from execution policy

Approval is **not** part of the managed Bash execution path.

- The `bash` tool has no approval gate. `bashTool`'s options carry `engine`, `config`, `scope`, `authorization`, `onWait`, `onCancel` (`bash/tool.ts:16-27`) — no approver.
- The production `AuthorizationSnapshot` is constructed unconditionally as an allow-ticket: `mode: "allow"` with a fresh `randomUUID()` (`chat/index.ts:2114-2124`). It can never deny.
- Approval lives in the **native command sink**: `managedTerminalCommands(..., approve, ...)` asks when `mode(command) === "ask"` and returns `{ ran:false, output:"" }` on decline (`tool-sinks.ts:1859-1862`), wired to `this._steps.approve(command, "command", { always: !team?.commands })` and the `chatToolsCommands` setting (`chat/index.ts:3791-3797`). The legacy `terminalCommands` sink asks through `askInNotification` (`tool-sinks.ts:1711-1712`, `1755-1762`).
- `CommandPolicy` refusal is policy, not approval: it reports `executed:false` and never prompts.
- A declined approval is recorded as an attempt via `CommandEvidenceAdapter.recordRefusal` with `code:"permission_denied"`, `executed:false` and no exit code (`evidence-adapter.ts:283-292`).

Per the mission instruction, no interactive approval mechanism is required for Alice; the separation above is recorded so that policy refusals are not mistaken for approval denials.

---

## 12. Configuration

Read from `<projectHome>/.moriarty/config.json` under the `commands` section through the shared document reader (`config.ts:1-17`, `227-259`). A missing section uses documented defaults; a corrupt or invalid file is reported as an actionable error naming the failing key and is **never silently fallen back on**; keys outside `commands` are reported as read-but-not-used.

Defaults (`config.ts:28-48`): `defaultSessionMode:"single"`, `experimentalConcurrency:false`, `maxSessionsPerProject:8`, `maxSessionsPerConversation:4`, `maxConcurrentSessions:4`, `maxConcurrentExecutionsPerProject:4`, `maxForegroundExecutionsPerSession:1`, `maxOutputCaptureBytesPerExecution:2_000_000`, `maxOutputPreviewChars:4_000`, `executionTimeoutMs:120_000`, `toolCallWaitMs:30_000`, `hostWaitTimeoutMs:60_000`, `mutationConcurrency:"serialize_mutating"`, `nativeToolPreference:"recommend"`, `terminalPresentation:"tools_terminal"`, `recovery:"host_restart_lost"`, `platformTarget:"linux"`, `synchronousWait:{allowanceMs:6000, enforce:true}`, `pollingBackoff:{initialMs:1000, multiplier:2, maxMs:60000, enforced:true}`.

Fixed by contract and un-settable: `defaultSessionMode`, `maxForegroundExecutionsPerSession`, `platformTarget` (`:73`, `:151-155`).

Reload is stamp-cached: an unchanged file is not re-parsed (`:241-259`).

---

## 13. Behaviour that is implemented but has no production effect

Recorded so Alice does not read these as enforced behaviour.

| Item | Read/validated | Actually enforced? |
|---|---|---|
| `effectiveSessionLimits` | `config.ts:278-303` | No — `ManagedSessionManager` enforces `maxSessionsPerProject`/`maxConcurrentSessions` directly (`session-manager.ts:73-78`) and never consults it. Only tests use it. |
| `mutationConcurrency` | `config.ts:204` | No — no consumer in `src/extension/command/`. |
| `terminalPresentation` | `config.ts:206` | No consumer. |
| `recovery` | `config.ts:207` | No consumer. |
| `maxForegroundExecutionsPerSession` | `config.ts:35`, `73` | No consumer. |
| `maxOutputPreviewChars` | `config.ts` | Only `CommandResultProjector`, which is not wired to the `bash` tool. |
| `PolicyPorts.priorExecution` | `command-policy.ts:59`, `322-326` | Never supplied in production — `CommandPolicy` is constructed only at `managed-execution.ts:105-109` without it. The "already ran as execution X" advisory is unreachable. |
| `request.mode` | `bash/tool.ts:52`, `tool-sinks.ts:1996` | **The engine never reads it** (no `request.mode` reference in `managed-execution.ts`). Only the native sink uses `mode` to decide whether to wait (`tool-sinks.ts:2064`). `bash.run(..., mode="background")` therefore still blocks for the synchronous allowance. |
| `ToolExtras.onWaitSettled` | `workspace.ts:1933-1937`, provided at `chat/index.ts:3831-3845` | Never called by the `bash` tool — `BashToolManagedOptions` has no such field (`bash/tool.ts:16-27`), and the `wait` handler calls only `onWait` (`:85`). |
| `CommandEvidenceAdapter` on the `bash` path | exists | Not attached to the `bash` tool (§7, Path B). |

---

## 14. Known limitations

1. **Linux only.** `child-process-transport.ts:107` throws on any other platform. `platformTarget` is fixed at `"linux"` and is not used to select a transport.
2. **Two policy layers with different strictness.** The tool layer refuses pipes, redirections, chains and `sleep` by raw-text regex (`bash/tool.ts:285-291`); the engine layer treats pipelines and chains as allowed and advises (`command-policy.ts:277-281`). Quoted operators are refused by the tool layer even though the tokenizer would read them as single words. The engine's `parseSimpleCommands`-based checks in `bash.run` (`:36-38`) are unreachable because `prohibited()` already refuses every operator that creates them.
3. **Engine config is frozen at defaults.** Built with `DEFAULT_COMMAND_CONFIG` at activation (`chat/index.ts:627`) and never reconfigured (`:2073-2087`), while the tool and sink read the project file. Engine-internal limits and `bash.sessions(create)`'s `experimentalConcurrency` decision (`bash/tool.ts:105`, file config) are evaluated against different configurations than the session-manager's enforcement configuration.
4. **`bash`-tool executions are not in the managed evidence store.** Retained stream bytes live only in the in-memory `ExecutionRegistry`; the tool-evidence record carries `command:""` and `streams:{}` (`bash/tool.ts:516-524`). Output is therefore not retrievable through the evidence tools after the process ends.
5. **No cancellation from a stop on the `bash` path.** `bash.run` passes no `signal` (§8).
6. **Silent read/search caps.** `readPosition` caps at 64 KiB (`execution-registry.ts:97`) and `searchOutput` caps matches at 1000 (`:329`) without reporting that the requested bound was reduced. The contract advertises defaults of 5000 and 1000 (`bash/tool.ts:317`, `320`).
7. **Invalid `regex` is not validated** at the tool layer; `new RegExp(query,"g")` (`execution-registry.ts:327`) throws out of the handler, and `invokeChain` does not catch handler exceptions.
8. **Temp capture files are never removed.** FIFOs are cleaned (`child-process-transport.ts:427`) but `<sessionId>/<executionId>.stdout|.stderr` accumulate under `os.tmpdir()/moriarty-managed-command/` (`session-manager.ts:287-288`).
9. **Terminal capture accounting is reset.** `onOutput` accumulates `capturedBytes.terminal` (`managed-execution.ts:228`) but `settleExecution` writes `terminal: 0` (`:300`). The `terminal` stream is virtual and derived on demand.
10. **Unreachable terminal-state guard.** `execution-registry.ts:149-153` returns the current record whenever it is terminal, so the explicit `throw` at `:154-157` can never run. Terminal immutability holds by early return, not by the reported error.
11. **Late lifecycle events are dropped.** `ExecutionRegistry.emit` allows exactly one terminal event per execution and suppresses non-output events after a terminal state (`:174-183`).
12. **`bash.sessions()` hides non-active sessions.** `ManagedSessionManager.list` filters to `idle`/`running` (`:122-130`), so a `failed` session is invisible while still counting toward limits when flagged in `failedLifecycleSessionIds`.
13. **`close()` ignores its reason.** `void reason` (`session-manager.ts:208`); `requested`, `conversation_closed` and `host_shutdown` are indistinguishable.
14. **`reset` drops the environment** (`session-manager.ts:171` passes `env: undefined`) while preserving cwd.
15. **`enabledTools` is hard-coded** to `{"read_file","grep"}` (`managed-execution.ts:107`), so native-equivalence claims do not reflect the host's actual tool inventory.
16. **Policy soft-refuse on the `bash` path is untyped.** It propagates as an exception rather than a `POLICY_REFUSAL` envelope (§2.2).
17. **`exitCode` is reported for non-zero exits identically to zero.** `terminationReason` is `"exit"` in both cases (`child-process-transport.ts:208`); only the numeric status distinguishes them.
18. **`experimentalConcurrency` gating is narrower than the report.** With the flag off, `ManagedSessionManager` still permits up to `maxConcurrentSessions` (default 4) sessions, while `effectiveSessionLimits` reports one session "in force".
19. **Structural casts reach private state.** `managed-execution.ts:593-596` (`registry.chunks`), `:793` (`registry.records`), and `bash/tool.ts:165`, `195` probe for optional engine methods and fall back to a path that returns an empty page for session reads (`:199-206`).

---

## 15. Regression tests

### Engine, transport and shell lifecycle — `src/test/standalone/managed-command-engine.standalone.ts` (1771 lines, 37 tests)

Fixture config at `:26-46` (`executionTimeoutMs:3000`, `toolCallWaitMs:0`, `hostWaitTimeoutMs:1000`, `synchronousWait:{allowanceMs:0,enforce:false}`, `pollingBackoff.enforced:false`).

| Line | Test |
|---|---|
| 150 | persistent shell retains cwd and export and captures stdout stderr independently |
| 195 | persistent shell preserves variables exports functions cwd and explicit exit |
| 260 | practical Unicode pipeline multiline no-output and stderr workload reuses session |
| 313 | concurrent repeated close retains unresolved obligations until verified recovery |
| 357 | ordinary settlement removes FIFO tracking and files |
| 385 | 100 sequential commands preserve identity and exact output |
| 439 | close verifies foreground and shell cleanup before reporting lost |
| 475 | explicit foreground cancellation reaches READY boundary and reuses shell state |
| 529 | foreground descendant ignoring SIGTERM is identity-verified terminated |
| 586 | background descendant ignoring SIGTERM is identity-verified by close |
| 628 | transport captures independent streams and exact exit status in a real shell |
| 665 | timeout, cancellation and wait timeout are distinct from shell exit |
| 701 | foreground timeout reaches READY boundary and reuses shell cwd export state |
| 767 | output pagination advances only returned byte ranges and handles limits |
| 796 | terminal lifecycle events are emitted once despite completion and cancel races |
| 831 | wait supports one any all and wait-registration races |
| 871 | binary invalid UTF-8 large output empty streams and capture limits are isolated |
| 901 | public cancellation lifecycle shares one result and permits later reuse |
| 974 | public close awaits cancellation authoritative result |
| 1018 | cancel settlement waits for persistent-shell READY boundary |
| 1090 | competing cancellation and shell exit await one authoritative completion |
| 1158 | owned process wait reports absent reused and deadline outcomes explicitly |
| 1205 | reuse boundary requires DONE and READY before deadline |
| 1264 | capture helper verification rejects nonzero signal and forced deadline termination |
| 1326 | READY drains fast stdout stderr and exact streams remain exact |
| 1353 | capture is disk-bounded and reports truncation |
| 1394 | delayed inherited descendant output is not claimed complete |
| 1419 | session cancellation coordinator returns affected executions |
| 1451 | protocol spoofing ordinary MI1 output cannot settle execution |
| 1478 | cancelSession cannot resurrect a session closed during cancellation |
| 1515 | cancelSession cannot overwrite reset replacement or cancel a newer execution |
| 1567 | cancelSession cannot overwrite failed session state |
| 1604 | an occupied implicit session yields an independent temporary session instead of refusing |
| 1634 | an explicit occupied session reports structured identity through ManagedSessionBusyError |
| 1666 | cancelSession cancels only its owned active execution and leaves another session alive |
| 1695 | distinct sessions run concurrently and cancellation is isolated |
| 1725 | retained output supports byte-bounded UTF-8 pages and literal search |

### Sessions and limits — `managed-command-sessions.standalone.ts` (517 lines, 13 tests)

`:89` explicit cwd and temporary sessions get independent identities · `:118` implicit session reuses and experimental sessions enforce limits · `:143` explicit session selection rejects cross-scope access · `:168` concurrent creation and reset are serialized and enforce session limits · `:191` simultaneous cross-conversation creation cannot exceed global and project limits · `:246` close releases capacity and reset replacement failure is releasable · `:281` failed creation releases session capacity · `:311` experimental concurrency is disabled by flag and project limits are not conversation-only · `:356` close retains capacity until cleanup and failed close retains ownership · `:399` repeated unresolved close and failed reset cleanup retain ownership.

### Policy, cwd and waits — `managed-command-enhancements.standalone.ts` (829 lines, 30 tests)

cwd: `:82` missing cwd rejected before process creation · `:103` empty cwd string · `:124` non-existent directory · `:145` cwd outside authorized roots · `:168` existing session retains cwd, conflicting cwd explicit · `:196` wait and readOutput need no cwd with an execution ID.
Config: `:221`, `:242`, `:264`, `:284` nested `synchronousWait`/`pollingBackoff` defaults, overrides and invalid values.
Synchronous wait and timeouts: `:307` claim ticket when the allowance is exceeded · `:737` `executionTimeoutMs` raisable within bounds · `:756` a background command past the allowance is not terminated · `:779` the execution timeout bounds a long run · `:801` a real run beyond the tool-call wait is delivered at an inference boundary without polling.
Polling backoff: `:341`, `:365`, `:402`, `:426`, `:453`.
Delivery: `:485` closed connection · `:513` duplicate delivery prevented, unacknowledged stays replayable.
Operations: `:542`–`:629` worktree isolation and shared global lock · `:665` a subscribed execution keeps an operation open · `:700` explicit pause keeps events queued · `:714` explicit cancellation ends the operation.

### Native-tool preference — `managed-command-policy.standalone.ts` (152 lines, 13 tests)

`:33` the tokenizer reads separators, quotes and redirections rather than matching substrings · `:44` enforce soft-refuses a plain source read with usable native arguments · `:54` recommend gives the same equivalence as guidance without refusing · `:62` off makes no claim · `:70` a pipeline or transformation is not an equivalent native read · `:79` nothing outside the caller's roots is claimed equivalent · `:86` shell programming is allowed with guidance · `:97` trailing background work stays guidance while nohup/disown remain unmanaged · `:108` redundant cd guidance, cd outside roots refused · `:118` the policy never rewrites the command.

### Configuration reading — `managed-command-config.standalone.ts` (121 lines, 7 tests)

`:26` missing file uses defaults with one session in force · `:37` the three timeouts stay independent · `:49` an aliased timeout key is refused · `:59` an invalid value is reported, never fallen back on · `:73` experimental concurrency off by default, four sessions when enabled · `:95` unused keys reported, not dropped · `:106` a changed file is re-read, an unchanged one is not parsed twice.

### Evidence journaling — `managed-command-evidence.standalone.ts` (352 lines, 16 tests)

`:39` arrival order with exact half-open ranges per stream · `:65` duplicate suppressed · `:80` mismatched range reported not repaired · `:93` arrived vs kept reported separately · `:109` empty and uncaptured are different facts · `:125` a signal death is not a successful exit · `:140` storage_error with no invented IDs · `:153` pending written first, retrieval reads the store · `:201` a refused call recorded as an attempt that never ran · `:212` lifecycle-delivered output journaled once · `:227` out-of-order events recorded in arrival order with the disorder reported · `:239` negative/non-integer sequence refused · `:252` unknown execution refused · `:261` eviction retention from the store's fact · `:284` repeated finalization settles once · `:317`, `:328`, `:343` invalid chunk isolation, partial capture, byte-length mismatch.

### Host delivery — `managed-command-delivery.standalone.ts` (245 lines, 14 tests)

`:49` stable ID published once · `:59` persisted before announced · `:68` unfinalized evidence reported as failure · `:77` user steering and host events separate · `:89` no delivery into an in-flight step · `:100` paused keeps events queued · `:112` stop records superseded waits · `:123` acknowledgement follows delivery, not a webview receipt · `:137` replay reuses original IDs · `:149` closing expires undelivered · `:157` renders as a host event with its IDs · `:167` stopped conversation not delivered into · `:183` undispatched delivery stays replayable · `:198`, `:222`, `:232` SQLite store appends once, expired events not resurrected, per-event acknowledgement.

### Model-facing projection — `managed-command-results.standalone.ts` (189 lines, 8 tests)

`:56` quiet run reported without an invented exit code · `:65` bounded preview as a preview · `:76` nonzero exit keeps both facts · `:85` unknown end never presented as success · `:93` soft refusal with the native tool that could answer · `:107` range read from the store, command not re-run · `:125` unretained stream reported missing · `:150`, `:169` coverage slicing and partial prefixes.

### Batches — `managed-command-batches.standalone.ts` (69 lines, 1 test)

`:32` ordered batch assigns independent identities and `stopOnFailure` cancels remaining work. (`BatchCoordinator`, `command/batch-coordinator.ts:14-107`.)

### The `bash` tool itself

`src/test/standalone/chat-tools.standalone.ts`:
- `:988` native managed status wait read cancel session and batch operations use the engine — asserts `bash.status` → `{id, exit:0}`, `bash.wait`, `bash.execution(id).output.read()` matching `native-✓-東京`, `bash.sessions("list")` matching `/session-/`, and `bash.cancel` → `status:"cancelled"`.
- `:1049` bash busy recovery identifies the active execution and independent session recovery — `MORIARTY_SESSION_BUSY` naming both ids.
- `:1068` bash reports the exit code and retained output → `{id:"execution-1", exit:0}`.
- `:1088` bash exposes cwd and temporary session parameters to the managed engine → `{mode:"foreground", sessionId:undefined, cwd:"/tmp/moriarty-work", temporary:true}`.

`src/test/standalone/hierarchical-tools.standalone.ts`:
- `:222` Bash provider contract advertises only the hierarchical expression field (`required:["expression"]`, `additionalProperties:false`).
- `:250` production registry conformance gate validates repeated construction and public identities (calls `registerBashHierarchy`).

`src/test/standalone/bash-git-advisory.standalone.ts` (102 lines, 3 tests):
- `:36` Git Bash detector covers valid and malformed expressions.
- `:43` first Bash Git invocation is refused exactly and subsequent invocation proceeds.
- `:79` malformed raw Git invocation is refused once and a new conversation resets eligibility.

`src/test/standalone/tool-loop.standalone.ts:1840`, `tool-safety.standalone.ts:688`, `hierarchical-invocation.standalone.ts`, `command-evidence.standalone.ts` (573 lines) also construct `bash` tools or the evidence adapter.

### VS Code integration — `src/test/suite/managed-command.test.ts` (438 lines, suite at `:22`, 30 s timeout)

- `:25` production Chat native tools background wait and completion continuation — drives a mock provider emitting `run_command` with `mode:"background"` and `run_command_wait`, asserting an execution ID reaches the next request.
- `:165` terminal host and resume callbacks cannot hold a foreground tool result.
- `:241` managed-command launch reuse and exact output.
- `:315` managed-command production sink persists evidence and host delivery.

### Running them

Per `.github/copilot-instructions.md`: `npm run test:sqlite` (standalone), `npm test` / `npm run test:vscode` (integration), `npm test -- --file=<test-file>`, `npm test -- --grep=<pattern>`, `npm run test:list`, `npm run test:status --`. No tests were run for this investigation; the table above is a source inventory, not a pass record.

---

## 16. Observed behaviour on this revision

Live probes through the model-facing `bash` tool, all in one reused idle non-temporary session (`sess-xmau-my4rt4kw-tocq9gji`, cwd `/home/stark/source/moriarty-two`):

| Invocation | Result |
|---|---|
| `bash.run("npx tsc --noEmit", mode="background")` | `{ id:"exec-xmau-my4rt4lg-uzn2duua", status:"running" }` — claim ticket, not a record |
| `bash.wait("exec-xmau-my4rt4lg-uzn2duua", condition="all")` | `{ id, exit:0 }`; stdout and stderr both empty |
| `bash.run("ls \| wc -l")` | `POLICY_REFUSAL` — "pipes are prohibited; use dependent bash.run() calls in one persistent session", `executed:false` |
| `bash.run("echo $?")` | exit 0, stdout `0\n` — allowed; engine advisory only at `recommend` |
| `bash.run("cd docs")` | exit 0, stdout empty |
| `bash.run("pwd")` | exit 0, stdout `/home/stark/source/moriarty-two/docs` |
| `bash.run("cd ..")` | exit 0 |
| `bash.run("export MI_ALICE7_PROBE=retained")` then `bash.run("printf %s $MI_ALICE7_PROBE")` | exit 0, stdout `retained` |
| `bash.run("ls /nonexistent-alice7-probe-path")` | exit **2**; stderr 78 bytes, stdout empty, both `captureComplete:"complete"` |
| `bash.exec(id).stdout.read(n)` / `.stderr.read(n)` / `.output.read(n)` | `bash_output_page` with `position`, `text`, `bytesRead`, `captureComplete`, `deliveryComplete`, `availableBytes` |
| `bash.sessions()` | one record: `sessionId`, full `scope`, `cwd`, `state:"idle"`, `temporary:false`, `createdAt`, `updatedAt` |

A separate `npx tsc --noEmit` over the whole project returned exit 0 with no output, confirming the sources cited here type-check under `strict` on this revision. Note that `terminateCaptureHelpers` calls `process.kill("SIGKILL")` (`child-process-transport.ts:616`) — this is **not** a defect: the loop variable is named `process` and shadows the global, so it resolves to `ChildProcess.kill(signal)`.

---

## 17. Acceptance

This document is **held for operator acceptance**. It records implemented behaviour with source references, lists limitations §13–§14, and maps regression coverage §15. No production code was modified and no general architectural review was performed. The experimental C++ native engine is excluded as instructed.