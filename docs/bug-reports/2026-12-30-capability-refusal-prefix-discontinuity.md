# Bug Report — Unexpected Prefix-Cache Invalidation Following Capability Refusal (and a Recurring Second Occurrence)

Date: 2026-12-30
Session: `session-1798642576917-v56nf4` ("Mission 11 — Clang-Assisted Single-File Decomposition")
Database: `/home/stark/.alice/engine/engine.db`
Provider: `4f6030af-5e65-4b85-a72b-0d3645b3785c` · Model: `qwen4-35b-a3b-gsq-rco-iq2_s`
Status: investigation complete; documentation held uncommitted for operator acceptance. No production code changed.

---

## 1. Summary of the finding

Two provider-bound requests in this session each reused only **10,886 cached tokens** and re-prefilled almost the entire prompt, despite the preceding request having been almost fully cached. In both cases the immediately preceding context was an **incrementally extended active context**, and the request that lost the cache was arranged against a **freshly rebuilt candidate context that had just been promoted to active** (a new context lineage).

The discontinuity is **not** caused by the capability refusal itself, and **not** by provider-side cache eviction. It is caused by the engine's context-management subsystem producing a **different provider-facing message list** from a full rebuild than from incremental extension, and then **promoting that rebuild to active** through a delivery-driven path that does not consult the cache-preservation guard. The refusal (and, more generally, any tool settlement that leaves a required result undelivered) is the **trigger**, not the cause.

This is **systematic**, not isolated: two occurrences inside one session, both reached by the same path.

---

## 2. Authoritative event timeline

All times are engine (WAS) `recorded_at`. The operator's Strata server log runs on a clock offset of −5 h from the engine timestamps (server `10:32:35` ≡ engine `15:32:35`); request completion-token counts corroborate the mapping exactly.

### Occurrence 1 — after the capability refusal

| WAS | kind | request | time | note |
|----|------|---------|------|------|
| 421 | mission_instruction (supervisor) | — | 15:30:50 | automatic "continue" obligation |
| 424 | tool_invocation `file.read` | infer-…-422 | 15:31:30 | lines 40–62 of `native_capabilities_test.cpp` |
| 426 | tool_result | infer-…-422:tool:0 | 15:31:31 | succeeded |
| 427 | assistant_response | infer-…-427 | 15:31:33 | finishReason `stop`; prompt 231,582; cached 231,143 |
| 429 | mission_instruction (supervisor) | — | 15:31:34 | automatic obligation |
| 430 | thinking | infer-…-430 | 15:32:35 | reasoning |
| 431 | tool_invocation `bash.run` | infer-…-430 | 15:32:35 | `grep -n "…\|…" … \| grep -v …` (quoted regex read as a pipeline) |
| 433 | event | infer-…-430 | 15:32:35 | **contextRevision 101, lineage …-315-…, cachedTokens 231,611, prefixPreserved true, firstDivergence none** |
| 434 | tool_result | infer-…-430:tool:0 | 15:32:35 | **refused**, `INVALID_ARGUMENT: pipelines are not permitted…` |
| — | context_projections | — | 15:32:36 | **rev 102 active** (311 items, excluded `redundant_tool_result`); **rev 103 candidate** (302 items, excluded `redundant_tool_result` + `consolidated_source_range`, new lineage …-694-…) |
| 435–437 | infer-…-442 | infer-…-442 | 15:35:41 | **contextRevision 103 (the candidate), lineage …-694-…, prompt 230,138, cachedTokens 10,886, prefill 219,252, commonPrefixMessages 1, firstDivergence "message 1 (user)"** |
| 441 | event | infer-…-443 | 15:36:48 | contextRevision 104 (active), cached 230,178, prefixPreserved true — cache recovered after the rebuilt context became the stable active |

### Occurrence 2 — the second invalidation (no refusal involved)

