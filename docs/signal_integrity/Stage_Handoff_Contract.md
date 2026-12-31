# Signal Integrity — Multi-Part Plan and Stage Handoff Contract

**Project:** Alice · **Mission:** 13 · **Status:** Required planning and execution reporting format

## 1. Purpose

Resume the successful staged Moriarty workflow: an evidence-backed implementation plan is the durable authority; each part has a bounded scope, defined interfaces, regression coverage, and a handoff that permits a fresh session or a different agent to resume without rereading a huge conversation. Do not treat the entire mission as one large prompt. Durable documentation, repository revision, session TODOs and actual evidence must agree. The stage format is a working contract, not a ceremonial status report.

This document defines the required plan structure and handoff machinery. Alice will produce the actual repository-specific multi-part plan after inspection. This is not itself that plan.

## 2. Plan entry and organization

Create `docs/signal_integrity/Mission_13_Implementation_Plan.md` as the master plan. Organize substantial individual part documents in the same folder (e.g. `Part_01_...md`) where they improve independent execution. Keep a single authoritative status index inside the master plan, with links to individual parts, and a durable handoff record for each completed or interrupted part. Avoid redundant copies of requirements, enormous append-only logs and conflicting status sources. Use relative links. Refer to the design docs as authority rather than duplicating them in each part.

The master plan must include:

- Mission scope, non-goals, operator decisions, design authority and screenshot path.
- Repository baseline: branch, exact commit, working-tree status, relevant existing architecture, current build/test state (established vs. not yet measured made explicit), and relevant known defects or baseline failures.
- Existing engine/web/IDE contracts, with actual paths/symbols/operations and evidence. Describe their current behavior and limits, not guessed APIs.
- Proposed decomposition into bounded, independently verifiable parts, dependency order, integration points, ownership and any decisions requiring operator acceptance. Separate investigation from implementation where uncertainty is material.
- A requirements-to-parts-and-tests matrix covering every accepted design item, with explicit deferred items (media, other application pages, later widget designs and any conditionally deferred session-load motion).
- Planned verification strategy: baseline and impact tests, live production-path verification, native/web full suites, visual acceptance and cross-application integration. Explain how conflicting tests will be classified and preserved. Do not create arbitrary limits solely to make a test pass.
- A progress/status table with stable part IDs, summary, dependency IDs, status, evidence link, last verified revision (and working-tree evidence when uncommitted), and next action. Initial entries should not be marked completed merely because they are planned.
- A clear instruction for resumption: where to start, what authority to read, what to verify and what not to redo.

Suggested statuses (adapt to the existing session TODO vocabulary instead of creating a separate execution system): Not started, Ready, In progress, Blocked, Implemented (verification pending), Verified, Accepted, Deferred. Distinguish work implemented from work verified and from operator acceptance. A blocked or partially verified part cannot be marked complete. Keep explicit outstanding work even when a later part begins with authorized dependencies resolved.

## 3. Required contents of every part

Each implementation part must be independently executable by an agent with fresh context. Include:

1. **Identity and goal:** stable part ID/title, why it exists, one coherent responsibility, expected observable result.
2. **Entry criteria and dependency evidence:** preceding parts, approved decisions, expected revision/branch or uncommitted handoff, working-tree expectations, tests that must already pass, known limitations. Do not assume a previous part was completed; verify its handoff against current repository state.
3. **Authority and scope:** exact required docs/sections; relevant paths, symbols and contracts; authorized changes and exclusions; expected compatibility guarantees. State where changing the architecture requires operator approval.
4. **Concrete implementation steps:** small decisions, affected interfaces and files, invariants, error handling, expected integration behavior and tests to add. Include safe sequencing so the tree remains usable at verified boundaries. Do not prescribe line numbers without source evidence; use symbol names and file paths, with revision if references are fragile.
5. **Verification and acceptance:** actual commands or equivalent reproducible procedures, expected outcomes, scope of targeted regressions, live scenarios and observable acceptance criteria. Include negative/error paths and existing test identities where applicable. Characterize required artifacts (screenshots, log records, operation results, test outputs) and how to record them without filling context with full raw dumps.
6. **Handoff section:** a pre-created section or linked handoff template containing the fields below. Mark as pending before execution. Complete it based on actual results, not projected success.

Every part must specify its exit condition and when to stop. If required entry evidence is missing or conflicts, reconcile it first or report the blocker. Do not regenerate completed work merely because task description appears in a new session. Preserve authorized prior uncommitted changes.

## 4. Handoff template (copy/use for each part)

```markdown
## Part <ID> — Handoff

### Identity and disposition
- Part ID/title:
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

In every verification row, use actual exit codes and counts if returned. Mark unavailable metrics explicitly, not zero. Capture enough to reproduce and classify; avoid dumping entire retained streams into model context. Persist full logs in an appropriate existing evidence location if available, and reference them. Never claim a complete pass when a job is still running, interrupted, or incomplete.

## 5. Evidence and regression discipline

- Establish a real baseline before implementation, including build and relevant native/web suite state. Record exact identifiers and counts. Run full suites at mission closeout (and earlier part gates where needed).
- Distinguish pre-existing failures from regressions using a reliable comparison at the actual starting revision, with an isolated check where necessary. Repeated passes in isolation alone do not prove concurrent failures are harmless. Investigate hangs rather than dismissing them as timing. If a timeout or deadlock is found, record the evidence; do not substitute arbitrary limits or skip tests to declare success.
- Preserve regression identities, assertions and production-path coverage. Do not weaken tests, conceal skipped tests, or eliminate scenarios as incidental cleanup. New tests should establish real behavior, not merely CSS classes, editor diagnostics or a mock returning the desired flags.
- For the composer, capture real browser interactions and engine outcomes. Include the two deployment environments where available. If a live environment is unavailable, explicitly record the missing acceptance and how to perform it; do not certify the untested environment.
- Record Git branch/revision and actual modified/untracked paths, especially when final acceptance requires work to remain uncommitted. Do not claim a commit or push occurred merely because it was planned. No outside-worktree inspection or changes unless explicitly authorized. No linked worktrees created without operator permission.
- Keep unrelated fixes in a separate backlog; do not derail the mission with a speculative investigation unless the defect truly blocks the authorized scope. If a blocker must be fixed to proceed, document evidence and get scope approval where required.

## 6. Fresh-session handoff and operator control

When completing a part or approaching context exhaustion, update the persistent TODO state and the handoff record before stopping. The master index identifies the next part and all outstanding work. Leave the repository in a coherent, explained state. If a part is incomplete, retain the precise resumption point and evidence instead of asserting completion. A new agent should be able to read the plan and one relevant handoff, verify current Git status, and proceed without replaying the previous conversation.

Planning authorization is not implementation authorization. The initial assignment ends when the plan is ready for operator acceptance. After approval, execute the authorized parts according to their entry/exit gates; the operator may issue one part at a time in fresh sessions or authorize multiple parts. Do not pause merely to ask whether to continue within an expressly authorized part. Do not start an unapproved part or broaden scope. Run the planned verification and provide actual stage handoff documents with status and evidence. Commit, push or merge only as separately authorized by the operator. Final source changes remain uncommitted unless the operator explicitly chooses a different checkpoint/commit policy.
