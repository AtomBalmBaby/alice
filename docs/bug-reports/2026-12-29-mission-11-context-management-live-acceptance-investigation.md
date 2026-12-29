# Mission 11 — Context Management Live Acceptance Investigation

**Date:** 2026-12-29
**Mode:** Investigation only. No code changed. Findings and proposed corrections
are held for operator acceptance.
**Evidence base:** source inspection of the delivery-liveness working tree plus
the live engine database (`~/.alice/engine/engine.db`), live engine configuration
(`~/.alice/alice.json`, `~/.alice/alice-providers.json`) and the committed
disposition/instruction history of the running session
`session-1798435201031-dfpcgd` (6,997 committed records, ~20 MB).
**Design authority reviewed before proposing changes:**
`docs/Moriarty_Context_Management_and_Evidence_Reuse_Design.md`,
`docs/native-engine/Mission_11_Context_Management_Assessment.md`,
`docs/native-engine/Assignment_10_Session_and_Context_Management.md`,
`docs/bug-reports/2026-12-28-mission-11-delivery-liveness-closeout.md`.

---

## 1. Candidate freshness and construction

### 1.1 Observed behaviour

The candidate remains stale during most ordinary agent operations and becomes
current primarily during longer operations or idle periods. Both halves of that
observation have distinct, independent causes.

### 1.2 Cause A — broad notification-based invalidation (ContextManager)

`ContextManager::observeNotifications()`
(`engine/src/session_context.cpp:1132–1193`) subscribes to the categories
`session_records`, `session_executions` and `handoffs` and, on **any** drained
notification, marks **every session's** candidate stale:

```cpp
for (auto& entry : sessions_)
    if (entry.second.candidate != nullptr)
        entry.second.candidateStale = true;
```

Consequences, each confirmed against the source and the live database:

- **Unrelated sessions invalidate candidates.** `ChangeNotification`
  (`engine/include/alice/engine/change_notification.h:87–98`) carries only
  scope, category, record id and nature — it has **no session identity**, and
  the manager does not attempt to recover one. Every session shares the engine
  scope, so a commit in any session marks all candidates stale.
- **Non-model-facing records invalidate candidates.** All record kinds live in
  one table (`session_records`): `user_message`, `assistant_response`,
  `tool_invocation`, `tool_result`, `mission_instruction`, **and** `thinking`,
  `evidence`, `event`. The last three are never transmitted to the provider
  (`ContextBuilder` skips them at `session_context.cpp:400–403` and
  `extend()` at `805–808`), yet their commits publish the same
  `session_records` category and invalidate candidates. The live session
  committed 37 thinking records, 272 evidence records and 1,674 outcome events
  — every one of them invalidates candidates although none is model input.
- **Projection persistence correctly does *not* invalidate.** Projections are
  committed to the `context_projections` table
  (`engine/src/session.cpp:149`), a category the manager does not subscribe to.
  The subscription comment (`session_context.cpp:1142–1145`) matches the
  behaviour. This part is correct and must stay correct.
- **TODO state changes do *not* invalidate.** The `session_todos` table is a
  category the manager does not subscribe to, yet constructed candidates carry
  synthetic outstanding-TODO items (`session_context.cpp:461–478`). A TODO
  completing or being added leaves the candidate nominally fresh while its
  todo content is outdated. This is an inconsistency in the other direction.
- **Publication overflow degrades everything.** When the dispatcher's consumer
  buffer overflows, `refreshRequired` marks **all** candidates stale
  (`session_context.cpp:1166–1179`) — conservative, but it converts any
  notification burst into a full freshness reset.

Because ordinary agent operation commits `session_records` rows continuously
(tool results, events, thinking), a candidate is essentially never fresh during
active work; it is fresh only in the windows between commits — longer tool
operations and idle periods. This exactly matches the reported behaviour.

### 1.3 Cause B — candidate evaluation deferral (AgentLoop)

`AgentLoop::evaluateCandidateAutomatically()`
(`engine/src/agent_loop.cpp:2505–2512`) refuses to evaluate while:

