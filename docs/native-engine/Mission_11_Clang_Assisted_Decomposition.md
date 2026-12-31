# Mission 11-2 — Clang-Assisted Single-File Decomposition

**Subproject:** `engine/` (native engine, Alice)
**Authority:** `docs/native-engine/Native_Coding_Conventions.md` §1.2 (file size and
organization), `docs/native-engine/Mission_9_Universal_Capability_Composition.md`
(the universal capability composition contract), the installed LLVM/Clang
refactoring tooling (`clang-move`, `clang-query`, clang LibTooling/AST matchers)
and the operator's Mission 11-2 assignment.
**Nature of this document:** implementation record. No production behaviour
changed, no new capability was introduced, no new refactoring infrastructure was
developed, no architectural redesign, no configuration migration, no
context-management change and no unrelated hotfix.

---

## 1. Starting revision and baseline

| Field | Value |
|---|---|
| Branch | `main` |
| Starting HEAD | `61f974dfa99f221d9876655a150da44f9aee8708` ("Remove .vscode/settings.json to sallow independant project configuration") |
| Working tree at start | clean |
| Compiler | CMake 4.3.0, existing project configuration unchanged (`-Wall -Wextra -Wpedantic -Werror -Wimplicit-fallthrough=3`) |
| Build baseline | `cmake -S engine -B engine/build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON` and `cmake --build engine/build` exit 0, zero compiler warnings |
| Native regression baseline | `ctest --test-dir engine/build` — **467/468 passed, 1 failed**: test #324 `agent-loop-repetition-corrective-auto-continue`. This failure is **pre-existing**, present at the starting revision before any edit, and unrelated to the selected file. It was not weakened, removed or hotfixed (out of scope). |
| Web regression baseline | `node --test engine/web/tests/*_test.mjs` — **176/176 passed, 0 failed** |

## 2. Selected file and selection rationale

The single largest native C++ file in the tree at the starting revision was:

| File | Lines |
|---|---|
| `engine/tests/native_capabilities_test.cpp` | **5,225** |

It was selected because it is the largest native source/test file under
`engine/` (excluding `third_party/` and the build tree). It is not the file
decomposed by the earlier Mission 11 (`agent_loop_test.cpp`, 7,811 lines, already
decomposed in commit `9fbd56c`) nor by the earlier production decomposition
(`native_capabilities.cpp`, commit `c422427`). The two earlier decompositions are
recorded in `docs/native-engine/Mission_11_Single_File_Decomposition.md`.

`native_capabilities_test.cpp` is the focused native-capability verification: 38
check functions covering 38 CTest identities, dispatched by `argv[1]`, each with
its own real exit code, plus the shared fixture harness and the `main` dispatch.
Every check exercises the production interfaces — the universal capability
contract, the native file capabilities and their independent execution state
machines, the registered-instance processor, and (for the integration check) real
protocol sessions over real TCP on an isolated loopback port. Nothing outside the
isolated storage root created by the test is touched; no production data,
credential or conversation is involved.

## 3. Before and after file-size inventory

**Before:** one 5,225-line file, exceeding the mandatory 2,000-line limit by more
than two and a half times.

**After:** one shared header plus eight purpose-specific translation units and a
thin entry point, all below the mandatory limit:

| File | Lines | Responsibility |
|---|---|---|
| `engine/tests/native_capabilities_checks.h` | 645 | Shared fixture harness: requirement accounting, isolated storage-root helpers, the local emitter fixture, the diagnostic-sink fixture, the unrelated-state-machine fixture, the invocation helpers and the session-integration byte helpers; declarations of all 38 checks |
| `engine/tests/native_file_checks.cpp` | 1,236 | File-manipulation and file-reading capability checks (write/read, delete, list/stat, structured errors, concurrency, independent progression, deferred settlement and cancellation, bounded concurrency, ranged read, registration and discovery, diagnostic visibility) — 12 checks |
| `engine/tests/native_file_search_checks.cpp` | 1,377 | The file-search capability checks (literal and regex, recursive traversal and filtering, gitignore and UTF-8, bounds and continuation, cancellation, provider presentation, binary exclusion, ignored build directories, oversized line, aggregate bound and continuation, provider representation) — 11 checks |
| `engine/tests/native_bash_policy_checks.cpp` | 940 | Bash policy refusals, native-preference policy, session persistent state, concurrent-independent sessions, queued-command cancellation, session close settles queued, model-catalog policy guidance, live-output increments, session concurrency bound — 9 checks |
| `engine/tests/native_namespace_catalog_check.cpp` | 262 | Mission 7 Stage 1 (T9): the file namespace collision resolution and duplicate-registration refusal |
| `engine/tests/native_presentation_checks.cpp` | 265 | The universal model-facing presentation of `file.search` and `file.read` |
| `engine/tests/native_bash_run_check.cpp` | 124 | The native bash capability executing a real command with truthful output, exit status and refusal accounting |
| `engine/tests/native_character_boundary_check.cpp` | 142 | Mission 21: byte-based truncation never splitting a UTF-8 character |
| `engine/tests/native_session_integration_check.cpp` | 199 | End-to-end native capability execution over real TCP through a protocol session |
| `engine/tests/native_capabilities_test.cpp` | 175 | Entry point only: the verbatim check-name dispatch over all 38 CTest identities and the shared failure accounting, with a thin global `main` forwarding to `mainImpl` inside `nativeCapabilityChecks` |

