# Mission 11 — Prefix Continuity and Automatic Session Context Lifecycle

**Affected session:** `session-1798435201031-dfpcgd`
**Date:** 2026-12-28
**Relationship:** Follow-up to the delivery-liveness correction and the
[context pressure accounting report](./mission-11-context-pressure-accounting.md).
**Status:** Held, uncommitted, for operator acceptance (`fix/mission11-delivery-liveness`).

## Summary

| # | Finding | Kind | Disposition |
|---|---------|------|-------------|
| D1 | Session TODO projections were reordered between consecutive requests | Alice changed the historical prefix | Fixed: `std::stable_sort` in context build and extend |
| D2 | Delivery could be arranged before the loop's initial authoritative scan completed | Liveness/ordering | Fixed: `deliveryReady()` requires `initialScanDone_` |
| D3 | The context estimate charged stored payloads, not the provider-facing rendering | Accounting | Fixed: `estimateProviderFacingTokens`; measured usage is authoritative |
| D4 | Provider/model selection was not restored after an engine restart | Lifecycle | Fixed: persisted per session, restored and resolved by the engine |
| D5 | The active context was established only when the browser asked | Lifecycle | Fixed: the Agent Loop establishes it automatically |
| D6 | A settling construction released a later construction's pending guard | Latent concurrency defect (also in `HEAD`) | Fixed: owner-tokened pending guard |
| D7 | Automatic establishment competed with delivery's own construction | Introduced during this work, caught by the existing suite | Fixed before acceptance |
| D8 | Sessions created before lifecycle records existed were not restored at startup | Upgrade lifecycle | Fixed: restored paused from history; recovered invocations held |
| D9 | History observers resubmitted fetches while the previous fetch was still queued, livelocking the database worker | Latent load defect (also in `HEAD`), exposed by D8 | Fixed: `DatabaseScope::isOutstanding`; observers wait |
| D10 | Restoring every session at once overflowed the database submission bound | Introduced by D8, found by live upgrade verification | Fixed: startup restoration is paced, one session at a time |
| D11 | An empty session/provider selection resolved through the first Intent-role entry, including `openai-chatgpt-plan` | Arbitrary provider selection | Fixed: no role/count/usable-provider fallback; persisted, configured-default or explicit selection only |

## 1. Repeated full prompt prefill

### Method

The production engine was run in isolation (copied database, scratch `HOME`)
against a capture provider that records every `/chat/completions` body and
replies with scripted `file_read` tool calls. Consecutive provider-facing
bodies were compared message by message, and the engine now records the same
comparison itself on every outcome event (`measurement` payload):
`promptTokens`, `cachedTokens`, `prefillTokens`, `prefillMs`,
`commonPrefixMessages`, `prefixPreserved`, `toolsChanged`, `settingsChanged`
and `firstDivergence`.

### Root cause (D1)

The earliest divergence between consecutive requests was inside the session
TODO projection near the start of the message list. TODO items with equal sort
keys were ordered with `std::sort`, which is not stable, so their order could
change between constructions. Everything after the first moved TODO had to be
prefilled again. **Alice changed the historical prefix**; Strata was not failing
to reuse a compatible cache.

No other examined boundary diverged. The comparison covered:

- historical message ordering
- tool-result presentation
- tool definitions and their order
- Mission Commander instructions
- provider and session identities
- chat-template and inference settings

### Verification after the fix

These are production-path consecutive requests with tool execution and result
delivery, measured by the engine:

| Request | Context revision | Common prefix (messages) | First divergence | Cached | Newly prefilled |
|---------|------------------|--------------------------|------------------|--------|-----------------|
| 1 | 1 | — | no previous request | 0 | 303,646 |
| 2 | 2 | 1430 / 1433 | none | 293,014 | 10,771 |
| 3 | 3 | 1433 / 1436 | none | 293,153 | 10,873 |
| 4 | 4 | 1436 / 1439 | none | 293,395 | 10,828 |
| 5–8 | 5–8 | full previous request | none | ~293,700 | ~10,700 |