```cpp
if (requestOutstanding || deliveryBlocked ||
    (deliveryNeeded_.load() && !paused_.load()) ||
    contextManager_->constructionPending(sessionId_))
    return;
```

`arrangedRequestIds_` stays non-empty from request acceptance until the
committed outcome event is observed (`agent_loop.cpp:1856–1860`, retired at
`1230`), and `deliveryNeeded_` is set by every committed tool result
(`1219–1220`). During ordinary operations one of these conditions is almost
always true, so evaluation is deferred nearly continuously. Evaluation also
re-runs only when its signature changes
(`agent_loop.cpp:2495–2503`); notification-driven staleness does not change
the signature, so a stale candidate is not automatically re-evaluated.

Note the coupling the mission calls out: the **construction itself** is already
independent of inference — `ContextConstructionExecution` is an ordinary state
machine that retrieves through the database scope boundary only
(`session_context.cpp:2224–2529`). What requires an idle inference connection
is the **evaluation trigger** in the loop, not the construction. Promotion
already respects the safe delivery boundary via `InferenceBoundaryProbe`
(`session_context.cpp:1881–1886`, `2107–2117`) and must continue to.

### 1.4 Cause C — full reconstruction versus incremental updates

- Candidate evaluation always performs a **full historical reconstruction**:
  `requestConstruction` → `fetchContextSource(sessionId, 0, …)` retrieves every
  record (`session.cpp:2828–2950`) and `ContextBuilder::build` re-selects the
  entire history. For the live session (~7,000 records, ~20 MB) this repeats on
  every evaluation opportunity.
- The **active** context is maintained incrementally by `extend()`
  (`session_context.cpp:766–952`), which appends only records beyond the
  covered sequence and applies **no exclusion policies at all** — only
  `budget_ceiling` and the essential-fit check. Redundant and superseded
  information therefore accumulates in the active context indefinitely and is
  removed only by a full rebuild/promotion. Live evidence: at revisions
  2261/2262 the active raw estimate was 719,598 while the candidate's was
  719,055; by revision 2551/2552 the active had grown to 830,692 while the
  candidate stayed at 795,199 — the gap is exactly the duplicates the
  incremental path never excludes.

### 1.5 Construction time is not measured

`InferenceContext::setConstructionMs()` is **never called anywhere** in the
engine (grep confirms zero call sites). The live database shows
`construction_ms = 0` on **all 2,553 persisted projections** of the running
session. `ContextConstructionExecution` captures `startedAt_` but uses it only
for its own 30 s bound; no phase breakdown exists for:

- scheduling/submission delay (SUBMIT → AWAIT_SOURCE admission),
- database retrieval time (AWAIT_SOURCE completion),
- deterministic build time (BUILD),
- projection persistence time (AWAIT_PROJECTION).

`CompactionInputs::candidateConstructionCostMs` therefore always evaluates 0,
and the persisted summary reports 0. The mission's requirement to "measure
actual construction time separately from scheduling delay, database retrieval
and persistence time" is currently unimplemented infrastructure, not a tuning
question.

### 1.6 Proposed corrections (for operator acceptance)

1. **Scope invalidation per session and per record kind.** Carry the session
   identity in `ChangeNotification` (the committing scope knows the record's
   `session_id`), and let the manager invalidate only the affected session's
   candidate. Filter non-model-facing record kinds (`thinking`, `evidence`,
   `event`) out of invalidation — they are never transmitted, so they cannot
   make a candidate wrong. Keep `context_projections` unsubscribed.
2. **Subscribe `session_todos`** (or otherwise reconcile TODO state) so TODO
   transitions invalidate candidates whose synthetic todo items they change.
3. **Decouple automatic evaluation from inference idleness.** Allow candidate
   construction while requests are outstanding (construction is database-only
   and already independent); keep the evaluation *result* recording idle-safe
   and keep promotion strictly at the existing safe delivery boundary.
4. **Re-evaluate on staleness.** When a candidate becomes stale and the
   evaluation threshold is met, re-arm evaluation instead of relying solely on
   the revision/signature gate.
