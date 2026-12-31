# Part 04 — File Attachments: Reference/Snapshot Lifecycle, Persistence and Correlation

**Mission:** 13 · **Status:** Not started (planned) · **Depends on:** Part 02 · **Operator decisions:** D3, D4

## 1. Identity and goal

Implement Add file and drag/drop with the two explicit meanings (default reference, Ctrl+drop
snapshot), full attachment lifecycle, native acquisition with authoritative persistence and
correct origin/correlation. Expected observable result: operator attachments become
identity-correlated acquisition evidence through the existing engine mechanisms; nothing is
routed as an ordinary undelivered model tool result; no source file is moved, renamed or
deleted; references and snapshots are visually distinguished.

## 2. Entry criteria and dependency evidence

- Part 02 handoff verified; composer chip rail exists.
- Baseline suites green (native 475, web 177).
- Established evidence (master plan §3.2):
  - `file.write`/`file.read` in namespace `file` (`engine/include/alice/engine/native_capabilities.h:76`),
    relative paths resolve through `projects::WorkspaceResolver::resolve(sessionId)`
    (`engine/src/project_registry.cpp:620`) — the one authoritative workspace mechanism; the
    browser cannot supply trustworthy absolute host paths.
  - `evidence`-kind records are provider-inert and accounting-inert
    (`engine/src/agent_loop.cpp:1078-1082`, `engine/src/session_context.cpp:727-734`) — the
    correct semantic for acquisition records.
  - `SessionStore::appendRecord` (`engine/src/session.cpp:629`) commits once with stable id/seq;
    `session.records` notification topic drives incremental retrieval.
  - **Genuine missing capability:** no engine operation today accepts an operator-supplied
    attachment as correlated acquisition evidence (D3).

## 3. Authority and scope

- Authority: `Signal_Composer_Specification.md` §4 (attachments and acquisition);
  `Signal_Integrity_Design.md` §2 (engine owns acquisition truth).
- Relevant paths/symbols above; `engine/src/native_file_manipulation_capability.cpp`
  (`content_hash` fingerprints, stale-fingerprint recovery), `engine/src/capability_composition.cpp`
  (evidence-record precedent, lines ~1440–1498).
- Authorized (frontend): chip lifecycle states (selected/dropped → submission pending →
  committed instruction → acquisition underway → success/failure), removable chips, link-vs-file
  icon distinction, dynamic mode indication over the drop target while the modifier changes,
  keyboard-accessible file selection with explicit snapshot-mode option, host drag/drop handling
  per environment.
- Authorized (engine, **only after D3 acceptance**): one bounded session-scoped capability of
  existing shape — operator origin, explicit correlation to the submitted operator record,
  committing an `evidence`-kind acquisition record plus acquisition state; reuse of
  `appendRecord`, `session.records` notifications, and existing file capabilities for reference
  resolution and snapshot byte identity. Native coding conventions apply
  (`docs/native-engine/Native_Coding_Conventions.md`).
- Excluded: parallel session state/memory/capability-execution systems; manufacturing model
  tool results or unsettled delivery obligations for UI-only intent; arbitrary copies onto new
  filesystem paths; moving/deleting originals; silently substituting one mode for the other;
  treating dropped media as supported image/audio acquisition.

## 4. Concrete implementation steps

1. **Reference (default):** Add file selects an authorized file; the chip holds a canonical
   workspace-relative reference resolved through the session's project association. Selecting a
   reference is not acquisition. At acquisition, resolve through `file.read`/stat semantics; a
   changed source is detected via `content_hash` fingerprint comparison, reported truthfully.
2. **Snapshot (Ctrl+drop):** capture the exact supplied contents at drop time as a retained
   acquisition/evidence item (D4 decides persistence location/retention semantics); the later
   model-facing content must not silently become a later on-disk revision. Retry preserves exact
   snapshot identity; if irrecoverable, tell the operator.
