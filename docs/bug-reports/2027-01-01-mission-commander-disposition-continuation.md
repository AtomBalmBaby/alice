# Bug report — Mission Commander disposition and continuation regression

**Date:** 2027-01-01 (investigation) · 2027-01-01 (correction implemented and verified)
**Observed in:** Mission 13, Part 03 — `session-1798733429863-0aw4tk`
**Scope:** investigation and the documented correction only. No timeout changed, no
supervision disabled, no arbitrary limit introduced, no test weakened, no Mission 13
modification. Changed files: `engine/src/mission_commander.cpp`,
`engine/include/alice/engine/mission_commander.h`, `engine/tests/mission_commander_test.cpp`,
`engine/CMakeLists.txt`.
**Status:** uncommitted, held for operator acceptance.

---

## 1. Observed defect (as reported)

During Mission 13 Part 03 the model completed the assigned work, reported completion and
declared `await_operator`. The Mission Commander nevertheless issued several further
automatic continuations, so the model had to restate its disposition repeatedly.

The authoritative records show **three** automatic continuations committed after the first
accepted `await_operator` disposition (obligations `…-17-9`, `…-17-10`, `…-17-11`), each
followed by another completion report. The reported "approximately four" is consistent with
that count plus the final restatement after the `complete` disposition.

---

## 2. Authoritative chronological evidence

Source: `~/.alice/engine/engine.db`, `session_records` for
`session-1798733429863-0aw4tk`, ordered by `seq`. All rows below were read from the
database; nothing is inferred from the model's own text.

### 2.1 Disposition invocations and accepted results

| seq | recorded_at | kind | identity | disposition | accepted |
|---|---|---|---|---|---|
| 809 | 2027-01-01T01:06:01Z | thinking | `…-809` | — | — |
| 811 | 2027-01-01T01:06:01Z | tool_invocation | `…-809:tool:0` | `await_operator` | requested |
| 813 | 2027-01-01T01:06:01Z | tool_result | `…-809:tool:0:result`, parent `…-809:tool:0` | `await_operator` | `accepted: true` |
| 814 | 2027-01-01T01:06:01Z | assistant_response | `…-814` | completion report, `finishReason: stop` | — |
| 815 | 2027-01-01T01:06:31Z | event | `…-814:event` | no tool invocations in request 814 | — |
| **816** | **2027-01-01T01:06:31Z** | mission_instruction | `commander-…-17-9` | automatic continuation | — |
| 819 | 2027-01-01T01:06:38Z | tool_invocation | `…-817:tool:0` | `await_operator` (restated) | requested |
| 821 | 2027-01-01T01:06:39Z | tool_result | `…-817:tool:0:result` | `await_operator` | `accepted: true` |
| 822 | 2027-01-01T01:06:55Z | assistant_response | `…-822` | `finishReason: stop`, no tool calls | — |
| **824** | **2027-01-01T01:06:55Z** | mission_instruction | `commander-…-17-10` | automatic continuation | — |
| **827** | **2027-01-01T01:06:58Z** | mission_instruction | `commander-…-17-11` | automatic continuation | — |
| 830 | 2027-01-01T01:07:14Z | tool_invocation | `…-828:tool:0` | `complete` | requested |
| 832 | 2027-01-01T01:07:14Z | tool_result | `…-828:tool:0:result` | `complete` | `accepted: true` |
| 833–835 | 2027-01-01T01:07:39Z | thinking/response/event | `…-833` | final report; **no further continuation** | — |

The `mission_instruction` payloads are authoritative for provenance:

```
{"provenance":"automatic","cause":"settled without tool invocations (finishReason: stop)",
 "obligationId":"commander-session-1798733429863-0aw4tk-commander-1798753939387-17-9"}
```

and the instruction text is the automatic (non-operator) continuation text produced at
`engine/src/mission_commander.cpp:962-964`. So these were **automatic** continuations, not
operator-provenance continuations, and not corrective instructions.

