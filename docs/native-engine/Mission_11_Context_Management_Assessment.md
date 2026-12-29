# Mission 11 — Context Management Assessment

**Status:** Assessment only; dedicated follow-up implementation required  
**Scope:** Existing evidence-reuse and context-management designs, compared
with the current native implementation and the accepted delivery-stall
investigation.

## Executive result

The current system already has the correct top-level architecture:

- WAS is authoritative.
- context is a disposable projection;
- active and candidate contexts coexist;
- candidates are reconciled and promoted only at a safe inference boundary;
- essential information that cannot fit fails explicitly;
- handoff preserves the session and authoritative history.

The immediate delivery corrections extend that architecture rather than
replace it. They protect unresolved delivery obligations as essential and
remove non-transmitted operational records from admission accounting.

The existing reconstruction infrastructure can now produce a valid candidate
for the affected incident snapshot. It does not, however, implement the full
evidence reuse and retrieval architecture. That is a separate mission.

## Design authority reviewed

- `docs/Moriarty_Context_Management_and_Evidence_Reuse_Design.md`
- `docs/native-engine/Assignment_10_Session_and_Context_Management.md`
- `docs/Alice_Architectural_Compliance_Audit_2026-12-27.md`
- The implementation in `engine/src/session_context.cpp`,
  `engine/src/agent_loop.cpp`, and the session persistence/capability surfaces.

## Implemented

### Authoritative projection separation

- WAS records, executions, TODOs, projections and handoffs remain separate
  SQLite facts.
- A context never deletes or rewrites committed history.
- Projection revision and covered sequence are tracked.
- Provider serialization consumes canonical messages, not raw database rows.

### Deterministic budget selection

- Last user direction, mission instructions, recent interaction, handoff
  report, unresolved invocation relationships and TODOs are treated as
  essential.
- Superseded file reads, duplicate tool results, repeated listings, obsolete
  diagnostics and settled reasoning have named exclusion categories.
- Excluded information remains in WAS.
- Essential-fit failure is explicit and produces an actionable reason.

### Active/candidate lifecycle

- Independent candidate construction exists.
- A pending construction guard prevents concurrent candidate runs for one
  session.
- Committed-change notifications mark candidates stale.
- Promotion is refused at an unsafe inference boundary.
- Full and incremental construction both use the existing database boundary.

### Optimization economics

- The compaction evaluator considers size, budget pressure, cache evidence and
  promotion churn.
- Measured provider information is distinguished from estimates.
- Automatic continuation and context optimization remain independent.

### Immediate delivery integration

Held in the Mission 11 liveness work:

- eligible undelivered tool invocation/result pairs are essential;
- a candidate missing a required delivery relationship is invalid;
- only newly discharged identities are committed as delivery evidence;
- failed identical reconstruction is exposed and not repeatedly attempted;
- non-transmitted thinking, evidence and outcome events do not consume
  admission accounting.

## Partially implemented

### Full versus incremental selection

Full construction can optimize history; incremental maintenance appends
records and only handles token overflow. This split remains intentional for
cache retention but means a long-running context can grow much less
optimally than a new full candidate.

The delivery correction addresses safety by making delivery relationships
essential and by validating outgoing inclusion. It does not turn incremental
maintenance into a full reranking engine.

### Token accounting

Alice counts conservatively at 3.5 characters/token and keeps provider-reported
usage only as diagnostics. For the affected requests, Alice's estimate was
43.4% above provider prompt usage.

The architecture still needs the dedicated design decision on whether provider
usage can safely feed future budgeting. A provider count is observed after a
request; it is not a tokenizer for arbitrary future canonical messages and may
not include identical tool-definition serialization.

### Handoff

Session-preserving handoff is implemented and authoritative history survives.
It does not yet provide the complete evidence-reference compaction and
retrieval semantics proposed in the evidence design.

### Reuse

