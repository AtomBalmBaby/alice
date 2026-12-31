# Mission 13 — Signal Integrity: Implementation Planning Assignment

**Session title:** Mission 13 — Signal Integrity — Implementation Planning

## Objective

Produce a comprehensive, repository-grounded, multi-part implementation plan for the first Signal-themed universal mission composer, preserving the current working Classic widgets, establishing a reusable theme and presentation-only inter-widget transition foundation, and supporting the same universal composer on the standalone Alice interface and Moriarty/VS Code integration page.

This is **planning and investigation only**. Do not implement production code in this assignment. The operator will review the plan and authorize its parts separately. Work autonomously through the planning investigation; do not stop merely to request approval of an obvious inspection or planning step.

## Mandatory design authority

Read in full:

- `docs/DESIGN-PRINCIPLES.md`
- `docs/ARCHITECTURE.md`
- `docs/native-engine/Native_Coding_Conventions.md` (where native changes are relevant)
- `docs/signal_integrity/Signal_Integrity_Design.md`
- `docs/signal_integrity/Signal_Composer_Specification.md`
- `docs/signal_integrity/Stage_Handoff_Contract.md`
- The operator-supplied approved composer screenshot in `docs/signal_integrity/`.

Inspect existing design/implementation documents relevant to session routing, web widget composition, provider/model selection, context reporting, WAS/NOW, notification/event identity, native file capabilities, application participant/project integration, and the current Moriarty page. Use actual repository evidence rather than assumptions. If there is no screenshot or a required document is missing, explicitly record the missing authority and request it at plan review; do not invent one. The screenshot governs visual appearance, the supplied design docs govern behavior and architecture.

Established decisions:

1. Classic is the existing widget family. Organize it mechanically and retain the original appearance and behavior. Signal is the first new theme family, not an app or a widget. The composer is its first widget. A page default and independent widget presentation selection permit mixed themes; future themes may look very different.
2. Universal widget logic does not belong to a particular application. Standalone and Moriarty use the same Signal composer. Pages are application/session-specific compositions of universal widgets; future Kate, KiCad and other integrations must not require copies of the composer. Reconcile conceptual application/session endpoints with existing routing instead of inventing an incompatible API.
3. Approved layout: sparse file-chip rail across the top, single borderless-internally Markdown entry area sized by its widget, vertical camera/mic/send icons along the right, Agent before Provider/online and compact Model in the footer, thin subtle context meter; Ctrl+Enter is a Send tooltip and shortcut, not permanent text. Strong structural borders and thin control/file-chip borders. No draggable entry resize handle.
4. Camera and microphone controls are inactive placeholders for future functionality. No real or simulated capture, upload, transcription, image rendering or model multimodal work for these controls in production during Mission 13. Plan their appearance and honest inactive behavior, not their underlying implementation.
5. Drag/drop is mandatory: default reference, Ctrl+drop snapshot (exact supplied contents), explicit visual indication of the active interpretation and accessible file selection. No movement/deletion of originals. Native acquisition and authoritative persistence; no undocumented substitution of one mode for the other.
6. Message and attachment motion into WAS follows real correlated engine events. Widgets remain independent. Include a reusable page-level transition seam for session-picker-to-history restoration motion and assess whether it can be realized without redesigning the old widgets. **Alice never waits for visual FX.** Do not require animation completion, visual observation or client presence for any engine action.
7. No new accounting subsystem; use authoritative context values. No context policy changes, fabricated progress or delivery obligations introduced by the UI. Do not create a parallel session state, memory or capability execution system.

## Investigation and planning method