| WAS | kind | request | time | note |
|----|------|---------|------|------|
| 488 | tool_invocation `file.read` | infer-…-488 | 15:40:13 | lines 2140–2152 |
| 490 | event | infer-…-488 | 15:40:13 | contextRevision 115, lineage …-694-…, prompt 240,972, cached 240,830, prefixPreserved true |
| 491 | tool_result | infer-…-488:tool:0 | 15:40:23 | succeeded — **settled after its own request was arranged, so it is an undelivered required result** |
| — | context_projections | — | 15:40:31 | **rev 117 candidate** (333 items, lineage …-772-…, built 15:40:31) |
| 492–494 | infer-…-568 | infer-…-568 | 15:43:45 | **contextRevision 117 (the candidate), lineage …-772-…, prompt 240,457, cachedTokens 10,886, prefill 229,571, commonPrefixMessages 216, firstDivergence "message 216 (assistant)", deliveredToolResultIds [infer-…-488:tool:0]** |

Operator actions / supervisory instructions in the window: only automatic `mission_instruction` obligations (WAS 421, 429, 442, 458, 506, 525, 537). No operator intervention between the refusal and either invalidating request.

---

## 3. Before-and-after context comparison

### Occurrence 1

- Previous request (infer-…-430, WAS 433): active revision **101**, lineage **…-315-…**, 310 messages, cached **231,611** of 231,648 — essentially fully cached.
- Invalidating request (infer-…-442, WAS 437): **revision 103 — a candidate that was kind-`candidate` in `context_projections`**, new lineage **…-694-…**, 303 messages, cached **10,886**, `prefixPreserved false`, `commonPrefixMessages 1`, `firstDivergence "message 1 (user)"`.
- The transmitted prefix was **not** preserved: the rebuilt context's message list diverges from the previously transmitted one at **message 1**, the first TODO-projection user message.
- Mechanism: the incremental active context (lineage …-315-…, last full-built at ≈15:11:07, extended append-only ever since) carries a **stale TODO snapshot** — `ContextBuilder::extend()` never re-renders TODO items, so the active context still holds the TODO projection as it stood when lineage …-315-… was built (only "Stage 1" pending). The full rebuild re-renders the **current** pending TODOs (Stage 3, Stage 4, Stage 5). Message 1 therefore changes from the stale Stage-1 rendering to the Stage-3 rendering. Tools and settings unchanged (`toolsChanged false`, `settingsChanged false`).
- The 10,886 retained tokens correspond to the **fixed leading region rendered identically in every request** (the system common-parameter instruction plus the tool-definition region — engine overhead estimate for that region is 13,609 estimated tokens; the provider-measured reusable prefix is 10,886). The divergence at message 1 sits immediately after this fixed region, so the provider reused only the fixed prefix and re-prefilled the whole message region (219,252 tokens).

### Occurrence 2

- Previous request (infer-…-488, WAS 490): active revision 115, lineage …-694-…, prompt 240,972, cached 240,830; the Strata log shows this request reading 240,971 of 240,972 tokens — fully cached moments earlier.
- Invalidating request (infer-…-568, WAS 494): **revision 117 — again a promoted candidate**, new lineage **…-772-…**, prompt **240,457** (a decrease of 515 tokens), cached **10,886**, `commonPrefixMessages 216`, `firstDivergence "message 216 (assistant)"`.
- The prompt **decrease** (240,972 → 240,457) is explained by the rebuild: revision 116 (active, incremental) held 338 items / 245,945 estimated tokens; revision 117 (full rebuild) held 333 items / 245,486 estimated tokens. The rebuild applied the full exclusion set (`redundant_tool_result` **and** `consolidated_source_range`) over the whole history, removing ~5 items that incremental extension had retained. `ContextBuilder::extend()` applies **only** `excludeRedundantToolResults` and never applies `consolidated_source_range`/supersession; `ContextBuilder::build()` applies the full policy set. The two constructions therefore disagree about which records are in the provider-facing list.
- Divergence at **message 216 (assistant)**: the rebuild's exclusion of a superseded/redundant invocation–result pair shifts the message list at that position, so message 216 in the rebuilt context is a different message than in the previously transmitted context.

### The significance of the 10,886-token retained prefix

Both occurrences reuse **exactly 10,886 tokens**, although the message-level divergence points differ (message 1 vs message 216) and the total prompts differ (230,138 vs 240,457). The Strata log's first progress report is **11,910 tokens in both cases** (= 10,886 cached + the first ~1,024-token processing batch). This establishes that **10,886 is a fixed prefix independent of message content** — the system common-parameter instruction plus tool-definition region that every request of this session shares — and that in **both** invalidations the provider's reuse of the **message region was zero**. The "identical reported prefill position" is therefore a consequence of the fixed prefix being the only reusable part, not a coincidence of divergence points.