5. **Wire construction-time measurement.** Set `constructionMs` from
   `ContextConstructionExecution` and persist a phase breakdown (schedule,
   fetch, build, persistence) so compaction economics use real cost and the
   operator can see where construction time goes.
6. **Consider incremental candidate maintenance** (extend the candidate from
   its covered sequence, applying the same exclusion policies) instead of a
   full rebuild per evaluation, preserving the provider-facing prefix.

---

## 2. Session resumption

### 2.1 The traced chain (live session evidence)

The running session's committed history shows the reported incident exactly:

| Time (2026-12-28/29) | seq | Fact |
| --- | --- | --- |
| 20:17:41 | 3126 | The **only** `mission.disposition` invocation of the session: `await_operator` ("Operator acceptance of the Stage 2 changes is required before proceeding…") |
| ~00:16 | — | Engine restart: instance tag `commander-…-1798503370079` (epoch ≈ 00:16:10); lifecycle settled ~00:19 |
| 00:30:02 | 6365/6366 | The post-restart request `infer-…-6365` settles with an analysis response ("I have the complete structural map…") and **no tool invocations** — a terminal response |
| 00:30:43 | 6367 | Operator's explicit **"continue"** user message (empty request id) |
| 00:31:04 onward | 6368+ | Normal operation resumes; automatic continuation obligations 6386–6592 from 00:31:36 |

Between the restart (~00:16) and the operator's continue (00:30:43) **no
commander obligation was committed at all** — automatic continuation did not
fire despite `auto_continue = "true"` being persisted in
`session_metadata`.

### 2.2 Root cause 1 — the committed disposition survives the restart

`MissionCommander::processObservedRecords` replays the authoritative history
from sequence 0 after recreation (`mission_commander.cpp:488–540`). The
disposition tool result at seq 3126 is re-interpreted: `applyDisposition("
await_operator")` sets `awaitingOperator_ = true` (`1080–1138`). Supersession
of that state happens **only** for an operator direction record with an empty
request id (`575–602`) — a committed user message. An engine restart plus
operator Resume is a **lifecycle action only**: `AgentLoop::resume()` sets the
paused flag and persists the lifecycle; it commits no operator record
(`agent_loop.cpp:255–260`, `2010–2045`). Therefore `awaitingOperator_` remains
true across the restart, and `decide()` refuses automatic continuation:

```cpp
if (awaitingOperator_) {
    terminalConsumed_ = true;
    refusalReason_ = "automatic continuation refused: the session awaits operator input";
    ...
}
```
(`mission_commander.cpp:813–828`)

The operator's explicit "continue" (seq 6367) is an operator direction record:
it resets progress, clears `awaitingOperator_`/`missionComplete_`
(`575–602`) and restores normal operation — exactly as reported. Note the
refusal **is** recorded in the commander's bounded diagnostics, but it is not
surfaced to the operator interface as a standing reason, which is why the stall
appeared unexplained.

### 2.3 Root cause 2 — the post-restart "analysis" itself was arranged by the replay path

The loop's own rule is explicit: "Pre-existing directions are not re-delivered
after restart" (`agent_loop.cpp:1075–1080` — delivery is needed only for
records this loop submitted or after the initial scan). But the tool-result
branch (`1212–1220`) sets `deliveryNeeded_ = true` for **any** result not named
by an already-settled request, with no initial-scan guard. During the restart
replay, results are processed before their outcome events (result at seq S,
event at S+2), so the flag is set even though the later event retires the
obligation — and `deliveryNeeded_` is never cleared by that retirement. Once
the initial scan and restoration settle, `ARRANGE_DELIVERY` arranges one request
carrying the existing direction (`lastUserContent_`, `1760`). That is the
mechanism by which the model "produced an analysis" immediately after
resumption without any new operator direction.

### 2.4 Latent defect — obligation lost inside the initial-scan window

