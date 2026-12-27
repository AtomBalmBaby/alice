# Mission 8 — Native File Editing Consolidation

**Subproject:** `engine/` (native engine, Alice)
**Authority:** `docs/native-engine/Mission_3_Native_File_Reading.md`, `docs/native-engine/Mission_4_Native_File_Search.md`, `docs/native-engine/Mission_7_Managed_Bash_Rework.md`, the native coding conventions and the architectural specification.
**Nature of this document:** implementation record. Every capability below is implemented in native C++ over Alice's independent state-machine architecture. No second file reader, no superseded filesystem or source namespace, no shell-based manipulation, no second history subsystem. All changes are held **uncommitted** for operator acceptance.

---

## 0. What this mission changed

Mission 8 consolidates the native file-manipulation capabilities under the single
`file` namespace. The superseded `NativeFilesystemCapability`
(`filesystem.write/delete/list/stat`, `FilesystemWorker`,
`NativeCapabilitySettings`) and `NativeSourceEditCapability`
(`source.create/append/replace/edit`, `SourceEditWorker`,
`SourceEditSettings`) are removed. Their implementations are consolidated, not
renamed: one authoritative `NativeFileManipulationCapability` serves **write,
edit, append, delete, move, copy, list and stat** through the same universal
capability contract as the file-reading and file-search capabilities.

The file namespace catalog carries ten operations: `file.read` (Mission 3) and
`file.search` (Mission 4) remain the one authoritative implementations of their
kind, beside the eight manipulation operations. No `filesystem` or `source`
namespace remains in the catalog, and the superseded model-facing names
(`filesystem_write`, `source_edit`, …) are absent from the model-facing catalog.

Result types: `file_read`, `file_search`, `file_write`, `file_edit`,
`file_append`, `file_delete`, `file_move`, `file_copy`, `file_list`,
`file_stat`. Model-facing function names are auto-derived by
`ModelToolAdapter` (`file_read`, `file_write`, …) and resolve back to their
exact canonical dotted operations.

---

## 1. One authoritative manipulation execution

`FileManipulationWorker` is one independent execution state machine per
invocation: `file:VALIDATE → file:EXECUTE → file:STALE_CHECK → file:SETTLE`.
It owns its identity, progression, timing, result and cleanup. Blocking file
work is progressed in bounded increments; the execution owns its own timeout;
a cancellation request reaches it directly and it reports what actually
happened. `NativeFileManipulationCapability` claims the correlation identity
before admitting any execution, enforces the explicit concurrency bound, and
resolves workspace-relative paths through the originating session's project
association.

Every committed change is atomic: the complete content is written to a
temporary file (`.alice-file-edit-…`) in the target's own directory,
synchronised with `fsync`, and renamed over the target. A failure before the
rename leaves the target untouched and the temporary file is removed; nothing
is partially modified.

Operation semantics:

- **write** — an absent file is created directly; an existing file is replaced
  only against its verified `expected_hash` fingerprint. A guarded replacement
  (a supplied `expected_hash`) of a nonexistent file is reported as
  `NOT_FOUND` with actionable recovery naming `file.write` without
  `expected_hash`; creation never happens behind a fingerprint that names no
  document.
- **edit** — coordinated line edits (replace, delete, insert_before,
  insert_after, replace_text) against one original snapshot.
- **append** — `expected_hash` is optional; an absent fingerprint appends
  directly, a supplied one follows the same match/stale semantics. The
  appended content is terminated so the next append starts on its own line.
- **delete / move / copy / list / stat** — real operating-system operations;
  a nonexistent file or directory is reported as such rather than accommodated.

---

## 2. Fingerprint interoperability

`contentFingerprint` ("sha256:" + lowercase hex SHA-256 digest, through the
established libcrypto boundary) is shared by the reading capability and the
manipulation capability. `file.read` reports `content_hash` as a queryable
member of the committed result; every manipulation operation verifies that
fingerprint against the canonical path before committing, and reports
`previous_hash` and the resulting `content_hash`. Read-to-edit interoperability
is preserved exactly: the fingerprint established by `file.read` is the
identity every verification compares against.

---

## 3. Stale-fingerprint recovery

