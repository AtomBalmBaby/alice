# Signal — Mission Composer Widget Specification

**Project:** Alice · **Mission:** 13 · **Status:** Approved design direction; implementation details to be planned against the repository

## 1. Visual authority

The operator will place the approved screenshot in `docs/signal_integrity/` (recommended filename `signal-composer.png`). Do not invent a substitute screenshot. This specification records the final approved iteration, not earlier concepts. The interactive mockup used illustrative files, provider/model names, token counts, successful acquisitions and simulated delays; none are production data or timing authorities.

### 1.1 Final anatomy

```
┌────────────────────────────────────────────────────────────────────┐
│ [file · name ×] [file · name ×] [ + Add file ]                    │
├────────────────────────────────────────────────────────────────────┤
│ **Formatted mission text**                                Camera │
│ - Compact Markdown content                                   Mic │
│ - Editable within the widget's available space              Send  │
├────────────────────────────────────────────────────────────────────┤
│ [Agent ▾] Provider ● [Jarvis ▾] Model [qwen4-… ▾]                 │
│ CTX 10.1% ────────────────────────────────────── 105.7k / 1.05M   │
└────────────────────────────────────────────────────────────────────┘
```

The diagram is schematic. Camera, microphone and send are icons only, arranged vertically at the right of the entry area. The bottom row has agent selection at the left, immediately before provider/online indicator, then the compact model selector. Keep field labels as needed to identify controls. The context meter is a thin, understated line with concise values. Use a tooltip for Ctrl+Enter on Send, not a permanently displayed keyboard hint.

- Compact padding around attachments and entry, with close gaps and minimal space to the widget edge. Attachment chips and Add file use thin 1 px outlines. Major dividers/outer frame generally use 2 px lines. The model selector must not expand to consume the whole available footer; truncate long names with an accessible full label/tooltip.
- No independent resize handle. The entry occupies the widget's allocated body; maintain the attachment and footer areas. Keep an accessible, usable editor for long text and small widget sizes. Reflow or scroll only where necessary, preserve all actions, and do not cause the page to overflow. No redundant box around the text editor; no decorative left accent in the composer.
- Preserve the existing page's title/chrome conventions where needed rather than adding a second heading or boilerplate explanation. No giant Submit button, walls of status prose or cosmetic progress numbers. Feedback should be concise, truthful and accessible.

## 2. Markdown entry

The composer accepts Markdown and displays formatted Markdown while preserving its source. The approved mockup used source editing on focus and formatted display while idle. This is an acceptable initial interaction; richer inline Markdown editing may be proposed only if it is a small, dependable solution that preserves exact source and normal editing. Do not require a separate preview pane or modify the operator's text merely to display it. Render through existing safe Markdown facilities where possible. Support ordinary paragraphs, emphasis, lists, code and headings; escape or sanitize untrusted content and deny unsafe script/HTML execution. Preserve line endings, pasted text, selection, undo and keyboard behavior to the extent the existing platform supports them. Empty input is visibly distinguishable; avoid HTML source being sent as prompt content. Verify multiline Markdown is transmitted as the intended original Markdown.

The Send icon and Ctrl+Enter submit through the same real operation. Ordinary Enter remains available for Markdown editing. Retain draft text and attachment choices on rejected or failed submission; do not clear until authoritative acceptance/commit. Use request/record correlation to prevent duplicate submissions in retries or repeated notifications. Do not invent a secondary persistent session history. Draft ownership and restoration follow existing session design; the plan must explicitly establish the correct behavior when switching, reconnecting or reloading (including how uncommitted drafts are recovered, if the existing engine supports them).

## 3. Session selectors and context meter

Agent, provider and model selection are authoritative session-scoped controls. Discover their actual existing semantics, operations and available choices. The sample Agent/Plan, Jarvis/Skynet and Qwen labels in the mockup are illustrative, not instructions to fabricate agent modes, provider entries or model support. Use the actual inventory. A provider selection and online/readiness indication come from the engine; connection readiness is not inferred from a selected name. Preserve explicit provider/model selection semantics, safe behavior during active inference, and visible error/refusal feedback. A provider does not silently switch the active session to a different model. Changes must apply to the correct session/page and survive reload according to the engine's established persistence contract.

The context meter reflects engine-reported active context usage and effective capacity, with an accessible descriptive tooltip if more detail is needed. Use the authoritative measurement/projection and distinguish estimated from measured where applicable. No browser token estimators, no separate accounting database, no candidate-side changes, no fabricated progress, and no assumption that simply attaching a file has increased the active prompt. It may transition visually when actual accounting changes; its number always corresponds to the engine's report. Provider changes and absent accounting must be shown truthfully. Do not modify context compaction or promotion logic to implement a visual meter.

## 4. File attachments and acquisition

### 4.1 Two explicit meanings

| Mode | Meaning |
|---|---|
| Reference (default) | Canonical reference to the workspace/file resource, resolved through Alice's existing authorized file capability when acquired. It is not an immediate copy of all contents into the active prompt. |
| Snapshot (Ctrl+drop) | Operator supplies the exact file contents at drop time as a retained acquisition/evidence item. The later model-facing content must not silently become a later on-disk revision. |

Use the Add file control to select an authorized file and create a reference by default. Drag and drop is a first-class requirement. Plain drop creates a reference; Ctrl+drop creates a snapshot (copy-like interaction). Indicate the selected interpretation dynamically over the drop target while the modifier changes. Use keyboard-accessible file selection, with an equivalent way to explicitly select snapshot mode where appropriate. The mapping is the design decision for this project; inspect host integration and test it. Never allow a drop to physically move, rename or delete the source. If the host cannot supply a trustworthy file reference/bytes for a requested mode, clearly refuse or offer the appropriate supported selection; do not silently perform the other mode. Distinguish references and snapshots visually (e.g. link vs. file icon). Integrate the actual workspace resolution rules rather than guessing filesystem paths from a basename or trusting unverified browser paths.

