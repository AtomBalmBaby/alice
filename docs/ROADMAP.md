# Roadmap and backlog

**Date:** 2026-12-29 (backlog extended 2027-01-01)

This is the backlog of outstanding work. It records what remains outstanding and
what has been accepted. Nothing here is a claim of completed behaviour.

---

## Outstanding — held for operator acceptance

### 1. Current-source replacement (automatic refresh)

**Document:** `docs/native-engine/Mission_11_Current_Source_Replacement_Proposal.md`
**Status:** proposal only. **No automatic refresh is implemented.**

Replaces accumulated historical source observations with a single authoritative
current snapshot where appropriate, through the existing native file capability and
the existing evidence infrastructure — no independent filesystem reader and no
secondary evidence store.

Automatic refresh remains **held for operator acceptance** of its semantics. The
proposal names four decisions that must not be made unilaterally (§4.5), including
whether the projector may replace an accumulated acquisition set with a reference at
all, and whether a compact reference is acceptable where the model needed content.

It respects the design's explicit source-resolution boundary: resolution remains an
explicit, authorized model request (design §6.1), and no exclusion reason ever
discloses a replacement fingerprint.

### 2. Known context-optimization limitations

**Document:** `docs/native-engine/Mission_11_Context_Selection_Configuration_and_Limitations.md` (§5)

Outstanding and unresolved by design or by measurement:

1. All consumption figures are **estimates** (characters/3.5), never measured token
   counts.
2. `replace-superseded` and the composable `excludeHistoricalSourceSnapshots`
   **coincide in effect** — measured identical results on the live session, because
   the historical-snapshot branch is evaluated before the mode-specific branches.
   Reported, not silently resolved.
3. **Prefix tension.** Excluding anything early in history breaks the provider-facing
   prefix; measured preservation was 5 messages / 607 estimated tokens for every
   excluding policy. Prefix continuity survives only under incremental append-only
   maintenance, not under an excluding full reconstruction.
4. The benchmark measures retrieval and the deterministic build only; scheduling
   delay and projection persistence are not part of it.
5. **Forced summarization is not implemented**, by design.
6. Committed-change identity depends on producer declaration. A transaction
   committing several record kinds of one category cannot declare a single kind, so
   the kind stays unestablished and invalidation is conservative. Attribution is
   never inferred.

### 3. Mission Commander disposition supersession — residual timing window

**Document:** `docs/bug-reports/2027-01-01-mission-commander-disposition-continuation.md` (§8, item 3)
**Status:** correction implemented and verified (478/478 native); this residual window is
**outstanding and unresolved**.

The correction gates disposition supersession on an actual advancement of the loop's
operator Resume count, applies it exactly once per genuine Resume, and bounds it at the
superseded disposition's own committed sequence rather than the instance's later observation
position. A replayed earlier operator direction no longer lowers a watermark established by
a later authorized action. An accepted `await_operator` disposition therefore remains
authoritative until a new authorized operator action supersedes it, and Auto-continue does
not override it.

**What remains.** A disposition committed between the operator's Resume and the commander's
next observation of it is **not** superseded. The boundary is the observation of the operator
action, not its exact instant. This errs conservatively — it never silently removes an
authoritative disposition — but the window is real and bounded by nothing other than the
observation interval.

Closing it requires the Resume's own instant to be carried authoritatively to the commander
and compared against the disposition's committed origin. That changes what the durable
`disposition_superseded_seq` watermark means and is a further design decision for the
operator; it was deliberately not made with this correction.

Also outstanding, recorded rather than claimed as covered: regression scenarios 9
(duplicate `disposition-superseded` delivery) and 10 (Auto-continue on/off matrix across
every disposition state) were **not** added as dedicated checks. The Auto-continue matrix is
exercised by existing checks and duplicate-notification coalescing by the existing
corrective-intervention checks, but no check is dedicated to either.
---

## Accepted on this branch

- Mission 11 context-management implementation stages 1–6, including the
  engine-owned selection policy configuration, the engine-facing policy controls and
  the live-session benchmark.
- The notification-contract extension carrying committed-change session identity and
  record kind, with TODO-driven invalidation wired through the production path.
- The Mission Commander recursive mutex acquisition hang, documented in
  `docs/bug-reports/2026-12-29-mission-11-mission-commander-recursive-mutex-hang.md`
  and causally regression-verified.

Operator acceptance was granted for the complete `fix/mission11-delivery-liveness`
branch. It was **not merged into `main`**, and no further mission was begun.