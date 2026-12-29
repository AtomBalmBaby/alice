# Mission 11 — Delivery-Liveness Branch: Native Regression Closeout

**Branch:** `fix/mission11-delivery-liveness`
**Committed ancestor examined:** `3ca40f7` — "HOTFIX: preserve nonzero exit status in managed bash run"
**Date:** 2026-12-28
**Relationship:** Final regression closeout over the accumulated, uncommitted
context accounting, candidate lifecycle and inference deadline corrections.
**State:** All changes held uncommitted for operator acceptance.

---

## 1. Observed failures

The full native suite was run before any correction:

```text
cmake --build engine/build -j 8
ctest --test-dir engine/build -j 4 --output-on-failure
```

**439 tests, 417 passed, 22 failed.** The 21 failures the operator listed were
present, plus one further failure that did not belong to the listed set:

| # | Test | Observed assertion |
| ---: | --- | --- |
| 1–17 | `inference-sse-fragmented-delivery`, `inference-thinking-and-content`, `inference-multiple-tool-calls`, `inference-malformed-tool-call`, `inference-provider-error`, `inference-connection-loss`, `inference-timeout`, `inference-cancellation`, `inference-concurrent-requests`, `inference-independent-progression`, `inference-model-discovery`, `inference-no-global-state`, `inference-final-sse-record-and-drainage`, `inference-session-integration`, `inference-rejected-tool-calls-interpretation`, `inference-invalid-utf8-request-repaired`, `inference-valid-utf8-request-preserved` | the request settled successfully / the stream began / increments were published / the fixture connection was served |
| 18–20 | `cancellation-prefill`, `cancellation-reasoning`, `cancellation-generation` | the outstanding request reached the named phase with no completed response |
| 21 | `commander-operator-continue-pause` | the continuation obligation was established and delivered on resume |
| 22 | `state_machine_coherent-snapshot` | the fixture published more than one distinct state and timestamp pair |

The reported failures cluster into exactly one root cause for checks 1–21.
Check 22 is investigated separately in §5.

---

## 2. Baseline against the committed ancestor

The branch's original committed ancestor was extracted without disturbing the
working tree and built independently:

```text
git archive --format=tar --output=/tmp/alice-baseline.tar HEAD
tar -xf /tmp/alice-baseline.tar -C /tmp/alice-baseline
cmake -S /tmp/alice-baseline/engine -B /tmp/alice-baseline/engine/build
cmake --build /tmp/alice-baseline/engine/build --target engine_inference_test \
    engine_inference_cancellation_test engine_mission_commander_test \
    state_machine_test engine_native_capabilities_test -j 8
```

Every listed failing check was run against that ancestor:

| Check | Ancestor `3ca40f7` | Working tree before correction |
| --- | --- | --- |
| `inference-sse-fragmented-delivery` | exit 0 | exit 1 |
| `cancellation-prefill` | exit 0 | exit 1 |
| `commander-operator-continue-pause` | exit 0 | exit 1 |

**Conclusion:** checks 1–21 are **regressions introduced by the accumulated
uncommitted changes**, not committed baseline defects. The committed inference,
cancellation and Mission Commander suites passed unchanged at the ancestor.

---

## 3. Root cause of checks 1–21

The accumulated provider-selection correction removed the implicit intent-role
resolution. In three production places an empty provider selection no longer
resolves to the Intent-role entry:

- `engine/src/provider_connection.cpp`, `ProviderConnection::resolve()` —
  `requestedProvider.empty()` now yields `nullptr` instead of
  `configuration->findByRole(provider::Role::Intent)`, settling the request as
  `InvalidArgument` with "no provider is selected for this session; select a
  provider explicitly".
- `engine/src/inference_capabilities.cpp`, `InferenceRequestExecution::resolve()`
  and `ModelDiscoveryExecution::submit()` — the same change for the capability
  invocation path and for model discovery.
- `engine/src/agent_loop.cpp`, `AgentLoop::submitUserMessage()` — an empty
  selection is refused, the operator's selection is persisted, and
  `arrangeDelivery()` now carries `request.provider` / `request.model` from the
  loop's own selection.

