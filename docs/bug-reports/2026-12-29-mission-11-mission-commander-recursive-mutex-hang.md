# Mission Commander operator-Resume observation: recursive mutex acquisition hang

**Subproject:** `engine/` (native engine)
**Date:** 2026-12-29
**Status:** implemented and causally verified. Operator acceptance granted for the
`fix/mission11-delivery-liveness` branch.
**Governing contract:** `engine/include/alice/engine/mission_commander.h`
(Mission 13.2 supervisory continuation), and the Mission 11 durable
operator-Resume supersession added on this branch.
**Discovery:** two CTest entries hung indefinitely during a parallel run.

---

## 1. Observed failure

A parallel run of the complete native suite reproduced as:

```text
ctest -j16 --test-dir engine/build/
```

451 of 453 entries completed. Two processes never terminated, both blocked in
`futex_do_wait`:

| PID | Elapsed | Blocked entry |
|---|---|---|
| 1235343 | 06:33 | `engine_session_lifecycle_restart_test lifecycle-upgrade-restores-unrecorded-sessions` |
| 1236247 | 06:32 | `engine_mission_commander_test commander-operator-continue-pause` |

Neither progressed. This is not slowness: neither process retired its registered
instances.

---

## 2. Established root cause

Investigation was scoped strictly to the Mission Commander's operator-Resume
observation and its mutex discipline.

### 2.1 The captured backtraces

**PID 1235343** (`lifecycle-upgrade-restores-unrecorded-sessions`):

- **Thread 2 (LWP 1235431)** — the Mission Commander's registered execution
  thread:
  `__lll_lock_wait` → `pthread_mutex_lock` → `std::mutex::lock()` →
  `std::lock_guard<std::mutex>` →
  `MissionCommander::commitDispositionSupersession(long)` →
  `MissionCommander::observeOperatorResume()` → `MissionCommander::execute()` →
  `StateMachine::advance()` → `StateMachine::run()` → `ThreadedRegistry::registerThread(...)`.
- **Thread 1 (main)** — `std::thread::join()` →
  `ThreadedRegistry::joinAndRetire()` → `LifecycleFixture::shutDown()` →
  `checkUpgradeRestoresUnrecordedSessions()` → `main`.
- Threads 3 and 4 were idle: `DatabaseScope::runWorker()` in `pthread_cond_wait`,
  and `FixtureHttpServer::acceptLoop()` in `accept`.

**PID 1236247** (`commander-operator-continue-pause`):

- **Thread 2 (LWP 1236252)** — the same frame chain as above, blocked at
  `pthread_mutex_lock` inside `commitDispositionSupersession`.
- **Thread 1 (main)** — `std::mutex::lock()` →
  `MissionCommander::status() const` → `checkOperatorPauseStop()` lambda #5 →
  `CommanderFixture::drive()` → `main`.
- Threads 3, 4 and 5 were idle or waiting without holding the commander mutex:
  `ProviderConnection::execute()` inside `OutgoingInferenceQueue::acquire()`'s
  `condition_variable::wait_for` (which releases the queue mutex while waiting),
  `DatabaseScope::runWorker()` in `pthread_cond_wait`, and
  `FixtureHttpServer::acceptLoop()` in `accept`.

### 2.2 The defect

`MissionCommander::observeOperatorResume()` acquired `mutex_` and then called
`MissionCommander::commitDispositionSupersession(seq)`, which acquired **the same
`std::mutex` again on the same thread**.

`std::mutex` is not recursive. Re-acquiring it does not recurse: the second
acquisition blocks permanently. The thread therefore holds `mutex_` forever while
itself blocked, and every other observer of that commander blocks forever behind
it.

`commitDispositionSupersession` had exactly one caller — `observeOperatorResume` —
so this was the only re-entrancy site in the commander, and the investigation was
not widened beyond it.

### 2.3 Why this is deterministic, not load-sensitive

The re-acquisition is reached whenever
`AgentLoop::operatorResumeCount` advances past zero. Both hung tests do exactly
that. In `commander-operator-continue-pause` (`engine/tests/mission_commander_test.cpp`):

- `loop->resume()` advances the count;
- the commander's next execution opportunity enters
  `observeOperatorResume()` → `commitDispositionSupersession()` and deadlocks;
- the test then reads `commander->status()`, which blocks on the held mutex —
  precisely Thread 1's frame in PID 1236247;
- shutdown joining the commander thread blocks forever — precisely PID 1235343.

