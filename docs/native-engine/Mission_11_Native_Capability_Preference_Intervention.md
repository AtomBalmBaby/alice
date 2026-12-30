# Mission 11 — Native Capability Preference and Cross-Capability Source Acquisition

**Subproject:** `engine/`
**Status:** implemented; changes held uncommitted for operator acceptance.
**Related:** `docs/native-engine/Hotfix_Fragmented_File_Read_Detection.md`,
`docs/bug-reports/2026-12-30-capability-refusal-prefix-discontinuity.md`.

## 1. The observed defect

During the cancelled Clang-assisted single-file decomposition mission, approximately 100
`bash.run` invocations used `sed` to inspect individual source lines, consuming approximately
1,000 WAS events for one source file, although the mission explicitly preferred native
capabilities and prohibited fragmented source inspection.

Two dispositions were observed for equivalent operations:

- a `sed` operation against `engine/CMakeLists.txt` was **refused** with guidance recommending
  `file.read`;
- equivalent single-line `sed` operations against
  `engine/tests/native_capabilities_test.cpp` **continued to execute**.

Both were merely source-boundary inspection. The fragmentation was unnecessary and
substantially less efficient than a coherent native read.

## 2. Why the dispositions differed (traced)

The existing native-preference machinery is `engine/src/command_policy.cpp`, applied by
`NativeBashCapability::runCommand` before any execution is admitted. Its recognition set was:

| Command shape | Recognised? |
|---|---|
| `cat <path>` | yes |
| `head -n <N> <path>` | yes |
| `tail -n <N> <path>` | yes |
| `sed -n '<start>,<end>p' <path>` | yes |
| `sed -n '<N>p' <path>` | **no** |
| `grep <pattern> <path>`, `rg <pattern> <path>` | yes |

`parsePrintRange` required a comma, so a **single-line** `sed -n '41p' <path>` established no
range and therefore no equivalence claim, and the command executed. A ranged `sed` was refused.
That single missing shape is the whole inconsistency: the disposition depended on the script's
address form, not on the target filename, and not on any operator policy.

The classifier was also **unconditional**: it had no disposition, no notion of whether the
recommended native capability is enabled, and no advisory mode.

## 3. What was corrected

### 3.1 One disposition regardless of the target filename

`parsePrintRange` now parses a sed print-only script into its actually requested inclusive line
range: `"Np"` is one line (`start == end == N`) and `"N,Mp"` is a range. Any other address form
— a line-address expression, a substitution command, a flag — is not a plain read and is never
recognized. Single-line and multi-line `sed` source reads therefore receive the same disposition
for every target filename.

### 3.2 Configurable intervention

`policy::NativePreferencePolicy` (declared in `engine/include/alice/engine/command_policy.h`)
carries the disposition and which native operations are enabled:

| Disposition | Behaviour |
|---|---|
| `Off` | Existing command admission behaviour. No native-preference intervention; an equivalent command executes with no guidance. |
| `Advisory` | The command **executes** and corrective native-capability guidance accompanies its real output through the model-facing presentation. Nothing is refused. |
| `Redirect` | An unambiguous native-equivalent operation is **refused before execution**, naming the appropriate enabled native capability and its equivalent arguments. |

`Redirect` is the compiled default for clearly equivalent source-inspection operations.

Availability: `fileReadEnabled` / `fileSearchEnabled`. A native operation that is not enabled is
never claimed as a native equivalent, so the command stays usable rather than being redirected to
a capability the engine does not hold.

Nothing is silently translated and executed as a different operation, and **no repetition
threshold precedes a redirect of an unambiguous native-equivalent operation**.

A redirect refusal states:

- that **no command was executed** (`ProtocolFailure::InvalidArgument`, `error.executed == false`);
- the actual reason (this command is an unambiguous equivalent of the registered capability);
- the recommended **enabled** native capability;
- its equivalent arguments, established reliably from the command's own literal words.

### 3.3 Command classification correctness

Classification remains the one authoritative real shell-syntax tokenizer in
`engine/src/command_policy.cpp`. It was not replaced by character or substring matching:

- a quoted pipe is one literal character, not a shell pipeline:
  `grep "TODO|FIXME" engine/src` is recognised as a `file.search` equivalent, not refused as a
  pipeline;