All eleven mission instructions in the session (`seq` 193, 456, 464, 471, 482, 545, 556,
724, 816, 824, 827) belong to one commander instance, tag
`commander-1798753939387-17` (created ≈ 2026-12-31T21:52Z, matching the session's first
records). Obligation `-17-8` (`seq` 724) is the `rejected-tool-call` corrective for the
undeclared `session_close` call — a distinct mechanism, unrelated to this defect.

### 2.2 Outstanding TODOs and their states

`session_todos` for the session: seq 1–6, all `done`
(`completed`). The last two updated at 2027-01-01T00:58:45Z–00:59:26Z; seq 5
("Verify: build, full suites, rendered interface, handoff") updated 2027-01-01T01:05:31Z.
So at the moment of the first disposition **no TODO stood outstanding** and the model's
`await_operator` was not contradicted by task state.

### 2.3 Operator actions

Only two `user_message` records exist in the session: `seq` 1 (2026-12-31T21:52:37Z, the
initial direction) and `seq` 836 (2027-01-01T15:16:03Z, a later genuine operator message).
Neither falls between the disposition acceptance and the unwanted continuations, so **no
operator direction superseded the disposition** in the defect window.

### 2.4 Durable supersession watermark

`session_metadata` for this session holds
`disposition_superseded_seq = 885`, `updated_at = 2027-01-01T15:38:43Z`. That key is
written only by `MissionCommander::applyDispositionSupersession`
(`engine/src/mission_commander.cpp:1221-1232`), and its only production caller is
`observeOperatorResume` (`…:1108`); `commitDispositionSupersession` has **no** production
caller. The presence of this row therefore establishes that
`loopStatus.operatorResumeCount > 0` was observed for this session's loop. The retained
row carries only the latest value and timestamp, so the exact moment of the operator
Resume before 01:06Z is **not** retained (see §7).

### 2.5 Session lifecycle metadata

`agent_lifecycle` for this session reads `{"state":"running", …}`; every older session in
this database reads `"paused"`. Auto-continue is a persisted per-session setting
(`session_metadata` key `auto_continue`). The continuations were established with
`autoContinueEnabled_` true, which is expected and is **not** by itself the defect.

---

## 3. Established root cause

`MissionCommander::observeOperatorResume()` (`engine/src/mission_commander.cpp:1091-1109`):

```cpp
std::lock_guard<std::mutex> lock(mutex_);
observedOperatorResumeCount_ = loopStatus.operatorResumeCount;
if (loopStatus.operatorResumeCount <= 0)
    return;
applyDispositionSupersession(observedSeq_);
```

The declared contract in
`engine/include/alice/engine/mission_commander.h:486-489` is:

> "…supersession **when it advances**. Pause, stop and cancel never advance it.
> It acquires mutex_ exactly once per observation."

The implementation never detects advancement. `observedOperatorResumeCount_` is assigned
but never compared against the previously observed value, so **once any explicit operator
Resume has occurred for this session's loop, every subsequent observation cycle re-applies
the supersession**, advancing the durable watermark to the commander's current
`observedSeq_` and, when a standing `await_operator` exists, clearing it:

`applyDispositionSupersession` (`…:1185-1200`):

```cpp
if (seq <= dispositionSupersedeSeq_) return;
dispositionSupersedeSeq_ = seq;
const bool supersededAwaiting = awaitingOperator_;
if (supersededAwaiting) { awaitingOperator_ = false; terminalConsumed_ = false; refusalReason_.clear(); }
```

Because `observedSeq_` grows every cycle, each cycle satisfies `seq > dispositionSupersedeSeq_`
and re-applies. The resulting sequence is exactly the observed behaviour:

1. `applyDisposition("await_operator", …, 813)` sets `awaitingOperator_ = true` (`…:1310`).
2. `decide()` (`…:822-839`) refuses continuation and sets `terminalConsumed_ = true`.
3. On the next OBSERVE cycle `observeOperatorResume()` sees the nonzero Resume count,
   advances the watermark past 813, clears `awaitingOperator_` and **un-consumes** the
   terminal observation (`terminalConsumed_ = false`).
