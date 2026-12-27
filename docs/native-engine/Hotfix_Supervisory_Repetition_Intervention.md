# HOTFIX — Supervisory Repetition Intervention

This hotfix moves the repetition intervention out of the capability tool-result
path and into the existing Mission Commander supervisory instruction path. It
preserves the repetition detection mechanism and its enforcement policies
untouched; nothing was committed, tagged or pushed — the work is held for
operator acceptance.

## 1. The correction

Previously, when a tool invocation was intercepted before execution by the
repetition admission guard, its correlated tool result carried the corrective
warning (`repetitionWarning`) as its content and reached the model as an ordinary
`tool`-role message. The warning was embedded in a capability result.

This hotfix removes that. The intervention is delivered as an explicit Mission
Commander supervisory instruction instead:

- The intercepted invocation's correlated result is still committed truthfully
  through the existing WAS persistence, with the truthful `refused` status and
  the `tool-repetition-refused` intervention marker in its metadata. Its content
  is the truthful refusal fact (`repetitionRefusalContent`): the invocation was
  not executed, no tool output was produced, and the corrective direction is
  delivered separately as a supervisory instruction. **No repetition warning is
  injected into the tool-result content.**
- The Mission Commander establishes the corrective supervisor instruction
  through the existing `mission_instruction` delivery mechanism. The committed
  instruction is supervisor-authored (role `supervisor`, commander-prefix
  identity, provenance `repetition-intervention`) and **never fabricates user
  authorship**. Its text now identifies, explicitly:
  - the **repeated operation** (`"The repeated operation is \"<operation>\"."`);
  - the **repetition count** within the lookback window (`"It was performed N
    times within the repetition lookback window and the results have not
    changed."`);
  - the **required corrective action** (`"Required corrective action: stop
    repeating this operation and proceed with a different approach using the
    information already obtained."`).
  The committed payload additionally carries the repeated `operation` and the
  `repetitionCount` as members. Absence stays absence and is never invented.

## 2. Preserved mechanisms (unchanged)

- The repetition **detection** mechanism is untouched: the bounded
  `SessionStore::fetchRepetitionWindow` retrieval, the deterministic
  `ToolRepetitionGuard::decide` admission decision, the three-execution bound and
  the lookback window all behave exactly as before.
- The **cancellation behaviour** and **repetition enforcement policies** are
  unchanged: the guard still intercepts before execution, commits no execution
  record, and the refusal result still never counts toward a later repetition.
- The intervention remains independent of the Auto-continue setting and of the
  Mission Commander's availability; duplicate notifications are still coalesced
  by the intervention evidence identity so a single intervention never generates
  multiple corrective instructions.

## 3. Delivery at the next eligible inference boundary

The committed supervisory instruction is observed by AgentLoop as ordinary
eligible information and carried through the one outgoing inference queue
alongside the settled refusal tool result — in the same provider-facing request.
No separate inference path, no concurrent inference request and no second
request are created. The provider-facing request presents the instruction as an
authoritative `system`-role message (the supervisor record's role), distinguishable
from operator authorship, not as a warning inside a `tool`-role result.

## 4. NOW and conversation-history visibility

The established repetition intervention is published into NOW through the
existing `NowTracker` boundary via the new `observeIntervention` observation:
the held observation carries the committed instruction's identity, its role
(`supervisor`), its content, its payload and its originating time. The
`session_now` capability reports these published observations under an
`interventions` member. The authoritative supervisor record is also committed to
WAS as ordinary conversation history. Runtime NOW data is bounded and newest-last;
its loss on restart is not a loss of durable information because the instruction
is committed by its producer.

## 5. Verification

The actual provider-facing request was verified to contain the supervisory
instruction with its intended role and attribution, rather than a warning
embedded in a tool result, delivered alongside the outstanding tool result with
no concurrent inference request.

Focused suites (all pass, exit 0):

- `engine/tests/tool_repetition_test.cpp` — 11/11 `repetition-` checks. The
  refused-result checks now assert the truthful refusal content and that no
  repetition warning is injected into the tool-result content.
- `engine/tests/mission_commander_test.cpp` — `commander-repetition-corrective`
  asserts the committed instruction identifies the repeated operation, its
  repetition count and the required corrective action, carries them in its
  payload, and publishes the intervention into NOW with supervisor authorship.
- `engine/tests/agent_loop_test.cpp` — the four repetition end-to-end checks:
  - `agent-loop-repetition-corrective-disabled` and
    `agent-loop-repetition-corrective-auto-continue` verify the provider-facing
    request carries the supervisor instruction as an explicit `system`-role
    message alongside the settled refusal `tool`-role result in the same request,
    identifies the operation/count/corrective action, contains no embedded
    warning, publishes the intervention into NOW, and never duplicates a request.
  - `agent-loop-tool-repetition-interception` and
    `agent-loop-tool-repetition-interleaved` verify the refusal result reaches
    the model with truthful content and no embedded warning.

Complete native regression: `ctest --test-dir engine/build -j1` — **387 entries,
100% passing, exit 0**. (A parallel run produced one timing flake on
`agent-loop-context-authority`, which passes on retry and serially; it is not
related to this correction.)

## 6. Status

Implemented and verified. **Held uncommitted for operator acceptance.** The
changed files are:

- `engine/include/alice/engine/tool_repetition.h` — refusal-content constant and
  corrected governing comments.
- `engine/src/tool_workers.cpp` — the refused result carries truthful content,
  never the warning; corrected marker comment.
- `engine/include/alice/engine/mission_commander.h` and
  `engine/src/mission_commander.cpp` — queued/in-flight repetition facts,
  enriched committed instruction and payload, NOW publication at establishment.
- `engine/include/alice/engine/session.h` and `engine/src/session.cpp` —
  `NowIntervention` observation and `NowTracker::observeIntervention`.
- `engine/src/session_capabilities.cpp` — `session_now` reports published
  interventions.
- `engine/tests/tool_repetition_test.cpp`, `engine/tests/mission_commander_test.cpp`,
  `engine/tests/agent_loop_test.cpp` — updated focused checks and the
  provider-facing verification.