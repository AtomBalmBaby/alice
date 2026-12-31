# Part 01 — Classic Organization and Signal Theme Foundation

**Mission:** 13 · **Status:** Not started (planned) · **Depends on:** none (baseline `b396588`)

## 1. Identity and goal

Organize the existing Classic widget family mechanically under a named base theme using the
project's actual frontend conventions, preserving its appearance and behavior exactly, and
establish the minimal reusable seams for theme families and widget/page presentation selection
that Signal (Part 02+) will use. Expected observable result: the current interface renders and
behaves identically, while a documented registration/selection mechanism exists and Classic is
observable as the fallback.

## 2. Entry criteria and dependency evidence

- Revision `main` @ `b396588fe2451ced80e860887eadfc42b22a1fa6`, clean working tree (verify, do
  not assume).
- Baseline must pass: native build (`cmake -S engine -B engine/build`, `cmake --build
  engine/build`), `ctest --test-dir engine/build` 475/475, `node --test
  engine/web/tests/*.mjs` 177/177 (measured 2026-12-31; re-verify at entry).
- Known limitation: no theme registry exists today (widgets are hard-wired script tags in
  `engine/web/index.html` and `app.widgets` assignments in `boot()` of `engine/web/js/app.js`).

## 3. Authority and scope

- Authority: `Signal_Integrity_Design.md` §3 (theme families, selection/coexistence),
  `DESIGN-PRINCIPLES.md` §12 (themeable interface, no business logic in theme code),
  `ARCHITECTURE.md` §4.7 (clients and themes), `Stage_Handoff_Contract.md`.
- Authorized: stylesheet scoping, CSS-variable theme tokens, a small widget-registration and
  page-default presentation-selection seam, mechanical grouping of Classic widgets under the
  base theme name.
- Excluded: visual redesign of Classic; renaming public engine operations; changing widget
  semantics; deleting the old composer; broad formatting churn; any engine-side change.
- Compatibility guarantee: persisted localStorage layouts (`alice-web-layout`,
  `alice-web-selected-session`) and all Classic widget behavior remain unchanged.

## 4. Concrete implementation steps

1. Introduce `engine/web/css/theme-classic.css` (or scoped sections within `style.css`) defining
   the Classic token set from current colors; Signal tokens are added in Part 02, not here.
   Use scoped CSS custom properties per theme family; no arbitrary color literals duplicated
   across widget code.
2. Add a minimal widget-registration seam: a documented registry mapping widget names to
   presentation/theme defaults and to page composition, replacing the implicit hard-wiring in
   `index.html`/`boot()` without changing load order semantics or the `app.widgets` contract
   other widgets depend on. Keep it small — no generic framework (Design §2: "Do not force
   implementation abstractions before they have a real use").
3. Document page-level default theme selection and per-widget-instance selection, with
   Classic as observable fallback when a Signal implementation is missing.
4. Keep `composer.js`, `conversation.js` and all other Classic widgets functionally identical.

## 5. Verification and acceptance

- Commands: native build; `ctest --test-dir engine/build` (475 baseline); `node --test
  engine/web/tests/*.mjs` (177 baseline) — all must still pass unchanged.
- New targeted tests: theme-registration/selection behavior; Classic fallback observability;
  persisted-layout compatibility (existing `app.js` localStorage keys untouched).
- Visual: before/after screenshots of Classic panels at representative widths; identical
  appearance required.
- Exit condition: registration seam exists and documented; Classic identical; suites green.
  Stop after exit; do not begin Signal widgets here.

## 6. Handoff

```markdown
## Part 01 — Handoff

### Identity and disposition
- Part ID/title: 01 — Classic Organization and Signal Theme Foundation
- Status: [Not started / In progress / Blocked / Implemented, verification pending / Verified / Accepted / Deferred]
- Session ID / associated TODO IDs:
- Date/time and agent/provider (if useful):
- Entry Git branch / revision:
- Exit Git branch / revision:
- Working tree: [clean / intended modified and untracked paths]
- Commit/tag identities (only if actually created and authorized):
- Scope completed / scope not completed:

### Implementation evidence
- Changed files and key symbols (include why):
- Authoritative operations/events/data structures used or changed:
- Integration / backward-compatibility details:
- Tests added/updated and exact test identities:
- Manual observations, screenshots, or evidence references:
- Design decisions taken; assumptions and deviations from accepted authority:
- Changes not undertaken / other unrelated work preserved:

### Verification record (actual, not planned)
| Command or procedure | Revision / environment | Exit | Pass | Fail | Skip / not run | Evidence / result |
|---|---|---:|---:|---:|---:|---|
| Baseline | | | | | | |
| Build | | | | | | |
| Targeted regression | | | | | | |
| Full native suite (when required) | | | | | | |
| Full web suite (when required) | | | | | | |
| Live UI / engine acceptance (when required) | | | | | | |

- Failing test names, failure observations and classification:
- If baseline-related: exact baseline comparison and evidence (not a guess):
- If interrupted/hung: elapsed, process/test identity, observed state, evidence, disposition:
- Not run / incomplete / blocked: why, and exact action to finish:
- Known limitations and open operator decisions:
- Final diff and scope review:

### Continuation instructions
- Next part ID and document:
- Preconditions proven / remaining:
- Exact next action or blocker:
- Minimal source paths and symbols to inspect next:
- What is already established and must not be repeated:
- Uncommitted changes or artifacts the next session must retain:
- Outstanding TODOs and evidence links:
- Operator acceptance required? If yes, for what specifically?
```