4. The next Observed history re-enters EVALUATE; `terminalObserved_` is still true and
   `terminalConsumed_` is false, so `decide()` falls through to
   `establishContinuation(Provenance::Automatic, lastTerminationCondition_)` (`…:841`) and
   commits obligation `-17-9`. Cause text "settled without tool invocations (finishReason:
   stop)" matches `lastTerminationCondition_` exactly.
5. Steps 1–4 repeat for obligations `-17-10` and `-17-11`.
6. The final `complete` disposition is **not** superseded by this path — the comment at
   `…:1190-1193` deliberately excludes completion — so `decide()` refuses at `…:805-820`
   and the session correctly stops. This is why the loop terminated after `seq` 832 and
   is a strong discriminator for this mechanism.

The same mechanism also explains the alternative path: `applyDisposition` early-returns when
`seq <= dispositionSupersedeSeq_` (`…:1254-1272`), reporting the disposition as superseded
history and never setting `awaitingOperator_`. Both paths require an advanced Resume
watermark, so the two are the same defect.

### Hypotheses tested and rejected

| Hypothesis | Finding |
|---|---|
| Continuations were already outstanding when the disposition was accepted | **Rejected.** Obligation `-17-9` was established after `seq` 813; `establishContinuation` refuses while `outstandingObligationId_` is non-empty (`…:895-910`). |
| Caused by delivery reconciliation / settling an existing obligation | **Rejected.** `settleObligation` sets `terminalConsumed_` only for `automatic` provenance and never establishes a new obligation; the unwanted obligations were newly established (`obligationSeqCounter_` 9, 10, 11). |
| Caused by notification/replay behaviour | **Rejected as trigger.** Notifications (`continuation-established`, `disposition-superseded`, `disposition`) are publications; they do not establish obligations. Replay matters only as a **future** exposure (see §6). |
| Incorrect TODO or completion-state evaluation | **Rejected.** All six TODOs were `done`; `outstandingTaskCount_` never decides completion (`…:456-460`). |
| Auto-continue enabled overrode the disposition | **Rejected as sole cause.** Auto-continue is checked first (`…:787`) and is legitimately enabled; the guard at `…:822` exists and is covered by tests. The guard was bypassed, not overridden. |
| Kind-string mismatch in `processObservedRecords` | **Rejected.** `recordUserMessage`/`recordMissionInstruction`/`recordToolInvocation`/`recordToolResult`/`recordEvent` in `engine/include/alice/engine/session.h` match the stored strings exactly; `seq` 811/813 correlate through `parent_id`. |
| Another established mechanism | **Established:** un-gated operator-Resume supersession, §3. |

### Secondary findings on the same code path

These are not the cause of the continuations but are real consequences of the same defect
and should be preserved-or-corrected together:

1. **Write and notification amplification.** Every OBSERVE cycle with a nonzero Resume
   count issues a `setSessionMetadata` write and a `disposition-superseded` notification,
   even when nothing was superseded (`decision = "explicit operator resume recorded
   durably"`, `…:1201-1212`). The bounded diagnostic `records_` list is churned each cycle.
2. **Watermark conflation.** The watermark is set from `observedSeq_` — the commander's own
   observation position — not from the sequence at which the operator actually resumed. A
   single genuine Resume therefore silently declares every committed record up to the
   current observation superseded, which is broader than "an authorized operator action
   supersedes it".
3. **Dead public entry point.** `commitDispositionSupersession` (`…:1177-1181`) has no
   production caller. It is retained as a documented API; it must not be used to re-introduce
   repeated supersession.

---

## 4. Relevant source paths and symbols

