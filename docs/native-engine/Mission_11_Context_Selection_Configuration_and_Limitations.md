# Mission 11 — Context Selection Configuration and Limitations

**Date:** 2026-12-29
**Authority:** `docs/Moriarty_Context_Management_and_Evidence_Reuse_Design.md`
§§0, 1, 6, 6.1, 8 and `docs/native-engine/Mission_11_Context_Management_Assessment.md`.

This documents the supported `alice.json` configuration for context selection,
the engine-facing controls, and every remaining limitation. Nothing here is a
claim of behaviour that has not been observed.

---

## 1. Supported `alice.json` configuration

The engine-wide configuration is `~/.alice/alice.json` by default. Precedence is
unchanged: explicit command-line arguments, then the engine configuration file,
then the compiled defaults. An absent setting takes the documented default and
the absence stands; a present value outside its documented bound is **rejected
with an actionable diagnostic and the engine exits with failure** — it is never
silently substituted.

### `context.selection` — the engine-owned selection policy

| Key | Type | Default | Meaning |
|---|---|---|---|
| `sourceRetentionMode` | string | `consolidate-overlapping` | The mutually exclusive source retention mode. Must be one of the four documented modes; anything else is rejected. |
| `recentInteractionRecords` | integer | `12` | The recent interaction window always retained as relevant recent interaction. Must retain at least one record. |
| `excludeSupersededFileReads` | boolean | `true` | Range-aware superseded source-read exclusion. |
| `excludeRedundantToolResults` | boolean | `true` | Duplicate tool-result exclusion by content fingerprint. |
| `excludeRepeatedDirectoryListings` | boolean | `true` | Repeated directory-listing exclusion. |
| `excludeObsoleteDiagnostics` | boolean | `true` | Obsolete diagnostic exclusion. |
| `excludeSettledHistoricalReasoning` | boolean | `true` | Settled historical reasoning exclusion. |
| `excludeHistoricalSourceSnapshots` | boolean | `true` | Exclusion of acquisitions observing an earlier source version. |
| `excludeConsolidatedSourceRanges` | boolean | `true` | Overlapping-range consolidation exclusion. |
| `promotionPressurePercent` | integer | `90` | Utilization percentage of the effective ceiling at which replacing the active context counts as budget pressure. Must be within 0..100. |
| `promotionChurnBound` | integer | `3` | Recent promotions beyond which a small benefit does not justify invalidating caches again. Must not be negative. |

### `context.candidateEvaluation`

| Key | Type | Default | Meaning |
|---|---|---|---|
| `enabled` | boolean | `true` | Automatic candidate evaluation. |
| `evaluationThresholdPercent` | integer | `60` | Utilization percentage at which a candidate is evaluated. Must be within 0..100. |

### Composability and mutual exclusion

- The seven `exclude*` switches are **independently composable**. Each decides its
  own exclusion; an item belongs to exactly one exclusion category, so per-strategy
  accounting is never double-counted.
- `sourceRetentionMode` is **mutually exclusive**: exactly one mode applies. Its
  semantics are the ones documented in `engine_settings.h` and in the benchmark
  report below.

---

## 2. Source retention modes — precise semantics and limitations

### `retain-historical`
Retains every historical source acquisition exactly as committed and applies no
supersession exclusion. Every retained acquisition is labelled historical; none is
ever presented as current source.

**Limitation:** this mode cannot reduce accumulated source history, so it is the
control group rather than an optimization.

### `retain-oldest`
Retains the **oldest** acquisition of each canonical source identity and excludes a
later acquisition whose retained range overlaps it.

**Limitation:** the retained oldest snapshot may describe an older source version,
so it is labelled historical and never presented as current. Range coverage of the
retained set can therefore be incomplete relative to the source.

### `consolidate-overlapping` (default)
Retains the smallest set of retained ranges whose union covers the same source
lines: an acquisition whose retained range is fully covered by another retained
acquisition of the same canonical identity is excluded **without duplicate bytes**.
The original records remain unchanged. This is the design-sanctioned consolidation
mechanism (§1: immutable derived references, no duplicate bytes).

**Limitation:** coverage is only asserted when **both** acquisitions state an
established range. When one states a range and the other does not, coverage is
undetermined and supersession is **never asserted**, so the earlier read is
retained rather than silently dropped.

### `replace-superseded`
Retains only acquisitions observing the latest observed source version of a
canonical identity and excludes earlier-version acquisitions as historical
snapshots.

**Limitation:** it **never resolves the current source itself**. Source resolution
remains an explicit, authorized model request (§6.1). No automatic refresh exists
and none is claimed. See
`docs/native-engine/Mission_11_Current_Source_Replacement_Proposal.md`.

**Observed overlap:** the composable `excludeHistoricalSourceSnapshots` strategy
is evaluated before the mode-specific branches, so on the live session
`replace-superseded` and `retain-historical` produced identical results
(605,278 estimated tokens). This overlap is reported, not silently resolved.

### Currentness is never fabricated
- An acquisition that reports no fingerprint reports none. An unobserved fingerprint
  never implies a source-version change.
