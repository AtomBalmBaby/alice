# Mission 3 — Native File Reading: the one authoritative `file.read` capability

**Subproject:** `engine/` (native engine)
**Branch:** `main`
**Status:** implemented and verified; held for operator acceptance before commit.

## Origin: the defect this consolidation removes

File reading existed in **two** places. The filesystem capability declared a
streaming `filesystem.read` that published raw bytes in bounded increments and
settled with a `text` member. The source-editing capability declared a
`source.read` that returned line-numbered content as a JSON array of
`{number, text}` objects plus a whole-document fingerprint. Two readers meant two
fingerprint conventions, two result shapes and two places a model could read a
file — and the line-numbered presentation the model needed was buried inside a
JSON-escaped structure rather than presented as plain text.

This mission consolidates file reading into **one authoritative implementation**:
the `file` capability's single `read` operation. `filesystem.read` and
`source.read` are removed; exactly one file-reading implementation exists.

## 1. The authoritative capability

`engine/include/alice/engine/native_capabilities.h`, `engine/src/native_capabilities.cpp`.

`NativeFileReadCapability` is one registration through the universal capability
contract with a single `read` operation, served by `FileReadWorker` — an ordinary
independently registered state machine that owns its own identity, state, timing,
result and cleanup. Blocking read work is progressed in bounded increments across
ordinary scheduling opportunities, so it never obstructs unrelated state machines
and never blocks the processing context.

States (implementation-specific, decided by ordinary switch statements):

```text
fileRead::VALIDATE → fileRead::EXECUTE → fileRead::PROGRESS → fileRead::SETTLE
```

- **VALIDATE** resolves the path (workspace-relative against the originating
  session's project association, or the configured base directory; an absolute
  path is used exactly as supplied) and the operation's preconditions.
- **EXECUTE** resolves the inclusive line range, checks the read bound, opens the
  file and reads one bounded chunk.
- **PROGRESS** continues bounded increments while bytes remain; a short read
  completes the transfer and assembles the result.
- **SETTLE** releases the owned descriptor, reports the outcome through the
  correlated emitter and accounts the execution.

### Arguments and result

| Argument | Type | Required | Meaning |
|----------|------|----------|---------|
| `path` | string | yes | The file to read. Absolute, or relative to the session's project workspace. |
| `start_line` | integer | no | The first line to return, from 1. Omit to start at the top. |
| `end_line` | integer | no | The last line to return, inclusive. Omit to read to the end. |

The settled result carries:

- `path` — the canonical resolved path.
- `content_hash` — the whole-document `sha256:` fingerprint of the bytes read.
- `bytes` — the byte count of the read text.
- `total_lines` — the whole document's line count.
- `start_line`, `end_line` — the actual returned range.
- `text` — **human-readable line-numbered plain text**, each line as
  `"<number>: <content>"`. The content is never presented to the model as a
  JSON-escaped string.
- `truncated` / `complete` — truthful reporting of whether the read reached its
  bound.

### Truthful failure reporting

- **Missing file** → `NOT_FOUND`, not retryable, with guidance to confirm the path
  through `filesystem.stat` or `filesystem.list`.
- **File beyond the read bound** → `CAPACITY_EXHAUSTED`, with guidance to read a
  smaller range or raise the bound.
- **Unreadable file / I/O error** → `INTERNAL`, retryable, stating the operating
  system error.
- **Invalid range** (`start_line < 1`, or `end_line < start_line`) →
  `INVALID_ARGUMENT`; a non-integer bound is likewise refused.
- **Empty path** → `INVALID_ARGUMENT`.
- **Cancellation** → `CANCELLED`; the execution reports what actually happened.
- **Timeout** → `INTERNAL`, stating the execution's own elapsed timeout.

A byte bound never splits a UTF-8 character: the reported text ends at a complete
character boundary (Mission 21), and truncation is reported truthfully.

## 2. WAS metadata and stale-fingerprint compatibility

The structured result keeps `path` and `content_hash` as queryable members of the
committed WAS result content, so SQLite can query the canonical path and
fingerprint directly through `json_extract`. This is exactly the shape the
source-editing stale-fingerprint recovery (`SessionStore::fingerprintPreviouslyIssued`)
probes, so **read-to-edit interoperability is preserved**: the fingerprint a
`file.read` reports is the same whole-document fingerprint `source.edit`,
`source.append` and `source.replace` verify, and a stale fingerprint is still
recovered through the committed history when it was previously issued.

## 3. Removal of the superseded readers

- `FilesystemOperation::Read` and the `filesystem.read` operation declaration are
  removed; `FilesystemWorker::progress()` no longer carries a read branch.
- `SourceOperation::Read`, `SourceEditWorker::executeRead()` and the `source.read`
  operation declaration are removed.
- The filesystem and source capability descriptions state that reading is provided
  by the `file` capability, so no second file reader exists.
- `session_context.cpp` keys its `superseded_file_read` exclusion on `file.read`.
- `production_startup.cpp` registers `NativeFileReadCapability` alongside the
  filesystem, bash and source-editing capabilities.
- Model-facing references that said `source.read` now say `file.read`.

## 4. Model-facing catalog

`ModelToolAdapter` encodes the catalog into the conventional OpenAI-compatible
representation. The `file.read` operation is offered as the function `file_read`
with the `path`, `start_line` and `end_line` schema, plus the universal
`purpose` common parameter. A model-originated `file_read` call resolves to the
canonical `file.read` operation and is dispatched to the engine's own capability.

## 5. Regression coverage

The actual model-facing invocation path is exercised in regression tests:

- **`native_capabilities_test`** — whole-file read, UTF-8 preservation, line
  numbering, fingerprint consistency, structured errors (missing path, missing
  file), concurrent invocations, independent progression, deferred settlement and
  cancellation, bounded concurrency, registration/discovery, diagnostic visibility,
  session integration over real TCP, and character-boundary truncation.
- **`source_edit_test`** — whole-file read with fingerprint and canonical path,
  bounded line ranges, open-ended reads, clamping, invalid ranges, CRLF and
  Unicode line endings, and the source catalog (create/append/replace/edit only).
- **`agent_loop_test`** — the autonomous cycle drives `file_read` through the real
  AgentLoop: end-to-end write-then-read, failed-tool truthfulness, the
  source-edit cycle (create → edit → read back), legacy/project routing, and the
  tool-repetition interventions, all against the registered `file.read` capability.
- **`tool_repetition_test`** — the repetition guard intercepts equivalent
  `file.read` calls through the real capability and the real Mission Commander.

## 6. Verification

- `cmake --build engine/build -j16` — exit 0.
- `ctest --test-dir engine/build -j32 --output-on-failure` — **337/337 passed**.
- Web suite (`node --test engine/web/tests/*_test.mjs`) — **144/144 passed, exit 0**.

## 7. Limitations

- The read bound is the configured `maximumReadBytes`; a file beyond it is refused
  as the capacity condition rather than partially read. Line ranges do not bypass
  the bound.
- The result reports the whole document's fingerprint and total line count even
  for a ranged read, so the range is echoed and clamping is stated.
- Truncation at the bound cuts before a multibyte character; the truncated flag is
  truthful and the complete flag distinguishes a full read.

**Held for operator acceptance before commit.**
