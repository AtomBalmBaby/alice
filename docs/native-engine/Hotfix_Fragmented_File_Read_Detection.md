# HOTFIX — Fragmented File Read Detection

This hotfix extends the existing repetition-detection infrastructure to identify
inefficient fragmented file.read invocations. It reuses the established
configuration infrastructure (Mission 10) and the existing Mission Commander
supervisory instruction path. Nothing was committed, tagged or pushed — the work
is held for operator acceptance.

## 1. The detection

Three consecutive `file.read` invocations against the same canonical file within
the same agent session are detected when their combined inclusive line span —
from the lowest requested start line to the highest requested end line — is at or
below the configured maximum (default 20 lines). Different arguments do not
exempt a call from detection: only the canonical file and the combined span
decide.

The detection is deterministic and lives in `ToolRepetitionGuard` as
`decideReadFragmentation`. It examines the proposal plus the preceding
consecutive `file.read` executions within the same bounded lookback-window
retrieval the repetition admission boundary already performs. It is **not** a
separate detector scheduler: no new database, no duplicated in-memory history, no
continuously running detector, no dedicated monitoring state machine. The
evidence is the authoritative committed records read through the existing
`SessionStore::fetchRepetitionWindow` retrieval.

A read that requests no end line reads to the end of the file and makes the
combined span unbounded, so it never triggers. Ordinary full-file and substantial
range reads remain unaffected. The detection imposes no minimum read size.

## 2. The intervention is advisory, not a refusal

Unlike the repetition guard, the read-fragmentation detection **never refuses,
discards or expands a read**. The intercepted-read invocation still executes and
commits its real result through the ordinary capability path. The detection only
establishes a Mission Commander supervisory instruction and publishes it into
NOW.

The Mission Commander's `observeReadFragmentation` records the occurrence,
publishes it through the existing notification infrastructure, and establishes a
corrective supervisor instruction through the existing `mission_instruction`
delivery mechanism. The committed instruction states the actual detection
evidence explicitly:

> "READ FRAGMENTATION DETECTED: You have made {count} read requests against
> {path} spanning only {span} lines. Read more lines per call. Retrieve a
> coherent source region in one invocation rather than repeatedly reading small
> ranges."

The instruction is supervisor-authored (role `supervisor`, commander-prefix
identity, provenance `read-fragmentation`) and never fabricates user authorship.
The committed payload carries the `path`, `callCount` and `lineSpan` members.
Duplicate notifications are coalesced by the intervention evidence identity, so a
single detection never generates multiple corrective instructions. The
intervention is independent of the Auto-continue setting and establishes no
continuation obligation, no suspension and no separate inference request.

## 3. Configuration

The settings are added to the engine-wide configuration `~/.alice/alice.json`
through the existing configuration vocabulary (Mission 10), with compiled
defaults and operator preservation:

```json
"repetition": {
  "readFragmentation": {
    "enabled": true,
    "minimumCalls": 3,
    "maximumLineSpan": 20
  }
}
```

- `repetition.readFragmentation.enabled` — when false, detection is suppressed
  entirely. Default true.
- `repetition.readFragmentation.minimumCalls` — the number of consecutive
  `file.read` invocations that establish the detection. Default 3, minimum 2.
- `repetition.readFragmentation.maximumLineSpan` — the combined inclusive line
  span at or below which the detection triggers. Default 20, minimum 1.

Validation is performed through the existing retrieval vocabulary: an absent path
yields the compiled default; a present value of the wrong kind is reported and
fails (never silently defaulted over); a present value outside its documented
bound is reported and fails. The operator's file is preserved, never overwritten
by the default document. The resolved policy is carried in `StartupConfiguration::readFragmentation` and wired into the repetition guard through the session capability at production startup.

The existing repetition detection thresholds (`repetitionThreshold`, the
lookback window) are **not** modified.

## 4. Verification

The actual provider-facing request was verified to contain the supervisory
instruction with its intended role and attribution, stating the read-request
count, the canonical path and the combined line span, delivered alongside the
ordinary read results with no concurrent inference request. All three fragmented
reads executed and committed their real results; none was refused or gated.

