# Mission 5 — Inference Scheduling and Delivery Correctness: root cause, corrections and verification

**Subproject:** `engine/` (native engine)
**Date:** 2026-12-26
**Status:** implemented and verified. All changes are held **uncommitted** for operator acceptance.
**Governing contract:** `engine/include/alice/engine/agent_loop.h`, `engine/include/alice/engine/outgoing_inference.h`

---

## 1. Observed failure

During live operation:

- Multiple inference requests accumulated in Agent Controls.
- An operator direction was committed to WAS.
- Eight additional repetitive tool invocations occurred before the model acknowledged the direction.
- Corrective interventions were generated without effectively interrupting the repetitive behaviour.

The symptom is a disconnect between **information availability**, **request construction** and **actual
delivery**: information becoming available generated independent inference cycles instead of one
ordinary request carrying all eligible information, and delivery accounting treated "placed in a
request" as "delivered".

---

## 2. Established root cause

Investigation was scoped to the implementation points named in the mission, not to a general
architectural rediscovery.

### 2.1 The Agent Loop had no outstanding-request gate

`AgentLoop::deliveryReady()` gated only on:

- a dispatched invocation whose committed result was not yet available, and
- a withheld committed result awaiting the operator's decision.

It had **no notion of an outstanding inference request**. Every newly available piece of eligible
information therefore satisfied `deliveryNeeded_ && deliveryReady()` on the loop's next polling
opportunity and produced its own `ARRANGE_DELIVERY` cycle.

`OutgoingInferenceQueue::submit()` only refuses a **duplicate request identity**. Distinct identities
belonging to the same session are all accepted, so several requests for one session accumulated in
the queue while a slow provider was still serving the first. The Mission Commander implemented
outstanding-request checks that the Agent Loop itself lacked — the scheduling authority was missing
from the subsystem that is the sole authority for arranging delivery.

### 2.2 Delivery was accounted at outgoing-queue acceptance

`AgentLoop::arrangeDelivery()` inserted every tool-result identity it placed in the request into
`settledDeliveredResultIds_` and `deliveredResults_` at the moment the queue **accepted** it. That is
before the provider connection acquired the request, before any bytes were transmitted and before any
outcome was committed. Queue acceptance was therefore treated as delivery.

### 2.3 A failed outcome did not gate settlement, although the code stated it should

The committed outcome event carries `"succeeded"`. The `recordEvent` branch of
`processObservedRecords()` commented that "a failed outcome retires only the request standing; it
never settles the obligations it carried", but the implementation never read `succeeded` and settled
every identity the payload named, whether the outcome succeeded or failed. A failed request therefore
falsely settled the delivery obligations it carried.

### 2.4 Defects left by the partial implementation

- `engine/src/agent_loop.cpp` had a **duplicated** `if (json::Document::parse(record.payload, ...))`
  line in the `recordEvent` branch, parsing the same payload twice.
- `engine/tests/agent_loop_test.cpp` had a stray extra `};` closing after the `FixtureHttpServer`
  class, so the translation unit did not compile.
- The `multiToolCallScript` fixture set each tool-call entry's `"id"` to the serialized **arguments**
  instead of a stable call identity, while the check asserted the tool results by call identity
  `call-pair-a` / `call-pair-b`. The correlation the test claimed to verify was never actually carried.

---

## 3. Corrections

### 3.1 One outstanding inference request per session

`AgentLoop` holds `arrangedRequestIds_`: the identities of arranged requests that have not yet been
committed as settled outcomes — queued, executing or settling. `deliveryReady()` returns false while
any identity stands outstanding, so **at most one inference request per session is constructed at a
time**.

The identity is retired **only** when the session's authoritative records carry that request's
committed outcome event (`arrangedRequestIds_.erase(record.requestId)` in the `recordEvent` branch).
It is never retired at acceptance, and never by a fabricated settlement. `AgentStatus::outstandingRequestId`
reports the standing identity, empty when none stands outstanding.

Because the gate is per session and each session owns its own loop, outgoing queue and provider
connection, one session's outstanding request never gates another.

### 3.2 Inclusion, acceptance and delivery are distinct

Three states are now distinguished rather than collapsed:

| State | Where it lives | Retired by |
|---|---|---|
| Included in a constructed request | `includedDeliveryIds_`, reported as `AgentStatus::includedDeliveryIds` | Retired together with the request standing |
| Accepted into the outgoing queue | `arrangedRequestIds_` (the outstanding standing), reported as `AgentStatus::outstandingRequestId` | The committed outcome event |
| Successfully delivered | `settledDeliveredResultIds_` / `deliveredResults_` | A **succeeded** outcome's own `deliveredToolResultIds` evidence |

`arrangeDelivery()` no longer settles delivery obligations at acceptance; it records inclusion only.
The `recordEvent` branch now reads `succeeded` and settles obligations only from a succeeded outcome's
own delivery evidence. A failed outcome retires the request standing and leaves every obligation it
carried outstanding — nothing is lost, because the authoritative records and the context still carry
that information and the next eligible request delivers it.

These are identity accounting read from authoritative records, not Boolean lifecycle flags: lifecycle
remains the published state alone.

### 3.3 Collection of all eligible information at the delivery boundary