| Path | Symbol / lines | Role |
|---|---|---|
| `engine/src/mission_commander.cpp` | `MissionCommander::observeOperatorResume` 1091–1109 | **Defective**: supersession applied on every cycle, advancement never detected |
| `engine/src/mission_commander.cpp` | `MissionCommander::applyDispositionSupersession` 1185–1240 | Clears `awaitingOperator_`, un-consumes terminal, advances durable watermark, notifies, persists |
| `engine/src/mission_commander.cpp` | `MissionCommander::applyDisposition` 1241–1324 | Sets `awaitingOperator_`/`missionComplete_`; early-return when `seq <= dispositionSupersedeSeq_` |
| `engine/src/mission_commander.cpp` | `MissionCommander::decide` 771–842 | Guards: auto-continue, `missionComplete_` (805), `awaitingOperator_` (822), then `establishContinuation` (841) |
| `engine/src/mission_commander.cpp` | `MissionCommander::establishContinuation` 844–968 | Automatic obligation identity, content and provenance |
| `engine/src/mission_commander.cpp` | `MissionCommander::processObservedRecords` 547–769 | Terminal observation, disposition correlation, operator-direction supersession |
| `engine/src/mission_commander.cpp` | `MissionCommander::execute` 2047–2135 | OBSERVE calls `observeOperatorResume()` at 2061 before `observeHistory()` at 2075 |
| `engine/src/mission_commander.cpp` | `NativeMissionCapability::invoke` 2201–2288 | Returns `accepted: true` for a valid disposition; interpretation is asynchronous |
| `engine/include/alice/engine/mission_commander.h` | contract 486–489; `dispositionSupersessionKey` 125; `obligationPrefix` 116; `dispositionSupersedeSeq_` 683; `observedOperatorResumeCount_` 699 | Declares "when it advances"; members |
| `engine/src/agent_loop.cpp` | `AgentLoop::resume` 256–262; `status()` 755–757 | `operatorResumeCount_.fetch_add(1)` on explicit operator Resume; in-memory, per session loop |
| `engine/tests/mission_commander_test.cpp` | `checkAwaitOperator` (~1485ff) | Existing coverage: asserts zero `mission_instruction` after `await_operator` — passes because the fixture never issues a Resume |
| `engine/src/session.cpp` | `appendRecord`, `fetchHistory` | Authoritative record commit and history observation used by the commander |

---

## 5. Git introduction (established)

`git blame engine/src/mission_commander.cpp` (HEAD `fde8a39`, working tree clean):

- `observeOperatorResume`, `applyDispositionSupersession`, `loadDispositionSupersession`,
  `observeDispositionSupersessionCompletion`, `commitDispositionSupersession`, the
  `dispositionSupersedeSeq_` early-return in `applyDisposition`, the durable watermark
  assignment in the operator-direction branch (line 592), the `status()` supersession fields
  and the OBSERVE-state call at line 2061 were all introduced by
  **`40d73d1`** — "Complete context management, configurable selection and delivery
  lifecycle corrections", 2026-12-28.
- The `awaitingOperator_` guard in `decide()` (line 822) and the `await_operator` branch of
  `applyDisposition` date from **`3725938`** (2026-12-25, "Mission Commander") and are
  unchanged.

So the disposition-supersession feature and its un-gated application were introduced on
2026-12-28 by `40d73d1`; the observed defect (2027-01-01T01:06Z) postdates it and is
consistent with that introduction. The file has not been touched since `40d73d1`.

### Preservation of the two earlier corrections

`40d73d1` also carries the recursive-mutex correction documented at
`…:1096-1100` and `…:1174-1176`: `mutex_` is non-recursive, `observeOperatorResume`
acquires it exactly once and calls the already-locked helper `applyDispositionSupersession`.
Any correction must preserve that single-acquisition structure. The durable supersession
semantics introduced by `40d73d1` — one explicit Resume supersedes a standing disposition
durably, completion is not superseded by Resume, and the watermark survives restart — are
the intended behaviour and must be preserved. The defect is only that the supersession is
re-applied without an advancing Resume.

---

## 6. Implemented correction

The investigation proposed a one-gate correction; the implemented correction realises it and
additionally resolves the watermark concern raised in §3 and §8. All changes are held
uncommitted.

