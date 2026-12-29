# Investigation — Agent Loop Delivery Stall and Session Recovery

**Affected mission:** Mission 11 — Native Source and Test Decomposition  
**Affected session:** `session-1798435201031-dfpcgd`  
**Investigation date:** 2026-12-28  
**Scope:** Investigation only. No production source, working tree, session record, configuration, or mission operation was modified. No engine restart, invocation replay, continuation, context rebuild, or delivery disposition was performed.  
**Database examined read-only:** `/home/stark/.alice/engine/engine.db`  
**Implementation examined:** `/home/stark/source/alice`

## Executive conclusion

**Confirmed root cause:** tool-result delivery obligations were allowed to fall out of the active model context at the token ceiling, while the Agent Loop's delivery accounting continued to use that incomplete projection as evidence of delivery. The authoritative SQLite records remained correct, but result identities absent from the projection were never placed in later inference requests and therefore could never be settled.

At the final blocking point:

- WAS contains records through sequence **2067**.
- The active context covers only sequence **2062**.
- The active context has **6 estimated tokens** of remaining admission headroom after model/tool/policy overhead.
- Nine committed tool results are not present in any successful outcome's `deliveredToolResultIds`.
- A Mission Commander instruction at sequence 2066 is essential, but incremental reconciliation fails because adding it would require **519,789** tokens against an effective admission ceiling of **519,680**.
- `AgentLoop::arrangeDelivery()` requests that reconciliation and returns to `WAIT`.
- On every later loop opportunity, delivery is still needed and readiness is otherwise satisfied, so the same failed construction is requested again.
- Live status reports **639,687 rebuild attempts**, no provider request, no pending tool invocation, and the Agent Loop in `WAIT`.

This is a liveness failure in the interaction between delivery eligibility, context-budget exclusion, and context failure propagation. It is **not** a capability-composition settlement failure.

## Required architecture reviewed

The investigation used:

- `docs/DESIGN-PRINCIPLES.md`: explicit state machines, meaningful errors, auditable/recoverable state, and separation of requested, executed, and observed operations.
- `docs/ARCHITECTURE.md`: observable and recoverable lifecycle, stable correlation identities, and separation of requested action from backend outcome.
- `docs/bug-reports/2026-12-26-mission5-inference-scheduling-delivery-defect.md`: the single-outstanding-inference guarantee and the distinction among result inclusion, queue acceptance, actual delivery, and committed inference outcome.

The correction must retain:

1. One outstanding inference request per session.
2. WAS as the authoritative source.
3. Distinct execution settlement, result inclusion, result delivery, and committed inference settlement.
4. Explicit operator withholding as a gate that auto-continue cannot override.
5. No forced continuation, periodic retry subsystem, arbitrary timeout, or eligibility bypass.

## Durable session evidence

### Session and policy state

- Session: `session-1798435201031-dfpcgd`
- Title: Mission 11 — Native Source and Test Decomposition
- Status: active
- Created: `2026-12-28T05:20:01Z`
- Last committed record: `2026-12-28T05:57:45Z`
- Records: 2,067
- `auto_continue = true`, persisted at `2026-12-28T05:21:40Z`
- Reasoning budget: 6,144
- Repetition lookback: 42
- TODOs:
  - Stage 1: done
  - Stage 2: in progress
  - Stages 3–5: pending

Thus live state and durable metadata confirm that the mission was not paused, stopped, completed, or lacking outstanding work.

### Record inventory

The session contains:

- 1 operator user message
- 24 assistant thinking records
- 484 tool invocations
- 484 tool results
- 479 assistant responses
- 479 committed inference outcome events
- 110 engine evidence records
- 6 Mission Commander instructions

All 484 complete capability invocations have a committed result. There is no genuinely unsettled capability invocation in WAS.

## Reconstructed chronology

### Before composition

At sequence 2022, a `file.read` invocation was followed by its result at sequence 2025. It is the first of the nine results that were never named in any later successful inference outcome.

The same pattern repeats for:

| Result seq | Invocation identity | Operation |
| ---: | --- | --- |
| 2025 | `infer-session-1798435201031-dfpcgd-2022:tool:0` | `file.read` |
| 2029 | `infer-session-1798435201031-dfpcgd-2026:tool:0` | `file.read` |
| 2042 | `infer-session-1798435201031-dfpcgd-2030:tool:0` | `compose.execute` |
| 2046 | `infer-session-1798435201031-dfpcgd-2043:tool:0` | `file.read` |
| 2050 | `infer-session-1798435201031-dfpcgd-2047:tool:0` | `file.read` |
| 2054 | `infer-session-1798435201031-dfpcgd-2051:tool:0` | `bash.run` |
| 2058 | `infer-session-1798435201031-dfpcgd-2055:tool:0` | `file.read` |
| 2062 | `infer-session-1798435201031-dfpcgd-2059:tool:0` | `file.read` |
| 2067 | `infer-session-1798435201031-dfpcgd-2063:tool:0` | `file.read` |

The database contains 484 `tool_result` records. The union of all successful outcome `deliveredToolResultIds` contains only 475 result identities. The nine rows above are exactly the difference.

### Context-pressure onset

Context projection revision 471 consumed 519,505 tokens. Revision 472 is the first durable projection whose excluded categories contain `budget_ceiling`.

Subsequent active projections settle around:

- capacity: 524,288 tokens
- generation reserve: 4,096 tokens
- effective admission before the estimation margin: approximately 520,192 tokens
- live admission accounting after the 512-token estimate margin: 519,680 tokens

At live revision 479:

- 1,535 included items
- 25 excluded items
- 519,674 estimated context tokens
- 6 tokens of reported remaining headroom
- `excludedCategories = ["budget_ceiling"]`
- `coveredSeq = 2062`
- 475 tool results included
- 477 tool invocations included

The context extension path advances `coveredSeq` even for excluded records. This allows the active projection to claim a later observed position without making every delivery obligation available to the model.

### Composition execution

The composition parent was invoked at sequence 2032:

- Parent invocation: `infer-session-1798435201031-dfpcgd-2030:tool:0`
- Operation: `compose.execute`
- Inference outcome: sequence 2033, succeeded, `finishReason=tool_calls`, 475 delivered IDs

Its constituent evidence is complete and correctly correlated:

| Seq | Identity | Composition step | Status |
| ---: | --- | --- | --- |
| 2034/2035 | `...-invocation-1` / `...-result-1` | 1 `file.read` | succeeded |
| 2036/2037 | `...-invocation-2` / `...-result-2` | 2 `file.write` | succeeded |
| 2038/2039 | `...-invocation-3` / `...-result-3` | 3 `file.edit` | succeeded |
| 2040/2041 | `...-invocation-4` / `...-result-4` | 4 `file.edit` | succeeded |
| 2042 | `infer-session-1798435201031-dfpcgd-2030:tool:0:result` | parent | succeeded |

All four constituent steps and the parent settled successfully. Their composition identities agree on:

- composition ID: `tool-worker-infer-session-1798435201031-dfpcgd-2030:tool:0`
- parent evidence correlation: `...:tool:0`
- step correlations: `...:tool:0-step-1` through `...-step-4`

**Confirmed:** composition contributed no unsettled or miscorrelated execution. It merely preceded the stall and produced one of the nine undelivered parent results.

### Final committed cycle

After the composition:

- 2043/2046: `file.read` invocation and result
- 2047/2050: `file.read` invocation and result
- 2051/2054: `bash.run` invocation and result
- 2055/2058: `file.read` invocation and result
- 2059/2062: `file.read` invocation and result
- 2063/2067: `file.read` invocation and result

Each inference request succeeded and committed a normal `tool_calls` outcome, but every outcome from 2028 through 2065 named the same 475 delivery identities. Comparing the arrays of sequence 2028, 2033, 2061, and 2065 yields no added or removed identity.

At sequence 2066, Mission Commander committed a read-fragmentation corrective instruction concerning three `file.read` calls against `engine/src/native_capabilities.cpp` spanning 13 lines. That instruction is already in WAS but is not in active context revision 479.

Sequence 2067 then committed the last successful tool result.

No later inference event exists.

## Exact invocation reported as outstanding during recovery

**Exact identity:**

`infer-session-1798435201031-dfpcgd-2047:tool:0`

The live diagnostic states:

> `1 outstanding tool invocations recovered from the committed records`

This invocation is:

- sequence 2047
- operation `file.read`
- call ID `call_a133e9cd782746b6a42a31a4`
- fully settled by result sequence 2050
- delivered through neither old nor later outcome delivery evidence because of the separate budget-projection defect