- `echo "a | b"` and `printf '%s' '|'` remain allowed;
- an **actual** pipeline (`grep TODO engine/src | grep -v TODO`) remains refused under every
  disposition, as do chaining, redirection, `sleep`, unmanaged background execution and shell
  wrappers;
- a command is never prohibited merely because its text names a native-equivalent utility:
  `printf 'cat notes.txt'` is allowed, because only the command segment's own program decides;
- substitutions are never treated as literal arguments, so no equivalence is claimed over them.

### 3.4 Bash remains the universal fallback

Legitimate shell-specific operations remain available in every disposition: `ls -l /tmp`,
`git status`, `pwd`, environment probes and every command that establishes no unambiguous
native equivalent. Bash is the fallback for operations the enabled native capabilities do not
adequately serve; it is not the default mechanism for ordinary file inspection.

## 4. Cross-capability fragmented-source-read detection

The existing fragmented-source-read detection (`ToolRepetitionGuard::decideReadFragmentation`,
consulted at the tool-dispatch admission boundary in `engine/src/tool_workers.cpp`) now
recognizes **recognized single-line and narrow-range Bash source acquisitions** as participants
in the same detection as native `file.read`.

`sourceAcquisitionOf(operation, argumentsJson, path, startLine, endLine)` establishes the
acquisition of one committed invocation whichever tool performed it:

- `file.read` — its own `path`, `start_line` and `end_line` arguments;
- `bash.*` — the `command` argument, recognized through the same authoritative command
  classifier (`policy::recognizeSourceAcquisition`).

The canonical source identity (lexically normalized path) and the **actual** requested ranges are
the same quantities either way, so a native read and a recognized Bash source read against one
file form one run. A whole-file acquisition (`cat`) and `tail -n` report an unbounded range —
their absolute position was never established — so they never contribute a bounded span. A
command that establishes no source acquisition interrupts the run.

Reused unchanged:

- the existing bounded history: the authoritative committed records read through the existing
  `SessionStore::fetchRepetitionWindow` retrieval;
- the existing Mission Commander supervisory machinery (`observeReadFragmentation`, the
  `mission_instruction` corrective commitment and its NOW publication);
- the existing `repetition.readFragmentation` policy.

No separate repetition guard, no new detector scheduler, no duplicated in-memory history, no
expanded requested ranges, no fabricated observations, and no refusal of legitimate native
fragmented reads because of their size. The intervention remains advisory.

## 5. Configuration

Resolved from the engine-wide configuration `~/.alice/alice.json` through the existing
configuration vocabulary (Mission 10), with compiled defaults and operator preservation:

```json
"bash": {
  "nativePreference": "redirect",
  "nativeFileReadEnabled": true,
  "nativeFileSearchEnabled": true
}
```

- `bash.nativePreference` — one of `off`, `advisory`, `redirect`. Default `redirect`. An unknown
  disposition is reported and fails startup resolution; it is never silently defaulted over.
- `bash.nativeFileReadEnabled` / `bash.nativeFileSearchEnabled` — whether the recommended native
  operations are enabled. Default `true`. A value of the wrong kind is reported and fails.

The resolved policy is carried in `StartupConfiguration::nativePreference` and wired into
`NativeBashSettings::nativePreference` at production startup. An existing operator configuration
file is preserved and never overwritten by the default document.

Existing repetition detection thresholds and the `repetition.readFragmentation` settings are not
modified.

## 6. Verification

New native regression entries, all passing:

- **`bash-native-preference-policy`** (`engine/tests/native_capabilities_test.cpp`)
  - the compiled default disposition is `Redirect`;
  - equivalent `sed` source reads are refused consistently regardless of the target filename
    (`engine/CMakeLists.txt` and `engine/tests/native_capabilities_test.cpp`), for both a
    single-line and a multi-line read, each carrying its actual range bounds;
  - a quoted regular-expression alternative containing `|` is classified as a `file.search`
    equivalent and is **not** a pipeline;
  - an actual pipeline remains refused under every disposition;
  - quoted and escaped arguments remain literal words;
  - `Off` admits the equivalent command with no intervention;
  - `Advisory` admits the command and carries guidance naming the capability and its arguments;
  - a disabled native reading capability is never claimed as equivalent;
  - legitimate shell-only operations remain usable in every disposition;
  - a command whose text names a native-equivalent utility is not prohibited;
  - **no command execution follows a redirect refusal**: nothing settled, `executed == false`,
    the refusal names the capability, and the refusal is accounted;
  - under `Advisory` the command is actually executed and settles, and the corrective guidance
    reaches the model-facing presentation.