### 6.1 Advancement gate — `engine/src/mission_commander.cpp`, `observeOperatorResume`

```cpp
std::lock_guard<std::mutex> lock(mutex_);

// An explicit operator Resume is a discrete operator event, not a persistent
// authorization to continue …
const std::int64_t observedCount = loopStatus.operatorResumeCount;

if (observedCount <= observedOperatorResumeCount_)
{
    observedOperatorResumeCount_ = observedCount;
    return;
}

observedOperatorResumeCount_ = observedCount;

if (!awaitingOperator_ || dispositionSeq_ <= dispositionSupersedeSeq_)
    return;

applyDispositionSupersession(dispositionSeq_);
```

The count is compared **before** it is assigned, so supersession happens exactly once per
genuine Resume. Every later observation cycle observes the same count and supersedes
nothing. The single `mutex_` acquisition and the already-locked helper are preserved, so the
`40d73d1` recursive-mutex correction is untouched. No new locking or supervision mechanism
was introduced.

### 6.2 Watermark boundary — the operator action, not the observation position

The proposed `applyDispositionSupersession(observedSeq_)` used the instance's observation
position, which can sit arbitrarily later than the operator action and would wrongly
supersede a disposition established between the action and its observation. The implemented
boundary is the **superseded disposition's own committed sequence** (`dispositionSeq_`), and
supersession is applied only when an applicable standing disposition exists. A completed
mission disposition is still not superseded by a Resume.

Consequences:

- The durable watermark now states the operator action's boundary, not a later observation.
- The per-cycle `setSessionMetadata` write, `disposition-superseded` notification and
  bounded-diagnostic churn (§3 findings 1 and 2) are eliminated: they occur only when a
  disposition is actually superseded.
- `dispositionSupersedeSeq_` retains its existing durable meaning, so replay semantics and
  the `applyDisposition` early-return are unchanged.

### 6.3 Replay must not reverse a durable supersession (found during verification)

The restart regression exposed a second defect on the same path. In
`processObservedRecords`, the genuine operator-direction branch assigned the watermark
unconditionally:

```cpp
dispositionSupersedeSeq_ = record.seq;      // before
if (record.seq > dispositionSupersedeSeq_)
    dispositionSupersedeSeq_ = record.seq;  // after
```

During history replay, an operator direction committed at an **earlier** position lowered a
watermark established by a **later** authorized operator action, silently reversing the
supersession and re-establishing standing state that the operator had already superseded —
a direct violation of the restart/replay invariant. The advance is now monotonic. The
intended behaviour of `40d73d1` (genuine operator direction is durable supersession, and a
restart never re-establishes superseded standing state from a replay) is preserved.

### 6.4 Declared contract

`engine/include/alice/engine/mission_commander.h` now states the implemented semantics:
exactly-once application on advancement, discrete operator event, a previous Resume never
reaching a later disposition, Pause/Stop/Cancel never advancing the count, notification
delivery, history replay and engine restoration not constituting a Resume, and the boundary
being the superseded disposition's own committed sequence.

### 6.5 Explicitly not done

No artificial limits, no delays, no weakened or skipped tests, no change to Auto-continue
semantics, no change to `establishContinuation` gating, no change to completion terminality,
no Mission 13 modification, no commit, no push.

---

## 7. Regression scenarios — implemented and measured

Three new checks were added to `engine/tests/mission_commander_test.cpp` and registered in
`engine/CMakeLists.txt` (`MISSION_COMMANDER_CHECKS`). All assertions are authoritative
observations — durable session metadata and committed record counts — and none reads the
commander's own state as its evidence.

| Scenario | Check | Covers |
|---|---|---|
| Accepted `await_operator` with no Resume | `commander-await-operator` (existing) | 1 |
| Accepted `complete` | `commander-mission-complete` (existing) | 2 |
| One Resume, then a restated disposition | `commander-disposition-survives-after-resume` (**new**) | 3, 4, 5 |
| Restart and history replay | `commander-disposition-supersession-restart` (**new**) | 7 |
| Pause / Stop never supersede | `commander-lifecycle-controls-never-supersede` (**new**) | 8 |
| Concurrency / non-recursive mutex | `commander-operator-resume-supersedes-durably` (existing) | 6 |