That behaviour is the branch's intended functionality: a provider selection is
explicit, persisted, restored, and never substituted from a role or an entry
count. The branch's own web regression expectations assert it
(`engine/web/tests/provider_choice_test.mjs`: a single usable provider is *not*
selected implicitly).

**The regression is therefore in the committed verification fixtures, which
still relied on the removed implicit resolution:**

- `engine/tests/inference_test.cpp` — every `inference.chat` and
  `inference.models` invocation, and the three directly constructed
  `InferenceRequestExecution` fixtures (`inference-cancellation`,
  `inference-no-global-state`, `inference-clean-shutdown`), were created with an
  empty provider selection. The end-to-end protocol payload in
  `inference-session-integration` likewise carried no provider. The fixture
  engine publishes exactly one configured entry, `fixture-intent`.
- `engine/tests/inference_cancellation_test.cpp` — `ConnectionFixture::makeConnection()`
  built `ProviderConnectionSettings` with an empty selection and submitted
  requests with no provider, so every stall request settled immediately as an
  invalid-argument failure instead of reaching a stream phase.
- `engine/tests/mission_commander_test.cpp` — `commander-operator-continue-pause`
  is the only commander check that never calls `submitUserMessage`, so its loop
  holds no provider selection; the fixture connection carried none either. The
  other sixteen commander checks pass because they submit an explicit provider
  through `submitUserMessage`, which now populates `request.provider`.

Observed evidence matching that cause:

```text
cancellation-prefill
  FAIL: the outstanding request reached prompt prefill ...
  DIAG: connection state=wait ... increments=0 requestsServed=1
```

The request was served once and settled at once: it never streamed.

```text
commander-operator-continue-pause
  FAIL: the continuation obligation was established and delivered on resume
```

The obligation was established; the arranged request could not be delivered
because the provider connection resolved no entry.

---

## 4. Corrections

The implicit intent-role resolution was **not** restored. Restoring it would
reinstate the silent substitution the correction removed and would contradict
the branch's own provider-choice regression expectations. The root cause is
corrected where it actually lives: the fixtures now select the provider
explicitly, exactly as production does.

| Path | Correction |
| --- | --- |
| `engine/tests/inference_test.cpp` | A named fixture provider identity (`fixtureProviderId`, the one configured entry) is supplied on every invocation that expects a real provider interaction: fifteen capability-path requests, the `inference.models` discovery request, the two directly constructed executions in `inference-no-global-state`, the directly constructed execution in `inference-cancellation`, and the protocol payload in `inference-session-integration`. `inference-clean-shutdown` and `inference-provider-absence` were left unchanged: they assert an absence that holds regardless, and altering them would change what they verify. |
| `engine/tests/inference_cancellation_test.cpp` | `ConnectionFixture::makeConnection()` names the fixture provider entry and its model. The zero idle and total bounds, the phase assertions and the truthful-cancellation assertions are unchanged. |
| `engine/tests/mission_commander_test.cpp` | `makeLoop()` applies the fixture's explicitly configured provider/model default through the production `applyConfiguredDefault()`, and `makeConnection()` names the fixture provider entry — the same fixture pattern the branch already uses in `engine/tests/agent_loop_test.cpp`. |

Three statements left by the accumulated changes now contradict the production
behaviour and were corrected to state what actually happens:

| Path | Statement corrected |
| --- | --- |
| `engine/include/alice/engine/outgoing_inference.h` | The `provider` field comment no longer claims an empty selection resolves the Intent role; it states that empty means no provider is selected and no role or entry-count heuristic substitutes for it. |
| `engine/src/inference_capabilities.cpp` | The declared `provider` parameter of `inference.chat` and `inference.models` no longer claims an empty value resolves the Intent role; it states the request is refused with that absence rather than routed to another entry. |
| `engine/web/js/widgets/providers.js` | The unselected option label "(engine default — intent role)" now reads "(no provider selected)". No test asserted the old label. |