- No exclusion reason discloses a replacement fingerprint. A new fingerprint
  requires a new authorized read (Rule 3, §6 wire rule).
- A superseded or historical acquisition is excluded with its category and reason;
  excluded information remains queryable through the database.

---

## 3. Engine-facing controls

Verified through the actual capability interface (`NativeSessionCapability::invoke`),
not through JavaScript syntax checking, by the five `policy-interface-*` CTest
entries:

| Operation | Behaviour |
|---|---|
| `session.context` | Reports `selectionPolicy`: configured, active and candidate policy identities, the candidate retention mode, whether an experimental candidate policy is established, per-strategy exclusions with estimated savings for both projections, and the phased construction cost of both. |
| `session.context.policy` | Absence reports the current policy. Presence sets the **experimental candidate policy only**. Reports `activeProjectionAltered:false` and `promoted:false`. With `recalculate:true` it requests candidate recalculation. An unusable retention mode is **refused with its real reason**. |

The widget (`engine/web/js/widgets/context.js`) offers the four modes as a dropdown,
one checkbox per composable strategy, and a recalculation control. It presents only
what the engine reports; it computes no accounting. Promotion remains exclusively
the press-and-hold candidate chart control.

---

## 4. Live-session benchmark results (session-1798435201031-dfpcgd)

Measured through `engine/tests/context_selection_benchmark.cpp` over a **read-only
copy** of the live database: 7,123 records, 5 TODOs, 0 handoffs. Retrieval measured
**39 ms**. Nothing was promoted and no projection was committed.

Persisted active projection, revision 2617: **754,149** estimated tokens over
**2,907** items; persisted `construction_ms` **2,646**.

Unfiltered baseline over identical evidence: **1,043,958** estimated tokens over
**4,799** items; build **2,630 ms**; 314 records excluded by `budget_ceiling`
(169,013 tokens); **1,170** source acquisitions across **18** canonical identities,
**40,052** covered source lines, **1,162** acquisitions carrying an observed
fingerprint with **55** distinct fingerprints.

| Policy | Candidate est. tokens | Items | Reduction vs active | Build |
|---|---|---|---|---|
| baseline (no strategies) | 1,043,958 | 4,799 | −289,809 (−38.4%) | 2,630 ms |
| `retain-historical` | 605,278 | 2,829 | 148,871 (19.7%) | 2,845 ms |
| `retain-oldest` | 581,243 | 2,697 | 172,906 (22.9%) | 2,948 ms |
| `consolidate-overlapping` | 591,740 | 2,739 | 162,409 (21.5%) | 2,986 ms |
| `replace-superseded` | 605,278 | 2,829 | 148,871 (19.7%) | 3,013 ms |
| duplicates only | 921,717 | 3,469 | −167,568 (−22.2%) | 3,005 ms |
| source strategies only | 592,535 | 2,753 | 161,614 (21.4%) | 2,932 ms |
| all strategies | 591,740 | 2,739 | 162,409 (21.5%) | 2,961 ms |

**Combined saving without double counting:** the unfiltered baseline's 1,043,958
falls to 591,740 with all strategies enabled — **452,218 estimated tokens (43.3%)**.
Every policy's per-strategy accounting summed exactly to its excluded total, so no
combination double-counted.

**Prefix-cache preservation:** every excluding policy preserved only **5 messages /
607 estimated tokens** of the provider-facing prefix, because excluding anything
early in history breaks the prefix from that point. **Source exclusion and
prefix-cache preservation are in tension.** Prefix continuity is preserved by
*incremental* maintenance, which appends only; it is not preserved by an excluding
full reconstruction.

---

## 5. Remaining limitations

1. **All consumption figures are estimates** (characters/3.5), never measured token
   counts. Provider-calibrated display is a proportionally normalized projection of
   a provider measurement, and calibrated category counts are distribution estimates.
2. **`replace-superseded` and `excludeHistoricalSourceSnapshots` overlap** in effect
   (observed identical results). Reported, not resolved.
3. **Prefix tension.** Excluding early history breaks the provider prefix. Measured
   preservation was 5 messages for every excluding policy.
4. **The benchmark does not measure scheduling delay or projection persistence.**
   It measures retrieval and the deterministic build and commits no projection.
5. **Automatic current-source refresh is not implemented.** It is a proposal held
   for operator acceptance; the design makes resolution an explicit, authorized
   model request.
6. **Committed-change identity depends on producer declaration.** SQLite's update
   hook reports no column values, so `ChangeNotification` carries session identity
   and record kind only when the submitting producer declares them. An operation
   committing several record kinds of one category (an inference completion commits
   a response, its invocations, its thinking and its outcome event together) cannot
   declare a single kind, so the kind stays unestablished and invalidation is
   conservative. An operation declaring no identity produces an unattributable
   indication, which invalidates every candidate conservatively. Attribution is
   never inferred.
7. **Forced summarization is not implemented**, by design: the design is explicit
   that forced summarization and arbitrary limits are not substitutes for proper
   context selection.
8. **Authoritative WAS is never modified.** No projection deletes an observation or
   rewrites the transcript; excluded information keeps its category and reason
   provenance and remains queryable through the database.