1. Inspect the current branch, exact revision and working tree. The operator reports the preceding merge complete; verify instead of assuming. Preserve existing changes. Identify the current frontend, engine and integration architecture before proposing paths, classes or APIs. Inventory relevant tests and commands. Establish a real baseline if the workspace supports it, documenting exact commands, exit/summary and any unrun checks. Avoid unrelated investigations. Do not create linked Git worktrees or touch another checkout without operator authorization.
2. Trace actual session binding, composer submit/persist/notify path, WAS rendering/identity, provider/model/agent control contracts, active-context reporting, native file resolution and evidence flow, and the host integration as far as present in the checkout. Identify what already works, what merely exists in presentation, and what truly requires a bounded engine-side extension. In particular, prove the acquisition origin/correlation and delivery semantics are correct for operator attachments; do not route a speculative acquisition into ordinary undelivered model tool results. Record concrete path/symbol evidence and any limitations.
3. Establish the screenshot-to-widget visual and behavior requirements—including mixed Classic history and Signal composer, compact/IDE layouts and the session transition case. Identify the minimal design seams for theme styles, widget registration, layout selection, cross-widget transition identities and environment-specific file drop handling. Do not design an overly generic framework. Specify what must be implemented now versus left for future widgets or applications.
4. Investigate actual host/browser drag-and-drop and authorized workspace reference/snapshot handling, including unavailable host paths, changed sources, persisted byte identity, and error/retry behavior. Do not presume the browser exposes absolute paths or that a provider accepts arbitrary binary files. If there is a genuine missing capability, document it and propose the smallest appropriate extension for operator acceptance rather than declaring a no-op UI feature.
5. Prepare the durable multi-part implementation plan with clear dependencies and acceptance gates. Use the mandatory structure in `Stage_Handoff_Contract.md`; every part must have a handoff/status section with exact verification obligations and continuation details. Structure parts so fresh sessions can execute them independently and prior work does not need to be rediscovered. Identify which stages require operator decisions, and distinguish planning assumptions from established observations.

The implementation plan must cover at least the following workstreams (you determine the appropriate part boundaries and order from the code, not a speculative sequence):

- Classic organization and backward compatibility; Signal theme foundation and widget/page selection.
- Approved composer geometry and safe editable/rendered Markdown.
- Actual agent/provider/model/online controls and authoritative context meter; media icons inactive.
- Add-file, drag/drop reference/snapshot lifecycle, persistence and correlation; legitimate engine changes only when necessary for this requirement.
- Independent widget motion and correct commit/acquisition triggers; graceful no-animation path; session-picker restoration motion contract and scope assessment.
- Reuse in the existing standalone and Moriarty/VS Code application/session pages; no future app implementations now.
- Targeted automated tests, live control operation, mixed-theme/host/session regression verification, and full native/web suite closeout.
- Documentation, part handoffs, acceptance and outstanding limitations.

## Deliverables

Write `docs/signal_integrity/Mission_13_Implementation_Plan.md`, with linked part documents in the same directory if appropriate. The master plan must include a status/dependency index, requirements-to-test/part coverage, a repository-specific baseline, implementation details and exact acceptance criteria, as specified in `Stage_Handoff_Contract.md`. Include pre-created part handoff sections/templates and an initial plan handoff with known state, evidence, outstanding decisions and next authorized action. Use persistent session TODOs for independently verifiable planning tasks and record their evidence when available. Do not pretend TODOs exist or mark work complete if the operation is unavailable; note the limitation.

The plan is to be sufficient for implementation by a fresh session with minimal rediscovery. No production implementation, no speculative refactor, no changes to compaction, no unrelated fixes, no new external integrations, no test weakening, no arbitrary resource ceilings, no broad formatting churn. Prefer native capabilities for source inspection; use managed Bash for builds/tests and tasks that truly require it. Use compact scoped reads and searches; keep large outputs in retained evidence rather than flooding the model. Do not silently begin an unrelated mission.

## Disposition

Complete the investigation and plan autonomously. Hold the new planning documents uncommitted for operator acceptance. Do not commit, push, merge, or begin implementation. End with an accurate summary of the plan paths, part IDs, established baseline, significant architectural findings, unresolved decisions, and any verification not performed. Explicitly distinguish a complete planning assignment from an unimplemented mission. Declare `await_operator` when the plan is ready or a genuine unresolvable blocker prevents completion.
