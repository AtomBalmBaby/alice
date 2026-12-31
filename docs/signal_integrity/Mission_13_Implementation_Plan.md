# Mission 13 — Signal Integrity: Implementation Plan (Master)

**Project:** Alice · **Mission:** 13 · **Status:** Planning complete; Part 01 implemented, verified and accepted (operator acceptance 2026-12-31); D1/D2 decided; D6 commit policy exercised for Part 01
**Prepared:** 2026-12-31, session `session-1798685620178-4r68u5`
**Authority documents:** `docs/signal_integrity/Signal_Integrity_Design.md`, `docs/signal_integrity/Signal_Composer_Specification.md`, `docs/signal_integrity/Stage_Handoff_Contract.md`, `docs/DESIGN-PRINCIPLES.md`, `docs/ARCHITECTURE.md`, `docs/native-engine/Native_Coding_Conventions.md`

> This is a **planning assignment only**. No production code was implemented. Nothing in this
> plan is committed, pushed or merged. The operator authorizes parts separately.

---

## 1. Scope, non-goals and design authority

Mission 13 introduces Alice's first new themed widget family, **Signal**, with the mission
composer as its first widget, while preserving the existing **Classic** widget family and
the current working web interface. Signal is a theme family, not an application; the composer
is universal widget logic reused by the standalone page and the Moriarty/VS Code integration
page without copies.

Non-goals (from `Signal_Integrity_Design.md` §1): wholesale interface rewrite; WAS/NOW
redesign; context-management changes; new model/provider capabilities; image/audio processing;
a layout editor; a generic animation framework; unrelated migration, decomposition or cleanup.
Mission 13 adds **no** Kate/KiCad or other application implementations.

**Design authority and screenshot.** The approved visual authority in
`docs/signal_integrity/` is `composer_widget_mockup.png` (97,883 bytes) plus the interactive
mockup `composer_animation_moclup.webm`. The specification recommends the filename
`signal-composer.png`; **no file with that name exists**. The planning assumption is that
`composer_widget_mockup.png` is the operator-supplied approved screenshot and governs visual
appearance, with `Signal_Composer_Specification.md` governing behavior. **Operator decision
D1** confirms this identification at plan review; if a different final screenshot exists it
must be supplied before Part 02 begins. The mockup's illustrative files, provider/model names,
token counts and simulated delays are not production data or timing authorities.

## 2. Repository baseline (measured, not assumed)

| Item | Value | Evidence |
|---|---|---|
| Branch | `main` (tracking `origin/main`) | `git status` |
| Exact revision | `b396588fe2451ced80e860887eadfc42b22a1fa6` ("add docs for mission 13") | `git rev-parse HEAD` |
| Preceding merge | `5b18e7f` "Merge origin/main … Mission 12 …" is present in history — **verified, not assumed** | `git log --oneline` |
| Working tree (alice) | **clean** — `git status --porcelain` returned empty | measured |
| Native build | `cmake -S engine -B engine/build` then `cmake --build engine/build` — exit 0, all targets built, `-Werror` in force | measured (executions …-382, …-386) |
| Native suite | `ctest --test-dir engine/build` — **475 tests, 100% passed, 0 failed, exit 0**, ~102 s | measured (execution …-390; stdout line 953: "100% tests passed, 0 tests failed out of 475") |
| Web suite | `node --test engine/web/tests/*.mjs` (Node v24.22.3) — **177 tests, 177 pass, 0 fail, exit 0** | measured (execution …-414) |
| Moriarty checkout (`/home/stark/source/moriarty-one`) | revision `75a736218d3e8cd530e2c5bcc029c53191e7cb50`; working tree has **unrelated uncommitted changes** (`src/common/managed-command-contract.ts`, `src/extension/bash/tool.ts`, `src/extension/command/managed-execution.ts` modified; untracked `build/`, `src/test/standalone/managed-command-status-backoff.standalone.ts`) | `git status --porcelain` |

**Baseline limitations recorded honestly:**

