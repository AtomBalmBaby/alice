# Mission 10 — Engine Configuration Foundation and A20 Resolution

**Subproject:** `engine/` (native engine, Alice)
**Authority:** `docs/DESIGN-PRINCIPLES.md` (§3 chosen policy, §7 stable contracts, §8 reuse, §11 observable/recoverable, §13 decision discipline), the native coding conventions, Mission 11.7 (`engine_settings`), Mission 8 (file fingerprint protection), Assignment 3.1 (configuration loading).
**Nature of this document:** implementation record. Every mechanism below runs over Alice's existing configuration infrastructure and independent state-machine architecture. No competing configuration loader, no second registry, no configuration UI, no provider-configuration redesign. All changes are held **uncommitted** for operator acceptance.

---

## 0. What this mission changed

Mission 10 establishes `~/.alice/alice.json` as the authoritative engine-wide
configuration file and resolves audit finding **A20** by making stale-fingerprint
recovery an explicit operator-controlled policy
(`file.allowStaleFingerprintRecovery`).

The existing configuration infrastructure (`configuration::loadFile`,
`configuration::Configuration`, the configuration loader state machine and its
readiness store) is reused unchanged. No competing loader or registry is
introduced. `alice-providers.json` and the existing per-project configuration
(`<workspace>/.alice/config.json`) are unchanged.

---

## 1. Configuration location and lifecycle

### Location

| File | Role | Status |
|---|---|---|
| `~/.alice/alice.json` | Engine-wide configuration (Mission 10) | **New authoritative file** |
| `~/.alice/alice-providers.json` | Existing provider configuration | Unchanged |
| `<workspace>/.alice/config.json` | Existing per-project configuration | Unchanged |

The engine-wide configuration is the persistent, engine-wide authority. It is
distinct from the engine storage directory (`~/.alice/engine/`) and from the
provider configuration.

### Loading lifecycle

1. **First start (file absent):** the engine creates `~/.alice/alice.json` from
   the documented default document (`defaultEngineConfigurationDocument()`). The
   parent directory (`~/.alice/`) is created when it does not exist. The default
   document carries the default policy and is the starting point the operator edits.
2. **Subsequent starts (file present):** the existing operator file is loaded and
   preserved, never overwritten. The operator's settings are authoritative.
3. **Validation:** the file is read through `configuration::loadFile` (the existing
   infrastructure). Invalid JSON, a non-object root, or a wrong-typed value is
   reported with an actionable diagnostic and the engine exits with failure; it is
   never silently substituted with a default.
4. **Read at startup:** configuration is read once at engine startup through the
   existing configuration loader state machine and published into the
   `ConfigurationStore`. Live reloading is not required in this mission.
5. **Settings to owning subsystems:** resolved settings are made available to their
   owning subsystems through the existing startup resolution (`StartupConfiguration`)
   and the readiness store. The file policy is wired into the file-manipulation
   capability settings at production startup.

### Persistence across restarts

The engine-wide configuration is a persistent file. It survives engine restarts:
the operator's edits are loaded on the next startup and preserved. The
`project-config-defaults` and `project-config-precedence` checks verify this
through the production startup path.

---

## 2. Validation

Validation is performed through the existing configuration retrieval vocabulary:

- **Required retrieval** reports absence and wrong type.
- **Optional retrieval** yields the compiled default when the path is absent, and
  reports a present value of the wrong kind as an error (never a silent fallback).
- **File access and parse failure** are reported distinctly, so a missing file is
  distinguished from a malformed one.

Invalid configuration is reported with an actionable diagnostic naming the file
and the failure kind; it never carries configuration content beyond the failing
path. An explicitly named file (`--engine-config`) that cannot be used is invalid;
the named value is never silently substituted.

The `project-config-invalid-rejection` check verifies: malformed JSON, wrong-typed
transport port, wrong-typed recovery policy, missing explicit file, and
workspace-less project seed — each rejected with an actionable diagnostic.

---

## 3. Default policy and the first setting

### `file.allowStaleFingerprintRecovery`

