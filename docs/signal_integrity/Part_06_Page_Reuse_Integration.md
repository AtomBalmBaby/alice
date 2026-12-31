# Part 06 — Standalone and Moriarty/VS Code Page Reuse and Binding

**Mission:** 13 · **Status:** Not started (planned) · **Depends on:** Parts 01–05 · **Operator decisions:** D5

## 1. Identity and goal

Make the same Signal composer implementation available on the standalone web page and the
Moriarty/VS Code integration page through page-level composition and session binding, without
copies of universal widget logic, and reconcile conceptual application/session endpoints with
existing routing. Expected observable result: both pages render the same composer bound to their
correct session; no forked widget copies; no Kate/KiCad implementations added.

## 2. Entry criteria and dependency evidence

- Parts 01–05 handoffs verified.
- Alice baseline green; **Moriarty checkout caveat:** `/home/stark/source/moriarty-one` is at
  `75a736218d3e8cd530e2c5bcc029c53191e7cb50` with **unrelated uncommitted changes**
  (`managed-command-contract.ts`, `tool.ts`, `managed-execution.ts` modified; untracked `build/`
  and a standalone test) — preserve untouched; verify entry state rather than assuming.
- Established: `moriarty-one/engine/web/` duplicates Alice's web widgets (composer.js identical;
  app.js differs only in storage keys and one missing lifecycle branch); Moriarty extension host
  (`native-engine-host.ts`, participant `moriarty-extension-<pid>-<n>`), `agent-chat-service.ts`
  submits through `session.agent.submit`, `workspace-registration.ts` registers the workspace as
  an engine project; engine static hosting serves one `webRoot` with `/` → `/index.html` and no
  application/session-scoped routes (`web_session.cpp:590`).

## 3. Authority and scope

- Authority: `Signal_Integrity_Design.md` §4 (application pages and session integration);
  `Signal_Composer_Specification.md` §6.
- Authorized: page composition selecting widget instances/themes per page; session binding
  scoping provider/model, history, activity, attachment requests and transitions correctly; a
  minimal environment adapter for host-specific drag/drop, file reference resolution or event
  routing where genuinely needed; a compatible binding/path convention reconciled with existing
  routing (D5). Do not confuse application participant ID, engine session ID and project ID.
- Excluded: replacing existing URLs with invented incompatible public routes; Kate/KiCad or other
  application implementations now; desktop integrations; hardcoded mockup provider names, sample
  files or context values; widget reading/altering another session because another page uses the
  same widget type.
- Compatibility: existing web/IDE integration and authority boundaries continue unchanged.

## 4. Concrete implementation steps

1. **Binding convention proposal (D5):** inspect existing static hosting and participant routing
   and propose the compatible form — options include query-parameter binding on the existing
   page, a second HTML entry per application, or minimal route support in static serving. The
   conceptual `/moriarty-<sessionid>` forms are design examples, not an instruction to replace
   existing URLs. Do not invent an incompatible API.
2. **Shared composer:** remove the duplicate-widget divergence between Alice's `engine/web` and
   Moriarty's copy for the composer (shared implementation or synchronized single source), so
   future integrations never copy the composer.
3. **Page composition:** each page chooses widgets, theme defaults, arrangement and relevant
   application capabilities through the Part 01 registration seam; standalone keeps its canvas
   layout; Moriarty provides IDE-layout arrangement and its host adapter for drag/drop and
   workspace file resolution.
4. **Session binding scope:** the composer on each page binds to that page's session; provider/
   model, history, activity, attachment requests and transitions are scoped to it; a widget never
   touches another session.
5. Tests: cross-page reuse (same composer implementation), binding isolation (no cross-session
   leakage), routing compatibility, Moriarty integration through the actual extension boundary.

## 5. Verification and acceptance

- Both deployment environments: live standalone page and Moriarty/VS Code integration operated
  with the real engine; acceptance cannot be certified for an untested environment.
- Web/native suites green with new integration tests.
- Exit condition: same composer on both pages, bound correctly, no copies, suites green.

## 6. Handoff

```markdown
## Part 06 — Handoff

### Identity and disposition
- Part ID/title: 06 — Standalone and Moriarty/VS Code Page Reuse and Binding
- Status: [Not started / In progress / Blocked / Implemented, verification pending / Verified / Accepted / Deferred]
- Session ID / associated TODO IDs:
- Date/time and agent/provider (if useful):
- Entry Git branch / revision (both checkouts):
- Exit Git branch / revision (both checkouts):
- Working tree (both checkouts; preserve moriarty-one unrelated changes):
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
| Live UI / engine acceptance (standalone) | | | | | | |
| Live UI / engine acceptance (Moriarty/VS Code) | | | | | | |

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