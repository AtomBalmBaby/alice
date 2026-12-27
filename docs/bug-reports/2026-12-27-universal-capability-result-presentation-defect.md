# Universal Capability Result Presentation — model-facing token waste: root cause, correction and verification

**Subproject:** `engine/` (native engine)
**Date:** 2026-12-27
**Status:** implemented and verified. All hotfix changes are held **uncommitted** for operator acceptance.
**Governing contracts:** `engine/include/alice/engine/protocol_capabilities.h` (universal capability contract), `engine/include/alice/engine/protocol.h` (wire vocabulary), `engine/include/alice/engine/tool_workers.h` (WAS commitment), `engine/include/alice/engine/session_context.h` (context projection).

---

## 1. Observed failure

The exact reproduction search through the real production delivery path:

```json
{"path":"engine/src/native_capabilities.cpp","pattern":"result.setMember","limit":60}
```

produced a provider-facing tool-result message of **14,345 bytes** — the *complete authoritative structured serialization*, including the structured `matches[]` array alongside the rendered `text`, with the file path repeated on every matching line. The JSON-escaped request-body contribution was **15,043 bytes**; the conservative token estimate was **~4,099** (estimate — no provider tokenizer is available in the engine). The same defect applies to `file.read`, whose structured result carried the source content **twice** (`text` rendering plus the authoritative `content` member) in one serialization.

## 2. Established root cause

The delivery path was traced from capability execution to the provider-facing request body:

| Stage | Location | Behavior |
|---|---|---|
| Execution | `FileSearchWorker::assemble` / `FileReadWorker::assembleResult` | Builds `InvocationOutcome{result}` — the authoritative structured result |
| WAS commitment | `ToolWorker` → `SessionStore::recordToolResult` | `resultContent_ = outcome.result.serialize()` — the **entire structured serialization** becomes the record content |
| Context projection | `ContextBuilder::build/extend` | `item.content = record.content` verbatim |
| Provider delivery | `InferenceContext::canonicalMessages` → `AgentLoop::arrangeDelivery` → `ProviderConnection` → OpenAI body | Tool message content = the full serialization, verbatim |

The authoritative structured result was therefore exactly what reached the model. There was **no universal distinction** between the three result kinds — authoritative structured WAS evidence, typed results for capability composition, and concise model-facing presentation — and capabilities had **no channel** to declare their intended presentation through the universal contract. `file.search` additionally sent the structured `matches` array alongside its text and repeated the path per line; `file.read` delivered source content twice.

## 3. Architectural correction

### 3.1 Universal presentation channel

- `protocol::InvocationOutcome` gained an optional `presentation` string: the concise model-facing presentation the capability supplies through the universal contract. Empty = none supplied.
- The wire vocabulary gained an optional `presentation` field on `Result` messages (`encodeMessage` emits it only when non-empty; `decodeMessage` reads it absentably). `respondResult`, `handleResult` and `forwardRoutedResult` carry it, so **external/remote capabilities use the same universal mechanism**. Absent-on-wire-when-empty keeps every existing declaration and response byte-identical; a peer that does not understand the field ignores it rather than refusing the response.
- **No capability-specific filtering** exists in the Agent Loop, provider adapters or context manager, and **no operation-name-dependent presentation logic** exists in the delivery infrastructure: the presentation is a committed generic fact.

### 3.2 WAS commitment boundary (the authoritative presentation point)

The `ToolWorker` captures the settled `presentation` and commits it into the result record's metadata (`$.data.presentation`) through the existing persistence boundary. The record's **content column remains the authoritative structured serialization** — unaltered, undeduplicated-query compatible (`json_extract(content,'$.content_hash'/'$.path')` stale-fingerprint recovery untouched), and the complete structured result stays queryable through WAS. No secondary evidence store exists.

### 3.3 Delivery boundary honours the presentation

`ContextBuilder::build` and `extend` extract the committed presentation generically for `tool_result` records; when present it is the item's model-facing content (estimation reflects it), otherwise the projection retains its **compatible fallback** — the serialized authoritative content. Because the presentation lives in the durable record, a **rebuilt historical context preserves it** through the same builder over the same records.

### 3.4 Correct file.search presentation