- Tool definitions and settings were identical across all requests.
- Each request appended only new messages.
- After an engine restart, the automatically reconstructed context reproduced
  all 1,447 pre-restart messages byte-identically, so the provider cache stays
  reusable across a restart.
- With automatic candidate evaluation running between requests (threshold
  lowered to 20%), the prefix was still preserved on every request and no
  promotion occurred.

> The capture provider approximates a cache by byte-prefix over the JSON body,
> and its token counts are bytes / 4. Its `tools` array follows `messages` in
> the JSON, so the ~10.7 K "newly prefilled" tokens per request are a harness
> artefact. With a real chat template, tools are rendered first and only the
> appended messages prefill. Absolute token figures above are therefore not
> Strata tokenizer measurements.

Regression coverage:

- `context-todo-order-stable` fails nine times with `std::sort` and passes with
  `std::stable_sort`.
- `prefix-continuity-tool-cycle` runs the production loop through tool cycles
  and asserts that the prefix is preserved, the tools are identical, a
  measurement exists per request, and evaluation does not promote.

## 2. Context accounting (452,020 estimate vs 344,956 provider prompt)

The two figures did not describe the same thing.

- The Alice figure was the **estimated** consumption of the active context
  revision. It charged stored record payloads, including evidence records that
  are never transmitted (D3; detailed in the earlier report).
- The Strata figure was the **measured** prompt of one specific request, built
  from an earlier revision.

Corrections:

- **Estimation:** estimates are computed from the provider-facing rendering of
  each item (`estimateProviderFacingTokens`), not from the stored payload.
- **Correlation:** every outcome measurement records its `contextRevision` and
  `contextLineage`, so a provider measurement is correlated with the exact
  revision it measured.
- **Basis:** the accounting reports `basis: measured` when the latest
  provider-reported usage applies to the current lineage. It then projects
  `measuredPromptTokens + estimatedDeltaTokens` for anything appended since.
  It reports `basis: estimated`, with `measurementApplies: false`, after a
  rebuild, a promotion or an engine restart.
- **No correction factor:** no arbitrary correction factor was added. The
  remaining overhead (chat-template framing and tokenizer differences) shows as
  the difference between `estimatedPromptTokens` and `promptTokens` on each
  outcome event, so it can be measured against Strata directly.

## 3. Automatic session context lifecycle

### Provider restoration (D4)

The session's provider/model selection is persisted
(`agent_provider_selection` session metadata) and restored by the Agent Loop on
restoration. The engine runs model discovery itself. Status reports these
separately:

- persisted selection (`source: persisted | operator`)
- resolved provider availability
- discovery state and whether the model is listed
- resolved capacity and `ready`

An unavailable provider is reported as unavailable; no other provider is
selected.

### Provider selection origin (D11)

The UUID `openai-chatgpt-plan` came from the provider configuration's
Intent-role entry. Its origin was not a persisted session choice: empty
provider selection was handled by `ProviderConnection`,
`InferenceRequestExecution` and `ModelDiscoveryExecution` through
`ProviderConfiguration::findByRole(Role::Intent)`. The browser also contained
fallback heuristics that selected the only usable provider and restored a
browser-provider preference.

Those paths are removed. Provider resolution now has only three sources:

1. a persisted session selection;
2. an explicitly configured default for a **new** session (`providers.defaultProvider`
   and optional `providers.defaultModel` in `~/.alice/alice.json`);
3. an explicit operator selection.

An existing or legacy session with no selection is not given the configured
default. The inference and discovery paths report “no provider is selected” and
stop; they do not search by role or provider count. A configured provider entry
that has no native implementation is reported unsupported and is never
silently replaced.

### Session restoration policy

