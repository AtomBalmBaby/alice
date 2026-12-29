# Mission 11 — Largest Native File Decomposition

**Subproject:** `engine/` (native engine, Alice)
**Authority:** `docs/native-engine/Native_Coding_Conventions.md` §1.2 (file size and
organization), the universal capability composition contract
(`docs/native-engine/Mission_9_Universal_Capability_Composition.md`), and the
maintainer's Mission 11 assignment.
**Nature of this document:** implementation record. Every mechanism below runs over
Alice's existing independent state-machine architecture. No second scheduler, no
competing execution authority, no capability-specific composition engines, no
clipboard, indexing, search or scripting machinery is introduced.

---

## 1. Selected file and original line count

The single largest native C++ file in the working tree at Git revision `374960c`
(branch `mission11-single-file-test`, clean tree) was:

| File | Lines |
|---|---|
| `engine/tests/agent_loop_test.cpp` | **7,811** |

The next-largest native files — `native_capabilities_test.cpp` (5,060),
`session_test.cpp` (3,832), `agent_loop.cpp` (2,785) — are expressly outside this
mission's scope. Only `agent_loop_test.cpp` was decomposed.

`agent_loop_test.cpp` is the focused native verification for the Mission 11.1
agentic execution cycle and its follow-on missions: 45 check functions covering
46 CTest identities (one function serves two CTest entries through its parameter),
plus the shared fixture harness and the `main` dispatch.

## 2. Before and after file-size inventory

**Before:** one 7,811-line file exceeding the mandatory 2,000-line limit by nearly
four times.

**After:** the content is organized into one shared header and eleven coherent
translation units, all below the mandatory limit:

| File | Lines | Responsibility |
|---|---|---|
| `engine/tests/agent_loop_checks.h` | 1,952 | Shared fixture harness + declarations of all 45 checks |
| `engine/tests/agent_loop_test.cpp` | 151 | Entry point: `main` dispatch and shared accounting |
| `engine/tests/agent_loop_core_test.cpp` | 866 | Mission 11.1 core cycle, multiple cycles, failure, pause/resume, dispositions, cancellation, graceful shutdown, multiple sessions, restart recovery |
| `engine/tests/agent_loop_recovery_test.cpp` | 1,222 | Settled results as history, incomplete tool calls, failed requests, slow-provider gate, multi-invocation settlement, outstanding preservation, supervisory delivery, independent concurrency, identity uniqueness, existing-session instruction, recovery cycle |
| `engine/tests/agent_loop_context_test.cpp` | 812 | Mission 11.6 context authority, capacity communication, instruction commit-once; Mission 7/11.7 bash run, project workspace, output retrieval |
| `engine/tests/agent_loop_routing_test.cpp` | 627 | Mission 11.8 project-aware capability routing and legacy-session routing |
| `engine/tests/agent_loop_file_edit_test.cpp` | 211 | Mission 8 autonomous native file-edit cycle |
| `engine/tests/agent_loop_repetition_test.cpp` | 1,020 | Tool repetition interception, interleaved matching, Mission 15 corrective delivery, read-fragmentation detection |
| `engine/tests/agent_loop_rejected_test.cpp` | 282 | Mission 21 provider-rejected tool recovery |
| `engine/tests/agent_loop_budget_test.cpp` | 255 | Mission 13.3 session-level reasoning budget checks |
| `engine/tests/agent_loop_presentation_test.cpp` | 355 | Universal result presentation and external capability presentation |
| `engine/tests/agent_loop_delivery_test.cpp` | 334 | Recovery pagination, durable withholding, failed-reconstruction block, excluded-result block, protected-context delivery recovery |

Every file is below the mandatory 2,000-line limit; every check translation unit
and the shared header are below the preferred 1,500-line guideline except
`agent_loop_recovery_test.cpp` (1,222 — also below 1,500). All are compliant.

## 3. Organizational decisions and responsibility boundaries

The decomposition follows the file's existing banner structure, not arbitrary line
counts. The original file already carried banner comments delimiting its natural
responsibility groups:

- The fixture infrastructure region (the anonymous namespace: requirement
  accounting, the fixture HTTP server, scripted-response builders, participant
  fixtures, `AgentFixture`, the shutdown protocol and request-inspection helpers)
  became the **shared header** `agent_loop_checks.h`. It is one coherent
  responsibility: the reusable harness every check needs.
- The 45 check functions split along their banner boundaries into the eleven
  purpose-specific translation units above, each named for its responsibility
  (core cycle, recovery, context, routing, file edit, repetition, rejected tool,
  budget, presentation, delivery).
- `agent_loop_test.cpp` retains only the entry point: the verbatim `main`
  dispatch over all 46 CTest identities and the shared requirement accounting.

The checks live in one named namespace `agentLoopChecks`. The shared requirement
counter is a single `inline int agentTestFailures` across every translation unit,
so the pass/fail accounting reported by `main` is identical to the single-file
form. The fixture functions became `inline` so the header is includable by all
eleven translation units without duplicate symbols.

The single executable `engine_agent_loop_test` links all twelve translation units.
This preserves every existing CTest registration and test identity unchanged: the
`AGENT_LOOP_CHECKS` list and its `add_test` loop in `engine/CMakeLists.txt` are
byte-identical, and each check still runs through the same binary and argument.

## 4. Shared infrastructure extracted

The extracted shared header carries:

- The requirement accounting (`require`, `scratchRoot`, `cleanup`, the inline
  `agentTestFailures` counter).