`FileSearchWorker` supplies a grouped presentation through the contract: each file's path **once**, then its matching lines as `<line>: <content>` grouped beneath it; then the truthful summary (`N matches returned.`) and, when bounded, `More matches available.` plus the actionable `Continuation: after_file=… after_line=…` cursor. The structured `matches` array is **not transmitted** alongside the presentation; the complete structured evidence is retained in WAS. Existing per-line and aggregate bounds are unchanged — no new token, byte or line limits were introduced (the grouped presentation is strictly smaller than the bounded serialization).

### 3.5 Correct file.read presentation

`FileReadWorker` supplies a presentation carrying the actionable facts the model needs — canonical path, returned line range, whole-document fingerprint (preserving read-to-edit `expected_hash` interoperability) and the truthful completeness state — then the source content as line-numbered plain text **exactly once**. The authoritative structured result retains the exact source bytes (`content`), fingerprint, ranges and `truncated`/`complete` members for capability composition; a bounded read states its truncation truthfully in the presentation.

### 3.6 Composition

Composition semantics are unchanged: it continues to consume the **typed authoritative results** (`Step.result`) and commits `recordEvidence` records that never enter provider-facing requests. Per the assignment, composition now **refuses** rather than merely retains: `resolveReference` refuses a textual binding whose source result explicitly reports incompleteness (`truncated` true or `complete` false) with an actionable message — it never consumes incomplete content as though it were complete. Absence stays absence: a result stating no completeness claim is not treated as incomplete.

## 4. Verification

### 4.1 Measured reduction (exact reproduction search, real pipeline)

Harness `engine/build/presentation_repro.cpp` (gitignored build tree) drives the real capability, the real ToolWorker WAS commitment, the real ContextBuilder projection and the real canonical provider-facing messages:

| Quantity | Before | After | Reduction |
|---|---|---|---|
| Authoritative WAS result (retained, queryable) | 14,345 B | 14,345 B | unchanged (no loss) |
| Provider-facing tool-result message | 14,345 B | 5,496 B | **8,849 B (61.7%)** |
| JSON-escaped request-body contribution | 15,043 B | 5,682 B | **9,361 B (62.2%)** |
| Token figure | ~4,099 | ~1,571 | ~2,528 (61.7%) |

