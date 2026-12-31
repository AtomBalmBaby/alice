# Part 02 — Signal Composer Geometry and Safe Markdown Entry

**Mission:** 13 · **Status:** Not started (planned) · **Depends on:** Part 01 · **Operator decisions:** D1, D2

## 1. Identity and goal

Implement the approved Signal mission composer widget geometry with a safe editable/rendered
Markdown entry area, reusing the existing `session.agent.submit` contract. Expected observable
result: the composer matches the approved screenshot anatomy (chip rail across the top, single
borderless-internally Markdown entry sized by the widget, vertical camera/mic/send icon rail at
the right, footer with Agent before Provider/online and compact Model, thin subtle context
meter — meter itself is Part 03), submits through the real operation, and displays formatted
Markdown without altering the operator's source.

## 2. Entry criteria and dependency evidence

- Part 01 handoff verified against current repository (theme foundation and registration seam
  exist; Classic intact).
- Baseline suites green at the entry revision.
- **D1 resolved:** the approved screenshot identified (planning assumption:
  `docs/signal_integrity/composer_widget_mockup.png`; no `signal-composer.png` exists — recorded
  in the master plan, operator confirms).
- **D2 resolved:** bounded safe-Markdown approach approved. Repository evidence: **no Markdown
  rendering facility exists** in `engine/web/js` or `engine/src` (searched; 0 matches). The
  smallest appropriate addition is a small local renderer/sanitizer module (no remote
  dependency), escaping untrusted content and denying unsafe script/HTML execution.

## 3. Authority and scope

- Authority: `Signal_Composer_Specification.md` §1–§2 (anatomy, Markdown),
  `Signal_Integrity_Design.md` §3.2 (Signal palette/tokens), approved screenshot (appearance).
- Relevant existing paths/symbols: `engine/web/js/widgets/composer.js` (current Classic
  composer: textarea, Submit button, Ctrl+Enter, `session.agent.submit` with
  `sessionId/content/provider/model`), `engine/web/index.html` panel wiring, `engine/web/css/style.css`.
- Authorized: new Signal composer widget implementation registered through the Part 01 seam;
  Markdown rendering module; tooltip on the Send icon for Ctrl+Enter (not permanent text).
- Excluded: attachment lifecycle (Part 04), context meter data (Part 03), motion (Part 05),
  any engine-side change, deleting the Classic composer, mockup sample data hardcoding.
- Compatibility: Classic composer remains available and unchanged; mixed-theme pages work.

## 4. Concrete implementation steps

1. Signal theme tokens from `Signal_Integrity_Design.md` §3.2 palette, applied as scoped CSS
   variables; structural borders 2 px, control/chip borders 1 px; compact 4–6 px spacing;
   restrained 3–6 px corners; no decorative left accent in the composer; no redundant editor box.
2. Composer geometry per Spec §1.1: top chip rail (attachment chips + Add file placeholder —
   chips themselves are Part 04), single entry area occupying the widget's allocated body,
   right vertical icon rail (camera/mic/send — camera/mic are Part 03 placeholders, send is real
   here), footer row: Agent selector left, then Provider + online indicator, then compact Model
   selector truncated with accessible full label/tooltip. No draggable entry resize handle.
3. Markdown entry: source editing on focus, formatted display while idle (the approved initial
   interaction); render through the new safe Markdown module; preserve line endings, pasted
   text, selection, undo and keyboard behavior; empty input visibly distinguishable; **the exact
   original Markdown source is transmitted**, never HTML.
4. Send icon and Ctrl+Enter submit through the same real `session.agent.submit` operation;
   ordinary Enter remains editing. Draft text retained on rejected/failed submission; clear only
   on authoritative acceptance. Request/record correlation prevents duplicate submissions.
5. Draft ownership/restoration: follow existing session design; document the behavior when
   switching/reconnecting/reloading (the engine currently has no draft-persistence contract —
   record this as a known limitation and propose no engine change unless the operator approves).
6. Tests: geometry/layout assertions from real DOM (not CSS classes alone), Markdown
   render/sanitize incl. script denial, multiline submit-content identity, draft retention on
   failure, no-duplicate-send correlation.

## 5. Verification and acceptance

- Native build + `ctest --test-dir engine/build` (475 baseline) unchanged; web suite grows
  (baseline 177 plus new tests), all passing.
- Targeted new tests with exact identities recorded in the handoff.
- Visual acceptance (with Part 07 live runs): screenshot comparison against the approved image
  at wide, compact and IDE-host widths; pixel differences from host fonts acceptable if layout,
  density and hierarchy preserved; deviations with rationale require operator review.
- Exit condition: composer renders per screenshot, submits through the real contract, Markdown
  safe and source-exact, Classic untouched, suites green.

## 6. Handoff

```markdown
## Part 02 — Handoff

### Identity and disposition
- Part ID/title: 02 — Signal Composer Geometry and Safe Markdown Entry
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