- The native suite and web suite were run at the clean `main` revision above. No pre-existing
  failures were observed; therefore regression classification for Mission 13 compares against
  475/475 native and 177/177 web as the baseline.
- The Moriarty checkout's uncommitted managed-command changes are **outside Mission 13 scope**
  and must be preserved untouched; its `engine/web` copy currently duplicates Alice's widgets
  (see §4.6).
- `docs/ROADMAP.md` records that `fix/mission11-delivery-liveness` was accepted but **not
  merged into `main`**; that branch is not part of this baseline.
- No live browser/engine acceptance run was performed during planning (planning-only
  assignment); live verification is a Part 07 obligation.
- No Git worktrees were created or another checkout touched.

## 3. Established architectural findings (repository evidence)

### 3.1 Frontend structure (Classic today)

- Single web root `engine/web/`: `index.html` (108 lines) with absolutely positioned
  `section.panel` widgets inside `#canvas`, one stylesheet `css/style.css` (1,350 lines), and
  plain-script widgets under `js/widgets/` loaded in fixed order by `index.html`.
- `js/app.js` (522 lines) is the orchestrator: `ProtocolClient`, widget registry
  `app.widgets`, rAF-consolidated `requestRender`, localStorage layout/session preferences
  (`alice-web-layout`, `alice-web-selected-session`), notification-topic dispatch
  (`session.records`, `session.activity`, `mission.commander`, `session.todos`,
  `session.context`, `sessions.changed`, `projects.changed`, `git.changed`), and
  `selectSession(sessionId)` which loads providers/sessions/projects/diagnostics, restores
  history (window-by-window with generation token), NOW, agent status, TODO, context, source
  control and the session's reasoning budget.
- `js/protocol.js` (375 lines): the universal capability protocol over WebSocket
  (`/protocol`), frame decoder, correlated `invoke`/`discover`, participant `alice-browser`.
- Existing widgets: `composer.js` (144 lines: textarea + Submit button + Ctrl+Enter, calls
  `session.agent.submit` with `sessionId/content/provider/model`), `conversation.js` (1,306
  lines, WAS history with record `id` identity, `committedById` dedup, commit-sequence
  cursor), `providers.js`, `sessions.js`, `agent.js`, `context.js`, `current_activity.js`,
  `todo.js`, `flextool.js`/`flextool-registry.js`, `content-host.js`, `loading-overlay.js`,
  etc. There is **no theme registry, no widget-registration API, no per-app page selection**
  today: widgets are hard-wired script tags and `app.widgets` assignments in `boot()`.
- There is **no Markdown rendering facility anywhere in the frontend** (searched `engine/web/js`
  and `engine/src` for markdown/marked/renderMarkdown: 0 matches). Safe Markdown display is a
  genuine gap requiring a bounded addition (Part 02, decision D2).
- Canvas dragging/resizing uses vendored `js/vendor/interact.min.js`; every panel is
  draggable/resizable and layout persists to localStorage.

### 3.2 Engine contracts relevant to Mission 13

- **Submit path (works today):** browser `session.agent.submit` →
  `engine/src/session_capabilities.cpp` (`agent.submit`, line ~3170) →
  `AgentLoop::submitUserMessage` (`engine/src/agent_loop.cpp:354`) which persists operator
  selection, generates record id `operator-<session>-<instanceTag>-<seq>`, commits exactly one
  `user_message` record through `SessionStore::appendRecord` (`engine/src/session.cpp:629`,
  `INSERT OR IGNORE`, sequence via `nextSequence`), marks it outstanding, and delivery becomes
  actionable when the history observation includes the committed record. Provider/model
  selection is engine-owned and persisted (`selectionSource_ = "operator"`).
- **Notifications (works today):** `SessionCommitNotifier` (`engine/src/session_commit_notifier.cpp`)
  publishes consolidated per-category indications on topics `session.records`, `session.todos`,
  `session.context`, `sessions.changed`, `projects.changed` (wired in
  `engine/src/production_startup.cpp:267-281`); `ActivityNotifier` publishes `session.activity`.
  These are the authoritative triggers any motion may use; the browser already consumes them.