Token figures are **estimates** (the engine's conservative 3.5-characters/token ratio); the actual provider tokenizer is not available in the engine, so no measured token counts are claimed.

The after-state presentation matches the assignment's required shape exactly:

```text
/home/stark/source/alice/engine/src/native_capabilities.cpp
963:     result.setMember("sessionId", protocol::Value::text(sessionId));
964:     result.setMember("state", protocol::Value::text(session->describeState(session->currentState())));
...
60 matches returned. More matches available.
Continuation: after_file=/home/stark/source/alice/engine/src/native_capabilities.cpp after_line=3285
```

### 4.2 Focused regression checks (actual provider-facing request bodies)

| Check | Demonstrates | Result |
|---|---|---|
| `agent-loop-universal-result-presentation` | End-to-end cycle through the real AgentLoop, ToolWorker, ContextManager and provider connection over an isolated scripted fixture server; asserts the **actual captured request body**: search filename exactly once, each matching line exactly once, truthful summary, structured `matches` array and serialization never transmitted, read source content exactly once with actionable facts, write result retains the serialized fallback, complete structured search result still queryable in WAS, rebuilt historical context preserves the presentation | PASS |
| `agent-loop-external-capability-presentation` | A connected participant supplies its presentation over the real TCP protocol path; the provider request carries exactly that presentation | PASS |
| `native-file-search-universal-presentation` | Single-file filename-once grouping; directory grouping by filename; bounded-search truthful summary and actionable continuation; structured evidence retained | PASS |
| `native-file-read-universal-presentation` | Read presentation carries content exactly once plus path/range/fingerprint/completeness; bounded read reports truncation truthfully; structured result retains exact bytes and completeness members; capability without presentation retains the fallback | PASS |
| `native-file-search-provider-representation` (updated) | Provider-facing representation is now the presentation: content exactly once, filename once, structured rows metadata-only and queryable, serialization within the configured bound | PASS |
| `compose-rejects-incomplete-source-content` | Composition **refuses** an explicitly incomplete source instead of consuming it: bounded read → write binding is refused with an actionable message and nothing is written downstream | PASS |

### 4.3 Full suite

```text
cmake --build engine/build -j8
ctest --test-dir engine/build --output-on-failure
```

Full build clean under `-Wall -Wextra -Wpedantic -Werror`. Suite results are itemized in §4.4.

### 4.4 Full-suite itemization

- Full build clean under `-Wall -Wextra -Wpedantic -Werror`; no warnings.
- `ctest --test-dir engine/build --output-on-failure`: **386 tests, 100% passed, 0 failed**.
- The four failures itemized by the earlier file-search bounding report (state-machine fixture, file-manipulation append, file-edit NOT_FOUND reporting and stat size) no longer fail: they were latent defects of the dirty Mission 8 working tree, resolved by the subsequently committed file-manipulation rework; nothing in this hotfix touches them.
- The pre-existing search, read, composition, agentic-loop, protocol golden-vector, session and web suites all pass unchanged, so the authoritative results, composition semantics, wire compatibility and fallback behavior are preserved.

## 5. Changed files

| Path | Change |
|---|---|
| `engine/include/alice/engine/protocol_capabilities.h` | `InvocationOutcome.presentation` — the universal model-facing presentation channel |
| `engine/include/alice/engine/protocol.h` | `Message.presentation` — optional wire field, absent when empty |
| `engine/src/protocol.cpp` | encode/decode of the optional presentation field |
| `engine/src/protocol_session.cpp` | `respondResult`, `handleResult`, `forwardRoutedResult` carry the presentation for remote participants |
| `engine/include/alice/engine/tool_workers.h`, `engine/src/tool_workers.cpp` | ToolWorker captures the settled presentation and commits it with the result record metadata; the authoritative content column is unchanged |
| `engine/src/session_context.cpp` | `committedPresentation` helper; `build`/`extend` generically honour the committed presentation with the serialized fallback |
| `engine/src/native_capabilities.cpp` | file.search grouped presentation + continuation/summary; file.read presentation with actionable facts; declaration descriptions updated |
| `engine/src/capability_composition.cpp` | `reportsIncompleteResult`; `resolveReference` refuses textual binding from explicitly incomplete sources |
| `engine/tests/native_capabilities_test.cpp` | provider-representation check updated; `native-file-search-universal-presentation`, `native-file-read-universal-presentation` added |
| `engine/tests/agent_loop_test.cpp` | `agent-loop-universal-result-presentation`, `agent-loop-external-capability-presentation` added; participant fixture carries presentations |
| `engine/tests/composition_test.cpp` | `compose-rejects-incomplete-source-content` added; fixture read-bound hook |
| `engine/CMakeLists.txt` | the five new check names registered |
| `engine/build/presentation_repro.cpp` | verification harness for the before/after measurement (gitignored build tree) |

## 6. Notes and limitations

- The authoritative structured result is retained verbatim in WAS: the record content column is unchanged, so `json_extract` fingerprint-issuance queries, `fetchToolResult` retrieval and composition evidence recovery are untouched. No secondary evidence store, no additional scheduler or state machine, and no summarization inference was introduced.
- No arbitrary token, byte or line limits were introduced: the existing per-line, aggregate-serialized and scan bounds are unchanged, and the grouped presentation is strictly smaller than the bounded serialization it replaces.
- Failure, cancellation and truncation remain truthful: failed invocations commit their error descriptions with no presentation (the fallback stands); bounded searches and reads report their cuts truthfully in both the structured members and the presentation.
- Capabilities that supply no presentation retain the compatible fallback — the serialized authoritative result — exactly as before (demonstrated by the file.write result in the end-to-end body check and the file.write presentation-absence check).
- The wire field is backward compatible: it is emitted only when non-empty, so every existing golden vector, declaration and response is byte-identical, and peers that do not carry the field ignore it.
- No sanitizer verification was performed; `ALICE_ENGINE_SANITIZER` was not exercised on this host.
- All hotfix changes are uncommitted; the pre-existing committed Mission 9 composition work is untouched by this correction (composition semantics unchanged; only the explicitly-required incomplete-content refusal was added).