### Why exactly this invocation is reported

History recovery fetches at most 256 records at a time. The invocation lies in the recovery page ending at sequence 2048, while its result lies in the next page at sequence 2050.

`AgentLoop::processObservedRecords()` admits unresolved candidates at the end of each page, not after obtaining the complete historical interval. The loop therefore temporarily reconstructs sequence 2047 as an outstanding invocation and records:

`"1 outstanding tool invocations recovered ..."`

The result appears in the next page and retires it from pending execution state. This is an **incorrect page-local reconstruction**, not a genuine execution orphan.

Seven invocation/result pairs cross nominal 256-record boundaries in this session. The last page-local false positive is sequence 2047, so it overwrites the intervention text with a count of one. The exact set of boundary crossings is:

- 254 → 257
- 768 → 771
- 1024 → 1027
- 1279 → 1282
- 1535 → 1538
- 1792 → 1795
- 2047 → 2050

The stale recovery text is also never cleared after the later page proves settlement. That message is therefore misleading after recovery completes.

For a read, duplicate dispatch would be a potentially unnecessary read. For a non-idempotent capability, this reconstruction can be a side-effect duplication hazard. No duplicate WAS result or repeated tool-invocation record was observed for this session, so duplicate physical execution is not proved from the retained evidence.

## Confirmed root-cause trace

### 1. A pending result is a delivery obligation independent of context projection

`AgentLoop::status()` constructs `pendingResultIds` from:

- `knownResultInvocations_`, minus
- `deliveredResults_`

It correctly reports all nine results as pending.

Live status:

- `pendingInvocationIds = []`
- `pendingInvocations = []`
- `pendingResultIds = 9`
- `pendingResultCount = 0`

`pendingResultCount` counts only explicit `Withhold` dispositions. Therefore **none of the nine results is explicitly withheld** in the live engine.

### 2. Context exclusion does not stop `coveredSeq` from advancing

`ContextBuilder::extend()`:

1. scans newly committed records;
2. advances `greatestSeq`;
3. appends non-event records;
4. applies the token ceiling;
5. places records which do not fit in `context.excluded_`;
6. sets `coveredSeq` to the greatest observed sequence.

This behavior is valid for context selection in isolation, but the Agent Loop currently treats projection coverage as if all committed delivery obligations were represented.

### 3. Reconciliation eventually has an essential-information failure

Live active projection:

- `coveredSeq = 2062`
- WAS `observedSeq = 2067`

Attempting to extend beyond 2062 includes the Mission Commander instruction at 2066 as essential. The live failure is:

> `the essential latest direction (519789 estimated tokens) exceeds the effective input ceiling (519680 tokens). Reconstruct or promote a candidate; the context is never silently exceeded`

Because the context construction fails, it is never incorporated, and active context remains at sequence 2062.

### 4. ARRANGE_DELIVERY enters but does not arrange a request

In `AgentLoop::execute()`:

- WAIT observes history.
- `deliveryNeeded_` is true because committed results/instructions remain.
- `deliveryReady()` returns true because:
  - no arranged request is outstanding;
  - no execution lacks a result;
  - no result is explicitly withheld.
- state changes to `ARRANGE_DELIVERY`.

In `arrangeDelivery()`:

- active context exists;
- `active->coveredSeq() < observedSeq_`;
- reconciliation is requested;
- the function returns without queue submission and without clearing `deliveryNeeded_`;
- state immediately returns to `WAIT`.

That is the exact observed Resume symptom: **ARRANGE_DELIVERY then WAIT**.

### 5. Failed reconciliation is retried without an eligibility change

The independent context construction fails and records its failure. Its pending-construction guard is released. The Agent Loop still has `deliveryNeeded_`, sees the same stale active context, and requests another identical reconciliation on the next opportunity.

Live evidence:

- `rebuildCount = 639,687`
- no candidate context
- no active provider requests in NOW
- Agent state remains WAIT

This is the precise indefinite wait/retry loop.

### 6. Results that did fit historically reveal the delivery-accounting defect

Before sequence 2062 became the final unreconciled boundary, Alice repeatedly continued the model by constructing requests from an active projection that omitted new tool results. The provider completed those requests successfully, and WAS correctly recorded the IDs they actually contained.

