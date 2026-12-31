# Part 08 — Documentation, Part Handoffs, Acceptance and Outstanding Limitations

**Mission:** 13 · **Status:** In progress (planning documentation) · **Depends on:** none (continues alongside implementation parts) · **Operator decisions:** D6 (commit policy)

## 1. Identity and goal

Maintain the durable documentation surface of Mission 13: the master plan status index, part
handoffs, acceptance tracking and the outstanding-limitations record. Expected observable
result: documentation, repository revision, session TODOs and actual evidence agree; a fresh
agent can read the plan and one relevant handoff, verify Git status, and proceed without
replaying any previous conversation.

## 2. Entry criteria

- This planning assignment produced the master plan and eight part documents, held
  **uncommitted** in `docs/signal_integrity/`.
- Planning authorization is not implementation authorization; documentation upkeep continues
  as parts execute under separate operator authorization.

## 3. Authority and scope

- Authority: `Stage_Handoff_Contract.md` §2 (plan organization), §4 (handoff template),
  §6 (fresh-session handoff and operator control).
- Authorized: relative links between master plan and parts; single authoritative status index;
  durable handoff record per completed or interrupted part; no redundant copies of requirements,
  enormous append-only logs or conflicting status sources; design docs referenced as authority
  rather than duplicated.
- Excluded: committing, pushing or merging without explicit operator authorization; claiming a
  commit occurred merely because it was planned; no outside-worktree inspection or changes; no
  linked worktrees without operator permission.

## 4. Ongoing responsibilities per executed part

- Update the master plan status table (stable part IDs, status, evidence link, last verified
  revision, uncommitted working-tree evidence, next action).
- Complete the part's handoff section from actual results, not projected success.
- Record Git branch/revision and actual modified/untracked paths when work remains uncommitted.
- Keep unrelated fixes in a separate backlog; do not derail the mission.
- When a part is incomplete, retain the precise resumption point and evidence instead of
  asserting completion.

## 5. Acceptance and limitations tracking

- Operator acceptance is distinguished from implemented and from verified.
- Outstanding limitations recorded honestly: screenshot naming discrepancy (D1), missing Markdown
  facility (D2), missing operator acquisition capability (D3), snapshot persistence semantics
  (D4), routing/binding convention (D5), commit policy (D6), Moriarty checkout's unrelated
  uncommitted changes, live-acceptance obligations per environment.
- Exit condition for the planning assignment: master plan and part documents complete and ready
  for operator acceptance. Exit condition for the part: handoffs complete, index agrees with
  repository state, limitations recorded.

## 6. Handoff

```markdown
## Part 08 — Handoff

### Identity and disposition
- Part ID/title: 08 — Documentation, Handoffs, Acceptance and Limitations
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