If the commander establishes a continuation obligation **while the loop's
initial scan is still running**, the obligation record is processed during the
scan with `initialScanDone_ == false` and is not outstanding in
`outstandingUserRecordIds_` — so it is never delivered
(`agent_loop.cpp:1057–1084`). It is then in `processedRecordIds_` forever, and
the commander's `outstandingObligationId_` never settles, so every later
automatic continuation is refused as "a continuation obligation is already
outstanding" (`mission_commander.cpp:884–899`). This is a permanent stall until
operator intervention. The commander's 200 ms observation cadence makes this
race likely for large histories (the live session needed ~28 pages of 256
records to replay).

### 2.5 Provider status reporting discovery failure

The reported failure — status reporting shows discovery failed while the same
selected provider serves inference — has a concrete mechanism:

- Provider readiness is a **one-shot, cached** state
  (`session_capabilities.cpp:1687–1745`): discovery is requested once per
  provider when the selection is established or changes; a **failed** discovery
  is cached as `"failed"` and retried only when the selection is re-established
  or changed (`1700–1705`). There is no retry, no backoff and no re-probe on
  status queries.
- Discovery resolves independently per request for inference
  (`provider_connection.cpp:226–267`, `inference_capabilities.cpp:367–422`),
  so inference succeeds while the cached readiness stays negative.
