# Part 01 — Classic Organization and Signal Theme Foundation

**Mission:** 13 · **Status:** Accepted (implemented, verified; operator acceptance 2026-12-31) · **Depends on:** none (baseline `b396588`)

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

## 6. Registration and presentation selection (implemented seam)

The implementation introduces the documented registration/selection mechanism the Signal parts use.

### 6.1 Theme families and the Classic token set

`engine/web/css/theme-classic.css` defines the Classic token set scoped to `body.theme-classic`:
`--bg`, `--panel`, `--panel-border`, `--text`, `--text-dim`, `--accent`, `--reasoning`, `--response`,
`--tool-call`, `--tool-result`, `--error`, `--mono`. The values are the interface's actual current
colours taken verbatim from the previous `:root` set, so the rendered appearance is unchanged; they
are now scoped to the page's theme family rather than unscoped document globals. `style.css` keeps
its `:root` set and all its rules unchanged, so every existing widget renders identically. Signal
tokens are added in Part 02, not here. Widget and theme code consume these custom properties; no
arbitrary colour literals are duplicated across widget code (the context donut's category palette
remains its own fixed mapping, unchanged).

### 6.2 The widget-registration seam

`engine/web/js/widget-registry.js` is the small, documented registration seam (no generic
framework — Design §2): it records what already exists and the selection rule Design §3.3 requires.

- `CLASSIC_THEME = "classic"` — the named base theme family.
- `widgetRegistry.families` — each family maps widget names to the presentation it offers; Classic
  maps every composed widget to its own identity.
- `widgetRegistry.widgets` — each family's widget constructors, keyed by family and widget name.
- `widgetRegistry.page` — the standalone page composition: the widgets it presents, in the exact
  order the page constructs them (preserved from the previous hard-wired `boot()`), each with its
  panel body id.
- `selectedTheme(page)` — the page-level default theme selection (the family the page's body carries).
- `resolvePresentation(widgetName, options)` — per-widget-instance selection. A per-instance
  `theme` option overrides the page default; a family that offers no presentation for the widget
  falls back to Classic and reports the fallback (`fallback: true`, `requested`), never a silent
  substitution between unrelated widget types. A widget no family offers is reported as
  `missing: true`, never invented.
- `buildPageWidgets(app, page)` — constructs every composed widget through the registry in the
  page's order, assigning each by name into `app.widgets` (the contract other widgets and the
  notification handlers depend on is unchanged). A missing presentation is reported through the
  app's notice, never silently dropped; an observable Classic fallback is stated.

`engine/web/js/app.js` `boot()` now adds `theme-classic` to `document.body` and constructs the
widgets through `buildPageWidgets(app)` instead of the hard-wired `app.widgets.*` assignments.
Load-order semantics and the `app.widgets` contract are preserved: the construction order, the
key set and every widget's `mount`/`refresh` behaviour are identical to before.

`engine/web/index.html` loads `css/theme-classic.css` and `js/widget-registry.js` (before the
widgets and before `app.js`); every widget script tag and its load order is unchanged.

### 6.3 Page-level and per-instance selection, Classic fallback

A page selects one theme family at a time through the body theme class (`theme-classic` today);
a page default is `widgetRegistry.page.theme`. A per-widget-instance selection overrides it through
`resolvePresentation`'s `theme` option. When a family's presentation for a widget is missing, Classic
is the observable fallback: the fallback is stated through the app notice and the resolved
presentation carries `fallback: true` with the requested family. Classic remains the fully usable
baseline and fallback; the old composer is not deleted.

### 6.4 Compatibility guarantee

The persisted localStorage layouts (`alice-web-layout`, `alice-web-selected-session`) and all
Classic widget behaviour are unchanged: the layout key, the default canvas arrangement, the load/save
semantics and the selected-session key are untouched (verified by `classic_layout_compatibility_test.mjs`).

## 7. Handoff