`resolveFingerprint` distinguishes Match, Missing, Unusable and Stale. A
matching fingerprint proceeds normally and no history query happens. A stale
fingerprint runs one SQL EXISTS query — the existing
`SessionStore::fingerprintPreviouslyIssued` probe over the committed
`tool_result` records, comparing `content_hash` and `path` via SQLite's
`json_extract` against the truthful succeeded status — establishing whether
the fingerprint was previously issued for the same session and canonical path.
A match proceeds against the current file contents with the explicit warning
("WARNING: Your supplied file fingerprint was stale. …"); no match retains the
refusal naming the current fingerprint for recovery. The query runs on the
existing database execution boundary in the execution's own `STALE_CHECK`
state; no history table, cache or state machine is introduced.

---

## 4. Atomic multi-range editing

`planSourceEdits` plans every edit against the original snapshot the
`expected_hash` names: all edits are validated before any patch is produced,
overlapping or ambiguously targeted edits are refused without partial
modification, ranges apply bottom-to-top deterministically, and a no-op edit
is refused naming the current fingerprint. `content` accepts an ordinary
multiline string (newlines, indentation and blank lines preserved exactly) or
the legacy array of complete lines. The patched result is committed atomically
through the shared temporary-file-and-rename primitive.

---

## 5. Structured WAS evidence

Every successful manipulation result carries queryable structured members:
`path`, `previous_hash`, `content_hash`, `bytes`, `total_lines`, `atomic`,
and for edit `eol`, `edits_applied` and the `changes` array (index, operation,
resolved coordinates in the original snapshot). The committed result content
is what the tool worker delivers and commits, so SQLite can query the canonical
path and fingerprint directly and the stale-recovery probe stays compatible.

---

## 6. Reference updates

- `mission_commander.cpp`: the replacement table extends for the superseded
  filesystem and source write/edit names (`filesystem.write` → `file_write`,
  `source.create`/`source.replace` → `file_write`, `source.append` →
  `file_append`, `source.edit` → `file_edit`, and their dotted kin). Historical
  records keep their original names untouched.
- `session_context.cpp`: the listing key is `file.list`.
- `command_policy.cpp` is unchanged: `file.read` and `file.search` addresses
  remain valid.
- Web regression fixtures present the consolidated names (`file_delete`,
  `file_stat`) exactly as the catalog presents them.

---

## 7. Corrections during the recovery continuation

The previous session's working tree carried two focused-test failures against
the consolidated implementation. Both were resolved without redesign:

1. **Guarded replacement of a nonexistent file** (`file-edit-write-and-replace`):
   `executeWrite` now reports an absent file supplied with `expected_hash` as
   `NOT_FOUND` ("use file.write without expected_hash to create it") instead of
   silently creating the file behind a fingerprint that names no document.
   Unguarded creation is unchanged.
2. **Exact stat size** (`file-edit-delete-list-and-stat`): the implementation
   reports a regular file's exact size from the status query; the test's
   expected count was corrected to the fixture's true byte count (10 for
   `"inspected\n"`).
3. **Append byte accounting** (`native-file-write-and-read`): appending to an
   unterminated document terminates the source and terminates the appended
   content, so the whole file carries the appended bytes plus two line-ending
   bytes; the test's expected count was corrected accordingly.

---

## 8. Acceptance

### Regressions

- `engine/tests/source_edit_test.cpp` — 18 `file-edit-*` checks covering
  write/replace, read-and-fingerprint, bounded range, line operations,
  replace_text, multiple-edits-one-snapshot, stale fingerprint, ambiguous and
  overlapping edits, Unicode/whitespace/line-endings, project isolation,
  authorization boundaries, registration and catalog, multiline content,
  append, stale-fingerprint recovery through committed WAS records, invalid
  edit requests, move-and-copy, and delete/list/stat.
- `engine/tests/native_capabilities_test.cpp` — the `native-file-*` and
  `capability-file-namespace-catalog` checks covering write/read, deletion,
  listing/stat, structured errors, concurrency, independent progression,
  deferred settlement and cancellation, bounded concurrency, ranged reads,
  registration and discovery, diagnostics, session integration, character-boundary
  truncation, the file-search checks and the consolidated catalog coexistence,
  obsolete-name absence and model-facing resolution.

### Verification results

- Focused file-edit suite: 18/18 passed.
- Focused native-file suite: 25/25 passed.
- Complete native suite: **368/368 CTest tests passed, 0 failed.**
- Complete web suite: **145/145 node tests passed, 0 failed** (including the
  consolidated-name fixtures in `flex_tool_test.mjs` and
  `timestamp_presentation_test.mjs`).

### Held uncommitted

All changes — the consolidated implementation, the reference updates and the
regression tests — are held **uncommitted** in the working tree for operator
acceptance. Nothing is committed and nothing is reverted.