`commander-disposition-survives-after-resume` is the deterministic regression. It drives the
real production state machines through the real interfaces: a scripted provider, the real
`mission.disposition` capability, the real outgoing inference queue, and an isolated storage
root.

### 7.1 Fails against the uncorrected implementation

With `observeOperatorResume` temporarily reverted to the `40d73d1` behaviour
(`observedOperatorResumeCount_` assigned, then unconditional
`applyDispositionSupersession(observedSeq_)`), the same check produced:

```
commander-disposition-survives-after-resume
  … 11 preceding assertions OK …
  FAIL: no unauthorized automatic continuation obligation was established after the standing disposition
  FAIL: subsequent observation cycles did not advance the durable watermark
  FAIL: the standing await-operator disposition was not cleared by the earlier Resume
  FAIL: exactly one continuation obligation exists in total
4 check(s) failed.
```

Those four failures reproduce the reported defect exactly: the watermark advanced, the
standing disposition was cleared by a previous Resume, and an unauthorized automatic
continuation was committed. The correction was then restored and the same check passed.

### 7.2 Passes after the correction

```
commander-disposition-survives-after-resume   Passed    4.89 sec
commander-disposition-supersession-restart     Passed    3.47 sec
commander-lifecycle-controls-never-supersede   Passed    4.50 sec
```

`commander-disposition-survives-after-resume` asserts, in order:

- no watermark exists before an operator Resume;
- one genuine Resume durably superseded the standing disposition;
- the durable watermark is a positive committed sequence;
- the Resume established exactly one continuation obligation;
- the restated `await_operator` disposition stands after the earlier Resume;
- no further automatic continuation obligation is established;
- subsequent observation cycles did not advance the durable watermark;
- the standing disposition was not cleared by the earlier Resume;
- exactly one continuation obligation exists in total;
- the operator Resume fabricated no chat message.

`commander-disposition-supersession-restart` asserts that a fresh engine instance over the
same durable storage loads the persisted watermark, applies that watermark rather than a
later observation position, never re-establishes the superseded awaiting-operator standing,
never advances the watermark, and that replay and engine restoration are not an operator
Resume (`operatorResumeCount == 0`).

`commander-lifecycle-controls-never-supersede` asserts that Pause and Stop leave
`operatorResumeCount` at zero, apply no supersession and leave the durable watermark absent,
with the absence resolved rather than left unknown.

### 7.3 Scenarios 9 and 10 — not separately implemented

Scenario 9 (duplicate `disposition-superseded` delivery) and scenario 10 (Auto-continue
on/off matrix in every disposition state) were **not** added as new checks. The Auto-continue
matrix is already covered by the existing `commander-auto-continue-disabled` and
`commander-auto-continue-default` checks together with `commander-await-operator` and
`commander-mission-complete`; duplicate-notification coalescing is covered by the existing
corrective-intervention checks for their own occurrence identities. No new check was added
for them, and this is recorded rather than claimed as covered.

---

## 8. Verification record (actual)

Repository `/home/stark/source/alice-one`, branch `main`, HEAD `fde8a39`.
Build and suite runs were performed on this working tree; all changes remain uncommitted.

| Procedure | Exit | Result |
|---|---:|---|
| `cmake --build engine/build -j16` | 0 | all targets built, `-Werror` in force |
| `ctest --test-dir engine/build -R ^commander- -j4` | 0 | 21/21 passed, 0 failed |
| `ctest --test-dir engine/build -j16` | 0 | **478 tests, 100% passed, 0 failed** |

The native suite measured 475 at the baseline recorded in the investigation; the three new
checks bring it to 478. No pre-existing failure appeared and none was dismissed.

