# Mission 9 — Universal Capability Composition

**Subproject:** `engine/` (native engine, Alice)
**Authority:** `docs/native-engine/Native_Coding_Conventions.md`, the universal capability
contract (`engine/include/alice/engine/protocol_capabilities.h`, `protocol.h`), Mission 3
(`file.read`), Mission 8 (`file.write`/`file.edit`), Mission 7 (managed bash), Assignment 10
(Sessions/WAS) and the native agentic loop (Mission 11.1).
**Nature of this document:** implementation record. Every mechanism below runs over Alice's
existing independent state-machine architecture. No second scheduler, no competing execution
authority, no capability-specific composition engines, and no clipboard, indexing, search or
scripting machinery is introduced.

---

## 1. Existing infrastructure reused

Targeted investigation established the following existing mechanisms, all reused unchanged:

| Concern | Existing mechanism |
|---|---|
| Universal capability contract | `protocol::CapabilityImplementation`, `CapabilityDeclaration`, `OperationDeclaration`, shared `validateArguments`/`validateParameter` (`protocol_capabilities.h/.cpp`) |
| Hierarchical invocation and resource resolution | dotted operation addresses, receiver discriminators, `CapabilityRegistry::invoke`, `findOperation`, `hasOperationForSession`, project-aware participant selection |
| Model-facing tool declaration | `ModelToolAdapter::encodeCatalog` auto-derives `compose_execute` from the canonical `compose.execute`; no adapter change was needed |
| Model tool-call translation | `ModelToolAdapter::translateCall` parses the model's accumulated argument JSON into canonical arguments unchanged |
| ToolWorker lifecycle | `workers::ToolWorker` (`INITIALISE → ADMIT → EXECUTE → AWAIT_SETTLEMENT → PUBLISH_RESULT → FINISHED`), its deferred settlement arrival and its truthful publication through `SessionStore::recordToolResult`/`recordExecution` |
| Correlation identities | `InvocationRequest::correlationId`, `InvocationEmitter::defer/settle`, the serving session's deferred-settlement accounting |
| Execution authority | the `StateMachineList` registered-collection processor gives each execution bounded opportunities; `ThreadedRegistry` runs tool workers in their own threads. The Agent Loop remains the sole authority for arranging inference delivery |
| SessionStore / WAS | `SessionStore::appendRecord` (stable producer-assigned record identities, duplicate reported not duplicated), `fetchHistoryWindow` (bounded chronological windows over committed records), `recordToolResult`, `recordExecution` |
| File contracts | `file.read` (ranged, fingerprinted), `file.write` (atomic, fingerprint-guarded), `file.edit` (coordinated multi-range edits against one snapshot), `bash.run` (persistent managed shell, deferred settlement) |
| Fingerprint protection | `contentFingerprint` / `verifyContentFingerprint` and the stale-fingerprint recovery probe over committed WAS `tool_result` records — composition supplies arguments through the ordinary contracts, so these protections are never bypassed |

## 2. Invocation syntax and wire representation

Composition is exposed through **one** universal mechanism: a single capability namespace
`compose` with one operation `compose.execute` (result type `compose_result`). No composed
variant of any individual tool is registered; the model-facing function is the auto-derived
`compose_execute`.

The wire representation is ordinary JSON arguments. The model constructs the complete
composition in one invocation:

```json
{
  "steps": [
    {
      "id": "source",
      "operation": "file.read",
      "arguments": { "path": "src/app.cpp", "start_line": 10, "end_line": 30 }
    },
    {
      "operation": "file.write",
      "arguments": {
        "path": "out/app_fragment.cpp",
        "content": { "ref": "source", "member": "content" }
      }
    }
  ]
}
```

- Each step names a canonical dotted capability operation (`file.read`, `bash.run`, any
  registered operation, native or bridged), an optional unique `id`, an optional `receiver`
  discriminator for receiver-dependent operations, and ordinary `arguments`.