An earlier conclusion on this branch classified two other entries
(`agent-loop-repetition-corrective-auto-continue`,
`agent-loop-external-capability-presentation`) as load-sensitive timing artifacts.
**That classification was wrong as a general claim and is withdrawn.** Those two
entries are unrelated to this defect — they do not resume the loop — and both
passed at their positions in later full runs. But the general inference
"passes in isolation, therefore timing" is not a valid basis for dismissing a hang,
and this hang was correctly reported as a defect.

### 2.4 What the defect is not

- Not a lock-order inversion between two mutexes. There is one mutex.
- Not a lost-wakeup race. The holder is the blocked thread itself.
- Not contention under parallelism. The parallel run only changed scheduling; the
  deadlock is present whenever the Resume path executes.

---

## 3. Correction

The supersession was split so that the mutex is acquired exactly once per
observation:

- `commitDispositionSupersession(std::int64_t seq)` (`mission_commander.cpp:1177`)
  — the **locking entry point**. It acquires `mutex_` and delegates. Its header
  comment now states it must be called with that mutex **not already held**.
- `applyDispositionSupersession(std::int64_t seq)` (`mission_commander.cpp:1185`)
  — the **already-locked helper**, documented "Requires mutex_ held".
- `observeOperatorResume()` (`mission_commander.cpp:1091`) now acquires `mutex_`
  **once**, reading `observedOperatorResumeCount_` and `observedSeq_` under that
  single acquisition, then calling the already-locked helper.

The durable semantics are unchanged: an explicit operator Resume still supersedes a
standing `await_operator` disposition through the persisted watermark, commits no
chat message, fabricates no operator direction, leaves a completed mission
disposition standing, and leaves Pause/Stop/Cancel untouched.

**No timeout, delay, retry or reduced parallelism was added anywhere.** Nothing was
masked.

---

## 4. Causal regression verification

The fix was proven causally, not merely correlated.

### 4.1 The defect reproduced when reintroduced

With `observeOperatorResume()` restored to call the locking entry point, a bounded
run of the regression check **hung hard** — the process never terminated and
produced no flushed output before the bound elapsed. This reproduces the reported
hang exactly.

### 4.2 The defect removed by the correction

With the single acquisition restored, the same check completed and reported every
assertion as passing.

### 4.3 Deterministic regression check

A new CTest entry, **`commander-operator-resume-supersedes-durably`**
(`engine/tests/mission_commander_test.cpp`, registered in `engine/CMakeLists.txt`),
was added. Every assertion is an **authoritative observation** — durable session
metadata read directly through the existing persistence boundary, and committed
record counts — and **none reads the commander's own state**. A recurrence therefore
**fails cleanly instead of hanging**:

- no supersession watermark exists before an operator Resume;
- the explicit operator Resume durably superseded the standing disposition;
- the durable watermark is a positive committed sequence;
- **the commander continues to make progress after an explicit operator Resume** —
  the assertion that catches this defect, because a permanently-held mutex means no
  continuation obligation is ever committed;
- the operator Resume fabricated no chat message (still exactly one user message).

A `readMetadata` helper was added to `CommanderFixture` so the watermark can be read
without going through the commander, which is what makes the check fail rather than
hang.

### 4.4 Concurrent verification at the reproduction's own parallelism

| Run | Result |
|---|---|
| `ctest -R commander -j16` | 18/18 passed, 0 failed |
| `ctest -R lifecycle -j16` | 10/10 passed, 0 failed |
| Full `ctest -j16` (run 1) | **454/454 passed, 0 failed** |
| Full `ctest -j16` (run 2) | **454/454 passed, 0 failed** |

454 entries include the new regression check. Parallelism was **not** reduced and
no timeout was introduced.

---

## 5. Constraints honoured

- The authoritative session history is never modified by this correction.
- No chat message is committed by an operator Resume, and no operator direction is
  fabricated.
- A completed mission disposition is not superseded by a Resume; it stands until the
  operator gives genuine new direction.
- Pause, Stop and Cancel semantics are untouched.
- `mutex_` is acquired exactly once per observation on every path.

---

## 6. Outstanding items preserved in the backlog

This correction closes the hang. It does **not** close the outstanding items
recorded in `docs/ROADMAP.md`:

- the current-source replacement proposal
  (`docs/native-engine/Mission_11_Current_Source_Replacement_Proposal.md`), whose
  automatic refresh remains **held for operator acceptance**; and
- the known context-optimization limitations
  (`docs/native-engine/Mission_11_Context_Selection_Configuration_and_Limitations.md`).

No merge into `main` was performed and no further mission was begun.