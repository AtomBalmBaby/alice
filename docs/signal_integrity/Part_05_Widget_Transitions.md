# Part 05 — Independent Widget Motion and Session-Picker Restoration Seam

**Mission:** 13 · **Status:** Not started (planned) · **Depends on:** Parts 02, 04 · **Operator decisions:** none new (scope assessment may defer restoration integration)

## 1. Identity and goal

Implement the reusable presentation-only inter-widget transition mechanism: composer draft →
committed WAS record and attachment chip → correlated acquisition record motion, driven by real
committed engine events, with a page-level seam for session-picker-to-history restoration motion.
Expected observable result: motion is ephemeral visual overlay only; Alice never waits for FX;
with effects disabled, hidden, interrupted or offscreen, state remains correct and fully usable.

## 2. Entry criteria and dependency evidence

- Parts 02 and 04 handoffs verified; record/acquisition identity contract established.
- Baseline suites green.
- Established: `conversation.js` presents records with stable `id`/`seq` identity and
  `committedById` dedup; `session.records` notifications drive incremental retrieval;
  `Signal_Integrity_Design.md` §5 trigger/destination matrix and §5.2 guarantees.

## 3. Authority and scope

- Authority: `Signal_Integrity_Design.md` §5; `Signal_Composer_Specification.md` §6.
- Relevant paths: `engine/web/js/widgets/conversation.js` (record rendering seam),
  `engine/web/js/app.js` (notification dispatch), Part 04 acquisition identities.
- Authorized: a small page-local presentation-only mechanism matching source visual elements to
  destinations by stable event/record/attachment identity, acquiring geometry, creating a
  temporary overlay, revealing/reconciling the real destination on arrival; WAS accent added at
  arrival, not in the editor; reference files animate individually in observed completion order;
  recompute/settle or omit on resize/scroll/layout change; cleanup on widget disposal, session
  switch and page teardown.
- Excluded: persistence, execution scheduling, result delivery, session restoration semantics in
  the mechanism; CSS selectors tied to one theme's DOM as a universal engine contract; one
  animation per thousands of records for large history; implementing the mockup's simulated timer
  sequence as production logic; redesigning WAS or the session picker in this assignment.
- **Scope assessment obligation:** determine whether existing Classic WAS widgets can support
  the restoration visual without invasive change. If integration requires later redesigned WAS
  or session picker, preserve the design contract, expose the seam, report the deferred
  integration explicitly, and do not redesign those widgets now.

## 4. Concrete implementation steps

1. Transition triggers: engine confirms the committed operator record (instruction motion) and
   confirms successful identity-correlated acquisition (file motion) — through the existing
   notification/record contracts, never animation callbacks.
2. Motion representation: lift away from origin, travel toward the actual record, settle and
   acquire the record's left accent; ~350–500 ms, smooth easing; no artificial delay to engine work.
3. Guarantees per Design §5.2: no effect completion/timer/frame/repaint authorizes a capability,
   advances agent state, settles delivery, changes active context or releases an execution lock;
   scope by page/widget instance, active session and correlated ID; ignore stale events for a
   previously selected session; never animate data into a different session; animate new relevant
   events once per active presentation; duplicates/reconnects/refreshes/historical replay cause no
   duplicate records or repeated acquisitions; a deliberate session-load effect is distinct from
   reenacting historical send/acquisition effects; missing destination/hidden widget/failed
   animation/changed layout settles immediately; honor reduced-motion preferences.
4. Session-picker restoration seam: expose the mechanism's destination/geometry contract for the
   newly visible WAS viewport; animate the visible viewport or a representative group, never one
   animation per record; do not gate loading, render completion or operation on the effect.
   Record the scope assessment outcome (implemented vs. conditionally deferred) in the handoff.
5. Tests: trigger-from-real-event tests; FX-independence tests (engine state correct with effects
   disabled); stale-session ignore; no duplicate replay on reconnect; failed acquisition never
   animates as success; cancellation/cleanup on teardown; reduced-motion path.

## 5. Verification and acceptance

- Web suite baseline 177 plus new motion tests, all passing; native suite unchanged.
- Live: motions land on correlated WAS elements in mixed Classic/Signal layouts; session switch,
  scrolling and widget resize handled safely; no engine delay observed.
- Exit condition: mechanism real and event-driven; guarantees tested; restoration seam exposed
  with an explicit scope assessment; suites green.

## 6. Handoff

```markdown
## Part 05 — Handoff

### Identity and disposition
- Part ID/title: 05 — Independent Widget Motion and Session-Picker Restoration Seam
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