- **WAS identity:** records carry stable `id`, `seq`, `kind`, `role`, `request_id`, `parent_id`,
  `content`, `payload`, `recorded_at`, `origin_at_ms` (`session.cpp:674-700`). Record kinds
  include `user_message`, `evidence`, `tool_invocation`, `tool_result`, `thinking`, `event`
  (`engine/include/alice/engine/session.h:68,74`). Evidence records are **never transmitted to
  the provider and never charged to context accounting** (`agent_loop.cpp:1078-1082`,
  `session_context.cpp:727-734`) — this is exactly the property an operator file acquisition
  needs, and it is the correct existing semantic to extend rather than invent.
- **Context reporting (works today):** `session.context` capability returns authoritative
  accounting (`accountingValue`, `contextSummaryValue` in `session_capabilities.cpp:366-495`):
  consumed estimated tokens, capacity, headroom, measured-vs-estimated distinction, calibrated
  categories. The composer meter must read these engine values only; no browser estimators.
- **Provider/model/agent controls (work today):** `inference.providers`, `inference.models`,
  `agent.status`, `agent.pause/resume/stop/cancel`, `agent.auto_continue`,
  `agent.repetition_lookback`, `agent.reasoning_budget`, Mission Commander controls
  (`session_capabilities.cpp:2505-2600`). `providers.js` already adopts the engine's restored
  session selection (`adoptSessionSelection`) — the Signal footer must reuse this contract, not
  a parallel one.
- **Native file capabilities (work today):** `file.read`, `file.write` (namespace `file`,
  `engine/include/alice/engine/native_capabilities.h:76`), `file.search`, managed bash.
  Relative paths resolve against the originating session's project workspace through
  `projects::WorkspaceResolver::resolve(sessionId)` (`engine/src/project_registry.cpp:620`) —
  **the browser cannot supply trustworthy absolute host paths**, and the engine already has the
  one authoritative workspace-resolution mechanism. `file.write`/`file.read` return
  whole-document `content_hash` fingerprints; stale-fingerprint recovery exists for edits.
- **Web hosting/routing (works today, limited):** `WebSession::serveStaticFile`
  (`engine/src/web_session.cpp:590`) serves `webRoot` static files; `/` maps to `/index.html`;
  traversal is rejected. There is **no application/session-scoped route** (no `/moriarty-<id>`),
  no per-page widget selection, and one participant id (`alice-browser`). Application binding
  must be proposed compatibly (Part 06, decision D5).
- **Moriarty integration (exists in presentation):** `moriarty-one/src/extension/native-engine/`
  hosts the engine process (`native-engine-host.ts`, participant `moriarty-extension-<pid>-<n>`),
  `agent-chat-service.ts` calls `session.agent.submit`, `workspace-registration.ts` registers the
  VS Code workspace as an engine project. `moriarty-one/engine/web/` is a **copy** of Alice's
  web widgets (composer.js identical; app.js differs only in storage keys and one missing
  lifecycle branch). The universal-widget requirement therefore includes de-duplicating the
  composer across the two pages without breaking either.

### 3.3 The genuine missing capability (operator decision D3)

**Operator file acquisition as correlated evidence.** Today no engine operation accepts an
operator-supplied attachment and commits it as identity-correlated acquisition evidence. The
specification forbids routing UI intent through ordinary undelivered model tool results, and
forbids a parallel memory path. The smallest appropriate extension (Part 04) is a bounded
session-scoped capability of the existing shape — operator origin, explicit correlation to the
submitted operator record, committing an `evidence`-kind record (already provider-inert and
accounting-inert) plus acquisition state — reusing `SessionStore::appendRecord`, the
`session.records` notification topic, and the existing file capabilities for reference
resolution and snapshot byte identity. This requires operator acceptance because it adds an
engine operation; it is deliberately **not** a no-op UI feature.

## 4. Proposed decomposition (parts, order, dependencies)