### Authoritative verification of the required properties

- **One Resume produces at most one supersession** — the watermark is written once and does
  not advance afterwards (`commander-disposition-survives-after-resume`).
- **Subsequent observation cycles do not advance the watermark** — asserted against the
  captured first watermark value after further cycles.
- **Subsequent `await_operator` dispositions remain standing** — `awaitingOperator` is true
  after the restatement and the obligation total stays at 1.
- **No unauthorized automatic continuation obligations** — `mission_instruction` count is
  exactly 1, established by the single genuine Resume.
- **Restart and history replay preserve these semantics** — the new instance applies the
  persisted watermark, does not re-establish superseded standing state, and reports
  `operatorResumeCount == 0`.

### Uncertainty that remains after the correction

1. **The exact operator-Resume time in the original session is still not retained.**
   `session_metadata` keeps only the latest `disposition_superseded_seq` value (885,
   2027-01-01T15:38:43Z). The mechanism is established from code plus observed behaviour,
   and now by the deterministic regression, but the original Resume's own timestamp is not
   authoritative.
2. **`operatorResumeCount_` is in-memory** (`agent_loop.cpp:261`, an atomic on the
   per-session `AgentLoop`) and is not persisted. The restart check measures that a restored
   instance reports zero, so restoration cannot itself trigger a supersession; that is now
   established rather than uncertain.
3. **The residual lag window.** A disposition committed between the operator's Resume and
   the commander's next observation of it is not superseded, because supersession is driven
   by the standing disposition at the moment of observation. This is the conservative
   direction — it never silently removes an authoritative disposition — but the boundary is
   the observation of the operator action rather than its exact instant. Closing it would
   require the Resume's own instant to be carried authoritatively, which is a further design
   decision for the operator and was deliberately not made here.
4. **A Resume with no standing disposition writes no watermark.** Nothing applicable is
   superseded, so no boundary is recorded; a replay then honours every disposition. This is
   consistent with the invariants but is a semantics choice worth operator confirmation.
5. **The original running binary was not fingerprint-matched to a revision**, as recorded in
   the investigation. The correction is verified against the source at `fde8a39` plus these
   uncommitted changes, built and measured here.

---

## 9. Evidence references

- `~/.alice/engine/engine.db`: `sessions`, `session_records` (seq 1, 193, 456, 464, 471,
  482, 545, 556, 724, 805–836, 841), `session_todos` (seq 1–6), `session_metadata`
  (`disposition_superseded_seq`, `auto_continue`, `agent_lifecycle`).
- `engine/src/mission_commander.cpp` — investigation fingerprint `xxh64:e478c09a01148f37`
  @ `fde8a39`; corrected fingerprint `xxh64:514bca60183e8460`.
- `engine/include/alice/engine/mission_commander.h` — investigation fingerprint
  `xxh64:ba2e9e3650cbd02b` @ `fde8a39`; corrected fingerprint `xxh64:9062d0d098a27d16`.
- `engine/tests/mission_commander_test.cpp` — investigation fingerprint
  `xxh64:ddf2f3ccbb8d0114` @ `fde8a39`; corrected fingerprint `xxh64:7538764c6a60e352`.
- `engine/src/agent_loop.cpp` @ `fde8a39`, fingerprint `xxh64:69bf710cc5668621` (unchanged).
- `git blame engine/src/mission_commander.cpp` — supersession mechanism introduced by
  `40d73d1` (2026-12-28); disposition guard `3725938` (2026-12-25).
- `git status` — unstaged: `engine/CMakeLists.txt`,
  `engine/include/alice/engine/mission_commander.h`, `engine/src/mission_commander.cpp`,
  `engine/tests/mission_commander_test.cpp`; untracked: this report. Nothing else changed.
- Prior related correction: `docs/bug-reports/2026-12-29-mission-11-mission-commander-recursive-mutex-hang.md`.

**Disposition:** `await_operator`. All changes — the correction, the regression checks and
this report — are uncommitted and held for operator acceptance.