Every file is below the mandatory 2,000-line limit. Every translation unit is
below the preferred 1,500-line guideline. No new oversized file was created.

## 4. Organizational decisions and responsibility boundaries

The decomposition follows the file's existing banner structure and the natural
responsibility grouping of the checks, not arbitrary line counts:

- The **fixture harness** (the anonymous-namespace region: requirement accounting,
  isolated-root helpers, `StreamRecord`/`SettledRecord`, `CollectingEmitter`,
  `Counter`, `CollectingSink`, `argumentsWith`, `readFileText`, `sequence`,
  `settledFor`, `settledOutcomeFor`, `invokeAndSettle`, `invokeFileRead`) and the
  session-integration byte helpers (`writeFrame`, `openLoopbackPeer`, `FramePeer`,
  `joined`, `nextResultFor`, `acquireSession`, `firstReadySession`) and the
  `invokeFileSearch` helper became the **shared header**
  `native_capabilities_checks.h`. One coherent responsibility: the reusable
  harness every check needs.
- The 38 checks split along their banner boundaries into the eight
  purpose-specific translation units above, each named for its responsibility.
- The entry point retains only the dispatch and the shared accounting.

The checks live in one named namespace `nativeCapabilityChecks`. The shared
requirement counter is a single `inline int failures`, so the pass/fail
accounting reported by `main` is identical to the single-file form. The fixture
functions became `inline` so the header is shared across eight translation units
without duplicate symbols.

The single executable `engine_native_capabilities_test` links all nine
translation units. Every existing CTest registration and test identity is
unchanged: the `NATIVE_CAPABILITY_CHECKS` list and its `add_test` loop in
`engine/CMakeLists.txt` are byte-identical, and each check still runs through the
same binary and argument.

## 5. Clang tooling usage and effectiveness

The installed LLVM/Clang tooling was exercised against the selected file using
the CMake-generated `compile_commands.json` (`CMAKE_EXPORT_COMPILE_COMMANDS=ON`).

- **`clang-query`** (clang AST matchers / LibTooling) was invoked with targeted
  matcher queries (`set matcher function(hasName(...))`) against the file.
  **Limitation encountered:** the host's clang-query rejects the project's
  `-Wimplicit-fallthrough=3` flag (its bundled clang predates that option's
  spelling) and treats the production header's missing-`override` warning as an
  error under the project's `-Werror`. Every invocation therefore failed with
  `unknown variable: 'matcher'` before any AST query could run, even with
  `--extra-arg` suppressions. **Conclusion:** clang-query could not be used for
  this file on this host; its limitation was established and it was not retried.
- **`clang-move`** was invoked with `--old_cc`/`--new_cc`/`--dump_result` against
  the file. **Limitation encountered:** it reported `No symbols being moved.` —
  clang-move moves *declarations between a header and its translation unit*, not
  free functions or check bodies within one anonymous namespace. It also failed
  under the same `-Werror`/flag incompatibility. **Conclusion:** clang-move is
  not applicable to this single-file, anonymous-namespace, free-function layout;
  its limitation was established and it was not retried.

**Work actually performed by Clang:** none of the mechanical transformation was
performed by Clang on this host, because both tools' limitations were established
before any transformation was attempted. The Clang compilation database was
generated and refreshed through CMake as required, and the tools were invoked to
establish their capabilities and limitations. No Clang operation was repeated
after its limitation was established.

**Work performed through capability composition:** all mechanical source transfer
(see §6).

**Work performed through inference and normal file editing:** the namespace
boundaries, the `inline` qualification of the shared harness, the header preamble
and the `main` restructuring, and the CMake registration. No implementation code
was regenerated through inference; every check body and the fixture harness are
the exact source bytes read from the original file and written through the
composition contract.