Order chosen from the code, not speculation. Each part is independently executable by a fresh
session; every part document contains the full `Stage_Handoff_Contract.md` §3 content and a
pre-created handoff section.

| Part | Title | Depends on | Document |
|---|---|---|---|
| 01 | Classic organization and Signal theme foundation | — (baseline `b396588`) | [Part_01_Classic_Theme_Foundation.md](Part_01_Classic_Theme_Foundation.md) |
| 02 | Signal composer geometry and safe Markdown entry | 01 | [Part_02_Signal_Composer_Geometry.md](Part_02_Signal_Composer_Geometry.md) |
| 03 | Session controls, authoritative context meter, inactive media icons | 02 | [Part_03_Controls_Context_Meter.md](Part_03_Controls_Context_Meter.md) |
| 04 | File attachments: reference/snapshot lifecycle, persistence, correlation (incl. bounded engine extension) | 02 (engine part may start after 01 with operator approval of D3) | [Part_04_File_Attachments.md](Part_04_File_Attachments.md) |
| 05 | Inter-widget transition mechanism and session-picker restoration seam | 02, 04 (record identities) | [Part_05_Widget_Transitions.md](Part_05_Widget_Transitions.md) |
| 06 | Standalone and Moriarty/VS Code page reuse and binding | 01–05 | [Part_06_Page_Reuse_Integration.md](Part_06_Page_Reuse_Integration.md) |
| 07 | Targeted tests, live control operation, regression and full-suite closeout | 01–06 | [Part_07_Verification_Closeout.md](Part_07_Verification_Closeout.md) |
| 08 | Documentation, handoffs, acceptance and outstanding limitations | continues alongside | [Part_08_Documentation_Acceptance.md](Part_08_Documentation_Acceptance.md) |

Integration points: theme tokens/CSS variables (01→02/03/05/06); widget registration seam
(01→02/06); record/acquisition identity contract (04→05); session binding and host drag/drop
adapter (06); every part's exit gate runs its targeted regressions before the next part starts.

## 5. Requirements-to-parts-and-tests matrix

| Accepted design item (authority) | Part | Tests / verification |
|---|---|---|
| Classic preserved, mechanically organized, original appearance/behavior (Design §3.1) | 01 | Classic widget DOM/behavior regression tests; existing web suite 177 must still pass; visual before/after of Classic panels |
| Signal theme foundation, scoped CSS variables, widget/page selection, mixed themes, Classic fallback (Design §3.2–3.3) | 01 | Theme-registration tests; mixed-theme page test; fallback-observability test |
| Approved composer geometry: chip rail, borderless Markdown entry, right icon rail, footer Agent→Provider/online→Model, thin context meter, Ctrl+Enter tooltip on Send, no resize handle, 2px structural / 1px control borders (Spec §1) | 02 | Geometry/layout tests; screenshot comparison at wide/compact/IDE widths (Part 07 live acceptance) |
| Safe editable/rendered Markdown; multiline transmitted as original Markdown; no HTML source sent; draft retained on failure (Spec §2) | 02 | Markdown render/sanitize tests; submit-content identity test; draft-retention test |
| Real agent/provider/model/online controls; authoritative context meter; no browser estimators; no compaction changes (Spec §3) | 03 | Control tests against real capabilities; meter reads `session.context` accounting; provider-change truthfulness test |
| Camera/mic visibly inactive, no permissions, no fake capture (Spec §5) | 03 | Disabled-control test asserting zero requests |
| Add file + drag/drop: reference default, Ctrl+drop snapshot, visual mode indication, accessible selection, no source movement/deletion, workspace resolution not guessed paths (Spec §4.1) | 04 | Drop-mode tests; workspace-resolution tests; source-integrity tests |
| Snapshot identity after later source edit; persisted byte identity; failure/retry without duplicate acquisition (Spec §4.2) | 04 | Acquisition-evidence tests incl. retry and changed-source cases |
| Operator acquisition origin/correlation; not routed as model tool results; `evidence`-kind provider-inert records (Spec §4.1; engine evidence above) | 04 | New engine capability tests (native suite); delivery-semantics test proving no fabricated tool-result obligations |
| Motion triggers on real committed events; independent widgets; never waits for FX; reduced-motion graceful path; no duplicate replay on reconnect (Design §5) | 05 | Motion tests: triggers, cancellation, stale-session ignore, no-animation correctness |
| Session-picker→history restoration motion contract + scope assessment (Design §5.1) | 05 | Seam exposed; integration deferred-or-implemented decision recorded; loading never gated on effect |
| Same composer on standalone and Moriarty pages; no app copies; compatible routing/binding (Design §4) | 06 | Cross-page reuse tests; Moriarty integration test; routing compatibility test (D5) |
| Targeted tests, live control operation, mixed-theme/host/session regression, full native+web closeout (Spec §7) | 07 | Native suite ≥475, web suite ≥177 baseline counts, live two-environment acceptance, screenshots |
| Documentation, handoffs, acceptance, limitations (Contract §2, §6) | 08 | Handoff completeness review; plan status index agreement |

