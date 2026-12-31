# Managed Bash — a session whose shell has ended was admitted into a finished instance: an invocation outstanding until the operator kills it

**Subproject:** `engine/` (native engine)
**Date:** 2026-12-30
**Status:** implemented and verified. All changes are held **uncommitted** for operator acceptance.
**Governing contract:** `engine/include/alice/engine/tool_workers.h` (the persistent Bash session worker) and `engine/include/alice/engine/native_capabilities.h` (the managed bash capability)

---

## 1. Observed failure

Live engine session `session-1798665620275-yenyfd`. The agent controls widget reported an
invocation awaiting a committed result:

```
infer-session-1798665620275-yenyfd-84:tool:0     outstanding 2m 17s     [kill]
```

The command's committed records (`~/.alice/engine/engine.db`, `session_records`, ordered by `seq`):

| seq | record | observed |
|-----|--------|----------|
| 75 | `bash.run` invocation, 21:23:30Z | a long `python3 -c` command |
| 78 | tool result, 21:28:10Z | `CANCELLED: the command execution was terminated by cancellation` |
| 80 | `bash.run` invocation, 21:28:20Z | another command |
| 83 | tool result, 21:28:21Z | `INTERNAL: the command could not be dispatched: the persistent shell is no longer alive` |
| 84 | `bash.run` invocation, 21:28:26Z | **never settled** — outstanding until the operator pressed kill |

The session appeared hung and unresponsive.

---

## 2. Established root cause

The cancellation of seq 75 ended the session's persistent shell: `PersistentShellSession`
either observed the shell's death or applied `endShell()` when the verified reuse boundary was
never re-established within `boundaryGrace`. Either way `shellDied_`/`shellReaped_` became true.

Three consequences compounded:

### 2.1 The worker stayed in `WAIT` with a dead shell

`BashSessionWorker::execute()`'s RUNNING disposition ended with
`state = shutdownRequested_.load() ? bash::SHUTDOWN : bash::WAIT;` — a session whose shell is
gone stayed in `WAIT`, where every next command is refused. That produced the one-time truthful
refusal at seq 83, and then `bash::SHUTDOWN` → `system::FINISHED`.

### 2.2 A finished instance accepted work

`BashSessionWorker::submitWork()` checked only `shutdownRequested_` and the queue bound. A
finished instance has no execution thread left (`StateMachine::run()` terminates at
`system::FINISHED`), so a command queued there could never be progressed and could never
settle. `NativeBashCapability::runCommand()` counted it as spawned and returned
`deferred:true`, and the deferred invocation waited forever.

### 2.3 `ensureSession()` returned the finished instance

`NativeBashCapability::ensureSession()` returned the cached worker for the session key without
checking whether it had finished, so the dead session was never replaced.

### 2.4 The safety net is far too slow to be one

`ExecutionDeadlineMonitor` resolves an outstanding invocation only after the operation deadline
(`DeadlinePolicy::defaultDeadline`, 30 minutes) plus `settlementGrace` (15 s). For an invocation
whose execution does not exist, that is a 30-minute stall — which is why the operator killed it
rather than waiting.

---

## 3. Corrections

1. `engine/src/tool_workers.cpp` — `submitWork()` refuses a finished instance: work cannot be
   admitted into an instance whose execution thread has terminated. The admission refusal is
   truthful, and the capability settles the invocation with its real reason.
2. `engine/src/tool_workers.cpp` — the RUNNING disposition ends the session when its shell is
   gone (`shutdownRequested_ || !shell_.shellAlive()`), so a dead shell settles its queue
   truthfully at once instead of lingering in `WAIT` and refusing commands one at a time.
3. `engine/src/native_bash_capability.cpp` — `runCommand()` treats a finished session as absent
   (unless it was explicitly closed), and `ensureSession()` retires it and establishes its
   replacement. A dead shell is therefore never a dead end for the session identity.
4. An explicitly closed session (`shutdownRequested()`) stays closed: its next command is refused
   truthfully at admission rather than silently re-opened. That refusal is not a hang.

No deadline, bound or reporting rule was weakened, and nothing is invented about an execution
that never began.

---

## 4. Verification

New check `bash-session-shell-death-recovers` (`engine/tests/native_capabilities_test.cpp`,
registered in `engine/CMakeLists.txt`):

- `exit` ends the session's own persistent shell and settles with its actual exit status;
- the instance is observed to reach its finished state;
- the next command is admitted and **settles** through a re-established session, reporting its
  actual captured stdout (`echo recovered`);
- the session identity remains one session, not a duplicate of a dead one.

Before the correction this check failed exactly where the live session hung — the command after
the shell ended never settled. After it, all assertions pass.

Full suite: `cmake --build engine/build -j16` and `ctest --test-dir engine/build -j16` — all
475 tests passed, including every managed-Bash check
(`bash-session-persistent-state`, `bash-session-close-settles-queued`,
`bash-queued-command-cancel`, `bash-session-concurrency-bound`,
`agent-loop-bash-run`, `agent-loop-bash-presentation-bounded`,
`agent-loop-bash-retained-search`, `agent-loop-bash-retained-pagination`).

---

## 5. What the operator should expect now

- A bash session whose shell died recovers on its next command with a **fresh shell**: the
  shell's retained state (working directory, exported variables) is gone with the shell, and
  nothing claims otherwise.
- A bash session explicitly closed through `bash.session.close` stays closed; a later command is
  refused with its real reason rather than hanging.