Each completed event from 2028 onward carries the same 475 IDs. `AgentLoop` settles only those IDs. It does not—and must not—pretend that omitted IDs were delivered.

Thus:

- result execution settlement is correct;
- inference outcome settlement is correct;
- provider evidence is correct;
- delivery inclusion is incomplete;
- delivery obligations remain correctly unsettled;
- Mission Commander correctly refuses to create another supervisory continuation while those obligations exist.

## Why auto-continue does not advance the session

This is correct policy, not an override failure.

Mission Commander observes:

- `autoContinue = true`
- mission not complete
- not awaiting operator
- multiple outstanding tasks
- a prior terminal inference condition

However, `establishContinuation()` deliberately defers while:

- `pendingInvocationIds` is nonempty, or
- `pendingResultIds` is nonempty, or
- an inference request is outstanding.

Auto-continue creates a supervisory obligation only after ordinary execution and result-delivery obligations settle. It is not a mechanism to force delivery around context failure, and it must not override explicit withholding.

The current stall is in the ordinary Agent Loop result-delivery path, not in automatic continuation policy.

## Operator delivery decisions

### Confirmed

The live engine has:

- nine `pendingResultIds`;
- `pendingResultCount = 0`;
- no withheld results;
- no paused state.

`pendingResultCount` means explicit `Withhold`, not "all pending delivery work". Therefore the UI text:

> “Committed results awaiting the operator's delivery decision”

is inaccurate for the current state. Undecided obligations are eligible for automatic delivery; no operator decision is required unless the operator intentionally sends, withholds, or deletes them.

### Persistence defect / policy risk

`pendingDispositions_` is only an in-memory `unordered_map`. No committed session record or metadata persists Send/Withhold/Delete decisions. The database therefore cannot reconstruct an explicit operator withholding decision after engine recreation.

No explicit withholding decision is present in this affected live process, so it did not cause this incident. However, recovery currently makes withholding non-durable and may alter policy after restart. This is a confirmed secondary architectural defect relevant to safe recovery and must be treated separately from the delivery/accounting root cause.

## Why Resume does not restore progress

`resume()` only clears the paused atomic value. It does not:

- reconstruct a compacted active context;
- promote a candidate (none exists);
- retry or replay a tool capability;
- settle delivery obligations;
- alter or persist operator dispositions;
- bypass the single-outstanding-inference gate.

In the current live state the agent is already not paused. Resume therefore changes no blocking condition. The stale `interventionReason` can also survive in status even after its page-local recovered invocation has settled.

## Why the engine gives no actionable diagnostic

Four presentation/accounting gaps combine:

1. `AgentLoop::status()` reports only state, pending identities, and `interventionReason`.
2. The repeated context reconciliation failure is stored in `SessionContextState::lastConstructionFailure`.
3. That failure is returned by `session.context`, but it is not copied into the Agent Loop's intervention reason, state, or engine terminal log.
4. The Agent Loop treats `ARRANGE_DELIVERY` followed by a failed, unqueued reconciliation as ordinary return-to-WAIT work, so its state looks healthy.

Additionally:

- the browser labels all pending results as awaiting an operator decision even though `pendingResultCount` is zero;
- the stale recovery diagnostic names an invocation that is not outstanding;
- no diagnostic ties `observedSeq`, `coveredSeq`, missing delivery IDs, excluded categories, and reconstruction failure together;
- no visible diagnostic reports the 639,687 repeated failed reconciliation attempts.

The root diagnostic is discoverable only by separately querying `session.context`. It is not presented in the Agent Loop or terminal when the liveness failure occurs.

## Architectural correction

### A. Preserve delivery as an authoritative obligation, not projection presence

At an arrangement boundary:

1. Derive eligible unresolved delivery identities from WAS/accounting state.
2. Exclude only explicit Withhold/Delete dispositions.
3. Build the outgoing request from the active or promoted context.
4. Compare the request's `deliveredToolResultIds` to the eligible unresolved set.
5. Do not submit or clear `deliveryNeeded_` unless every required eligible result is represented, or is validly excluded by an explicit durable operator disposition.

A successful provider outcome must still settle only the identities actually named in its committed `deliveredToolResultIds` evidence.

### B. Treat budget exclusion of a delivery obligation as a compaction condition

The Agent Loop already owns the delivery boundary, and the Context Manager already owns candidate reconstruction and promotion. Use that existing path:

- if an eligible pending result is absent from active canonical messages;
- or the active projection reports `budget_ceiling` while unresolved obligations exist;

request a candidate reconstruction from authoritative history, reconcile it, and promote at the existing safe inference boundary.

Do not submit an inference request that omits an obligation merely because a context item was excluded.

The current `remainingHeadroom() <= 0` trigger is too late: live context had 6 tokens of headroom while several required records could not fit. Admission is record-obligation-aware, not merely zero-headroom-aware.

### C. Make reconstruction failure terminally observable, not a blind retry loop

If candidate reconstruction/reconciliation cannot make all eligible obligations fit:

- publish one actionable blocked-state diagnostic through existing status/intervention mechanisms;
- include observed versus covered sequence, missing result identities, excluded categories, effective ceiling, and the construction error;
- do not repeatedly submit the same known-failing reconciliation on each polling opportunity;
- resume only on a changed eligibility input, successful candidate construction, context promotion, or explicit operator disposition.

This requires no new scheduler or arbitrary retry timer. It uses the existing arrangement boundary, context construction execution, and state/status publication.

### D. Reconstruct invocation settlement across the complete observation

Recovery must not admit an invocation as outstanding at a 256-record page boundary. Options consistent with the current architecture include:

- defer execution admission until the requested historical scan has reconciled to the then-current maximum sequence;
- or query committed result existence authoritatively for each candidate before dispatch.

The `interventionReason` must clear or be replaced when the authoritative result is observed.

### E. Persist explicit operator delivery dispositions

Before any correction relies on reconstructed withholding:

- persist Send/Withhold/Delete decisions through the existing session metadata/record boundary;
- reconstruct them before initial delivery eligibility is evaluated;
- keep auto-continue subordinate to Withhold.

The DB must remain authoritative; in-memory maps alone cannot safely represent operator policy across recovery.

### F. Correct UI terminology

Separate:

- eligible unresolved delivery obligations; and
- explicitly withheld obligations.

Suggested wording:

- “Committed results with unsettled delivery: 9”
- “Withheld by operator: 0”

Do not imply that automatic delivery is awaiting a human decision unless an explicit withholding/approval policy actually requires one.

## Production-path regression tests

### 1. Near-ceiling result delivery

Use the real AgentLoop, ContextManager, provider connection, native capability, queue, and fixture provider.

- Fill active context near its effective admission ceiling.
- Commit a tool result whose message does not fit by a small margin.
- Assert no inference request is submitted while that eligible result is absent from `deliveredToolResultIds`.
- Assert a candidate is constructed/promoted through the existing path.
- Assert the provider-facing body contains the result with the canonical tool-call ID.
- Assert a succeeded outcome settles exactly that identity.

### 2. Essential instruction plus excluded results

- Leave only a few tokens of headroom.
- Commit a supervisor mission instruction after several large tool results.
- Force incremental reconciliation's essential-total failure.
- Assert the Agent Loop enters an explicit blocked/intervention diagnosis.
- Assert it does not perform hundreds of identical reconciliation attempts.
- Assert no request is accepted with a missing obligation.

### 3. Eligibility change after a blocked context

- Establish the blocked condition above.
- Construct/promote a compact candidate through the existing operator `session.rebuild` path.
- Resume ordinary flow.
- Assert all pending results are included and settled once.
- Assert the one-outstanding-inference invariant throughout.

### 4. Recovery pagination

- Place a complete invocation at the end of a 256-record fetch page.
- Place its already-committed result at the beginning of the next page.
- Recreate the Agent Loop.
- Assert the historical invocation is never dispatched.
- Assert the recovery diagnostic does not report it outstanding.
- Repeat with a side-effecting non-idempotent test capability to prove no duplicate invocation.

### 5. Stale diagnostic retirement

- Cause a real page-local recovery candidate.
- Observe its result later in the authoritative scan.
- Assert intervention status is replaced/cleared once settlement is proven.

### 6. Persistent operator withholding

- Explicitly withhold one result.
- Recreate the loop/commander.
- Assert it remains excluded and gates automatic delivery.
- Enable auto-continue and assert it does not override the withholding.
- Send the result explicitly, assert ordinary delivery, and assert settlement once.

### 7. Composition non-regression