**Established inconsistency (observability gap):** in occurrence 2 the engine's own prefix comparison reports **216 matching messages**, yet the provider reused only 10,886 tokens — far less than 216 messages' worth (~230k tokens). The engine does **not retain the actual transmitted wire bytes**, so this cannot be resolved from the available evidence. Two hypotheses remain open and neither is established:
1. **Provider-side cache invalidation / slot reassignment** between infer-…-488 and infer-…-568 (only ~13 s apart; infer-…-488 was fully cached moments earlier, which argues against simple eviction but does not exclude slot reassignment for a structurally new request).
2. **A wire-rendering difference inside the hash-matched messages** that `PrefixContinuityTracker`'s per-message hashing (role, content, toolName, toolArguments, toolCallId) does not capture, causing the token-level prefix to diverge earlier than the message-level comparison detects.

The engine-side cause (rebuild-vs-extension asymmetry + promotion) is established for both occurrences regardless; the *magnitude* of occurrence 2's limited reuse carries this unresolved provider-side/rendering component.

---

## 4. Refusal settlement path (traced)

Production path from capability validation to provider submission:

1. `bash.run` with a quoted regex containing `|` is classified as a prohibited pipeline and **refused before execution** (`INVALID_ARGUMENT`), committed as tool_result WAS 434 with `{"status":"refused","data":{}}`.
2. AgentLoop observes the committed result (`agent_loop.cpp` `processObservedRecords`, ~1188–1265): status `refused` is recognised; because the result was newly committed / dispatched by this instance, `deliveryNeeded_` is set.
3. `arrangeDelivery` (`agent_loop.cpp` ~1571) computes `eligibleUndeliveredResultIds()`; the refused result is an **undelivered required result**.
4. The incremental reconcile (revision 102) **excluded the refused result as `redundant_tool_result`** — its content is byte-identical to an earlier refusal already retained in the active context (WAS 41: the same "pipelines are not permitted…" message). `extend()`'s redundancy check (`session_context.cpp` ~1549–1575) has **no required-delivery protection for the result itself**, so the result is dropped while its invocation is retained by the essential-pair guard (~1596–1600) — orphaning the pair.
5. Delivery arrangement therefore finds a missing required result the active context does not carry → `requestConstruction` builds a **candidate** (revision 103, full rebuild, new lineage).
6. The candidate carries the required result → the **delivery-completeness promotion** (`agent_loop.cpp` ~1832–1863) calls `promoteCandidate` and **returns**, making the rebuilt candidate the active context for the next request.
7. The next request (infer-…-442) is arranged against the rebuilt active context and transmitted; the message list diverges at message 1 → cache invalidation.

**Comparison against other settlements:**
- *Successful execution / nonzero Bash exit / execution failure:* these settle through the same AgentLoop observation and delivery arrangement. They do **not** inherently trigger candidate promotion, because the settled result is normally carried by the incrementally reconciled active context (no missing required result). Promotion happens only when the active context **cannot carry a required undelivered result** — which the refusal reached because its result was excluded as a redundant duplicate.
- *Other pre-execution capability refusals:* a refusal whose message text is **unique** would be carried by the incremental reconcile and would **not** trigger promotion. This refusal triggered it specifically because its text duplicated an earlier refusal, making it "redundant" and thus excluded from the active context while remaining a delivery obligation.

**Key structural defect:** the delivery-completeness promotion path **does not consult `CompactionEvaluator`'s cache-preservation guard** (`session_context.cpp` ~1865: "measured prefix-cache reuse exists and no budget pressure is projected → retaining the active context preserves cache value"). Before occurrence 1, measured cache reuse was 231,611 tokens — exactly the condition under which compaction-driven promotion would be refused. The delivery-driven promotion bypasses that guard entirely and promotes a context whose rendering differs from the incremental active context.

---

## 5. Established cause and responsible subsystem

**Established cause (both occurrences):** `ContextBuilder::extend()` (incremental reconciliation) and `ContextBuilder::build()` (full rebuild) produce **different provider-facing message lists from the same authoritative records**, because:
- `extend()` never refreshes the TODO projection (TODO items stay at their last-build snapshot), while `build()` re-renders current TODOs; and
- `extend()` applies only `excludeRedundantToolResults`, while `build()` applies the full exclusion set including `consolidated_source_range`/supersession.