| Setting | Behaviour |
|---------|-----------|
| `session.resumeOnEngineRestart = false` (default) | A running session is restored **paused**, awaiting operator Resume |
| `session.resumeOnEngineRestart = true` | The previous running/paused state is preserved |
| `agent.authorize_restart` | One-time continuation authorization, consumed exactly once by the next restoration |
| Stopped sessions | Never resumed |

### Startup restoration of existing sessions (D8–D10)

**D8 — sessions without lifecycle records.** The existing database has no
`agent_lifecycle` records. Startup restoration therefore also lists active
sessions that have history but no lifecycle record, and restores them
**paused** with previous state `unknown`, regardless of
`resumeOnEngineRestart`. Each restored session then receives a durable
`paused` record, so later restarts restore it from that record until the
operator stops it. No provider selection was ever persisted for these
sessions; that is reported as source `none` and no provider is substituted.

Invocations that were outstanding before the restart are **held**, not
re-executed, while the session is paused. They are admitted only when the
operator resumes it. The existing Execution Deadline Monitor settles stale
ones with a truthful `outcome-unknown` failed result. The held-invocation
intervention text follows the held count and clears when it reaches zero.

**D9 — history-observation livelock.** The Agent Loop, Execution Deadline
Monitor and Mission Commander observe history by submitting `fetchHistory` at
a polling interval (100–250 ms). When the interval elapsed while the previous
fetch was still queued, each submitted a new fetch under a new owner. With 19
sessions restored at once:

- the single database worker's queue grew to its 64-submission bound
- abandoned completions filled the 256-record retained buffer and evicted live
  completions
- no observer ever converged; every session stayed in restoration `loading`
  for more than 5 minutes

The defect is present in `HEAD`; it needs enough concurrent observers to
appear. `DatabaseScope::isOutstanding(handle)` reports whether an operation is
queued or running, and observers now wait while their fetch is outstanding.
They resubmit only after it settles, or if its completion was evicted.
Regression test `engine_history_observation_load_test` (purpose-specific)
reproduces the livelock exactly without the fix: the queue stays pinned at 64
and the loops never settle.

**D10 — startup flood.** Each new loop submits four metadata loads plus history
and monitor fetches. With D9 fixed, creating 19 loops at once still exceeded
the submission bound, and refusals were treated as permanent read failures:
11 sessions reported context `failed`. Startup restoration now collects
candidates from both listings and establishes them one at a time. It waits for
each loop's restoration to complete, bounded at 2 minutes per session, and
reports progress as `restoring session i of N`. Check
`lifecycle-startup-restoration-paced` (24 sessions) fails without the pacing.

### Context establishment (D5)

After restoration settles and capacity discovery resolves, the Agent Loop
establishes the active context once, reconciled against WAS and the resolved
capacity.

- **Unchanged inputs:** never constructed twice; a failure stands until an
  input changes or the operator explicitly reconstructs.
- **Delivery ownership:** establishment defers to delivery when delivery will
  construct the context itself (D7), and does not retry a delivery block's
  failed construction.

Verified live, with no browser and no provider reselection:

- restored paused from running
- the persisted provider was resolved and ready
- the context was established exactly once
- no inference request was sent

### Automatic candidate evaluation

`~/.alice/alice.json`:

```json
"context": {
  "candidateEvaluation": {
    "enabled": true,
    "evaluationThresholdPercent": 60
  }
}
```

- **Below the threshold:** no candidate is constructed; the candidate view
  mirrors the active context with zero potential reduction.
- **At or above the threshold:** a candidate is evaluated once per distinct
  input signature (active revision, model-input position, capacity, exclusions,
  threshold).
- **Deferral:** evaluation waits while a request is outstanding, a delivery is
  about to be arranged, or delivery is blocked.
- **No promotion:** evaluation never promotes. Promotion remains at the
  existing safe boundaries only:
  - the Compaction Evaluator's existing ≥90% pressure or zero-headroom decision
    at delivery
  - the missing-results path
  - explicit operator promotion

  Because evaluation can now produce a candidate earlier, that existing 90%
  boundary may find one ready.