- Repeat a four-step `compose.execute` at near-ceiling context pressure.
- Assert all constituent evidence and the parent result settle correctly.
- Assert only the parent `tool_result` becomes a model-delivery obligation.
- Assert the corrected path compacts rather than re-executing composition steps.

### 8. Outcome-evidence integrity

- Serve a provider request whose `deliveredToolResultIds` omit an eligible pending result.
- Commit the successful outcome.
- Assert the omitted result remains pending.
- Assert no fallback or inference success can falsely settle it.

### 9. Diagnostic production path

- Reproduce the incident conditions through real engine status/capability APIs.
- Assert the Agent status contains a blocked reason with:
  - observed sequence;
  - covered sequence;
  - unresolved delivery identities;
  - active context exclusion categories;
  - context construction error.
- Assert the UI and terminal identify the same blocking cause.

## Safe recovery procedure

No recovery was attempted during this investigation.

Recommended order, after operator acceptance and implementation of the correction:

1. Preserve a filesystem-consistent backup of:
   - the affected engine database;
   - its WAL and shared-memory files as part of the same quiesced snapshot;
   - the Mission 11 working tree and diff;
   - relevant terminal diagnostics.
2. Do **not** delete pending results, clear tables, replay any invocation, or edit WAS directly.
3. Do **not** press `send`/`send all` on the affected build. It re-triggers the same projection path and cannot make an excluded result appear.
4. Do **not** use `resume` as a repair. It is safe but ineffective for this condition.
5. Verify the recovery on a copy first:
   - run a corrected binary;
   - load the session;
   - reconstruct authoritative pending obligations;
   - build and promote a smaller candidate context;
   - verify its projected messages include the nine pending result identities and the Mission Commander instruction;
   - verify no tool invocation is re-executed.
6. On the validated production session:
   - use the ordinary context rebuild/promote capability at a safe inference boundary;
   - allow the Agent Loop to arrange one request containing every eligible pending result;
   - wait for its committed outcome;
   - verify the new event's `deliveredToolResultIds` and `pendingResultIds` before allowing another inference.
7. Preserve any explicit operator withholding separately. With the current build, such decisions are not durable, so do not restart while relying on them.

If the reconstructed candidate still cannot include every eligible obligation within policy, stop with the actionable diagnostic rather than forcing continuation, deleting delivery evidence, increasing capacity silently, or rewriting history.

## Confirmed findings

1. No capability invocation is genuinely outstanding: all 484 complete invocations have results.
2. The one “recovered” invocation is `infer-session-1798435201031-dfpcgd-2047:tool:0`; it was falsely reconstructed at a 256-record fetch boundary and had already settled at sequence 2050.
3. Composition settled all four constituents and its parent result correctly.
4. Nine later tool results were committed but omitted from the active projection and never named in successful inference outcomes.
5. The Agent Loop submits a request only while the result is in the projected canonical messages; projection exclusion therefore prevents settlement.
6. The active context covers 2062 while WAS ends at 2067.
7. Reconciliation of 2063–2067 fails because sequence 2066's essential Mission Commander instruction cannot fit.
8. The Agent Loop re-enters ARRANGE_DELIVERY indefinitely, requests the same failed reconciliation, and returns to WAIT.
9. There are no live provider requests and no unsettled capability executions.
10. Auto-continue is enabled and persisted, but correctly defers while result delivery obligations exist.
11. No explicit operator withholding is active (`pendingResultCount = 0`).
12. Resume only clears pause and cannot correct context projection or accounting.
13. The engine terminal and Agent status omit the underlying reconciliation error, while context status exposes it separately.
14. Explicit delivery dispositions are not durable across engine reconstruction.

## Hypotheses and limits

- **Not proved:** a repeated physical execution occurred for the false-positive recovery invocation. The record is an idempotent `file.read`, and WAS does not encode worker side-effect attempts beyond the stable committed identity.
- **Not proved:** the provider would have accepted a larger physical context if the 512-token estimation margin were removed. Silently increasing admission is not proposed.
- **Not yet tested on a candidate copy:** whether the existing full-context selection can compact this exact session sufficiently. The proposed recovery requires that verification before promotion.
- Live in-memory status was inspected only through read-only capability invocations. No resume, rebuild, send, withhold, delete, or continuation operation was issued.

## Acceptance gate

No implementation change is included in this report. Operator acceptance is required before correcting code, adding regressions, or attempting recovery.