When a candidate built by `build()` is **promoted to active** (via the delivery-completeness path), the next provider-bound request carries the rebuilt rendering, which diverges from the previously transmitted incremental rendering, invalidating the provider's message-region cache. Only the fixed 10,886-token leading region is reused.

**Responsible subsystem:** the engine's **context-management subsystem** — specifically the `extend()`/`build()` rendering asymmetry in `session_context.cpp` combined with the **delivery-completeness promotion path** in `agent_loop.cpp` that promotes a rebuilt candidate without the cache-preservation guard. Strata (provider) is **not** established as responsible for occurrence 1; for occurrence 2 a provider-side/rendering component remains open (Section 3), but the engine-side cause stands independently.

The triggering refusal is a **symptom path**, not the root cause: the acknowledged quoted-regex pipeline-validation defect caused the refusal, and the refusal's duplicate text caused redundant exclusion, but the **prefix discontinuity** is produced by context construction and promotion, which would recur for any promotion.

---

## 6. Systematic or isolated

**Systematic.** Two occurrences in one session, reached by the same path (undelivered required result → candidate rebuild → delivery-completeness promotion → rendering divergence → cache invalidation). The defect lives in the interaction of incremental extension, full rebuild, and the promotion path, so it will recur on **every** candidate promotion whose rendering differs from the incremental active context — not only on refusals. Occurrence 2 (no refusal at all) confirms it is not refusal-specific.

---

## 7. Limitations in the available evidence

- **No retained wire bytes.** The engine records provider-reported usage and a message-hash prefix comparison, but not the actual serialized request. Therefore: (a) the exact composition of the 10,886 fixed prefix (system instruction vs tool definitions split) is inferred, not measured; (b) occurrence 2's limited reuse (10,886 despite 216 hash-matching messages) cannot be attributed between provider-side invalidation and an unhashed rendering difference.
- **Occurrence 2 trigger detail.** The exact record excluded from the incremental active context that made infer-…-488's result a missing required result is inferred from the revision/exclusion accounting and the delivery evidence (`deliveredToolResultIds [infer-…-488:tool:0]`), not from a logged exclusion event for that specific record.
- **TODO staleness (occurrence 1)** is established from the code path (`extend()` does not refresh TODOs) and the divergence at message 1, but the precise stale vs fresh TODO renderings were not captured as transmitted bytes.
- No reproduction was performed (scope restricts interruption of the live mission); recurrence is established from the two in-session occurrences and the code path.

---

## 8. Narrowly scoped proposed correction (not implemented)

Make candidate promotion preserve the provider-bound prefix unless an actual reconstruction is unavoidable:

1. **Rendering parity.** Align `ContextBuilder::extend()` with `ContextBuilder::build()` so both produce identical provider-facing contexts for the same records: refresh the TODO projection during incremental extension, and apply the same exclusion policies (or document and enforce that incremental extension never diverges from rebuild). This removes the root asymmetry.
2. **Guard the delivery-completeness promotion.** Before promoting a candidate solely to deliver an undelivered result, consult the cache-preservation condition (measured prefix-cache reuse with no budget pressure) and prefer an incremental extension that carries the required result over a wholesale replacement.
3. **Protect required results from redundant exclusion.** In `extend()`, do not exclude a tool result that is a required undelivered delivery, so the active context carries it and no promotion is needed.

Any of these, alone or combined, restores prefix continuity for tool settlement including refusal-before-execution.

---

## 9. Proposed regression tests (provider-bound prefix continuity)

1. **extend/build parity:** for a fixed record set and policy, assert `extend()` and `build()` yield identical `canonicalMessages()` (no message-list divergence), including TODO refresh and exclusion parity.
2. **TODO refresh:** after a TODO status change, assert incremental extension re-renders the TODO projection identically to a rebuild (message 1 stable).
3. **Required-result protection:** assert a refused/undelivered required tool result is retained by incremental extension and is not excluded as `redundant_tool_result`.
4. **Promotion prefix continuity:** simulate refusal → undelivered result → candidate promotion → next request, and assert `PrefixContinuityTracker` reports `prefixPreserved true`, `firstDivergence "none"`, and `commonPrefixMessages == previousMessages`.
5. **Guard respect:** assert delivery-completeness promotion is declined (or deferred to incremental extension) when measured cache reuse is high and no budget pressure exists.
6. **Wire-level prefix check (closes the observability gap):** retain the serialized request body (or its stable hash per message) so occurrence-2-style inconsistencies between message-hash prefix and provider cache reuse can be attributed definitively.