Focused suites (all pass, exit 0):

- `engine/tests/tool_repetition_test.cpp` — eight new `repetition-read-fragmentation-*`
  checks:
  - `adjacent` — three adjacent small reads (1-3, 4-6, 7-9) trigger; the run holds
    three calls and the combined span is nine lines.
  - `overlapping` — overlapping small reads (1-5, 3-8, 2-6) trigger; the combined
    span is eight lines.
  - `separated` — widely separated reads (1-3, 100-102, 50-52) do not trigger; the
    combined span exceeds the maximum.
  - `different-files` — reads from different files do not trigger; a consecutive
    run against one file does.
  - `disabled` — a disabled configuration suppresses detection.
  - `thresholds` — modified thresholds are honoured (raised minimumCalls, lowered
    maximumLineSpan, and a relaxed pair that satisfies the run).
  - `ordinary-reads-unaffected` — an ordinary full-file read and a substantial
    range read remain unaffected; a preceding unbounded read interrupts the run.
  - `session-isolation` — independent sessions remain isolated through the real
    session store: session A's fragmented reads trigger within its own window,
    session B never triggers.
- `engine/tests/project_test.cpp` — `project-config-read-fragmentation`: default
  policy and document, operator override preservation, wrong-kind rejection,
  out-of-bound rejection.
- `engine/tests/agent_loop_test.cpp` — `agent-loop-read-fragmentation-corrective`:
  the end-to-end provider-facing verification. Three consecutive small-range reads
  against one file with distinct arguments trigger the detection; all three reads
  execute and commit their real results; the supervisory instruction reaches the
  model as an explicit system-role instruction stating the count, path and span;
  the detection is published into NOW; exactly one corrective instruction is
  committed, none duplicated; no inference request is queued or delivered twice.

Complete native regression: `ctest --test-dir engine/build -j1` — **402 entries,
100% passing, exit 0**.

## 5. Scope restrictions observed

- No separate detector scheduler is introduced.
- No existing repetition detection threshold is modified.
- No minimum read size is imposed.
- No requested range is automatically expanded.
- No read result is discarded or refused.
- The provider configuration and per-project configuration are unchanged.
- No configuration UI is implemented.
- No unrelated refactoring is undertaken.

## 6. Files changed

| File | Change |
|---|---|
| `engine/src/engine_settings.h` | `ReadFragmentationPolicy` struct; `StartupConfiguration::readFragmentation`. |
| `engine/src/engine_settings.cpp` | Default document carries the `repetition` section; policy resolution and validation. |
| `engine/include/alice/engine/tool_repetition.h` | `ReadFragmentationPolicy`, `ReadFragmentationDecision`, detection and publication declarations. |
| `engine/src/tool_repetition.cpp` | `decideReadFragmentation`, canonical-path helpers, policy accessors, `publishReadFragmentation`. |
| `engine/src/tool_workers.cpp` | The advisory detection is consulted at the admission step; the invocation still executes. |
| `engine/include/alice/engine/mission_commander.h` | `observeReadFragmentation`, `ReadFragmentation` corrective kind, read-fragmentation facts. |
| `engine/src/mission_commander.cpp` | `observeReadFragmentation`; the read-fragmentation corrective commitment and NOW publication. |
| `engine/include/alice/engine/session_capabilities.h` | `setReadFragmentationPolicy`. |
| `engine/src/session_capabilities.cpp` | The policy is made available to the repetition guard. |
| `engine/src/production_startup.cpp` | The resolved policy is wired into the guard at startup. |
| `engine/CMakeLists.txt` | New `agent-loop-read-fragmentation-corrective`, `project-config-read-fragmentation` and eight `repetition-read-fragmentation-*` checks. |
| `engine/tests/tool_repetition_test.cpp` | Eight focused detection checks. |
| `engine/tests/project_test.cpp` | `project-config-read-fragmentation`. |
| `engine/tests/agent_loop_test.cpp` | `agent-loop-read-fragmentation-corrective` end-to-end verification. |
| `~/.alice/alice.json` | The three `repetition.readFragmentation` settings added, operator configuration preserved. |

All changes are held **uncommitted** for operator acceptance.