- **Missing keys:** an existing `alice.json` without these keys uses the
  defaults; the file is not rewritten.

### Pending-guard defect (D6)

`incorporateConstruction` intentionally releases the session's pending guard
before the projection summary is persisted, so the next construction can start.
That construction's later `SETTLE`, however, released the guard
unconditionally, including a newer construction's guard. "Not pending" could
therefore be reported before the newer candidate was placed. Live, automatic
evaluation recorded "settled without a candidate" and the candidate appeared
afterwards. The guard now carries the owning construction's token. Regression
check `context-pending-guard-ownership` fails deterministically when the release
is unconditional.

### Operator interface

The Context widget renders engine state:

- provider readiness
- restoration and context-lifecycle phases
- evaluation state, threshold and utilisation
- measured versus estimated accounting
- truthful failures

**Evaluate optimization** and manual reconstruction remain only as explicit
recovery/diagnostic actions, and rendering never invokes them.

## Caveats for acceptance

- **First start after upgrade:** every active session (19 in the current
  database) is restored **paused** and its context established. Startup takes
  about 75 s on a copy of the current database, with progress reported. Each
  session needs an operator Resume. Each also needs a provider selection,
  because none was persisted before this change. Sessions the operator does not
  want restored on every restart should be stopped.
- **Stale invocations:** 13 `bash_run` invocations in the current database
  have no result. After the upgrade, the deadline monitor records
  `outcome-unknown` failed results for them; none is executed.
- **New tool:** `agent.authorize_restart` appears in the model's tool list,
  which is a one-time tool-list change and one full prefill after deployment.
  The model is refused when it calls it; only the operator path is accepted.
- **Empty assistant messages:** historical tool calls are followed by an empty
  `{"role":"assistant","content":""}` before the tool result. The 10,683
  existing empty `assistant_response` records produce these. They are stable
  across requests and do not affect cache reuse. This existing projection
  behaviour was not changed here.
- **Load-sensitive test:** `agent-loop-failed-request-preserves-outstanding`
  fails about 1 run in 45 under load. The cause is a fixture race in
  `engine/tests/support`: `FixtureHttpServer` counts a connection as handled at
  accept, before its request body is recorded. The race predates this work and
  is not changed here.

## Provider-calibrated context visualization (follow-up)

### Observed discrepancy

The context widget displayed uncalibrated engine estimates while the candidate
evaluation was computed against provider-measured occupancy. In the observed
session Strata reported a 632,912-token prompt while the chart continued to
display the engine's estimated occupancy; the two presentations disagreed.

### Measurement authority

The provider-reported prompt token measurements are traced through the existing
Context Manager measurement infrastructure. Every settled outcome commits a
correlated `measurement` payload carrying `promptTokens`, `contextRevision`,
`contextLineage`, the engine's `estimatedContextTokens` / `estimatedPromptTokens`,
and — new in this correction — the provider/model selection identity the request
was arranged with. The compared measurements refer to the same provider, model,
inference request and context revision. No second context accounting system was
introduced.

### Normalization

For a measured context revision the engine computes

    scale = measuredPromptTokens / estimatedPromptTokens

and applies proportional normalization to the estimated context category counts
so their sum equals the provider-reported prompt token count (the example above
has scale ≈ 1.1343). Rounding is handled so the displayed categories sum exactly
to the displayed total. The normalized category counts remain estimates of the
distribution and are never represented as individually measured token counts.
Capacity, utilization, admission headroom and reserved capacity are computed
consistently from the displayed occupancy while preserving their distinct
meanings. The raw estimates and the provider measurement are preserved for
diagnostics and forensic analysis.

### Unmeasured contexts and candidates