These tests verify that ordinary tool settlement — including refusal before execution — extends the active context while preserving the previously transmitted prefix, and that candidate construction/evaluation never invalidates provider prefix reuse unless an actual promotion occurs.

---

## 10. Disposition

Investigation complete. Documentation held **uncommitted** for operator acceptance. No production code changed; no corrections implemented. **await_operator.**

---

## 11. Git and specification trace of the delivery-completeness promotion path

### Introduction in Git history

The delivery-completeness promotion path was introduced by commit **`8b6f137`** (2026-12-28, Bart VandeBelt, *"Mission 11 delivery-liveness: context accounting, candidate lifecycle, inference deadline, and the native regression closeout"*) on branch **`fix/mission11-delivery-liveness`**. Its diff to `engine/src/agent_loop.cpp` adds exactly the machinery traced in Section 4:

- `eligibleUndeliveredResultIds()` — committed results not yet delivered, minus withheld/deleted dispositions;
- `contextManager_->requireDeliveryResults(...)` plus the `missingResultIds` set-difference in `arrangeDelivery`;
- the **promote-candidate block** (~1820–1886 in HEAD): when `missingResultIds` is non-empty and a non-stale candidate carries every required result, it calls `promoteCandidate` and returns; otherwise it requests a candidate construction.

Commit `40d73d1` (*"Complete context management, configurable selection and delivery lifecycle corrections"*) later refined context management; the promotion block persists in HEAD unchanged.

### Which requirement authorized it

Two specifications authorize the path, and they agree:

1. **`docs/native-engine/Mission_11_Context_Management_Assessment.md`**, "Immediate delivery integration" (held in the Mission 11 liveness work):
   - *"eligible undelivered tool invocation/result pairs are essential"*;
   - *"a candidate missing a required delivery relationship is invalid"*;
   - the production constraint *"Do not exclude a required delivery invocation/result pair."*
   - Its regression fixture describes the authorized mechanism: construct an active context which excludes an old result → observe the authoritative delivery obligation → **rebuild a delivery-protected candidate → promote it at a safe boundary** → send the missing tool result with its canonical call identity → settle exactly that obligation.

