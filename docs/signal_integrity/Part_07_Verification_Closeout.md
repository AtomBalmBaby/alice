# Part 07 — Targeted Tests, Live Control Operation, Regression and Full-Suite Closeout

**Mission:** 13 · **Status:** Not started (planned) · **Depends on:** Parts 01–06 · **Operator decisions:** none new

## 1. Identity and goal

Run the mission's verification closeout: targeted automated tests for every implemented part,
live control operation in realistic environments, mixed-theme/host/session regression
verification, and the full native/web suite closeout with real counts. Expected observable
result: recorded verification evidence satisfying `Signal_Composer_Specification.md` §7 and
`Stage_Handoff_Contract.md` §5, with no weakened tests, skipped concealment or arbitrary limits.

## 2. Entry criteria and dependency evidence

- Parts 01–06 handoffs verified against current repository state.
- Baseline identities: native `ctest` 475/475, web `node --test` 177/177 at `b396588` (master
  plan §2). Regression classification compares against this measured baseline at the actual
  starting revision; pre-existing failures are recorded with isolated comparison evidence, never
  dismissed; repeated isolated passes alone do not prove concurrent failures harmless; hangs are
  investigated, not dismissed as timing.

## 3. Authority and scope

- Authority: `Signal_Composer_Specification.md` §7 (acceptance checklist);
  `Stage_Handoff_Contract.md` §5 (evidence and regression discipline);
  `docs/native-engine/Native_Coding_Conventions.md` for any native test code.
- Authorized: new targeted tests establishing real behavior (not CSS classes, editor diagnostics
  or mocks returning desired flags); live production-path verification; full suites.
- Excluded: test weakening; eliminating scenarios as incidental cleanup; arbitrary resource
  ceilings solely to make a test pass; JS syntax checks or isolated DOM presence assertions as
  acceptance substitutes; certifying an untested environment.

## 4. Concrete verification procedures

1. **Native:** `cmake -S engine -B engine/build`; `cmake --build engine/build`;
   `ctest --test-dir engine/build` — record real counts, exit code, failing identities.
2. **Web:** `node --test engine/web/tests/*.mjs` — record real counts, exit code.
3. **Live standalone:** run `engine/build/alice-engine --engine` with isolated
   `--engine-storage-root` and `--engine-port`; operate every enabled control in a realistic
   environment; verify disabled media controls perform no requests; keyboard navigation,
   Ctrl+Enter tooltip/action, multiline editing, safe Markdown display, focus, no duplicate send.
4. **Live Moriarty/VS Code:** operate the integration page through the actual extension boundary;
   verify real browser drag/drop (plain and Ctrl+drop), snapshot identity after a later source
   edit, reference resolution, authorization, pending/retry, multi-file completion order.
5. **Visual acceptance:** real before/after screenshots against the approved screenshot at
   representative wide, compact and IDE-host widths; layout/density/hierarchy preserved;
   deviations with rationale for operator review.
6. **Mixed-theme/host/session regression:** animations land on correlated WAS elements with
   Classic WAS and mixed widgets; do not delay engine state or work; disabled motion, hidden
   destinations, reload, session switch, unexpected teardown handled safely; completed failures
   never animate as success; original Classic composer and surrounding widgets functionally
   unchanged; old pages and configurations tested; new widget in both deployment environments.
7. **Engine outcome assertions:** actual operations and outcomes for agent/provider/model,
   context reporting and attachments including refusals; real persistence and correct
   origin/identity; no hardcoded sample data or mock behavior in production.

## 5. Acceptance criteria

- All targeted tests and full suites run; real counts, exit codes and failing identities recorded.
- Live acceptance in **both** environments; if one is unavailable, the missing acceptance and how
  to perform it are explicitly recorded — the untested environment is not certified.
- Conflicting-test classification documented with baseline comparison evidence.
- Exit condition: closeout evidence complete and truthful; stop and hand off.

## 6. Handoff

```markdown
## Part 07 — Handoff

### Identity and disposition
- Part ID/title: 07 — Verification Closeout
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
| Full native suite | | | | | | |
| Full web suite | | | | | | |
| Live UI standalone acceptance | | | | | | |
| Live UI Moriarty acceptance | | | | | | |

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