The first engine-wide setting implemented in Mission 10. It controls the
stale-fingerprint recovery policy of the native file-manipulation capability.

**Default:** `true` — preserves the existing WAS-validated fingerprint recovery
behaviour (Mission 8 / Mission 20). When absent, the compiled default stands.

**When enabled (`true`):**
- A stale fingerprint that the committed WAS records establish was previously
  issued for the same session and canonical path is recovered through one SQL
  EXISTS query, and the operation proceeds against the current file with an
  explicit warning.
- All existing validation and edit safeguards are preserved.
- An unknown fingerprint (never issued for this session/path) retains the refusal.

**When disabled (`false`):**
- The supplied fingerprint must match the current file.
- A stale fingerprint is refused with actionable recovery guidance naming the
  current fingerprint; it is **never silently recovered** and no history query runs.
- An unknown or unusable fingerprint remains subject to the existing rejection rules.

**In both modes:** a current (matching) fingerprint is accepted; an unknown
fingerprint is rejected; a missing or unusable fingerprint is refused with its
existing recovery guidance.

### Resolution

`FilePolicy::loadFromConfiguration` retrieves `file.allowStaleFingerprintRecovery`
through `configuration::optionalBoolean`. The compiled default (`true`) is applied
when the path is absent; a present value of the wrong kind is reported and fails.
The resolved policy is carried in `StartupConfiguration::filePolicy` and wired into
`FileManipulationSettings::allowStaleFingerprintRecovery` at production startup.

---

## 4. Extension mechanism

Adding a new engine-wide setting follows the same mechanism:

1. Declare the setting's path in the engine-wide configuration document (e.g.
   `"file.allowStaleFingerprintRecovery"`).
2. Retrieve it through the existing configuration vocabulary (`optionalString`,
   `optionalInteger`, `optionalNumber`, `optionalBoolean`, `section`, array access)
   with a defined compiled default.
3. Report a present value of the wrong kind as an error; never silently default over.
4. Carry the resolved value in `StartupConfiguration` and make it available to its
   owning subsystem through the existing readiness publication.
5. Add regression coverage through the production capability path.

This is the same vocabulary the existing engine configuration already uses
(`transport`, `database`, `providers`, `projects`, `tools`). No new accessor
vocabulary, no schema registration, no configuration editing mechanism is
introduced.

---

## 5. Scope restrictions observed

- Only the new stale-fingerprint recovery setting is implemented.
- Existing settings and hardcoded defaults are **not** migrated into `alice.json`
  during this mission (see the backlog item below).
- No project-level overrides are introduced.
- No configuration UI is implemented.
- The provider configuration is not redesigned.
- No unrelated refactoring is undertaken.

---

## 6. Verification

### Regression coverage added

| Check | What it verifies |
|---|---|
| `project-config-defaults` | First-start default configuration creation; the file is created at `~/.alice/alice.json` with the default policy; no diagnostic. |
| `project-config-precedence` | Loading an existing operator configuration; the operator's file is preserved unchanged; command-line precedence; the operator's disabled recovery policy is preserved. |
| `project-config-invalid-rejection` | Invalid configuration handling: malformed JSON, wrong-typed transport, wrong-typed recovery policy, missing explicit file, workspace-less seed — each rejected with an actionable diagnostic. |
| `project-storage-isolation` | Configuration-driven storage root with explicit override precedence. |
| `file-edit-stale-recovery-policy` | Recovery enabled (stale recovered with warning); recovery disabled (stale refused with guidance, never silently recovered); current fingerprint accepted in both modes; unknown fingerprint rejected in both modes. |
| `file-edit-stale-fingerprint-recovery` | Existing WAS-validated recovery (recovery-enabled path) preserved. |
| `file-edit-stale-fingerprint` | Existing stale refusal (no store) preserved. |

### Verification through the production capability path

The `file-edit-stale-recovery-policy` check invokes `file.edit` through the actual
model-facing registry path (`invokeThroughRegistry`), exactly as the registry
dispatches a translated model tool call. The stale-fingerprint recovery query runs
through the real `SessionStore` over an isolated database scope. No production
database, workspace or credential is touched.