2. **`docs/bug-reports/mission-11-prefix-continuity-and-session-lifecycle.md`** names **"the missing-results path"** as one of exactly three safe promotion boundaries (alongside the Compaction Evaluator's ≥90%-pressure/zero-headroom decision and explicit operator promotion), and states evaluation never promotes.

So the authorizing requirement is **delivery liveness**: every eligible undelivered tool result must reach the provider with its canonical call identity, and unresolved delivery obligations must be protected as essential. Promotion at the missing-results boundary was authorized as the way to guarantee that when the active context cannot carry a required result.

### What defect it was intended to solve

**Delivery stalls / lost tool results.** The assessment records the original failure mode: *"ordinary redundancy rules could exclude an old invocation while its result remained or vice versa"* (lines 163–164), leaving committed results as **unresolved obligations that never reached the provider**. The delivery-liveness work made delivery pairs essential, validated outgoing inclusion (`missingResultIds`), and added the missing-results promotion path to rebuild a delivery-protected candidate and deliver the missing result. This is the same family as the earlier D1 finding in the prefix-continuity report (TODO reordering breaking the prefix) — both are about the incremental/rebuilt context disagreeing with what was transmitted.

### Is promoting a reconstructed context actually necessary?

**No — it is not necessary to satisfy the requirement.** The decisive code fact is an asymmetry between the two constructions:

- **`build()` (full rebuild)** marks required delivery pairs **essential** and never excludes them — `session_context.cpp` ~1048–1057: `requiredDelivery` (invocation id in `requiredDeliveryIds`, or result `parentId` in `requiredDeliveryIds`) ⇒ `ItemOrigin::Included`. So a full rebuild **always carries** every required undelivered result.
- **`extend()` (incremental maintenance)** does **not** apply that guard to the result itself. Its redundant-result exclusion (~1549–1575) has **no `requiredDeliveryIds` check**; only the *invocation* is protected by the essential-pair rule (~1596–1600). So the incremental active context **can exclude a required result** as `redundant_tool_result` even though it is a required delivery.

This is precisely what produced both occurrences: the refused result (occurrence 1, byte-identical to an earlier refusal) and infer-…-488's file.read result (occurrence 2) were excluded from the incrementally-extended active context, became undelivered required results, and forced a candidate rebuild + promotion.

Because `build()` already enforces "never exclude a required delivery pair," the requirement is satisfiable **without promotion**: if `extend()` enforced the same essential protection for required results, the active context would carry them, and ordinary append-only extension would deliver them while **preserving the transmitted prefix**. No reconstruction, no promotion, no cache invalidation.

Promotion of a reconstructed context is therefore only a **recovery mechanism** for the specific case where a required pair was *already* excluded from the active context — a case that incremental extension cannot undo (it only appends records beyond `coveredSeq`; an excluded result inside the covered range is not re-addable). That recovery is legitimate, but:

1. It exists **only because `extend()` fails to enforce the constraint `build()` enforces** — it masks an upstream exclusion defect rather than solving the requirement at its source.
2. It **need not invalidate the prefix**. The cache loss is a side effect of the promoted candidate rendering differently from the incrementally-extended active (TODO refresh + `consolidated_source_range`), combined with the promotion bypassing `CompactionEvaluator`'s cache-preservation guard. A prefix-preserving recovery (append the excluded required result back, or rebuild without diverging rendering) would satisfy the requirement and keep the cache.

### Effect on the proposed correction

This trace confirms the narrowly scoped correction in Section 8 addresses the requirement **at its source**: extending the essential-protection of required delivery pairs to incremental maintenance (`extend()`) removes the need to promote a reconstructed context for delivery, so ordinary tool settlement — including refusal-before-execution — delivers required results while preserving prefix continuity. The delivery-completeness promotion path was authorized and correctly intended (delivery liveness); the defect is that it fires whenever `extend()`'s guard-less redundancy check drops a required result, which is common in a long decomposition session, so promotion is not actually rare.

_(Trace added 2026-12-30 as a follow-up investigation; documentation remains held uncommitted for operator acceptance.)_

---

## 12. Correction implemented (Mission 11 integration mission)

### 12.1 The source correction

`ContextBuilder::extend()` applied its redundant-result exclusion with **no** required-delivery protection for the result itself, while the essential-pair rule protected only the invocation. `ContextBuilder::build()` marks a required delivery pair essential and never excludes it. That asymmetry is exactly the cause Sections 4 and 5 established.

`engine/src/session_context.cpp`, in the incremental redundant-result pass:

```cpp
if (!item.parentId.empty() && requiredDeliveryIds.count(item.parentId) != 0)
    continue;
```

Consequences, each against the required correction:

- An eligible undelivered result is **never** excluded because its content duplicates another result.
- Its canonical invocation is retained with it, so invocation/result correlation stays intact and the pair is never orphaned.
- The incrementally reconciled active context carries the newly settled obligation, so `arrangeDelivery` computes an empty `missingResultIds` and the delivery-completeness promotion is **not reached**. Routine tool settlement — including refusal-before-execution — delivers through ordinary incremental extension.
- The previously transmitted prefix and the context lineage are unchanged, so provider prefix-cache reuse survives.
- Operator-withheld and deleted dispositions, truthful delivery accounting and exactly-once settlement are unchanged: `eligibleUndeliveredResultIds()` still excludes withheld and deleted identities, and settlement still occurs only from a succeeded outcome's own delivery evidence.

### 12.2 What is deliberately not changed

- Incremental extension does **not** retroactively apply the complete candidate exclusion policy to previously transmitted messages. `extend()` still applies only `excludeRedundantToolResults`; `consolidated_source_range` and supersession remain full-reconstruction strategies. Retention decisions need not be identical between extension and reconstruction — the shared rules that must be consistent are the essential-delivery rules.
- The TODO-rendering asymmetry of occurrence 1 is left as it stands: it is a rendering difference between extension and reconstruction, not an essential-delivery defect, and this correction removes the promotion that made it reachable.
- The delivery-completeness promotion path introduced by `8b6f137` is preserved as the authorized recovery mechanism for a genuinely missing historical delivery obligation. It is no longer reached on routine settlement.

### 12.3 Historical recovery necessity (established, documented)

A required pair excluded **inside** the covered range cannot be re-added by incremental extension: `extend()` only appends records beyond `coveredSeq`. A prefix-preserving append is also not permitted by the provider's message protocol — a tool-role message must follow the assistant message carrying its `tool_call`, so appending the missing result at the tail would be an invalid request. Reconstruction is therefore genuinely necessary for that specific case, and it is now rare: reached only when a required pair was already excluded before this correction, never on routine settlement. Missing-result recovery is not an unrestricted alternative compaction mechanism.

### 12.4 Verification

New regression `selection-required-result-never-excluded-as-redundant` (`engine/tests/context_selection_test.cpp`, CTest entry over the real `ContextBuilder::build`/`extend` over committed record evidence):

- an eligible undelivered result whose content byte-duplicates a retained result is retained by incremental extension;
- its canonical invocation is retained with it;
- the obligation pair is never excluded, so no reconstruction is required to deliver it;
- the previously transmitted prefix is preserved item-for-item and the lineage is unchanged;
- a duplicate result carrying **no** delivery obligation is still excluded as `redundant_tool_result`, so the existing redundancy strategy is preserved.

Existing coverage retained unchanged and passing: `incremental-maintenance-applies-exclusions`, `selection-outstanding-delivery-obligations-preserved`, `selection-correlation-integrity`, `prefix-continuity-tool-cycle`, `prefix-continuity-comparison`, `prefix-continuity-tracker`, `agent-loop-excluded-result-blocks-delivery`, `agent-loop-failed-reconstruction-block`, `agent-loop-durable-withholding`, `agent-loop-recovery-pagination-settlement`.

### 12.5 Stage 3 — the remaining recovery and delivery-liveness defect

`agent-loop-protected-context-recovers-delivery` (CTest #335) did **not** resolve from the Section 12.1 correction. Its actual failure was established by instrumenting the precondition, which reported:

```text
blockingReason=delivery is blocked because no valid projection includes every eligible undelivered
              tool result;
contextFailure=essential information alone (2139 estimated tokens) exceeds the effective content
              ceiling (1660 tokens) once the request overhead and provider calibration are
              accounted for
```

The delivery obligation was established correctly; the defect was that a delivery-protected candidate **could not be built**, so the obligation could never be discharged and delivery stalled permanently. `ContextBuilder::build()` treated ordinary recent interaction inside the window as indispensable for the fit gate, so it crowded out the required delivery and failed the whole reconstruction.

Correction (`engine/src/session_context.cpp`, `ContextBuilder::build`): the fit gate now applies to **indispensable** information only — synthetic projections, the operator's latest direction, unresolved invocations, committed provider-rejection records and required delivery obligations. Ordinary recent interaction inside the window remains essential for exclusion classification but is included newest-first while it fits and yields its room when the ceiling is reached; a yielded exclusion never orphans a tool pair (its correlated partner yields with it unless that partner is itself indispensable). This matches the indispensable notion `ContextBuilder::extend()` already applies.

- Genuinely undelivered results are distinguished from already delivered ones: `requiredDeliveryIds` comes from `eligibleUndeliveredResultIds()`, which excludes settled, withheld and deleted identities.
- No duplicate execution or duplicate delivery is introduced; settlement remains exactly once from the outcome's own evidence.
- Unrestricted historical replay is not reinstated.
- Stop, Pause, Resume and Cancel semantics are unchanged.

The regression's scenario and assertions are preserved. Its failed precondition now produces a meaningful diagnostic instead of undefined behaviour: the delivery state is reported before the requirement is evaluated and the request-body inspection is guarded, so an unarranged request never reaches an unguarded `.front()`.

Verified: `agent-loop-protected-context-recovers-delivery` passes (0.35 s, previously a 60.4 s subprocess abort), and `agent-loop-external-capability-presentation` (#330 at the baseline revision) remains fixed.

### 12.6 Disposition

The correction and its regression are held **uncommitted** for operator acceptance. The complete native regression suite reports **468 entries, 100% passed, 0 failed, exit 0** at Git revision `b224f0e` plus the held working-tree changes; the web regression entries (14) are included in that suite and pass. No push was performed and `main` was not merged.