- **`repetition-read-fragmentation-bash-source`** (`engine/tests/tool_repetition_test.cpp`)
  - three consecutive Bash source reads against one file trigger, with the correct call count,
    combined span and canonical path, referenced oldest first;
  - a single-line acquisition participates in the same detection;
  - native reads and recognized Bash source acquisitions form one cross-capability run;
  - a different file does not trigger;
  - a Bash command that is not a source acquisition interrupts the run;
  - a whole-file Bash acquisition never triggers;
  - a disabled policy suppresses detection.

- **`project-config-native-preference`** (`engine/tests/project_test.cpp`)
  - absent settings yield the compiled `Redirect` default and enabled capabilities;
  - the default document carries the `bash` section;
  - an operator's configured disposition and capability availability are preserved, and the
    operator's file is preserved unchanged;
  - an unknown disposition and a wrong-typed value are both rejected with actionable diagnostics.

Existing entries retained unchanged and passing: `bash-policy-refusals`, the eight
`repetition-read-fragmentation-*` checks, `agent-loop-read-fragmentation-corrective`,
`project-config-read-fragmentation`, `native-bash-run`, `bash-session-persistent-state`,
`threaded_registry_*`.

Complete native regression: `ctest --test-dir engine/build -j8 --output-on-failure` —
**468 entries, 100% passed, 0 failed, exit 0**. The 14 web regression entries are included in
that suite and pass. The build is clean under `-Wall -Wextra -Wpedantic -Werror` plus
`-Wimplicit-fallthrough=3`.

## 7. Scope restrictions observed

- No parallel classification or policy infrastructure: the existing classifier, the existing
  repetition guard, the existing bounded retrieval and the existing Mission Commander supervisory
  path are reused and corrected.
- No new capability system, no arbitrary resource limits, no weakened or removed tests.
- No further source decomposition, no Clang integration development, no general
  context-management redesign.
- No unrelated hotfixes.
- Nothing pushed; `main` not merged.

## 8. Files changed

| File | Change |
|---|---|
| `engine/include/alice/engine/command_policy.h` | `NativePreferenceMode`, `NativePreferencePolicy`, `SourceAcquisition`; `evaluateCommand` takes the policy; `recognizeSourceAcquisition`; `CommandDecision::guidance`. |
| `engine/src/command_policy.cpp` | Range parsing for single-line and multi-line sed print scripts; read-equivalence recognition; the enabled-capability gate; the three dispositions; `recognizeSourceAcquisition`; configuration resolution. |
| `engine/include/alice/engine/native_capabilities.h` | `NativeBashSettings::nativePreference`. |
| `engine/src/native_bash_capability.cpp` | The policy is applied before admission; the advisory guidance is carried into the work item. |
| `engine/include/alice/engine/tool_workers.h` | `BashWorkItem::nativePreferenceGuidance`. |
| `engine/src/tool_workers.cpp` | The advisory guidance accompanies the model-facing presentation of a settled execution. |
| `engine/src/tool_repetition.cpp` | File-local `sourceAcquisitionOf`; cross-capability fragmented-source-read detection. The public `decideReadFragmentation` contract, its policy and its retrieval are unchanged. |
| `engine/src/engine_settings.h` / `engine/src/engine_settings.cpp` | `StartupConfiguration::nativePreference`; the `bash` section in the default document; resolution and rejection. |
| `engine/src/production_startup.cpp` | The resolved policy is wired into the bash capability at startup. |
| `engine/CMakeLists.txt` | `bash-native-preference-policy`, `repetition-read-fragmentation-bash-source`, `project-config-native-preference`. |
| `engine/tests/native_capabilities_test.cpp`, `engine/tests/tool_repetition_test.cpp`, `engine/tests/project_test.cpp` | The three new checks. |
| `~/.alice/alice.json` | Not modified by this work: the operator's engine-wide configuration is never overwritten, and the new settings take their compiled defaults when absent. |