**Explicitly deferred:** media capture/processing (Spec §5); Kate/KiCad and other application
pages (Design §4); future image/audio widget transitions (Design §5.1); WAS/session-picker
redesign (Design §5.1 — seam only, conditionally deferred integration); context-policy changes;
compaction changes.

## 6. Verification strategy

- **Baseline:** re-verify at each part entry: `git rev-parse HEAD`, `git status --porcelain`,
  native build (`cmake -S engine -B engine/build`, `cmake --build engine/build`), native suite
  (`ctest --test-dir engine/build`, baseline 475/475), web suite
  (`node --test engine/web/tests/*.mjs`, baseline 177/177). Conflicting-test classification
  compares against this measured baseline at the actual starting revision; pre-existing failures
  are recorded, never dismissed; hangs are investigated, not skipped; no arbitrary limits or
  weakened tests.
- **Live production-path verification:** run `engine/build/alice-engine --engine` with an
  isolated `--engine-storage-root` and `--engine-port`, operate the real browser UI in both the
  standalone page and the Moriarty/VS Code integration, capture real screenshots and engine
  outcomes. JS syntax checks and isolated DOM assertions are **not** acceptance substitutes.
- **Full suites at closeout** (Part 07) with real counts, exit codes and failing identities.
- **Artifacts:** screenshots, logs and operation results are recorded by reference in part
  handoffs; full retained streams stay in execution evidence, not model context.

## 7. Operator decisions required

| ID | Decision | Status | Needed by |
|---|---|---|---|
| D1 | Confirm `composer_widget_mockup.png` is the approved visual authority (no `signal-composer.png` exists); supply a final screenshot if different | **Decided:** `composer_widget_mockup.png` is the approved visual authority; the accompanying screencast (`composer_animation_moclup.webm`) is the motion design authority | Part 02 start |
| D2 | Approve the bounded safe-Markdown approach (no existing facility exists; small local renderer or minimal vendored library, no remote dependency) | **Decided:** approved — use a dependable, locally supplied Markdown rendering solution; preserve the original Markdown source; no external runtime dependencies | Part 02 start |
| D3 | Accept the bounded engine extension for operator attachment acquisition (new session-scoped capability, `evidence`-kind correlated records, no model-tool-result routing) | Pending | Part 04 engine step |
| D4 | Confirm snapshot persistence location/retention semantics (engine storage evidence record vs. workspace copy) — spec says snapshot is not an arbitrary copy onto a new filesystem path | Pending | Part 04 start |
| D5 | Approve the application/page binding convention (query-parameter or second HTML entry vs. invented routes like `/moriarty-<sessionid>`); reconcile with existing static hosting and participant routing | Pending | Part 06 start |
| D6 | Confirm commit policy: planning docs stay uncommitted; implementation parts remain uncommitted until the operator chooses checkpoints | **Exercised for Part 01:** operator authorized committing and pushing the accepted Part 01 changes (2026-12-31); later parts remain uncommitted until the operator chooses checkpoints | all parts |

