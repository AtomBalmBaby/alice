# Signal Integrity — Widget and Theme Architecture

**Project:** Alice · **Mission:** 13 · **Status:** Operator design authority for implementation planning

## 1. Purpose and non-goals

Introduce Alice's first new themed widget, the mission composer, without dismantling the existing web interface. Establish a reusable foundation for progressively replacing or adding widgets, for multiple application-specific pages, and for meaningful inter-widget motion. The operator's approved screenshot and the interaction description in `Signal_Composer_Specification.md` are the visual and behavioral authority.

Alice is an application-independent agent engine, not a VS Code-specific chatbot. The engine remains the authority for session identity, committed records, current activity, capability execution, provider/model selection, and context accounting. Presentation must not become another source of execution truth. A UI disconnected from the engine cannot prevent it from progressing.

Non-goals: a wholesale interface rewrite; redesign of WAS or NOW; context-management changes; new model/provider capabilities; adding image or audio processing; a new layout editor; a generic animation framework beyond the demonstrated use cases; migration of unrelated architecture; source decomposition or cleanup unrelated to the mission.

## 2. Separate concerns

| Concern | Responsibility | Must not own |
|---|---|---|
| Engine/session | Durable session state, WAS, NOW, capability execution, context projection, authoritative events | DOM, timing of effects, theme |
| Universal widget | Presents a coherent function and binds the existing engine contracts | Application-specific placement, duplicated engine state |
| Theme family | Visual conventions; widget presentations where a family calls for different geometry | Agent behavior, capability choice, session authority |
| Page/layout | Selects and arranges widget instances; binds them to the intended session and application | A second version of widget or engine behavior |
| Application integration | Session routing/binding and application-specific capability access | Forked copies of universal widgets |
| Visual transition mechanism | Optional, ephemeral visual motion between widget instances | Persistence, execution scheduling, result delivery, session restoration |

Universal does not mean that every widget fits every page, nor that each theme must supply every widget immediately. Theme presentation and layout may legitimately change substantially; common behavior should be reused rather than copied. Do not force implementation abstractions before they have a real use. The first concrete case is the Signal composer.

## 3. Theme families

### 3.1 Classic

Classic is the existing widget collection and appearance. Organize it under a named base theme using the project's actual frontend conventions. Preserve its behavior, controls, existing layouts and functionality. Mechanical grouping, stylesheet scoping and registration changes are allowed; unrelated edits, visual redesigns, renaming public engine operations, and changing semantics are not.

Classic remains a fully usable baseline and fallback. In particular, the old composer remains available. Do not delete it when Signal is introduced. Do not alter an old widget's behavior merely to satisfy the new presentation. Shared contracts may be extended only where needed and with backward-compatibility tests.

### 3.2 Signal

Signal is the first new theme family. It is not the name of a particular widget, and it is not an application page. The composer is its first deliverable. Future families may offer radically different layouts and treatments.

Signal's design language is a compact precision instrument: dark graphite, small radii, restrained accent, close spacing, consistent icons, meaningful state, and minimal permanent text. Use shared scoped CSS variables/rules for visual decisions rather than repeating arbitrary color literals throughout widget code. Example initial palette from the approved mockup (illustrative until reconciled with the screenshot):

| Semantic token | Initial value / direction |
|---|---|
| Main surface | #171924 |
| Raised surface | #1B1E2B |
| History background | #12141D (not a redesign requirement for Classic) |
| Primary text | #E2E7F0 |
| Muted text | #99A2B6 |
| Structural border | #434457, generally 2 px |
| Control / file chip border | subtle neutral or muted violet, generally 1 px |
| Primary accent | #A299F9 |
| Connected / success | muted green, e.g. #75D7B0 |
| Pending / caution | restrained amber, where appropriate |
| Failure | restrained red with a readable status |
| Spacing | compact, predominantly 4–6 px |
| Corners | restrained, approximately 3–6 px |
| Type | readable sans-serif; monospace for telemetry or identifiers as appropriate |
| Motion | short, directional, event-driven; never required for comprehension or behavior |

Do not blindly apply every sample token to every element. Use contrast, focus visibility, legibility and visual acceptance to settle exact values. Structural hierarchy, thin attachment borders, and removal of redundant container chrome are intentional. Colors must not be the only indication of state. Icons use an appropriate consistent existing icon mechanism or a minimal local accessible equivalent; no unnecessary remote dependency.

### 3.3 Selection and coexistence

Provide a documented way to select a registered presentation for a widget instance and a page-level default. A page may have mixed Classic and Signal widgets. Missing Signal implementations fall back to Classic, unless the page deliberately omits the widget. Keep fallback observable enough for developers to diagnose configuration; no silent behavioral substitution between unrelated widget types. Preserve current persisted layouts and settings, or document any compatibility steps and verify them. Do not assume the exact registration or configuration API before inspecting the existing code.

## 4. Application pages and session integration