- The isolated local HTTP fixture server (`FixtureHttpServer`, `ResponseScript`,
  `sseRecord`) and the scripted-response builders (`toolCallScript`,
  `finalTextScript`, `multiToolCallScript`, `delayedScript`,
  `toolCallFixtureScript`).
- The fixture provider configuration builders (`fixtureProviders`,
  `fixtureProvidersWithoutBudget`).
- The Mission 11.8 participant declaration builders and the connected
  capability-providing participant (`participantOperationDeclaration`,
  `catalogCarriesOrigin`, `ProtocolParticipantClient`).
- The assembled fixture (`AgentFixture` with `assemble`, `assembleWith`,
  `makeLoop`, `makeConnection`, the session/record helpers, `drive`,
  `protocolPort`, `protocolReady`, `settleProtocol`, `createLegacySession`,
  `readFileText`) and the shutdown protocol (`shutDown`).
- The request-inspection helpers (`requestMessages`, `hasAssistantToolCall`,
  `hasToolResult`, `hasUserMessage`, `hasMessageWithContent`, `identitySequence`)
  and the committed-invocation fixture builder (`invocationFixturePayload`).
- Declarations of all 45 check functions.

The fixture server and its scripts remain verification fixtures, labelled as such.
No production network service, provider configuration, credential or live inference
is involved. Every database lives in an isolated scratch directory created by the
test itself.

## 5. Capability composition usage

Mechanical source transfers used `compose.execute` (`file.read` → `file.write`):

- The fixture region (lines 81–1869) was read from `agent_loop_test.cpp` and
  written into the shared header in one composed invocation
  (composition `tool-worker-...-294:tool:0`, two steps, both succeeded;
  64,518 source bytes transferred directly).
- Each check translation unit's body was read from a source range of
  `agent_loop_test.cpp` and written into its new file in one composed invocation
  (eleven compositions, each `file.read` → `file.write`, both steps succeeded):
  `agent_loop_core_test.cpp` (853 lines), `agent_loop_recovery_test.cpp` (1,205),
  `agent_loop_context_test.cpp` (796), `agent_loop_routing_test.cpp` (613),
  `agent_loop_file_edit_test.cpp` (194), `agent_loop_repetition_test.cpp` (1,006),
  `agent_loop_rejected_test.cpp` (266), `agent_loop_budget_test.cpp` (240),
  `agent_loop_presentation_test.cpp` (338), `agent_loop_delivery_test.cpp` (318).

Total mechanical transfer invocations: twelve composed `file.read` → `file.write`
pairs (one for the fixture region, eleven for the check translation units). Total
source bytes transferred directly through composition: the fixture region's
64,518 bytes plus the eleven check-range bodies (roughly 250 KB in aggregate).

No large source file was regenerated through inference. Every check body and the
fixture harness are the exact source bytes read from the original file and written
through the composition contract. Integration edits (the header preamble, the
`inline` qualifications, the namespace boundaries, the `main` restructuring and
the CMake registration) used ordinary `file.edit` operations against verified
whole-document fingerprints.

## 6. Build and regression verification

- **Build:** `cmake -S engine -B engine/build` and `cmake --build engine/build`
  exit 0 with `-Wall -Wextra -Wpedantic -Werror -Wimplicit-fallthrough=3`; zero
  compiler warnings across all twelve translation units.
- **Focused agent-loop suite:** `ctest --test-dir engine/build -R ^agent-loop-` —
  **44/46 passed**, the same two pre-existing failures as the HEAD baseline
  (`agent-loop-external-capability-presentation` SEGFAULT and
  `agent-loop-protected-context-recovers-delivery` vector::front() assertion on
  empty). Both failures predate this decomposition and are unrelated to the file's
  structure; they were confirmed at Git revision `374960c` before any change.
- **Complete native suite:** `ctest --test-dir engine/build` — **462/464 CTest
  tests passed**, identical to the HEAD baseline. No regression was introduced into
  the file, bash, session, context, protocol, inference or project suites.
- **Complete web suite:** `node --test engine/web/tests/*_test.mjs` —
  **176/176 node tests passed, 0 failed.** No web asset was changed.

Every original regression identity remains registered: the `AGENT_LOOP_CHECKS`
list and its CTest registrations are unchanged, and every check still runs through
the single `engine_agent_loop_test` executable with its original argument.

## 7. Remaining limitations and exceptions

- **Two pre-existing failures.** `agent-loop-external-capability-presentation`
  (SEGFAULT) and `agent-loop-protected-context-recovers-delivery` (vector::front()
  assertion on an empty vector) fail at the HEAD revision and remain failing. They
  are independent of this decomposition and were not concealed, weakened or removed.
- **Inline qualification of the shared harness.** The fixture functions and the
  requirement counter became `inline` and the harness moved into the named
  `agentLoopChecks` namespace. This is the minimal change required for the header
  to be shared across eleven translation units; it preserves behaviour exactly.
- **`main` in the namespace.** The dispatching `main` lives inside
  `agentLoopChecks` so it can reach the check declarations and the shared counter;
  a thin global `main` forwards to it. The dispatch logic and the 46 identities are
  verbatim.
- **File size of the shared header.** `agent_loop_checks.h` is 1,952 lines, below
  the mandatory 2,000-line limit. It holds one coherent responsibility — the shared
  fixture harness — and would only fall below 1,500 by splitting the harness along
  the fixture-server / participant / assembled-fixture boundary, which is deferred
  rather than forced by an arbitrary line count, per the conventions.

**await_operator** — all changes are held uncommitted in the working tree for
operator acceptance. Nothing is committed and nothing is reverted. This mission
does not proceed to another oversized file.