The existing selector reuses raw committed records and recognizes repeated
file results. It does not provide stable retrieval ranges, exact retained byte
coverage, a general `query_evidence` API, or an evidence-reference compaction
format.

## Missing against the evidence-reuse design

### Exact retained evidence

- no independent blob store or complete captured-byte contract;
- no explicit original/captured/retained size for every operation;
- no line/byte range coverage map for general tool outputs;
- no universal source-version/currentness index.

### Query and range API

- no model-visible `query_evidence` range/search/filter/continuation API;
- no literal/regex search over retained outputs;
- no deterministic cursor for evidence pages;
- no exact byte/line conversion for arbitrary output;
- no explicit access-only audit event that cannot create content evidence
  recursively.

### Observation validity

- file fingerprints provide an implemented subset;
- project/session-wide source-currentness and dependency invalidation graphs are
  incomplete;
- current, historical, stale, unknown and superseded states are not one
  universal evidence vocabulary.

### Reusable model references

- canonical messages still contain complete tool result presentations;
- no compact observation reference is substituted under pressure;
- composition evidence is retained but is not a reusable model-facing
  reference;
- a context projection is not the same thing as evidence storage.

## Affected-session assessment

### Before immediate corrections

The active projection was not a valid compaction candidate because:

- 60,244 internal evidence tokens were charged at revision 471 but never
  transmitted;
- 25 records were excluded by budget;
- nine committed results were unresolved obligations;
- full reconstruction's ordinary redundancy rules could exclude an old
  invocation while its result remained or vice versa.

### With the immediate delivery-aware correction

Static reproduction of the checked-in selector for the accepted sequence-2067
cutoff, with all nine invocation identities protected, produces:

- 428,084 estimated tokens;
- 1,165 included model-facing items;
- 91,596 tokens of headroom;
- all nine invocation/result relationships retained;
- 294 ordinary records excluded through existing superseded/redundant
  policies.

This is a valid smaller context. It does not summarize, discard essential
direction, or require a new context architecture.

The production path is covered by a real fixture-provider regression that:

1. constructs an active context which excludes an old result;
2. observes the authoritative delivery obligation;
3. rebuilds a delivery-protected candidate;
4. promotes it at a safe boundary;
5. sends the missing tool result with its canonical call identity;
6. settles exactly that obligation.

## Recommended dedicated mission

### Mission boundary

Keep the accepted immediate liveness branch limited to:

- delivery identity completeness;
- recovery pagination;
- reconstruction failure propagation;
- durable operator withholding;
- internal-event accounting;
- provider-scoped capacity.

Do not add `query_evidence`, blob retention, summaries or a new retrieval
protocol to that branch.

### Follow-up context/evidence mission

1. Define the retained-evidence completeness and byte-coverage contract.
2. Implement exact bounded retrieval and search over existing authoritative
   results before rerun/reread.
3. Add reusable observation references with current/historical validity.
4. Reconcile context compaction with references rather than complete historical
   payload insertion.
5. Decide how provider-reported usage informs estimates without treating a
   past aggregate count as a tokenizer.
6. Add stale/deleted/unavailable/redacted evidence tests.
7. Preserve the existing active/candidate, safe-boundary and WAS architecture.

## Production constraints

- Do not compact by deleting or rewriting WAS.
- Do not exclude a required delivery invocation/result pair.
- Do not replace exact evidence with unverified summaries.
- Do not treat an evidence reference as permission to read.
- Do not create evidence recursively merely by querying evidence.
- Do not add another scheduler or a separate inference path.

## Acceptance for the dedicated mission

- Exact retained bytes/ranges remain retrievable without tool rerun.
- Coverage and completeness are explicit.
- Current versus historical validity is explicit.
- Context uses supported references under pressure.
- All retrieval remains project/host/authorization scoped.
- Existing Agent Loop, provider connection and candidate promotion paths remain
  the only inference scheduling authorities.
