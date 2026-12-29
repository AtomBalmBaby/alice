# Mission 11 — Current Source Replacement: Design Proposal

**Date:** 2026-12-29
**Status:** Proposal only. **No automatic refresh is implemented.** Automatic
refresh is held for operator acceptance of its semantics.
**Design authority reviewed before proposing:**
`docs/Moriarty_Context_Management_and_Evidence_Reuse_Design.md` §§1, 3, 4, 6,
6.1, and `docs/native-engine/Mission_11_Context_Management_Assessment.md`.
**Evidence base:** the live exhausted Mission 11 session
`session-1798435201031-dfpcgd` (7,123 committed records), measured through
`engine_context_benchmark` over a read-only copy of the live database.

---

## 1. The problem this proposal addresses

The benchmark establishes the accumulated-source cost precisely:

| Quantity | Measured value |
|---|---|
| Source acquisitions in the unfiltered baseline | 1,170 |
| Canonical source identities among them | 18 |
| Covered source lines across all acquisitions | 40,052 |
| Distinct observed source fingerprints | 55 |
| Estimated tokens of the unfiltered baseline | 1,043,958 |

1,170 acquisitions covering 18 source identities and 40,052 lines is the
accumulation the operator's requirement targets: **replace accumulated historical
source observations with a single authoritative current snapshot where
appropriate.**

The existing `replace-superseded` retention mode already excludes earlier-version
acquisitions, but it does **not** produce a current snapshot. It only removes
history. That is deliberate and must stay deliberate: design §6.1 makes
current-source resolution an **explicit, authorized model request**, and an
automatic projector-side refresh would violate Rule 3 (never leak a replacement
fingerprint through invalidation) and §6.1 invariant 8 (a lookup must not be used
to bypass mutation authorization guards).

## 2. What is explicitly out of scope

- **No independent filesystem reader.** The engine must not introduce a second
  path to source content. All current-source acquisition goes through the
  existing native file capability (`file.read`) and its committed evidence.
- **No secondary evidence store.** No parallel snapshot cache, no derived byte
  store, no second authoritative representation. Existing WAS records and the
  unified project database remain the only evidence authority.
- **No automatic refresh.** Nothing refreshes source knowledge without an
  explicit, authorized request.
- **No deletion or rewriting of authoritative history.** Rule 1 and Rule 2: a
  projection never deletes an observation or rewrites the transcript.

## 3. Proposed semantics

### 3.1 The replacement unit

A **source snapshot reference** replaces accumulated acquisitions for one
canonical source identity when all of the following hold:

1. The identity has at least one acquisition whose observed original fingerprint
   is established (not absent).
2. Every earlier acquisition of that identity carries an **older or equal**
   fingerprint than the newest one — i.e. the newest acquisition describes the
   most recent observed version.
3. The union of the retained ranges of the retained acquisitions is contiguous or
   the replacement is explicitly requested for the whole identity.

The replacement produces **one reference item**, not one byte blob:

- canonical source identity,
- the observation identity of the newest acquisition,
- its observed original fingerprint,
- the covered line range,
- an explicit statement that it is a **reference to authoritative evidence**, not
  a re-transmission of stored content.

Design §3 requires exactly this shape: a compact reference to the real stored
observation with original operation status, delivered coverage and retained
coverage, and **only supported** recovery tool calls. §4.4 forbids sending the
retained blob and its summary together.

### 3.2 Currentness classification

Each retained source item carries a validity class, computed and never assumed:

- `current` — the acquisition's observed fingerprint still matches the source.
- `stale` — the source version changed after the acquisition.
- `unknown` — insufficient or inaccessible evidence to determine. Unknown is
  never silently inferred as current (Rule 4).
- `historical` — an old snapshot that happened; factual as history, not current.

Design §6 already defines these five classes; the proposal reuses them unchanged.

### 3.3 What replacement does and does not do

**Does:**
- Reduce accumulated duplicate and overlapping source history to one reference per
  identity, reported with its own coverage and provenance.
- Label every retained acquisition truthful about currentness.
- Keep excluded information queryable through the database with its category and
  reason provenance.

**Does not:**
- Fetch a new fingerprint. A new fingerprint requires a new authorized read.
- Disclose a replacement fingerprint in any invalidation or projection notice.
- Treat a stale snapshot as current, in any mode.
- Infer currentness from hash coincidence. Two files with identical content are
  not the same source (design §6.1 invariant 1 and the adversarial test list).

## 4. The authorized refresh mechanism (proposed, not implemented)

The mechanism reuses infrastructure that already exists and introduces nothing
new.

### 4.1 Trigger

Refresh is requested **explicitly and only**:

- by the model, through a read-only operation accepting an **old observation
  identity** or a legacy original fingerprint with enough source and project scope
  to disambiguate — design §6.1's `resolve_current_evidence`; or
- by the operator, through the existing engine-facing session interface.

There is no timer, no background probe, no automatic trigger on source change.

### 4.2 Acquisition path

1. Follow the recorded source identity/path, the workspace root and any verified
   rename relationship to locate the successor. Do **not** find any current file
   with a matching old hash and treat it as the same source.
2. Verify existence, active permission scope, disk-versus-unsaved-buffer source
   selection, current content and fingerprint at lookup time.
3. If a verified, authorized observation of the current content already exists,
   return its observation identity and fingerprint without repeating a read
   (§6.1 invariant 4).
4. Otherwise perform an authorized, explicit fresh read **through the existing
   native file capability** and store it before returning a fresh fingerprint.
5. Persist the fresh observation with provenance linking
   `supersedes_observation_id` to the old item, keeping histories and timestamps
   intact.

### 4.3 Response states (sparse but truthful)

- `current` — verified observation identity and content hash.
- `deleted` / `no_current_version` — neither identity nor hash.
- `ambiguous` — bounded authorized candidates; no invented replacement.
- `not_found` / `history_unavailable` — the old observation is missing or evicted.
- `permission_denied` — no restricted candidate names disclosed.
- `not_applicable` — the output has no single current successor (transient
  commands, diagnostics, test runs, multi-file searches).

### 4.4 Interaction with the projector

An invalidation notice may carry the observation identity, the **original obsolete**
hash and `reason: "source_modified"`. It may never carry a new hash or new
content (Rule 3, §6 wire rule). A stale source is therefore represented by a
compact **historical** reference when its content no longer fits, and the model
obtains a current fingerprint only through the explicit request above.

### 4.5 Guardrails requiring operator acceptance

These are the decisions I am **not** making unilaterally:

1. **Whether the projector may replace an accumulated acquisition set with a
   reference at all**, versus only excluding superseded acquisitions. Replacement
   changes what the provider sees, so it is a projection decision with cache
   consequences.
2. **Whether a reference item is acceptable to the provider as a substitute for
   content.** A compact reference is not source content; if the model needs the
   bytes, a read is required. Accepting a reference silently where the model
   needed content would be dishonest delivery.
3. **Cache consequence.** Measured evidence: every excluding policy preserved
   only **5 messages / 607 estimated tokens** of the provider-facing prefix,
   because excluding anything early in history breaks the prefix from that point.
   Replacement therefore has a real prefix-cache cost, and the operator must
   accept that trade explicitly rather than have it discovered later.
4. **Authorization independence.** Neither hash matching nor possession of an
   observation identity conveys read/write permission (Rule 7). Refresh must not
   weaken mutation guards.

## 5. Why this is not implemented now

- Design §6.1 lists it as a **required model-visible capability** with ten
  invariants and its own test matrix. Implementing it half-way would create a
  refresh path whose semantics the operator has not accepted.
- The benchmark shows the dominant saving comes from **exclusion**, not from
  replacement: the unfiltered baseline's 1,043,958 estimated tokens fall to
  591,740 with the implemented composable strategies, a saving of 452,218
  estimated tokens (43.3%) with no refresh mechanism involved.
- Introducing refresh before acceptance would risk exactly the failure the design
  warns about: presenting historical source as current, or leaking a replacement
  fingerprint through a notice.

## 6. Recommended acceptance sequence

1. Accept or reject §4.5 decisions 1–4.
2. If accepted, implement `resolve_current_evidence` as a read-only operation
   with the §4.3 states and the §6.1 test matrix, reusing the native file
   capability and the unified database only.
3. Then, and only then, allow the projector's replacement unit (§3.1) to compose
   from resolved current references, keeping every retained acquisition truthful
   about currentness.
4. Re-measure with `engine_context_benchmark` on the same session and compare
   against the recorded baseline in §1.

## 7. Limitations stated rather than accommodated

- All consumption figures in this proposal are **estimates** (characters/3.5),
  never measured token counts.
- The `replace-superseded` mode and the composable
  `excludeHistoricalSourceSnapshots` strategy currently coincide in effect,
  because the historical-snapshot branch is evaluated before the mode-specific
  branches. On the live session both produced 605,278 estimated tokens. This
  overlap is reported, not silently resolved.
- Prefix preservation is low for every excluding policy (5 messages measured).
  Prefix continuity is preserved by **incremental** maintenance, which appends
  only; it is not preserved by an excluding full reconstruction.
- No scheduling-delay or persistence cost is measured here: this benchmark
  measures retrieval (39 ms) and the deterministic build (2,630–3,013 ms) and
  commits no projection.