A snapshot is content-bearing evidence, not an arbitrary copy onto a new filesystem path and not a promise to send every byte to the provider. Use existing acquisition/persistence and presentation mechanisms; respect actual capability, workspace authorization and provider constraints. Retained evidence and model-facing presentation are distinct. Identify any missing contract in the plan. A minimal engine correction within attachment scope is permitted after plan acceptance; avoid separate candidate/context stores or another parallel memory path. In particular, do not manufacture ordinary model-driven tool results or unsettled model tool-delivery obligations for UI-only intent. Operator-triggered acquisitions need deliberate origin/correlation and correct handling of their delivery semantics.

### 4.2 Lifecycle and visual state

1. Selected/dropped: show a compact removable chip with identifiable filename and type. No fabricated progress. Merely selecting a reference is not acquisition. If a snapshot must be captured at drop to preserve the supplied revision, keep the draft acquisition separate from submitted session delivery.
2. Submission pending: preserve the instruction and attachment intent until acceptance. If submission fails, retain recoverable operator input and explain the real failure. Avoid orphaned duplicated attachment work on a retry.
3. Committed instruction: animate its representation to its canonical WAS record. Do not wait for the effect before continuing.
4. Pending acquisitions remain in the originating attachment area, scoped to the submitted instruction/session, not re-enqueued as new draft attachments. The new text editor may be used for the next intervention, subject to actual submission/admission rules. Prevent chip state from mixing two different instruction batches.
5. Acquisition underway: highlight the corresponding chip when actual engine evidence indicates work in progress. No invented progress percentage.
6. Acquisition success and commit: animate the individual chip to the correlated WAS record (completion order, including concurrent acquisition). Remove it from the pending queue without deleting existing history. If a destination is unavailable, update normally without motion. No animation should delay further work.
7. Acquisition failure: keep a truthful failed item with reason and actionable retry/remove behavior if supported. A retry must not repeat a completed acquisition or fabricate a record. Preserve exact snapshot identity where retry requires original bytes; if irrecoverable, tell the operator.
8. On reconnect/reload, reconstruct the relevant state from authoritative records; do not re-submit work simply because the browser is new, do not replay all historical animation, and do not show stale pending entries for another session.

File selection, cancellation, failed permission, nonexistent source, snapshot vs changed reference, multiple files, duplicate source names in different paths, session switches, and late/duplicated notifications must be addressed in the implementation plan. Attachment ids and action/record correlation come from actual engine contracts or a bounded extension. Do not assume a path alone uniquely identifies a particular acquisition.

## 5. Media controls — deliberately deferred

Show a camera and microphone in the right-hand action rail at their final positions. Both are visibly inactive/disabled, with accessible descriptions/tooltips stating that the feature is not yet available. Do not request photo, screen or microphone permissions, add fake captures, invoke placeholder capabilities, or implement audio transcription or multimodal model support as part of Mission 13. Do not interpret dropped media as supported image/audio acquisition if the engine cannot represent/process it; handle unsupported types truthfully under existing file capability rules.

Future intent: the image itself (not just a filename) moves from composer into its rendered WAS representation; audio has an analogous presentation. The inter-widget transition mechanism should permit alternate visual representations, without requiring their implementation now.

## 6. Cross-widget motion, theme and page integration

Follow `Signal_Integrity_Design.md`. Use independent source and destination widget instances, a visual-only overlay, stable identities and authoritative committed events. Motion adds the WAS accent at arrival, not in the text editor. Failure or lack of motion cannot block rendering or processing. Confirm source/destination geometry in mixed Classic/Signal layouts, session switches, scrolling and widget resize. No new WAS design is required to introduce the Signal composer; minimally adapt the existing history's record identity/presentation seam if needed and preserving its Classic appearance.

The same composer should be available in the standalone and Moriarty integration pages; the page chooses layout and session binding. Do not add Kate/KiCad-specific implementations in this mission. Do not hardcode mockup provider names, sample files or context values.

## 7. Acceptance checklist

- Visual comparison against supplied screenshot at representative wide, compact and IDE-host widths. Capture real before/after screenshots. Pixel differences due to host fonts are acceptable if the approved layout, density, and hierarchy are preserved; deviations with rationale require operator review.
- Operate every enabled control in a realistic environment. Verify disabled media controls perform no requests. Check keyboard navigation, Ctrl+Enter tooltip/action, multiline editing, safe Markdown display, focus and no duplicate send.
- Assert actual engine operations and outcomes for agent/provider/model, context reporting and attachments, including refusals. Test real persistence and correct origin/identity. No hardcoded sample data or mock behavior in production.
- Test plain drop and modifier drop through the actual browser/integration boundary, snapshot identity after a later source edit, reference resolution, authorization, pending/retry and multi-file completion order.
- Verify event-driven animations land on correlated WAS elements, work with Classic WAS and mixed widgets, do not delay engine state or work, and safely handle disabled motion, hidden destinations, reload, session switch and unexpected teardown. Test that completed failures do not animate as success.
- Verify the original Classic composer and surrounding widgets remain functionally unchanged; test old pages and configurations and the new widget in both deployment environments.
- All relevant targeted tests and full native/web regression suites must run; record real counts, exit codes, failing identities and limitations. Live visual and integration acceptance cannot be replaced by JS syntax checks or isolated DOM presence assertions.