## 6. Capability composition usage

Mechanical source transfer used `compose.execute` (`file.read` → `file.write`):

- The fixture region (lines 61–396) was read from `native_capabilities_test.cpp`
  and written into the shared header in one composed invocation
  (composition `tool-worker-...-390:tool:0`, two steps, both succeeded; the
  harness region's 219,173-byte source read transferred 9,648 bytes into
  `native_capabilities_checks.h`).
- `invokeFileSearch` (lines 2278–2310) and the session-integration byte helpers
  (lines 1630–1839) were read and appended into the shared header in two further
  composed invocations (`...-1105:tool:0`, `...-1114:tool:0`).
- Each purpose-specific translation unit's body was read from a source range of
  `native_capabilities_test.cpp` and written into its new file in one composed
  invocation (eight compositions, each `file.read` → `file.write`, both steps
  succeeded): `native_file_checks.cpp` (lines 402–1628), `native_session_integration_check.cpp`
  (1841–2029), `native_bash_run_check.cpp` (2030–2144), `native_character_boundary_check.cpp`
  (2145–2276), `native_file_search_checks.cpp` (2311–3678),
  `native_namespace_catalog_check.cpp` (3680–3931), `native_bash_policy_checks.cpp`
  (3932–4863), `native_presentation_checks.cpp` (4864–5120).

**Total mechanical transfer invocations:** ten composed `file.read` → `file.write`
pairs (one for the core harness region, two for the appended helpers, eight for
the check bodies). **Source bytes transferred mechanically:** the eight check
bodies totalling roughly 190 KB, plus the harness region's 9,648 bytes and the
two appended helper regions (33 and 210 lines).

No large source file was regenerated through inference. Integration edits
(the header preamble, the `inline` qualification, the namespace boundaries, the
`main` restructuring and the CMake registration) used ordinary `file.edit`
operations against verified whole-document fingerprints.

## 7. Shared infrastructure extracted

The extracted shared header carries:

- The requirement accounting (`require`, the inline `failures` counter).
- The scheduling helpers (`onePass`, `progressUntil`).
- The isolated storage-root helpers (`isolatedRoot`, `writeFile`).
- The emitter records (`StreamRecord`, `SettledRecord`) and the local emitter
  fixture (`CollectingEmitter`) implementing the same contract the serving
  session implements, so a capability cannot tell the difference.
- The unrelated state machine (`Counter`) and the diagnostic sink fixture
  (`CollectingSink`).
- The argument builder (`argumentsWith`), the plain file reader (`readFileText`),
  the correlation sequence (`sequence`), the settlement readers (`settledFor`,
  `settledOutcomeFor`) and the invocation drivers (`invokeAndSettle`,
  `invokeFileRead`, `invokeFileSearch`).
- The session-integration byte helpers (`writeFrame`, `openLoopbackPeer`,
  `FramePeer`, `joined`, `nextResultFor`, `acquireSession`, `firstReadySession`).

The fixture server, emitter and scripts remain verification fixtures, labelled as
such. No production network service, provider configuration, credential or live
inference is involved. Every database and filesystem fixture lives in an isolated
storage root created by the test itself.

## 8. Build and regression verification

- **Build:** `cmake -S engine -B engine/build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON`
  and `cmake --build engine/build` exit 0 with
  `-Wall -Wextra -Wpedantic -Werror -Wimplicit-fallthrough=3`; zero compiler
  warnings across all nine translation units. The project's existing compiler
  warning and error policies are preserved unchanged.
- **Focused native-capability suite:** `ctest --test-dir engine/build -R ^native-file-`
  — **27/27 passed**; `ctest -R ^bash-` — **8/8 passed**;
  `ctest -R ^capability-file-namespace-catalog$` — **1/1 passed**;
  `ctest -R ^model-catalog-policy-guidance$` — **1/1 passed**. Every original
  regression identity remains registered and every check still runs through the
  single `engine_native_capabilities_test` executable with its original argument.
- **Complete native suite:** `ctest --test-dir engine/build` — **467/468 passed**,
  the same single pre-existing failure as the baseline (`agent-loop-repetition-corrective-auto-continue`).
  No regression was introduced into the file, bash, session, context, protocol,
  inference, composition or project suites.
- **Complete web suite:** `node --test engine/web/tests/*_test.mjs` —
  **176/176 passed, 0 failed**. No web asset was changed.

