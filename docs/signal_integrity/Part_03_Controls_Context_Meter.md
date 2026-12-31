# Part 03 — Session Controls, Authoritative Context Meter, Inactive Media Icons

**Mission:** 13 · **Status:** Not started (planned) · **Depends on:** Part 02 · **Operator decisions:** none new

## 1. Identity and goal

Wire the composer footer's real agent/provider/model/online controls to the engine's existing
authoritative contracts, present the thin context meter from engine-reported accounting only,
and render camera/mic as visibly inactive placeholders with honest behavior. Expected observable
result: every enabled control operates against real engine state; the meter always corresponds
to the engine's report; disabled media controls perform no requests.

## 2. Entry criteria and dependency evidence

- Part 02 handoff verified; composer geometry exists.
- Baseline suites green.
- Established contracts (master plan §3.2): `inference.providers`, `inference.models`,
  `agent.status`, `agent.pause/resume/stop/cancel`, `agent.auto_continue`,
  `agent.repetition_lookback`, `agent.reasoning_budget`; `session.context` accounting
  (`accountingValue`/`contextSummaryValue`, measured-vs-estimated distinction);
  `providers.js` `adoptSessionSelection` adoption pattern.

## 3. Authority and scope

- Authority: `Signal_Composer_Specification.md` §3 (selectors and meter), §5 (media deferred);
  `Signal_Integrity_Design.md` §2 (engine owns provider/model selection and accounting).
- Relevant paths: `engine/web/js/widgets/providers.js`, `engine/web/js/widgets/context.js`,
  `engine/web/js/widgets/agent.js`, `engine/src/session_capabilities.cpp` (declarations
  ~2505–2600).
- Authorized: composer footer controls bound to existing operations; meter reading
  `session.context`; notification-driven refresh via existing topics (`session.context`,
  `mission.commander`, `session.activity`); camera/mic disabled icons with accessible
  descriptions/tooltips.
- Excluded: no context-policy changes, no compaction/promotion changes, no fabricated progress,
  no browser token estimators, no new accounting subsystem, no media permissions/capture/
  transcription/multimodal work, no provider silently switching the session's model.
- Compatibility: existing `providers.js` panel and `context.js` widget remain unchanged.

## 4. Concrete implementation steps

1. Footer Agent selector: use the actual existing agent control inventory (Mission Commander
   state, auto-continue, pause/resume) — do not fabricate "Agent/Plan" modes from the mockup.
2. Provider + online indicator: engine-reported provider selection and connection readiness
   (`inference.providers` plus readiness); readiness is never inferred from a selected name.
   Compact Model selector from `inference.models`, truncated with accessible full label.
3. Context meter: thin subtle line with concise values from `session.context` accounting
   (occupied tokens, capacity, estimated-vs-measured distinction), accessible descriptive
   tooltip; transitions visually only when actual accounting changes; provider changes and
   absent accounting shown truthfully.
4. Camera/mic: final positions in the right rail, visibly inactive/disabled, accessible
   tooltips stating the feature is not yet available; zero requests issued (test asserts this).
5. Safe behavior during active inference; visible error/refusal feedback from real operations.
6. Tests: control operations against real capability contract (native-backed where the web test
   harness supports it), meter accounting identity, provider-change truthfulness, disabled-media
   no-request assertion.

## 5. Verification and acceptance

- Web suite baseline 177 plus new tests, all passing; native suite unchanged at 475.
- Targeted tests with exact identities; live control operation verified with Part 07.
- Exit condition: controls real, meter authoritative, media inert, suites green.

## 6. Handoff

```markdown
## Part 03 — Handoff

### Identity and disposition
- Part ID/title: 03 — Session Controls, Authoritative Context Meter, Inactive Media Icons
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