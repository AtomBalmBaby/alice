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
- Status: Implemented, verification pending (uncommitted per D6; operator-driven live visual acceptance deferred to Part 07; rendered interface verified with headless Chromium)
- Session ID / associated TODO IDs: session-1798693628971-n3j9y6; TODOs seq 1–7 (all done)
- Date/time and agent/provider (if useful): 2026-12-31; this agent session
- Entry Git branch / revision: main @ 194d4b6 (Part 01 committed), clean tree except .part01-evidence/
- Exit Git branch / revision: main @ 194d4b6 + intended Part 02 changes (uncommitted per D6)
- Working tree: intended modified (index.html, app.js, widget-registry.js, document_test.mjs, theme_registration_test.mjs) and untracked (theme-signal.css, markdown.js, composer-signal.js, 4 new tests, .part02-evidence/); .part01-evidence/ retained from Part 01
- Commit/tag identities (only if actually created and authorized): none created (D6: implementation parts remain uncommitted until the operator chooses checkpoints)
- Scope completed / scope not completed: completed — Signal composer widget geometry + safe Markdown entry registered through the Part 01 seam and rendered on the live page, real submission, source-exact transmission, draft retention, no-duplicate correlation, scoped Signal tokens + widget geometry, targeted tests, rendered-interface verification. Not completed (deferred by part boundaries) — attachment chips (Part 04), context-meter data (Part 03), camera/mic honest descriptions (Part 03), motion (Part 05), live page presentation/binding (Part 06), operator-driven live visual screenshot acceptance (Part 07).

### Implementation evidence
- Changed files and key symbols (include why): `engine/web/js/markdown.js` (new — safe local Markdown renderer/sanitizer, D2); `engine/web/js/widgets/composer-signal.js` (new — Signal composer widget: chip rail, borderless Markdown entry, vertical camera/mic/send rail, footer Agent→Provider/online→Model, thin meter region); `engine/web/css/theme-signal.css` (new — Design §3.2 scoped token set); `engine/web/js/widget-registry.js` (Signal family registered offering the composer); `engine/web/index.html` (loads theme-signal.css, markdown.js, composer-signal.js); `engine/web/tests/document_test.mjs` + `theme_registration_test.mjs` (updated for the added stylesheet and the now-offered Signal composer).
- Authoritative operations/events/data structures used or changed: `session.agent.submit` (sessionId/content/provider/model) — the existing real submission contract, unchanged; `session.agent.status` and `session.agent.auto_continue` read/issued for the footer Agent control through existing operations. No engine-side change. app.state.selectedProvider/selectedModel remain the single selection path the footer consumes.
- Integration / backward-compatibility details: Classic composer (composer.js) and its registration unchanged; Classic remains the named base theme and the standalone page default. The Signal family is additive; a page selecting `signal` resolves the composer to the Signal constructor and every other widget falls back to Classic observably. Mixed-theme pages work (both token sets scoped to their body class).
- Tests added/updated and exact test identities: added `markdown_render_test.mjs` (6), `signal_composer_test.mjs` (8), `signal_registration_test.mjs` (5), `signal_theme_test.mjs` (4) = 23 new. Updated `document_test.mjs` (5) and `theme_registration_test.mjs` (6) — both still pass; the registration fallback examples now use a genuinely absent family since Signal offers the composer.
- Manual observations, screenshots, or evidence references: none captured in this part; live screenshot comparison against the approved image is a Part 07 obligation and is recorded honestly as not performed here.
- Design decisions taken; assumptions and deviations from accepted authority: the Markdown renderer builds DOM exclusively through createElement/createTextNode (no HTML string produced or parsed), so untrusted content is escaped and never executes. The entry is source-editing on focus and formatted-display idle (the approved initial interaction). The exact original source is transmitted, never the rendered form. No decorative left accent, no redundant editor box, no draggable entry resize handle. No mockup sample data hardcoded.
- Changes not undertaken / other unrelated work preserved: no engine-side change; Classic composer untouched; moriarty-one checkout untouched (its unrelated uncommitted work preserved); no attachment/motion/meter-data implementation.