Alice serves multiple independently bound application pages. Examples include the standalone interface, Moriarty/VS Code, Kate, and KiCad. Intended conceptual application/session routes include `/moriarty-<sessionid>`, `/kate-<sessionid>` and comparable forms. These are design examples, not an instruction to replace existing URLs or to invent an incompatible public route. Inspect existing client/participant/session routing and propose the compatible binding and path convention. Do not confuse an application participant ID, engine session ID and project ID.

A page may choose different widgets, theme defaults, arrangements, and relevant application capabilities. Its session binding must scope provider/model, history, activity, attachment requests and transitions correctly. A widget must never read or alter another session merely because another page uses the same type of widget.

The standalone and Moriarty integration pages must reuse the same Signal composer implementation. The integration may provide a minimal environment adapter for host-specific drag/drop, file reference resolution or event routing where genuinely needed. Continue to use the existing web/IDE integration and authority boundaries. Do not add desktop integrations for Kate/KiCad in Mission 13; design so they can be added without copying the composer.

## 5. Inter-widget visual transition contract

The composer and WAS history are independent widgets. Neither owns the other's DOM, lifetime or execution flow. A page-local presentation-only mechanism can match a source visual element to a destination by a stable event/record/attachment identity, acquire their geometry and create a temporary overlay representation. On arrival, reveal or reconcile the real destination. Preserve normal content rendering and scroll behavior. The overlay is ephemeral; it is not an extra data or event store. Do not use CSS selectors tied to a single theme's DOM as a universal engine contract.

### 5.1 Trigger and destination matrix

| Transition | Origin | Destination | Authority / trigger |
|---|---|---|---|
| Instruction | Composer draft | Corresponding committed WAS record | Engine confirms the committed operator record |
| File acquisition | Attachment chip | Corresponding committed acquisition/evidence record | Engine confirms successful, identity-correlated acquisition |
| Session selection/restoration | Session picker or selected session representation | Newly visible WAS viewport | Actual restoration data becomes visible; never a simulated engine load |
| Future image | Thumbnail | Rendered image record | Future committed acquisition; not implemented here |
| Future audio | Audio representation | Corresponding rendered audio record | Future committed acquisition; not implemented here |

For instruction/file motion, the visual representation should lift away from its origin, travel smoothly toward the actual record, then settle and acquire the record's left accent. Reference files move individually, in observed completion order. The window/viewport may resize, scroll or change during flight; safely recompute/settle or omit the animation rather than corrupting the page. The actual record is always available through normal rendering, including on reduced-motion settings.

Session-picker-to-history motion is a desired presentation capability of the same mechanism. For a large history, animate the visible viewport or a representative group; do not create one animation per thousands of records. If integration requires the later redesigned WAS or session picker, preserve the design contract and expose the seam, report the deferred integration explicitly, and do not redesign those widgets during this assignment. The plan should identify whether the existing widgets can support the visual without invasive change. Do not gate loading, render completion, or operation of a session on this effect.

### 5.2 Essential guarantees

- **Alice never waits for visual FX.** No effect completion, animation callback, timer, frame or repaint authorizes a capability, advances agent state, settles delivery, changes active context, or releases an execution lock.
- The engine is not aware of animation completion. Effects cannot alter or delay database commits. Inference and acquisition continue even if no page is open.
- UI actions and authoritative data updates do not depend on animations. With effects disabled, unavailable, interrupted or offscreen, state remains correct and fully usable.
- Scope transitions by page/widget instance, active session and correlated record/acquisition ID. Ignore stale events for a previously selected session. Never animate data into a different session.
- Animate new relevant events once per active presentation; duplicate events, reconnects, refreshes, and historical replay must not cause duplicate records or repeated acquisitions. A deliberate session-load effect is distinct from reenacting historical send/acquisition effects.
- A missing destination, hidden widget, failed animation or changed layout must settle immediately to correct visual state. Honor reduced-motion preferences. Use cancellation/cleanup on widget disposal, session switch and page teardown.
- Timing is a visual choice, approximately 350–500 ms for individual transfers, with smooth easing and no artificial delay to acquisition or engine work. Do not implement the mockup's simulated timer sequence as production logic.
- Avoid adding speculative subsystems, extensive configuration, or unnecessary new dependencies. Prefer a small mechanism integrated with actual DOM and notification contracts, and adapters where justified by the existing architecture.

## 6. Design authority and change control

Read this file, `Signal_Composer_Specification.md`, `Stage_Handoff_Contract.md`, and the supplied screenshot in `docs/signal_integrity/` alongside existing repository design authority. The screenshot governs appearance; these documents govern behavior and architecture. If screenshot micro-detail conflicts with an explicit behavioral requirement, preserve the latter and report the visual adjustment. If an existing contract prevents the design, establish evidence and propose a bounded correction; do not silently substitute a different design. Ask the operator for decisions that expand scope or change semantics.