### Suites run

- Focused: `project-config-*`, `file-edit-stale-*` — all passed.
- Complete: full `ctest` — **387/387 tests passed**, 0 failures.

---

## 7. A20 resolution

Audit finding **A20** (P1) stated that file stale-fingerprint recovery is an
explicit design tension: the original evidence design called for source
revalidation before mutation, while Mission 8 explicitly allowed stale
previously-issued same-session/path fingerprints with a warning. The audit asked
for a narrow operator decision rather than a silent reversal.

**Resolution:** Mission 10 makes stale-fingerprint recovery an explicit
operator-controlled policy through `file.allowStaleFingerprintRecovery`. The
operator chooses whether recovery is attempted:

- **Enabled (default):** the existing WAS-validated recovery is retained, preserving
  the operator's accepted Mission 8 policy. This is not a silent reversal; it is the
  documented default that preserves existing behaviour.
- **Disabled:** the supplied fingerprint must match the current file; a stale
  fingerprint is refused with actionable recovery guidance and never silently
  recovered. This satisfies the original evidence design's source-revalidation
  intent.

The policy is read once at startup from the authoritative engine-wide configuration
and is never silently changed. The operator's choice is explicit and persistent.
A20 is recorded as **resolved** following successful verification.

---

## 8. Backlog: incremental migration of existing engine settings

**Not performed during this mission.** The following existing engine settings remain
in their current locations and are candidates for incremental migration into
`~/.alice/alice.json`:

- `transport.address`, `transport.port` (listening endpoint).
- `database.storageRoot` (engine storage root).
- `providers.config` (provider configuration location).
- `projects` (registered project seeds).
- `tools.invocationPurpose` (tool invocation purpose).

**Justification for migration:** these settings are already engine-wide concerns
currently resolved through `engine_settings.cpp`. Migrating them into the
authoritative engine-wide configuration file gives the operator one persistent,
observable configuration authority rather than a mix of file-based and
compiled-default resolution. This aligns with DESIGN-PRINCIPLES §11 (observable,
explainable, recoverable) and §13 (decision discipline).

**Required verification before migration:**

- Each setting's resource limit and bound must be justified as chosen policy, not an
  arbitrary ceiling (DESIGN-PRINCIPLES §3). Document the rationale for each bound.
- Each configuration binding must be verified: the setting must reach its owning
  subsystem through the existing readiness publication, and a wrong-typed value must
  be reported, never silently defaulted.
- Migration must preserve existing behaviour: the compiled default must stand when
  the setting is absent, and the operator's existing value must be preserved.
- Regression coverage must verify each migrated setting through the production path.

Migration is incremental: one setting at a time, each with its own verification, so
a regression is isolated to one setting rather than collapsing the whole resolution.

---

## 9. Files changed

| File | Change |
|---|---|
| `engine/src/engine_settings.h` | `FilePolicy` struct, `defaultEngineConfigurationPath` (alice.json), `defaultEngineConfigurationDocument`, `establishEngineConfiguration`, `StartupConfiguration::filePolicy`. |
| `engine/src/engine_settings.cpp` | Engine-wide configuration establishment (default creation, operator preservation, validation, policy resolution). |
| `engine/include/alice/engine/native_capabilities.h` | `FileManipulationSettings::allowStaleFingerprintRecovery`. |
| `engine/src/native_capabilities.cpp` | `resolveFingerprint` honours the recovery policy: disabled refuses stale without a history query. |
| `engine/src/production_startup.cpp` | `establishEngineConfiguration` at startup; policy wired into file capability settings. |
| `engine/src/main.cpp` | Help text updated for `~/.alice/alice.json`. |
| `engine/CMakeLists.txt` | New `file-edit-stale-recovery-policy` check. |
| `engine/tests/project_test.cpp` | Updated config checks for alice.json; invalid-rejection coverage. |
| `engine/tests/source_edit_test.cpp` | New `checkStaleRecoveryPolicy` coverage. |

All changes are held **uncommitted** for operator acceptance.