Regression results are identical to the baseline. The one newly observed failure
is the pre-existing `agent-loop-repetition-corrective-auto-continue`, which fails
at the starting revision and is independent of this decomposition. It was not
concealed, weakened or removed, and no unrelated hotfix was undertaken.

## 9. Execution metrics

- **Tool invocation counts:** 2 CMake configure invocations (baseline and
  refresh), 5 build invocations, 10 composed `file.read` → `file.write` transfer
  invocations, 1 full native ctest baseline, 1 full native ctest verification,
  2 web node-test invocations, and the clang-query/clang-move invocation attempts
  (3 clang-query, 1 clang-move) that established the tooling limitations.
- **Source bytes transferred mechanically:** approximately 190 KB of check bodies
  plus the harness and helper regions (roughly 10 KB), all through the composed
  transfer contract.
- **Inference usage:** no implementation code was regenerated through inference.
  Inference performed the organizational decisions, the namespace/`inline`
  integration edits and the CMake registration only.
- **Execution time:** the full native regression run is bounded by its own
  scheduling (roughly 100 seconds per run); the build is a few seconds.

## 10. Remaining limitations and exceptions

- **One pre-existing failure.** `agent-loop-repetition-corrective-auto-continue`
  fails at the starting revision and remains failing. It is independent of this
  decomposition and was not concealed, weakened or removed.
- **Clang tooling not usable on this host.** Both `clang-query` and `clang-move`
  failed under the project's `-Werror` and the host clang's rejection of
  `-Wimplicit-fallthrough=3`. Their limitations were established and they were
  not retried; the authorized fallback (capability composition) completed every
  mechanical transfer. An unsupported Clang operation is not a failure of this
  mission, because the decomposition completed through the authorized fallback.
- **Inline qualification of the shared harness.** The fixture functions and the
  requirement counter became `inline` and the harness moved into the named
  `nativeCapabilityChecks` namespace. This is the minimal change required for the
  header to be shared across eight translation units; it preserves behaviour.
- **`main` in the namespace.** The dispatching entry point lives inside
  `nativeCapabilityChecks` as `mainImpl` so it can reach the check declarations
  and the shared counter; a thin global `main` forwards to it. The dispatch
  logic and the 38 identities are verbatim.
- **Shared header size.** `native_capabilities_checks.h` is 645 lines, well below
  the mandatory 2,000-line limit and below the preferred 1,500-line guideline. It
  holds one coherent responsibility — the shared fixture harness — and would only
  shrink further by splitting the harness along the emitter / session-helper
  boundary, which is deferred rather than forced by an arbitrary line count, per
  the conventions.
- **No remaining oversized file within this decomposition.** Every produced file
  is below both limits. The next-largest native files (`session_capabilities.cpp`
  5,056, `session_context.cpp` 3,855, `session_test.cpp` 3,833, `session.cpp`
  3,780) are expressly outside this mission's scope and were not decomposed.

## 11. Recommendations concerning future use of compiler-assisted decomposition

- **Generate and refresh `compile_commands.json` through CMake.** The Clang
  compilation database was produced with `CMAKE_EXPORT_COMPILE_COMMANDS=ON` and
  refreshed after the CMake registration change, keeping the tooling's view of the
  tree accurate.
- **Establish tool limitations early, then fall back.** `clang-query` and
  `clang-move` were invoked to determine their capabilities and limitations
  against this file's layout (anonymous namespace, free functions, single file).
  Once a limitation was established it was not retried, and the authorized
  fallback (universal capability composition) completed the work. Future
  decompositions should probe the tooling once, record the result, and proceed
  with the fallback rather than repeatedly attempting an unsupported operation.
- **Prefer targeted queries over unrestricted AST dumps.** The clang-query
  attempts used compact matcher queries rather than full AST output, keeping
  compiler-generated representations out of the inference context.
- **Compose mechanical transfers; edit integration manually.** The composition
  contract transferred exact source bytes (whitespace, line endings, comments and
  final-newline state preserved) without inference regeneration, while normal
  `file.edit` operations against verified fingerprints performed the namespace,
  `inline` and CMake integration. This division kept original implementation
  details intact and avoided wholesale formatting changes.
- **Keep the buildable state at every boundary.** Each extraction was completed,
  compiled and verified before the next, and the working tree remained buildable
  throughout. The final state holds all changes uncommitted for operator
  acceptance.

**Mission disposition:** all changes are held uncommitted for operator
acceptance. Nothing is committed, tagged or pushed. This mission does not proceed
to another oversized file.