No assertion was weakened, no test was disabled, removed or renamed, and no new
test translation unit was needed: every correction is inside an existing
purpose-specific unit and leaves the check's assertions exactly as they were.

---

## 5. Itemized remaining failures — committed baseline defects

Two intermittent failures beyond the operator's listed 21 were observed. Both
were investigated and both **reproduce identically at the committed ancestor**,
so neither is a regression from the accumulated uncommitted changes. They are
itemized here rather than suppressed, and are held for the operator because
correcting them would expand this closeout's scope.

### 5.1 `state_machine_coherent-snapshot`

Observed with an instrumented run:

```text
DIAG: published=1 mismatches=0 observed=2000 firstObserved=257 state=257
```

`257` is `probe::STEP`. The check performs exactly **one** deterministic
`advance()` and then 2000 reader passes. `recordPublishedPair()` runs once per
`execute()`, so the published set holds a single pair unless the publisher
thread has been scheduled by the operating system within the reader's window.
When it has not, the set holds that one pair and
"the fixture published more than one distinct state and timestamp pair" fails.

The coherence contract itself is intact: `mismatches == 0` and
`observed == 2000` both hold, so no reader ever observed a mixed pair. The
defect is that the check's guard depends on OS thread scheduling rather than on
an established concurrent publication phase.

Anchored evidence: the same failure occurs in the ancestor build over 1500
repetitions, and it is already itemized as a pre-existing unrelated failure in
`docs/bug-reports/2026-12-27-native-file-search-result-bounding-defect.md`.

### 5.2 `native-bash-run`

Observed with an instrumented run:

```text
DIAG: failure=16 message=the command execution was lost executed=1 resultType=
```

`failure=16` is `ProtocolFailure::Internal`, produced by
`DispatchDisposition::Lost`.

The check dispatches `exit 3` through the persistent shell. That command is
`eval`'d in the shell's own process, so `exit 3` ends the shell itself: the
dispatch line's `ALICE DONE` and `ALICE READY` markers are never produced, and
the dispatch can only settle through the shell-death path in
`engine/src/persistent_shell.cpp`. That path earns the command's actual exit
status through a **non-blocking** `waitpid`; when the child has closed its
descriptors but has not yet been reaped, the disposition is settled as `Lost`
and the earned status 3 is discarded. The next opportunity would have reaped it
normally, but the dispatch is already settled.

This is the same class of defect the ancestor commit
"HOTFIX: preserve nonzero exit status in managed bash run" addressed for the
one-shot execution path; the persistent-shell reuse path retains the race.

Anchored evidence: the same failure occurs in the ancestor build over 400
repetitions. No file involved (`engine/src/persistent_shell.cpp`,
`engine/src/tool_workers.cpp`, `engine/src/native_capabilities.cpp`,
`engine/tests/native_capabilities_test.cpp`) is modified by the accumulated
uncommitted changes.

---

## 6. Verification after the corrections

```text
cmake --build engine/build -j 8
ctest --test-dir engine/build -j 4 --output-on-failure
node --test engine/web/tests/*_test.mjs
```

| Suite | Result |
| --- | --- |
| Native (CTest) | **439 tests, 439 passed, 0 failed** |
| Web (node --test) | **157 tests, 157 passed, 0 failed** |

Focused runs recorded during the closeout:

| Run | Result |
| --- | --- |
| `ctest -R inference` | 26 passed, 0 failed (all 17 previously failing checks) |
| `ctest -R cancellation-` | 6 passed, 0 failed (all 3 previously failing checks) |
| `ctest -R commander` | 17 passed, 0 failed (including `commander-operator-continue-pause`) |

The two itemized intermittent defects did not occur in the final full-suite
runs; they remain intermittent and are held as described in §5.

---

## 7. Scope discipline

- The delivered context accounting, candidate lifecycle, prefix continuity,
  inference deadline, restoration and provider-readiness functionality is
  untouched by this closeout and remains as it was.
- No feature, refactor or new test translation unit was introduced.
- The implicit intent-role resolution was not reinstated.
- All changes are held uncommitted for operator acceptance.