```markdown
## Part 01 — Handoff

### Identity and disposition
- Part ID/title: 01 — Classic Organization and Signal Theme Foundation
- Status: Accepted (operator acceptance 2026-12-31; changes committed and pushed per operator authorization)
- Session ID / associated TODO IDs: this session; TODOs seq 1–3 (entry verification, implementation, design decisions) — all completed
- Date/time and agent/provider: 2026-12-31, agent inference session `infer-session-1798689392806-njuucm-2`
- Entry Git branch / revision: `main` @ `abea35631279b78e53c705a80ddc2351700929d0` (the stated baseline `b396588` plus the committed Mission 13 planning documents only; engine/web content identical to the baseline; clean tree measured at entry)
- Exit Git branch / revision: `main` @ `abea35631279b78e53c705a80ddc2351700929d0` (entry revision; Part 01 changes committed and pushed per operator authorization — the new commit identity is recorded below)
- Working tree: intended modified and untracked paths (see Implementation evidence); no commit/tag created
- Commit/tag identities: Part 01 changes committed and pushed to `origin/main` per operator authorization (2026-12-31); the commit identity is recorded in the master plan status index and the git history
- Scope completed: Classic theme token set, registration seam, page-default + per-instance selection with observable Classic fallback, documented, targeted tests, visual before/after identical. Scope not completed: Signal widgets (Part 02, not begun here, per exit condition).

### Implementation evidence
- Changed files and key symbols (include why):
  - `engine/web/css/theme-classic.css` (new): Classic token set scoped to `body.theme-classic` — the interface's actual current colours verbatim, so appearance is unchanged; scoped rather than unscoped globals.
  - `engine/web/js/widget-registry.js` (new): the registration seam — `CLASSIC_THEME`, `widgetRegistry` (families/widgets/page), `selectedTheme`, `resolvePresentation`, `buildPageWidgets`. Replaces the implicit hard-wiring without changing load-order semantics or the `app.widgets` contract.
  - `engine/web/js/app.js` (modified): `boot()` adds `theme-classic` to `document.body` and constructs widgets through `buildPageWidgets(app)` instead of the hard-wired `app.widgets.*` assignments; construction order, key set and mount/refresh behaviour identical.
  - `engine/web/index.html` (modified): loads `css/theme-classic.css` and `js/widget-registry.js`; every widget script tag and load order unchanged.
  - `engine/web/tests/document_test.mjs` (modified): updated to the new document contract (two stylesheets; registry referenced once before widgets and app.js).
  - `engine/web/tests/theme_registration_test.mjs` (new): theme-registration/selection behaviour, Classic fallback observability, app.widgets contract.
  - `engine/web/tests/classic_layout_compatibility_test.mjs` (new): persisted-layout compatibility (localStorage keys, default arrangement, load/save semantics, token values).
  - `docs/signal_integrity/Part_01_Classic_Theme_Foundation.md` (modified): added §6 registration/selection documentation and this handoff.
- Authoritative operations/events/data structures used or changed: none — no engine-side change; the registration seam is browser-side presentation selection only.
- Integration / backward-compatibility details: `app.widgets` contract preserved (key set, order, mount/refresh); localStorage keys `alice-web-layout` / `alice-web-selected-session` and the default canvas arrangement untouched; old composer and conversation widget remain composed; load order of widget scripts unchanged.
- Tests added/updated and exact test identities:
  - Added `theme_registration_test.mjs` (6 tests): Classic base theme; page composition order + app.widgets contract; page-default resolution; observable Classic fallback; missing-presentation report; fallback build report.
  - Added `classic_layout_compatibility_test.mjs` (4 tests): layout key + default arrangement; load/save semantics; Classic token values; base stylesheet token values.
  - Updated `document_test.mjs` (5 tests): two stylesheets; registry referenced once before widgets/app.js; existing document/panel/layout checks unchanged.
- Manual observations, screenshots, or evidence references: before/after Classic panels at representative widths — `.part01-evidence/before-wide.png` / `after-wide.png` (1400×900) and `before-compact.png` / `after-compact.png` (800×600); byte-identical SHA-256 pairs (wide `583166bf…`, compact `843d57e9…`), captured from a temporary read-only worktree at `abea356` (removed after capture). No live engine acceptance run (Part 07 obligation).
- Design decisions taken; assumptions and deviations: the Classic token set duplicates the `:root` values by design (identical appearance guaranteed; `:root` retained as the unscoped baseline so existing widgets render identically). The registry is deliberately minimal (no generic framework) per Design §2. The page composition order is preserved exactly from the previous hard-wired `boot()`.
- Changes not undertaken / other unrelated work preserved: no Signal widgets (Part 02); no engine-side change; no visual redesign; no widget-semantics change; old composer not deleted; `moriarty-one` checkout untouched (its unrelated uncommitted work preserved).

### Verification record (actual, not planned)
| Command or procedure | Revision / environment | Exit | Pass | Fail | Skip / not run | Evidence / result |
|---|---|---:|---:|---:|---:|---|
| Baseline (entry) | `abea356` clean, Node v24.22.3 | 0 | 177 | 0 | 0 | `node --test engine/web/tests/*.mjs`: tests 177, pass 177, fail 0 (execution …-124) |
| Baseline native (entry) | `abea356` clean | 0 | 475 | 0 | 0 | `ctest --test-dir engine/build`: "100% tests passed, 0 tests failed out of 475" (execution …-116, stdout line 953) |
| Build | `abea356` + intended changes | 0 | — | — | 0 | `cmake --build engine/build` exit 0, all targets built (execution …-851) |
| Targeted regression | intended changes | 0 | 15 | 0 | 0 | `node --test` theme_registration + classic_layout_compatibility + document_test: 15 pass, 0 fail (execution …-959) |
| Full native suite | intended changes | 0 | 475 | 0 | 0 | `ctest --test-dir engine/build`: "100% tests passed, 0 tests failed out of 475" (execution …-855, stdout line 953) |
| Full web suite | intended changes | 0 | 187 | 0 | 0 | `node --test engine/web/tests/*.mjs`: tests 187, pass 187, fail 0 (execution …-883, stdout lines 188–191) |
| Visual before/after | `abea356` worktree vs intended changes | 0 | — | — | 0 | Byte-identical PNG pairs at 1400×900 and 800×600 (SHA-256 wide `583166bf…`, compact `843d57e9…`); temporary worktree removed |
| Live UI / engine acceptance | — | — | — | — | not run | Part 07 obligation; not performed here (static file serving verified by existing engine_web_test; no live browser run in this part) |

- Failing test names, failure observations and classification: none. All suites green.
- If baseline-related: exact baseline comparison — entry baseline re-measured at `abea356` (475/475 native, 177/177 web) before implementation; exit compared against the same baseline (475/475 native unchanged; web 177→187 with 10 added targeted tests, 0 regressions).
- If interrupted/hung: none; all commands completed with exit 0.
- Not run / incomplete / blocked: live browser/engine acceptance not run (Part 07 obligation; recorded honestly, not certified). Moriarty checkout suites not run (out of scope; its tree carries unrelated uncommitted work).
- Known limitations and open operator decisions: D6 commit policy (implementation parts remain uncommitted until the operator chooses checkpoints); D1/D2 (Part 02 prerequisites) not yet decided; the Classic token set intentionally duplicates `:root` values (documented design decision, not a deviation).
- Final diff and scope review: 3 modified files (`index.html` +2, `app.js` +5/−14 net, `document_test.mjs` +25/−4), 4 new files (`theme-classic.css`, `widget-registry.js`, `theme_registration_test.mjs`, `classic_layout_compatibility_test.mjs`), plus the Part 01 doc §6/§7. No engine-side change; no unrelated work touched.

### Continuation instructions
- Next part ID and document: 02 — Signal Composer Geometry and Safe Markdown (`docs/signal_integrity/Part_02_Signal_Composer_Geometry.md`), pending operator acceptance of this part and decisions D1/D2.
- Preconditions proven / remaining: proven — registration seam exists and documented; Classic identical (byte-identical screenshots); suites green (475/475 native, 187/177+10 web). Remaining — operator acceptance of Part 01; D1 (screenshot authority) and D2 (Markdown approach) for Part 02.
- Exact next action or blocker: operator reviews and accepts Part 01; then Part 02 may begin after D1/D2. No blocker within Part 01 scope.
- Minimal source paths and symbols to inspect next: `engine/web/js/widget-registry.js` (`CLASSIC_THEME`, `widgetRegistry`, `selectedTheme`, `resolvePresentation`, `buildPageWidgets`); `engine/web/css/theme-classic.css` (token set); `engine/web/js/app.js` `boot()`; `engine/web/index.html` (stylesheet + registry script tags).
- What is already established and must not be repeated: the registration seam and Classic token set are implemented and tested; the baseline measurement (§2 of the master plan) and architectural findings (§3) are established; the before/after visual identity is captured.
- Uncommitted changes or artifacts the next session must retain: the modified/new files listed above remain uncommitted in the working tree (D6 policy); `.part01-evidence/` holds the before/after screenshots; the temporary worktree at `/tmp/alice-before` was removed.
- Outstanding TODOs and evidence links: TODOs seq 1–3 completed; evidence in execution records …-116/…-124 (baseline), …-851/…-855/…-883 (exit), …-927 (screenshot hashes), …-959 (targeted regression).
- Operator acceptance required? Yes — for Part 01 acceptance and the D6 commit policy; D1/D2 for Part 02.
```