- At engine start the discovery can fail transiently: the provider
  configuration may not be ready yet ("the provider configuration is not
  available", `inference_capabilities.cpp:1314–1322`), the local server may not
  be listening yet, the fetch has a hard 10 s bound
  (`openai_compatible_provider.cpp:924`), and any non-200 is a failure
  (`947–951`). The live endpoint `GET http://localhost:8081/v1/models` currently
  returns **200**, confirming the observed failure was transient-but-persistent
  reporting rather than a permanently unreachable provider.
- Two further defects in the same path:
  - `config.apiKey = entry.hasCredentialReference ? std::string() : std::string()`
    (`openai_compatible_provider.cpp:907`) is dead code — credentials are never
    resolved for discovery, and the inference paths never set `apiKey` either
    (`inference_capabilities.cpp:410–415`, `provider_connection.cpp:261–267`).
    Any provider with a credential reference fails both discovery and inference
    identically.
  - The session's selected provider entry (`4f6030af-…`, label "Jarvis INTENT")
    has `"type": "intent"` yet serves chat inference. The native engine performs
    no role separation at selection; this contradicts the architectural rule in
    `INTENT.md` §3 ("role identity cannot" be shared) and is worth an explicit
    operator decision even though it is outside this mission's defect list.

### 2.6 Proposed corrections (for operator acceptance)

1. **Deliver restart-committed supervisor obligations.** Treat mission
   instructions committed by this engine instance's commander as outstanding
   (the same mechanism as `outstandingUserRecordIds_`), or mark records
   committed after loop creation as deliverable regardless of the initial-scan
   window, so an obligation is never silently lost (§2.4).
2. **Decide resumption semantics for dispositions.** Either treat an explicit
   operator Resume as an operator direction that supersedes `await_operator`
   (while Pause/Stop remain untouched, per the existing rule), or keep the
   current semantics but **surface the standing refusal reason** in the session
   status so the operator sees "auto-continue refused: awaiting operator input
   (disposition at seq N)" instead of an unexplained stall.
3. **Stop the replay path from re-delivering pre-existing directions.** Guard
   the tool-result `deliveryNeeded_` assignment with the same
   initial-scan/outstanding rule used for directions (§2.3).
4. **Retry failed discovery.** Re-probe on status query or with bounded backoff;
   distinguish transient (connection, timeout, config-not-ready, 5xx) from
   permanent (404, unsupported identity) failures and report which actually
   occurred; never leave a stale `"failed"` standing while the provider serves
   requests.
5. **Resolve credentials for discovery** (and for inference) through the
   existing credential-reference mechanism, or remove the dead ternary and
   report absence truthfully.
6. **Role separation decision** for the selected entry's `type` — operator
   acceptance item, not a silent fix.

---

## 3. Effectiveness of context optimization

### 3.1 The observed near-equality, from live evidence

Observed display: active 718,110 / candidate 717,285 tokens (Δ825). The raw
estimates behind it (live `context_projections`, session `dfpcgd`):

| Revision | Kind | Consumed (est.) | Items | Excluded categories |
| --- | --- | --- | --- | --- |
| 2261 | active | 719,598 | 3,904 | redundant_tool_result |
| 2262 | candidate | 719,055 | 3,902 | redundant_tool_result |
| 2551 | active | 830,692 | 4,224 | redundant_tool_result |
| 2552 | candidate | 795,199 | 4,204 | redundant_tool_result |

Across **all 2,553 persisted projections** of this session the only exclusion
categories that ever appeared are `redundant_tool_result` and, early in the
session when the discovered capacity was 524,288, `budget_ceiling`
(consumed 519,565–520,108 against the ceiling 519,680). With the later
capacity of 1,048,576 the ceiling (~1,043,968) is never reached, so
`budget_ceiling` cannot fire.

### 3.2 Why the candidate is constructed with virtually the same consumption

**The superseded-file-read policy is dead code in production.** Every tool
invocation in the live session stores `arguments` as a nested JSON **object**
(`json_type(payload,'$.arguments') = 'object'` for all 1,658 invocations), but
`ContextBuilder` reads it with `payloadMember()`, which accepts **only string
members** (`session_context.cpp:99–113`). The path extraction therefore yields
an empty string for every invocation:

- `latestReadSeqByPath` is never populated (`496–515`),
- the `superseded_file_read` branch never matches (`609–625`),
- `excludeRepeatedDirectoryListings` collapses **every** `file.list` into the
  empty-arguments key (`513–514`, `644–655`) — it can only ever supersede any
  listing with any other, for the wrong reason.

Evidence it never fired: the session committed **795 reads of
`engine/tests/agent_loop_test.cpp`** and 215 of `native_capabilities.cpp` —
every earlier read is superseded by a later read of the same path — yet no
projection ever carries the `superseded_file_read` category.

The only functioning policy is `redundant_tool_result` (content fingerprint of
the committed presentation, `516–543`, `626–643`). At the observed revision the
redundant set was small, so the candidate mirrored the active context. The
displayed near-equality is additionally compressed by calibration: the active
display anchors to the provider measurement plus a calibrated delta, while the
candidate display scales its own estimate by the same provider calibration
(`session_context.cpp:1764–1802`) — both are anchored to the same measurement,
so the visible difference understates or overstates the raw difference
depending on the anchoring point.

**There is no distinct optimization target.** The candidate is the same full
historical projection with the same budget minus narrow redundancy filters.
`CompactionEvaluator` only requires the candidate to be strictly smaller
(`958–1067`); no relevance ranking, no range consolidation, no task-stage
targeting exists. The design document is explicit that forced summarization and
arbitrary limits are not substitutes (§8, §0 Rule 0), and the assessment
document confirms the selector "reuses raw committed records and recognizes
repeated file results" but provides no stable retrieval ranges or coverage map.

### 3.3 Retained/excluded breakdown from the live session (estimates, chars/3.5)

| Information category | Estimated tokens | Status |
| --- | --- | --- |
| Tool results retained (deduplicated) | ~689,300 | included (provisional/essential mix) |
| Tool results excluded as `redundant_tool_result` | ~261,500 (815 results) | excluded — the only firing policy |
| Tool invocations | ~94,000 (1,658 invocations, including 795 superseded read invocations that the dead policy failed to exclude) | included |
| Request overhead (tool definitions + common instruction) | ~12,300 (`estimatedPromptTokens` − `estimatedContextTokens` at seq 4437) | included, accounted separately |
| Assistant responses | ~3,500 | included |
| User messages | ~1,600 | included |
| Mission instructions (incl. 9 automatic continuation obligations, corrective interventions) | ~2,000 | included (essential) |
| Outstanding TODOs | small | included as synthetic essential items |
| Completed/cancelled TODOs | — | correctly not included (`461–464`) |
| Thinking / evidence / event records | ~460 KB + 3.2 MB + 6.5 MB stored | correctly never transmitted nor charged |

**Historical file-read results and source fingerprints.** The dominant consumer
is fragmented reading of `engine/tests/agent_loop_test.cpp` (Stage 3 of the
live mission): **803 read results ≈ 380,900 estimated tokens, of which only 85
distinct contents ≈ 142,200 tokens** — about **239,000 tokens are exact
duplicates** of already-retained results. The projection carries no source
fingerprint or currentness dimension at all: `ContextItem` has no fingerprint
field, so **superseded source snapshots** (reads of an earlier version of a
file) are indistinguishable from current ones. Design §6 (revisioned source
validity, old-hash-only invalidation notices) is not implemented in the
projection.

**Exact duplicate and overlapping source ranges.** Exact duplicates are removed
only when the *result content* is identical (fingerprint). Read invocations with
identical ranges (e.g. seq 6890/6898/6914/6950 all reading lines 60–95) keep
their invocations and lose their duplicate results. **Partially overlapping**
ranges (e.g. lines 120–228 vs 80–100 of the same file) are both retained in
full — no overlap consolidation exists (design §1 consolidation semantics are
unimplemented). Note also that the dead supersession policy, if revived naively,
would exclude a read of lines 1–50 when a *disjoint* later read of lines
100–200 exists — supersession must be range-aware, not path-only.

**Completed versus outstanding task-stage evidence.** Outstanding TODOs are
included as essential synthetic items; completed/cancelled TODOs are excluded
from context items while their work evidence remains in history. Task-stage
evidence (todo update results) is retained as ordinary history with no
stage-based targeting.

**Essential versus provisional.** Implemented: essential = handoff report,
outstanding TODOs, the recent-interaction window (12 records), the last user
message, unresolved invocations, required delivery identities, mission
instructions and provider-rejected invocations; everything else is provisional
and decided newest-first under the ceiling (`556–732`). Essential-fit failure
is explicit, never silently exceeded.

**Tool invocation / result correlation.** Excluding a tool invocation does
**not** handle its correlated result: there is no policy that excludes a result
whose invocation was excluded, and `canonicalMessages()` resolves a tool
message's `tool_call_id` only from **included** invocations
(`310–334`). If an invocation were excluded while its result remained, the
result would be rendered as a tool-role message with an **empty tool_call_id** —
an invalid provider request. The assessment document already flagged this
("full reconstruction's ordinary redundancy rules could exclude an old
invocation while its result remained or vice versa", lines 163–164); it is
currently *latent* only because the supersession policy is dead. The
`requiredDeliveryIds` protection (`574–583`, `861–871`) correctly keeps
outstanding delivery pairs intact and must be preserved.

### 3.4 Why promotion never helps even when the candidate is smaller

The provider reports massive prefix-cache reuse on every settled request of
the live session (e.g. seq 6996: `promptTokens 951,826`, `cachedTokens
951,614`, `prefixPreserved true`, `commonPrefixMessages 4215`).
`CompactionEvaluator` treats measured cache reuse as a reason **not** to
promote absent budget pressure (`1044–1051`), and the churn bound
(`1035–1042`) further suppresses promotion. With a 1 M capacity and ~830 k
consumption there is no budget pressure, so the economics correctly refuse
promotion — but the operator-visible "optimization" is then structurally
pointless: the candidate is barely smaller, the cache is preserved, and
construction cost is unmeasured (always 0).

### 3.5 Proposed corrections (for operator acceptance)

1. **Revive superseded-file-read selection correctly.** Parse `arguments` as
   the committed JSON object (or string) consistently with how invocations are
   actually committed; make supersession **range-aware** (a later read supersedes
   an earlier read only for the overlapping/identical range, not the whole
   path), and exclude the **correlated result** together with the invocation so
   tool-call/result pairing is never orphaned. Preserve `requiredDeliveryIds`
   protection above all.
2. **Apply the same exclusion policies in incremental `extend()`.** The active
   context should not accumulate known-redundant records that a full rebuild
   would exclude; apply redundancy/supersession filtering to appended records
   while preserving the provider-facing prefix for cache retention.
3. **Give the candidate a distinct optimization target.** Selection should
   target task relevance (outstanding task stages, essential direction,
   current-source reads) rather than mirroring the active history; consolidation
   of overlapping retained ranges per design §1 (immutable derived references,
   no duplicate bytes) is the design-sanctioned mechanism. No arbitrary record
   limits, token limits, history deletion or forced summarization.
4. **Add source-fingerprint currentness to projections** per design §6: reads
   carry the observed original fingerprint; changed sources mark prior reads
   stale/historical; invalidation notices carry only the **old** hash, never a
   replacement fingerprint; explicit resolution remains model-requested only.
5. **Measure and use construction cost.** Set `constructionMs` and the phase
   breakdown (§1.6 item 5) so `candidateConstructionCostMs` participates in
   compaction economics truthfully.
6. **Preserve everything the mission requires:** authoritative WAS evidence,
   correlation integrity of invocation/result pairs, outstanding delivery
   obligations as essential, and model access to excluded information through
   the database (excluded items keep their category/reason provenance,
   `session_context.cpp:734–748`).

---

## 4. Summary of root causes

| # | Defect | Location | Evidence |
| --- | --- | --- | --- |
| 1 | All sessions' candidates invalidated by any commit, including non-model-facing records | `session_context.cpp:1182–1193`; `ChangeNotification` has no session identity | live session: 37 thinking + 272 evidence + 1,674 event commits all invalidate |
| 2 | Candidate evaluation deferred until inference idle | `agent_loop.cpp:2505–2512` | construction itself is inference-independent |
| 3 | Construction time never measured | `setConstructionMs` never called | `construction_ms=0` on all 2,553 projections |
| 4 | Incremental maintenance applies no exclusion policies | `session_context.cpp:766–952` | active 830,692 vs candidate 795,199 at rev 2551/2552 |
| 5 | `await_operator` disposition survives restart; Resume is not supersession | `mission_commander.cpp:813–828`, `575–602`; `agent_loop.cpp:255–260` | disposition seq 3126; operator continue seq 6367 restores operation |
| 6 | Replay path re-delivers pre-existing directions after restart | `agent_loop.cpp:1212–1220` vs `1075–1080` | post-restart analysis seq 6365 with no new direction |
| 7 | Obligation committed inside initial-scan window is never delivered and blocks future auto-continue | `agent_loop.cpp:1057–1084`; `mission_commander.cpp:884–899` | latent race; commander cadence 200 ms |
| 8 | Provider readiness caches failed discovery with no retry; dead credential ternary | `session_capabilities.cpp:1700–1705`; `openai_compatible_provider.cpp:907` | `/v1/models` currently 200 while status reported failure |
| 9 | `superseded_file_read` dead: arguments stored as JSON object, read as string | `session_context.cpp:99–113`, `609–625` | `json_type='object'` for all 1,658 invocations; category never appears despite 795 superseded reads |
| 10 | Excluded invocation leaves correlated result included (orphan tool message risk) | `session_context.cpp:310–334`, `626–643` | assessment doc lines 163–164; latent while #9 is dead |
| 11 | No distinct optimization target; near-equality structural | `ContextBuilder::build`, `CompactionEvaluator` | candidate = same history minus narrow filters; ~99.9% cache reuse blocks promotion |

## 5. Constraints honoured by every proposal above

- No arbitrary record limits, token limits, history deletion or forced
  summarization as substitutes for proper context selection.
- Authoritative WAS evidence is never deleted or rewritten by projection.
- Invocation/result correlation integrity is preserved (required delivery pairs
  stay essential; excluded pairs exclude together).
- Outstanding delivery obligations remain essential and are never excluded.
- Excluded information remains accessible through the database with truthful
  category/reason provenance.
- Promotion remains exclusively at the existing safe inference boundary.
- Invalidation notices never disclose a replacement fingerprint; current-source
  resolution remains an explicit, authorized model request.