Planning assumptions vs. established observations: everything in §2–§3 is **measured**; §4
decomposition and the D2–D5 proposals are **planning proposals** pending operator acceptance.

## 8. Progress / status index

| Part | Summary | Depends | Status | Evidence | Last verified revision | Next action |
|---|---|---|---|---|---|---|
| 01 | Classic organization + theme foundation | — | **Accepted** (implemented, verified) | [Part_01_Classic_Theme_Foundation.md](Part_01_Classic_Theme_Foundation.md) §7 handoff; build exit 0, ctest 475/475, web 187/187 (177 baseline + 10 added), byte-identical before/after screenshots | `abea356` + intended Part 01 changes (committed per operator authorization) | Part 02 (fresh session) |
| 02 | Composer geometry + Markdown | 01 | **Accepted** (implemented, verified) | [Part_02_Signal_Composer_Geometry.md](Part_02_Signal_Composer_Geometry.md) §6 handoff; build exit 0, ctest 475/475, web 210/210 (187 baseline + 23 added); rendered interface verified with headless Chromium (both composers side by side); operator-driven live visual acceptance deferred to Part 07 | `194d4b6` + intended Part 02 changes (committed per operator authorization, commit `1bfecb4`) | Part 03 (fresh session) |
| 03 | Controls + context meter + media placeholders | 02 | Not started | — | `abea356` | — |
| 04 | Attachments + acquisition engine extension | 02 | Not started | — | `abea356` | D3, D4 |
| 05 | Widget transitions + restoration seam | 02, 04 | Not started | — | `abea356` | — |
| 06 | Page reuse + Moriarty binding | 01–05 | Not started | — | `abea356` (alice); `75a7362` (moriarty-one, dirty tree preserved) | D5 |
| 07 | Verification closeout | 01–06 | Not started | baseline 475/475 native, 177/177 web | `abea356` | — |
| 08 | Documentation/acceptance | — | **In progress** | this document + part docs; Part 01 handoff recorded | `abea356` | Operator review |

No part is marked completed merely because it is planned.

## 9. Resumption instruction

A fresh session resuming Mission 13:

1. Read this master plan, the relevant part document, and its handoff section; verify current
   `git status`/`git rev-parse HEAD` in `/home/stark/source/alice` before assuming anything.
2. Read the authority docs listed in §1 and the part's Authority/scope section.
3. Re-run the part's entry-criteria verification (build + targeted suites) rather than trusting
   a previous handoff's claims.
4. Do **not** redo: the baseline measurement (§2), the architectural findings (§3), or any
   completed part whose handoff verifies against the current repository.
5. Preserve unrelated uncommitted changes (notably in `moriarty-one`).
6. Do not commit, push, merge or start an unapproved part. Planning authorization is not
   implementation authorization (`Stage_Handoff_Contract.md` §6).

## 10. Initial plan handoff (known state)

### Plan handoff — planning assignment

- **Disposition:** planning complete; awaiting operator acceptance.
- **Session:** `session-1798685620178-4r68u5`; TODOs recorded in this session (authority-doc
  reading: done; baseline establishment: done, with measured evidence).
- **Repository:** alice `main` @ `b396588`, clean tree; planning documents written **uncommitted**
  in `docs/signal_integrity/` (this file plus eight part documents).
- **Established:** baseline 475/475 native, 177/177 web; submit/notification/context/file/
  provider contracts verified in source; missing Markdown facility and missing operator
  acquisition capability documented; screenshot naming discrepancy recorded.
- **Outstanding decisions:** D1–D6 above.
- **Next authorized action:** operator reviews the plan and authorizes Part 01 (and decisions
  D1/D2). No implementation has begun.
- **Verification not performed:** live browser/engine acceptance (planning-only); Moriarty
  checkout test suites (its tree carries unrelated uncommitted work and is out of scope);
  `signal-composer.png` does not exist — recorded, not invented.