- `id` is optional; an omitted `id` takes its positional name (`"1"`, `"2"`, …).
- Steps execute strictly in declared order. A reference may name only a **preceding** step;
  references to unknown or later steps are unresolved and refused before anything executes.

The chained semantics of the mission's examples map directly:

```text
file.read(source).range(10,30).into(file.write(dest))
  → step 1 file.read {path, start_line:10, end_line:30};
    step 2 file.write {path: dest, content: {"ref":"1","member":"content"}}

file.read(source).range(10,30).into(file.edit(dest, insert_after=120))
  → step 2 file.edit {path: dest, expected_hash: {...}, edits:[{operation:"insert_after",
     "line":120, "content":{"ref":"1","member":"content"}}]}

bash.run(command).select("stdout").into(file.write(dest))
  → step 1 bash.run {command}; step 2 file.write {path: dest,
     content: {"ref":"1","member":"output"}}
```

## 3. Universal argument binding

A **typed reference** is an ordinary argument value of the shape:

```json
{ "ref": "<step>", "member": "<result member>", "start_line": <n>, "end_line": <n> }
```

- `ref` — required; names a preceding step's `id` or positional name.
- `member` — optional; selects that member of the step's settled result object. A missing or
  null member is refused.
- `start_line` / `end_line` — optional; select an **inclusive, one-based line range** from the
  selected textual content. The selection is the exact source bytes from the first selected
  line's start through the last selected line's end, including each line's terminator where
  present, so whitespace, indentation, line endings and the final-newline state are preserved.
  Ranges are one-based and inclusive, exactly as `file.read`'s own range arguments.
- A reference object carrying members other than `ref`/`member`/`start_line`/`end_line` is an
  **ambiguous binding** and is refused. Duplicate step identities are refused.

Binding rules, applied by the composition mechanism — never by an individual capability:

- The bound value replaces the reference object at exactly the position where the reference
  appeared, so the receiving capability receives an **ordinary, validated argument of its
  declared type**. Top-level references are checked against the receiving operation's declared
  parameter types through the existing shared `validateArguments` before the receiver is
  invoked; nested references (e.g. inside `file.edit`'s `edits` array) are inserted as ordinary
  values and the receiver's own declaration validation applies at invocation.
- There is **no implicit string substitution**: a whole-result reference binds the result value
  itself; a `member` reference binds that member's value; a range reference binds selected
  bytes. A bound value whose kind is incompatible with the receiving declared type
  (`string`, `integer`, `boolean`, `number`, `object`, `array`) is refused.
- There are no executable expressions and no embedded scripting: a reference is a typed
  selector, evaluated once by the composition mechanism against settled results.
- **Unauthorized data access**: references resolve only within the composition's own step
  results; a step's operation must be available for the originating session
  (`hasOperationForSession`), and constituent invocations carry the originating session
  identity, so workspace resolution and project isolation are the existing ones. No reference
  can reach another session's or another composition's results.

Refusals — missing result members, invalid or unavailable ranges, incompatible argument types,
unresolved references, unauthorized access, ambiguous bindings — are reported with their real
cause and **the receiving capability is never executed**. Statically decidable faults
(unknown/later references, malformed ranges, ambiguity, unknown operations, unavailable
operations) are refused at validation before any step executes; content-dependent faults
(missing members, ranges beyond available content, type mismatches against actual values) are
refused at binding time, still before the receiver executes.

## 4. Composition execution lifecycle

One authoritative composition lifecycle exists: `NativeCompositionCapability` plus its
`CompositionExecution`, an ordinary independent state machine admitted through the existing
`StateMachineList` processor. There is no independent scheduler, no blocking wait and no
parallel lifecycle flags; lifecycle is represented by the published state alone.

```text
compose::VALIDATE → compose::RECONCILE → compose::STEP_BIND →
compose::STEP_INVOCATION_EVIDENCE → compose::STEP_INVOKE →
compose::STEP_AWAIT_SETTLEMENT → compose::STEP_RESULT_EVIDENCE →
(next step …) → compose::SETTLE
```

Each constituent invocation:

- resolves through the universal registry (`CapabilityRegistry::invoke`, local or remote);
- retains its **own unique correlation identity**: `"<composition correlation>-step-<n>"`,
  deterministic from the top-level invocation's correlation identity, so recovery derives the
  same identity;
- executes through its ordinary capability contract with the originating session identity,
  preserving its existing resource validation, workspace resolution and concurrency bounds;
- settles through the existing settlement mechanism: the composition execution is the
  constituent's `InvocationEmitter`, claims each constituent correlation through
  `defer()` with a cancellation request that reaches the constituent's own execution, and
  captures the settlement from whatever execution context the constituent's work runs in;
- commits truthful WAS invocation and result evidence (Section 6).

A dependent step does not execute until its predecessor has settled successfully and its
required data is available: binding occurs in `STEP_BIND` after the predecessor's settlement,
and a failed predecessor stops the composition — downstream steps are reported
`not-executed`, never executed against a failed predecessor.

The composition yields across scheduling opportunities: every state performs bounded work and
returns; evidence submissions are the existing non-blocking `Submitted<…>` pattern observed
through `takeCompletedFor`; settlement observation is a prompt poll.

## 5. Settlement, cancellation and recovery semantics

- **Success**: every step settles successfully; the composition settles the top correlation
  with a concise `compose_result` reporting per-step outcomes, identities and relevant
  metadata. Intermediate payloads are never part of it.
- **Failure**: a step that fails settles the composition as failed with a concise cause that
  states which step failed and that preceding steps **did execute successfully** — a failed
  downstream operation never causes a successful upstream operation to be reported as
  unexecuted. Atomicity across independent operations is never claimed.
- **Cancellation**: `ToolWorker::requestCancellation` reaches the composition through the
  cancellation it supplied at `defer()`; the composition requests cancellation of its
  currently executing constituent, which reports what actually happened; remaining steps are
  reported `not-executed` and the committed result is truthful about what ran.
- **Recovery**: the Agent Loop's restart reconciliation re-dispatches a tool invocation whose
  result was never committed. The composition execution therefore begins in `RECONCILE`: it
  scans this composition's committed evidence through bounded `fetchHistoryWindow` pages over
  the existing records.
  - A step with committed result evidence is **reused from its committed evidence and never
    automatically re-executed**; its settled result is re-bound from the retained content.
  - A step with invocation evidence but no result evidence has an **unknown outcome**: it is
    never automatically re-executed (its side effects may have occurred); the composition is
    refused truthfully naming the interrupted step.
  - A step with no evidence at all executes normally.
  - A repeated commitment of the same evidence identity is reported as already-committed,
    never duplicated — the existing `appendRecord` semantics.
- **Concurrency**: each composition is one independent execution with its own identity,
  timing, timeout and accounting; explicit concurrency bound reported rather than
  accommodated. Independent compositions in different sessions progress independently.

## 6. WAS evidence and content retention

- **Content fidelity**: `file.read`'s settled result gains the authoritative `content` member —
  the exact source bytes of the returned range — beside the existing line-numbered `text`
  presentation. A composed source transfer binds `content`, never the line-numbered
  presentation, and authoritative content is never reconstructed by stripping presentation
  prefixes. The authoritative bytes are retained through the existing committed WAS result
  record; no second store, no payload duplication beyond the constituent's own committed
  evidence, and no clipboard stack.
- **Constituent evidence**: each constituent commits two `evidence`-kind records through the
  existing `SessionStore::appendRecord` with stable producer-assigned identities
  (`compose-invocation-<correlation>-step-<n>`, `compose-result-<correlation>-step-<n>`):
  the invocation evidence (operation, receiver, arguments, correlation identity, session) and
  the result evidence (truthful status, result type, the settled result serialization, or the
  structured failure). These are durable evidence, not `tool_invocation`/`tool_result` records:
  the Agent Loop never dispatches them, they never gate delivery, and they never enter
  provider-facing requests — so intermediate results do not independently trigger model
  continuation while the composition remains outstanding.
- **Model-facing result**: the composed invocation commits exactly one `tool_result` through
  the existing ToolWorker publication path, carrying the concise `compose_result`: per-step
  status, correlation identities, operation and bounded metadata summaries. Intermediate
  payloads are never serialized into the model-facing context to transfer between
  capabilities, and transferred content is never silently truncated: if required content is
  unavailable or incomplete, that condition is reported and the dependent operation is refused.

## 7. Model-facing representation

`compose.execute` is declared once with a concise description and worked examples (copying
source ranges into new files, inserting source ranges into existing files, transferring a
structured result member between unrelated capabilities). `ModelToolAdapter` presents it as
`compose_execute` with the `steps` schema and the universal `purpose` common parameter, and
translates the model's call back to the canonical operation unchanged. Ordinary capability
invocations continue to work exactly as before: composition is an additional operation, not a
replacement, and it routes every constituent through the ordinary contracts — including the
file mutation fingerprint protections.

## 8. Acceptance demonstrations

The twelve acceptance items are demonstrated by thirteen focused production-path regression
checks in `engine/tests/composition_test.cpp`. Every check drives the real production
interfaces: the real composition capability and its independent execution state machine, the
real `ToolWorker` through the threaded registry, the real native file-reading,
file-manipulation and managed-bash capabilities against real temporary files inside an
isolated storage root, the real `SessionStore` committed WAS records, and the model-facing
adapter catalog. No substitute loop, no directly invoked tools standing in for model-generated
invocations, and no production database, workspace, provider configuration or credential is
touched.

| # | Acceptance item | Regression check |
|---|---|---|
| 1 | Read a source range and write the exact selected content to a new file in one composed invocation | `compose-copy-range-to-new-file` |
| 2 | Read a source range and insert it into an existing file at a specified location | `compose-insert-range-into-existing-file` |
| 3 | Execute a Bash command and transfer stdout directly into a file without model-mediated reproduction | `compose-bash-stdout-to-file` |
| 4 | Compose a capability with no file-specific knowledge with another independently declared capability | `compose-unrelated-capabilities` |
| 5 | Reject invalid ranges, types and unresolved references without executing the receiving capability | `compose-reject-invalid-range-type-reference` |
| 6 | Upstream failure prevents downstream execution | `compose-upstream-failure-blocks-downstream` |
| 7 | Truthful cancellation and partial execution outcomes | `compose-cancellation-partial-execution` |
| 8 | Independent concurrent compositions in different sessions | `compose-concurrent-sessions` |
| 9 | Intermediate payloads do not enter the provider-facing request unnecessarily | `compose-intermediate-payloads-not-model-facing` |
| 10 | Exact source content preservation: whitespace, line endings, final-newline state | `compose-exact-content-preservation` |
| 11 | Ordinary non-composed invocations remain functional | `compose-ordinary-invocations-unchanged` |
| 12 | Restart reconciliation does not duplicate execution | `compose-restart-reconciliation` |
| — | Model-facing registration, discovery and translation | `compose-registration-and-catalog` |

Notes on the demonstrations:

- **Item 5** covers an invalid inclusive range (`end_line` before `start_line`), an unresolved
  reference, a reference to a later step, a missing result member, a range beyond the available
  content, an incompatible argument type (a whole-result reference bound to an integer parameter)
  and an ambiguous reference binding. In every case the composition is refused and the receiving
  capability is never executed: the destination file is never created.
- **Item 7** cancels through the production path (`ToolWorker::requestCancellation`) while a
  long-running Bash constituent is awaiting settlement. The upstream `file.write` stands as
  executed, the composition settles as a truthful cancellation failure, and the per-step
  accounting names the executed upstream step.
- **Item 9** asserts the committed composed tool result carries only the concise `compose_result`
  (no source bytes), that exactly one `tool_invocation` and one `tool_result` record exist, and
  that the four constituent records are `evidence` kind — never dispatchable and never delivered.
- **Item 12** settles a first run and commits its evidence, then discards the engine before the
  publication boundary. A fresh run over the same committed store reconciles: the settled append
  step is reused and never re-executed (its content stands exactly once), and no settled step is
  reported as unexecuted.

## 9. Verification results

- **Build:** `cmake -S engine -B engine/build` and `cmake --build engine/build` exit 0 with
  `-Wall -Wextra -Wpedantic -Werror -Wimplicit-fallthrough=3`; zero compiler warnings.

- **Focused composition suite:** `ctest --test-dir engine/build -R ^compose-` —
  **13/13 passed, 0 failed**.

- **Complete native suite:** `ctest --test-dir engine/build` —
  **381/381 CTest tests passed, 0 failed** (the 368 pre-existing tests plus the 13 new
  composition checks). The `file.read` authoritative `content` member and the composition
  capability introduce no regression into the existing file, bash, session, context, agentic-loop,
  protocol, inference or project suites.

- **Complete web suite:** `node --test engine/web/tests/*_test.mjs` —
  **144/144 node tests passed, 0 failed.** No web asset was changed by this mission.

- **Held uncommitted:** every change — the composition capability and header, the `file.read`
  authoritative-content addition, the production-startup registration, the CMake registration and
  the regression tests — is held **uncommitted** in the working tree for operator acceptance.
  Nothing is committed and nothing is reverted.

## 10. Known limitations and deferred functionality

- **Evidence scan bound.** Recovery reconciliation scans this composition's committed evidence
  through bounded `fetchHistoryWindow` pages. A session whose committed evidence exceeds the scan
  bound (default 1024 records) reports that bound rather than establishing reconciliation, and the
  dependent operation is refused. No history table, cache or state machine is introduced.

- **`file.read` carries both members.** The authoritative `content` member is retained beside the
  line-numbered `text` presentation, so an ordinary `file.read` delivery carries both. This is the
  honest cost of retaining the authoritative bytes a composed transfer binds; the context
  manager's existing superseded-read and redundant-result exclusion continues to bound the cost
  over time. Authoritative content is never reconstructed by stripping presentation prefixes.

- **Concise summaries, never silent truncation.** The composed result's per-step summary is
  bounded metadata (240 characters, cut at a UTF-8 character boundary), never a payload.
  Transferred content is never silently truncated: if required content is unavailable or
  incomplete, that condition is reported and the dependent operation is refused.

- **Constituent admission.** Each constituent is admitted through its ordinary capability
  contract — its own validation, concurrency bound, workspace resolution and fingerprint
  protection. The top-level composed invocation passes through the ordinary `ToolWorker`
  repetition guard; constituents do not each receive a separate repetition admission.

- **Cancellation.** Requesting cancellation of a composition requests cancellation of its
  currently executing constituent. Steps not yet invoked are reported `not-executed`; a constituent
  that already settled stands as executed. Atomicity across independent operations is never
  claimed.

- **Deferred per the mission scope (not implemented):** a clipboard stack, project-wide source
  indexing, semantic search or embeddings, general historical evidence search, arbitrary
  scripting, branching/loops/conditional execution, and transactional cross-file move operations.
  The foundation — typed references to settled results and stable evidence identities — is
  compatible with future evidence references and clipboard functionality without prematurely
  implementing them.

- **File size.** `capability_composition.cpp` is 1,944 lines, `capability_composition.h` is 378
  lines and `composition_test.cpp` is 1,741 lines — all below the mandatory 2,000-line limit.
  The two larger files exceed the preferred 1,500-line guideline; each holds a single coherent
  responsibility, and `capability_composition.cpp` would only fall below 1,500 by splitting along
  the natural universal-data-binding / composition-execution-lifecycle boundary. That split is
  deferred rather than forced by an arbitrary line count, per the conventions.

**await_operator** — all changes are held uncommitted for operator acceptance. This mission does
not proceed to another mission.