For an active revision changed since the last provider measurement, the display
uses the measured baseline plus calibrated estimated changes. The same
calibration applies to candidate context estimates. When the candidate mirrors
the active context both charts display identical totals and distributions.
Measured totals are distinguished from calibrated estimates. Calibration is
invalidated when the provider, model or other relevant tokenization assumptions
change, and an estimate is never claimed as a provider measurement.

### Engine-owned presentation

Normalization is performed in the existing engine context subsystem and its
status projection (`ContextManager::accounting`, reported through `session.context`).
The browser widget renders the authoritative presentation data returned by the
engine and performs no independent accounting.

## Candidate evaluation independent of promotion, and its lifecycle (additional defect)

### Investigation

The genuine candidate appeared for approximately 250 milliseconds before
reverting to mirroring the active context. Investigation established that the
engine does not discard the candidate: `requestReconciliation` never touches it,
and the candidate is cleared only on promotion (`promoteCandidate` and the
promote placement of `incorporateConstruction`), which evaluation never
performs. The revert was the engine's status projection: it mirrored the
candidate whenever the candidate was marked stale (any committed change
conservatively marks the candidate stale) or absent, and the evaluation reason
reported the promotion decision. The web client renders the engine's
authoritative state faithfully and does not replace its display incorrectly.

Candidate construction and evaluation are not gated by promotion economics:
construction is requested whenever utilization reaches the threshold with
`promote = false`. The coupling was in presentation, not in construction.

### Corrections

- The status projection presents a genuine candidate whenever it exists and the
  evaluation is not below the configured threshold, independently of whether
  promotion is currently advantageous. Mirroring is appropriate only below the
  threshold, not as an intermediate state between evaluations above it.
- A stale candidate is retained and reported with its truthful freshness (its
  revision and staleness), never mirrored away merely because the active context
  revision has advanced.
- Evaluation and promotion are distinct decisions. The evaluation reason reports
  the computed candidate; the promotion decision is reported separately.
  Preserving the provider's existing prompt cache is a valid reason not to
  promote a candidate; it is not a valid reason not to calculate one.
- The last valid candidate is retained during recalculation and replaced
  atomically when a newer valid candidate becomes available. While recalculation
  is in progress the widget indicates the displayed candidate is being updated.
- A displayed candidate is distinguished from one currently eligible for
  promotion: the promotion control is offered only for a candidate that is
  present and not stale, at a safe inference boundary.
- The two charts remain vertically aligned regardless of their status labels.
- No additional inference requests, arbitrary timers, polling loops, secondary
  context authorities or automatic promotion were introduced merely because the
  evaluation threshold was reached.

### Regression coverage

Native, through the actual production context management path (ContextBuilder,
ContextManager, session capability):

- `engine_calibration_test`: provider measurement greater, smaller and exactly
  equal to the estimate; category rounding and total consistency; missing
  provider measurement; changed context revision; provider/model change
  invalidation; candidate calibration and candidate reduction.
- `engine_candidate_presentation_test`: presented above the threshold; stale
  candidate retained truthfully; mirroring below the threshold; and the genuine
  candidate retained across multiple consecutive active revisions and candidate
  evaluations with atomic replacement.
- The lifecycle threshold check asserts the evaluation reason distinguishes
  evaluation from promotion.

Web: `context_calibration_widget_test.mjs` covers the calibrated displayed total
and distribution, the measured-versus-calibrated-estimate distinction, identical
mirroring totals, the engine-reported reduction, absence without a measurement,
and automatic widget updates without operator intervention.

## Authoritative context accounting across decision consumers (follow-up)

The provider-calibrated correction is not confined to the context widget. Every
context-dependent decision consumes the same authoritative engine accounting
(`ContextManager::accounting`): the candidate evaluation threshold, the candidate
promotion threshold and pressure classification, remaining capacity, and the
potential reduction. The promotion decision (`evaluateCompaction`) now takes the
authoritative projected occupancy — the provider-measured/calibrated projection
for the transmitted active revision, and the provider-calibrated estimate for the
untransmitted candidate — instead of raw estimates, so no subsystem derives its
own correction factor. Inference admission keeps its conservative ceiling and
margin safeguards unchanged; reserved completion capacity and the estimation
margin remain distinct policy quantities. Raw estimates and the provider
measurement are retained for diagnostics. Calibration stays specific to the
provider and model and is invalidated across model or tokenization changes.