3. **Acquisition engine extension (D3):** operator-triggered acquisition capability with
   deliberate origin/correlation; commits `evidence`-kind records (provider-inert by existing
   semantics); acquisition success/failure states published through existing notification
   infrastructure; no fabricated progress percentages.
4. **Host integration:** plain browser drop yields no absolute host paths — references resolve
   workspace-relative or are refused with the real reason; the Moriarty/VS Code environment may
   supply host-specific resolution through its existing integration boundary (Part 06 seam).
   Never trust unverified browser paths; never guess paths from a basename.
5. **Lifecycle:** submission pending retains instruction + attachment intent until acceptance;
   failure retains recoverable input and explains the real failure; pending acquisitions stay in
   the originating attachment area scoped to the submitted batch; reconnect/reload reconstructs
   from authoritative records without re-submitting or replaying history.
6. **Edge cases addressed in implementation and tests:** cancellation, failed permission,
   nonexistent source, snapshot-vs-changed reference, multiple files, duplicate source names in
   different paths, session switches, late/duplicated notifications. Attachment ids and
   action/record correlation come from actual engine contracts; a path alone never uniquely
   identifies an acquisition.
7. Tests: drop-mode tests (plain vs Ctrl), workspace resolution, source integrity (no
   movement/deletion), snapshot identity after later source edit, retry without duplicate
   acquisition, delivery-semantics proof that acquisitions never create tool-result obligations.

## 5. Verification and acceptance

- Native suite baseline 475 plus new engine capability tests; web suite baseline 177 plus new
  attachment tests; all passing.
- Live: real browser drag/drop through the actual integration boundary in both environments;
  snapshot identity verified after editing the source; reference resolution and authorization
  verified; pending/retry and multi-file completion order observed.
- Exit condition: both modes real and distinct, acquisition correlated and persisted, failure
  paths truthful, suites green.

## 6. Handoff

```markdown
## Part 04 — Handoff

### Identity and disposition
- Part ID/title: 04 — File Attachments: Reference/Snapshot Lifecycle, Persistence and Correlation
- Status: [Not started / In progress / Blocked / Implemented, verification pending / Verified / Accepted / Deferred]
- Session ID / associated TODO IDs:
- Date/time and agent/provider (if useful):
- Entry Git branch / revision:
- Exit Git branch / revision:
- Working tree: [clean / intended modified and untracked paths]
- Commit/tag identities (only if actually created and authorized):
- Scope completed / scope not completed:

### Implementation evidence
- Changed files and key symbols (include why):
- Authoritative operations/events/data structures used or changed:
- Integration / backward-compatibility details:
- Tests added/updated and exact test identities:
- Manual observations, screenshots, or evidence references:
- Design decisions taken; assumptions and deviations from accepted authority:
- Changes not undertaken / other unrelated work preserved:

### Verification record (actual, not planned)
| Command or procedure | Revision / environment | Exit | Pass | Fail | Skip / not run | Evidence / result |
|---|---|---:|---:|---:|---:|---|
| Baseline | | | | | | |
| Build | | | | | | |
| Targeted regression | | | | | | |
| Full native suite (when required) | | | | | | |
| Full web suite (when required) | | | | | | |
| Live UI / engine acceptance (when required) | | | | | | |

- Failing test names, failure observations and classification:
- If baseline-related: exact baseline comparison and evidence (not a guess):
- If interrupted/hung: elapsed, process/test identity, observed state, evidence, disposition:
- Not run / incomplete / blocked: why, and exact action to finish:
- Known limitations and open operator decisions:
- Final diff and scope review:

### Continuation instructions
- Next part ID and document:
- Preconditions proven / remaining:
- Exact next action or blocker:
- Minimal source paths and symbols to inspect next:
- What is already established and must not be repeated:
- Uncommitted changes or artifacts the next session must retain:
- Outstanding TODOs and evidence links:
- Operator acceptance required? If yes, for what specifically?
```