With the gate in place, information committed while a request stands outstanding — operator
directions, completed tool results and Mission Commander instructions — remains pending. At the next
eligible delivery boundary the Agent Loop constructs **one** ordinary request whose message projection
comes from the context manager (the sole authority for session context), so roles, session ordering and
tool-call correlation are preserved: a mission instruction projects as a system message, an operator
direction as a user message, and each completed tool result as a tool message carrying its canonical
tool-call identity. Withheld and deleted results stay excluded while their truthful records remain
committed.

### 3.4 Responsibilities preserved

- The Mission Commander establishes instructions; the Agent Loop remains the sole authority for
  arranging inference delivery. No supervisory gate is bypassed.
- No parallel inference scheduler and no delivery subsystem were introduced.
- No cycle limits, artificial delays, queue purges or fabricated settlement.
- Existing state machines, context management, notification infrastructure and the SQLite persistence
  boundary are used unchanged; the existing `deliveredToolResultIds` accounting is built upon.

---

## 4. Verification

Build: out-of-source configuration (`cmake -S engine -B engine/build`) and a full build under
`-Wall -Wextra -Wpedantic -Werror` completed with no warnings.

Focused Mission 5 production-path checks, each against **actual provider-facing request bodies** on an
isolated scripted fixture server, with the real AgentLoop, real provider connection, real tool workers
and real native filesystem capabilities:

| Check | Demonstrates | Result |
|---|---|---|
| `agent-loop-slow-provider-single-request` | A slow provider cannot accumulate requests for one session: the outstanding identity is reported, a direction committed during the outstanding request stays pending, exactly two requests are served, and the second carries both directions together | PASS |
| `agent-loop-multiple-invocations-settle` | Multiple tool invocations from one model response all settle before the next request is constructed; exactly two requests are served and the second carries both tool results together, each with its own tool-call identity; both real file side effects occur | PASS |
| `agent-loop-pause-preserves-outstanding` | A direction committed while paused is not dropped or purged; resume delivers it in the next eligible request; exactly two requests are served | PASS |
| `agent-loop-failed-request-preserves-outstanding` | A failed request settles truthfully and preserves the direction committed around it; the preserved direction reaches the next eligible request; exactly two requests are served | PASS |
| `agent-loop-supervisory-instruction-pending` | A supervisory instruction committed while a tool execution stands outstanding generates no independent inference cycle; it reaches the next eligible request together with the completed tool result, preserving its system role and the tool-call correlation | PASS |
| `agent-loop-independent-sessions-concurrent` | One session's request standing outstanding across a slow response gates only that session; the independent session progresses through its own loop, queue and connection, and the slow session then settles through its ordinary path; exactly two requests are served, one per session | PASS |

Full suites:

```text
ctest --test-dir engine/build --output-on-failure
```

**350 tests, 100% passed, 0 failed, total 79.89 s.** The complete native and web suites are included:
`engine_smoke`, the state-machine, diagnostics, JSON, configuration, provider, loader, database,
notification, transport, protocol, capability, execution, monitor, source-edit, inference, session,
agent-loop, Mission Commander, repetition, threaded-registry and web entries, and the project-identity
entries.

One regression was found and corrected during verification rather than suppressed: moving obligation
settlement from queue acceptance to the committed outcome exposed that `agent-loop-settled-results-are-history`
asserted the obligation as settled at serve time. That check now awaits the loop's real observation of
the committed outcome and passes. The assertion was strengthened, not weakened.

---

## 5. Changed files

| Path | Change |
|---|---|
| `engine/include/alice/engine/agent_loop.h` | `AgentStatus::outstandingRequestId` and `AgentStatus::includedDeliveryIds`; members `arrangedRequestIds_` and `includedDeliveryIds_` |
| `engine/src/agent_loop.cpp` | Outstanding-request gate in `deliveryReady()`; standing retired only by the committed outcome event; `succeeded` read from the outcome payload; acceptance records inclusion instead of settling delivery; duplicated parse line removed; `status()` reports both accountings |
| `engine/tests/agent_loop_test.cpp` | Six Mission 5 checks, the `ScriptedToolCall` fixture carrying real call identities, delayed-response scripting, `hasMessageWithContent`, and the strengthened settlement observation in `agent-loop-settled-results-are-history`; stray class terminator removed |
| `engine/CMakeLists.txt` | The six Mission 5 check names registered in `AGENT_LOOP_CHECKS` |

The working tree also carries uncommitted changes from earlier missions
(`engine/src/mission_commander.cpp`, `engine/include/alice/engine/mission_commander.h`,
`engine/src/native_capabilities.cpp`, `engine/tests/mission_commander_test.cpp`). They are left as they
were and are covered by the passing suite.

---

## 6. Notes and limitations

- A failed request leaves the tool-result obligations it carried outstanding. The loop does not
  fabricate a retry and imposes no delay: those obligations are carried by the next eligible delivery,
  which any newly available eligible information triggers. The information is preserved in the
  authoritative records and in the context, so nothing is lost.
- The outstanding standing is retired by observation of the committed outcome event, so the retirement
  is observable and durable across a restart: a recreated loop recovers the standing from the
  authoritative records rather than assuming it.
- No sanitizer verification was performed; `ALICE_ENGINE_SANITIZER` was not exercised on this host.