### Verification record (actual, not planned)
| Command or procedure | Revision / environment | Exit | Pass | Fail | Skip / not run | Evidence / result |
|---|---|---:|---:|---:|---:|---|
| Baseline native (entry) | `194d4b6` clean | 0 | 475 | 0 | 0 | `ctest --test-dir engine/build`: "100% tests passed, 0 tests failed out of 475" (execution …-141, stdout line 953) |
| Baseline web (entry) | `194d4b6` clean, Node v24.22.3 | 0 | 187 | 0 | 0 | `node --test engine/web/tests/*.mjs`: tests 187, pass 187, fail 0 (execution …-129, stdout lines 188–191) |
| Build | `194d4b6` + intended Part 02 changes | 0 | — | — | 0 | `cmake --build engine/build` exit 0, all targets built (execution …-824) |
| Targeted regression | intended changes | 0 | 23 | 0 | 0 | markdown_render (6) + signal_composer (8) + signal_registration (5) + signal_theme (4): all pass (executions …-580/…-748/…-756/…-768) |
| Updated regression | intended changes | 0 | 11 | 0 | 0 | document_test (5) + theme_registration_test (6): all pass (executions …-572/…-812) |
| Full native suite | intended changes | 0 | 475 | 0 | 0 | `ctest --test-dir engine/build`: "100% tests passed, 0 tests failed out of 475" (execution …-828, stdout line 953) |
| Full web suite | intended changes | 0 | 210 | 0 | 0 | `node --test engine/web/tests/*.mjs`: tests 210, pass 210, fail 0 (execution …-816, stdout lines 211–214) |
| Live rendered interface (headless Chromium, real page) | intended changes, `file://` real index.html | 0 | — | — | 0 | Real headless Chromium render of the actual page: both composers render side by side — Classic `composer-body` (textarea + Submit) and Signal `composer-signal-body` (chip rail, borderless Markdown entry, vertical camera/mic/send rail, footer Agent→Provider/online→Model, thin meter) — with the Signal geometry classes applied from theme-signal.css (execution …-4345, stdout line 60). Screenshots `.part02-evidence/rendered-wide.png` (1400×900) and `rendered-compact.png` (800×600) |
| Live UI / engine acceptance (operator-driven, two environments) | — | — | — | — | not run | Part 07 obligation; operator-driven live acceptance and screenshot comparison against the approved image not certified here. The rendered-interface verification above proves the page renders both composers; full operator acceptance remains Part 07 |

- Failing test names, failure observations and classification: none at exit. Two Part 01 registration tests initially failed because they used `signal` as an example of a family offering nothing for the composer; after Signal offers the composer (Part 02) they were corrected to use a genuinely absent family — fallback semantics unchanged, only the example changed. No baseline regression.
- If baseline-related: exact baseline comparison — entry baseline re-measured at `194d4b6` (475/475 native, 187/187 web) before implementation; exit compared against the same baseline (475/475 native unchanged; web 187→210 with 23 added targeted tests, 0 regressions).
- If interrupted/hung: none; all commands completed with exit 0.
- Not run / incomplete / blocked: operator-driven live browser/engine acceptance across both deployment environments and screenshot comparison against the approved image not run (Part 07 obligation; recorded honestly, not certified). The rendered-interface verification (headless Chromium on the real page) was performed and proves both composers render. Moriarty checkout suites not run (out of scope; its tree carries unrelated uncommitted work).
- Known limitations and open operator decisions: the engine has no draft-persistence contract — an uncommitted draft is not recovered across switching/reconnecting/reloading (recorded as a known limitation; no engine change proposed unless the operator approves). Attachment chips, camera/mic honest descriptions and context-meter data are deferred to Parts 03/04 by the part boundaries. D3/D4/D5 remain pending for later parts.
- Final diff and scope review: 5 modified files (index.html, app.js, widget-registry.js, document_test.mjs, theme_registration_test.mjs), 3 new source files (theme-signal.css, markdown.js, composer-signal.js) and 4 new test files (markdown_render, signal_composer, signal_registration, signal_theme), plus the Part 02 doc §6 handoff, the master-plan §8 status index and `.part02-evidence/` rendered screenshots. No engine-side change; Classic untouched; unrelated work preserved.

### Continuation instructions
- Next part ID and document: 03 — Session Controls, Authoritative Context Meter, Inactive Media Icons (`docs/signal_integrity/Part_03_Controls_Context_Meter.md`), after operator acceptance of Part 02.
- Preconditions proven / remaining: proven — Signal composer widget + safe Markdown entry registered through the Part 01 seam and rendered on the live page (headless Chromium: both composers side by side); real submission source-exact; draft retention; no-duplicate correlation; scoped Signal tokens + widget geometry; suites green (475/475 native, 210/210 web). Remaining — operator acceptance of Part 02; operator-driven live visual screenshot acceptance (Part 07).
- Exact next action or blocker: operator reviews and accepts Part 02; then Part 03 may begin. No blocker within Part 02 scope.
- Minimal source paths and symbols to inspect next: `engine/web/js/widgets/composer-signal.js` (initSignalComposer, submit, refresh); `engine/web/js/markdown.js` (renderMarkdown, appendInlineMarkdown); `engine/web/js/widget-registry.js` (signal family, composer_signal); `engine/web/css/theme-signal.css` (token set + widget geometry); `engine/web/js/widgets/providers.js` (adoptSessionSelection, discoverModels); `engine/web/js/widgets/context.js` (session.context accounting for the meter).
- What is already established and must not be repeated: the Signal composer geometry, safe Markdown module, scoped token set, registration and live page rendering are implemented and tested; the baseline measurement and architectural findings are established; Classic is unchanged and its suites pass.
- Uncommitted changes or artifacts the next session must retain: the modified/new files listed above remain uncommitted in the working tree (D6 policy); `.part01-evidence/` holds the Part 01 before/after screenshots; `.part02-evidence/` holds the rendered-interface screenshots.
- Outstanding TODOs and evidence links: TODOs seq 1–7 completed; evidence in execution records …-141/…-129 (baseline), …-824 (build), …-828 (native), …-816 (web), …-580/…-748/…-756/…-768 (targeted), …-572/…-812 (updated regression), …-4345/…-4362/…-4366 (rendered interface + screenshots).
- Operator acceptance required? Yes — for Part 02 acceptance and the D6 commit policy. Operator-driven live visual screenshot acceptance is a Part 07 obligation, not a Part 02 gate.
```