Regression: `calibration-under-and-over-estimation`, `calibration-threshold-crossing`
(raw estimate and calibrated utilization on opposite sides of a configured
threshold) and `calibration-compaction-authoritative` verify the engine
decisions, not merely displayed values.

## Hotfix: arbitrary inference transfer deadline (follow-up)

### Root cause

Alice terminated a healthy inference request after exactly 600 seconds while the
provider was actively processing a large prompt. The originating deadline was the
HTTP transport's own mandatory total bound: `HttpRequest.totalTimeout` defaulted
to 600000 ms, and the OpenAI-compatible driver applied the provider connection's
configured timeout to the request only when that value was positive. The
connection's default is zero, so the transport's invented 600 s bound remained
active and cut the request through libcurl's `CURLOPT_TIMEOUT`.

### Correction

- The transport's default total bound is now zero (unlimited): there is no
  mandatory finite inference duration. A healthy request runs until the provider
  completes or the operator cancels it.
- The optional inference timeout is `inference.totalTimeoutMs` in the engine
  configuration (`~/.alice/alice.json`), defaulting to zero (unlimited). A
  positive value propagates through `ProviderConnectionSettings::loadFromConfiguration`
  into the provider connection's absolute-duration bound.
- Connection-establishment timeouts remain independent; operator Stop and Cancel
  and truthful timeout/cancellation settlement are unchanged. Absence of streamed
  tokens during prefill is not treated as a stall: real provider prefill progress
  resets the no-progress bound, and that bound stays generously sized.
- No substitute arbitrary timeout was introduced elsewhere.

Regression: `engine_inference_deadline_test` (`deadline-no-arbitrary-total-bound`,
`deadline-configured-inference-timeout`).

## Verification

- CTest: 422/422 (two consecutive full runs), including the new checks:
  - `engine_history_observation_load_test`:
    - `scope-outstanding-tracks-queued-and-running`
    - `history-observation-awaits-saturated-scope`
  - `engine_session_lifecycle_policy_test`:
    - `lifecycle-restoration-decision`
    - `lifecycle-metadata-records`
    - `prefix-continuity-comparison`
    - `prefix-continuity-tracker`
    - `context-todo-order-stable`
    - `context-provider-facing-estimate`
  - `engine_session_lifecycle_restart_test`:
    - `lifecycle-restart-restores-provider-and-context`, a real second engine
      process
    - `lifecycle-candidate-evaluation-threshold`
    - `prefix-continuity-tool-cycle`
    - `context-pending-guard-ownership`
    - `lifecycle-upgrade-restores-unrecorded-sessions`
    - `lifecycle-startup-restoration-paced`
- Web: `node --test *_test.mjs` in `engine/web/tests` passes 150/150, including
  `context_lifecycle_widget_test.mjs`.
- Live isolated engine:
  - three restarts with no browser interaction
  - consecutive production tool cycles before and after a restart
  - live threshold reconfiguration (60 → 20)
- Live isolated upgrade, run on a copy of the current database:
  - setup:
    - 19 active sessions, about 48k records
    - an unreachable provider
    - the 13 unsettled commands neutralized to a marker
  - first start:
    - all 19 sessions restored paused in 73 s
    - each context established exactly once
    - no restoration errors and no deliveries
    - the 13 stale invocations settled as `outcome-unknown`; the marker never
      ran
    - held text cleared
    - 19 `paused` lifecycle records written
  - second start:
    - all 19 restored from their records (previous `paused`) in 79 s
    - each context established once
    - no new tool results
