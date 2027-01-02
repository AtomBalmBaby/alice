# Bug report — Undetected tool-call repetition loop and coincident history-queue bound

**Date:** 2027-01-01/02 (investigation)
**Observed in:** Mission 13, Part 3 — `session-1798733429863-0aw4tk` (native engine, provider
`qwen4-35b-a3b-gsq-rco-iq2_s`, executionOrigin `native-engine`)
**Scope:** investigation and documentation only. No production change, no new detector, no new
subsystem, no resource-limit increase, no Mission 13 modification. The pending Mission 13
correction for this same session (`2027-01-01-mission-commander-disposition-continuation.md`)
is untouched.
**Status:** findings established from committed records; corrections implemented and verified (§8–§9),
 including the progressive repetition intervention (§8.6), held uncommitted for operator acceptance.

---

## 1. Observed symptoms (as reported)

1. Repeated `file.search` invocations against
   `/home/stark/source/alice/engine/src/engine_settings.cpp`, with visible invocation sequence
   numbers 8649, 8653, 8657, 8661, 8665, 8669, 8673 — apparently undetected by any repetition
   mechanism.
2. Coincident interface diagnostic:
   `session.history: submission refused: scope 'engine' submission queue is at its bound (64)`.

Both symptoms are real and are documented below from committed records. The second is not a
separate defect: its origin, consumption path and causal relationship to the first are
established in §4.

---

## 2. Authoritative evidence base

Source: `~/.alice/engine/engine.db`, table `session_records` for
`session-1798733429863-0aw4tk`, ordered by `seq`; plus `context_projections` for the same
session. All statements below were read from committed rows; nothing is inferred from the
model's own text. The engine process (pid 17952) was still running during this investigation
and was still committing loop records at the time of reading (max seq grew 8930 → 9290 across
the investigation window).

### 2.1 The seven visible invocations (operator-observed subset)

Each invocation is followed by its committed correlated result; every inference event in this
range lists the previous tool result in `deliveredToolResultIds`.

| seq | recorded_at (UTC) | operation | arguments (committed) | result presentation (committed) |
|---|---|---|---|---|
| 8649 | 23:06:59 | file.search | path=engine_settings.cpp, pattern=`providerSelection.defaultProvider`, context_lines=4, limit=**1222** | `0 matches returned.` |
| 8653 | 23:07:12 | file.search | path=engine_settings.cpp, pattern=`providerSelection`, context_lines=2, limit=**2480** | 14 matches, lines 659–668 (identical set, byte offsets 26495–26965) |
| 8657 | 23:07:21 | file.search | pattern=`providerSelection.defaultProvider`, context_lines=4, limit=**1228** | `0 matches returned.` |
| 8661 | 23:07:30 | file.search | pattern=`providerSelection`, context_lines=2, limit=**2492** | 14 matches — byte-identical to 8653's result |
| 8665 | 23:07:42 | file.search | pattern=`providerSelection.defaultProvider`, context_lines=4, limit=**1230** | `0 matches returned.` |
| 8669 | 23:07:49 | file.search | pattern=`providerSelection`, context_lines=2, limit=**2496** | 14 matches — byte-identical to 8653's result |
| 8673 | 23:08:02 | file.search | pattern=`providerSelection.defaultProvider`, context_lines=4, limit=**1232** | `0 matches returned.` |

All results committed `status: succeeded`. The assistant responses paired with these
invocations carry empty content (tool-call-only completions; usage measurement payloads only).

### 2.2 Full extent of the repetition

The operator-visible seven calls are a window inside a much larger, continuous degeneration:

- **Emergence.** Exploratory searches for `providerSelection`-family terms begin ~18:48
  (seq 3549 onward, small limits 3–8, varied patterns). Between 18:55 and 19:02 the model
  settles into a strict two-pattern alternation: `providerSelection` (context_lines 2) and
  `providerSelection.defaultProvider` (context_lines 4), with `limit` monotonically drifting
  upward on every call (16 → 20 → … → 100 → 104 → … → 1222/2480 by seq 8649). The strict
  phase is counted from seq 3761 (18:57:28).
- **Strict phase duration.** seq 3761 → 8825: **18:57:28 → 23:16:39 UTC, ~4 h 19 m,
  unattended.** 5,065 committed records; 1,267 tool invocations, of which 1,257 are the two
  alternating patterns (limit ≥ 30). One iteration every ~9–11 s.
- **Second degeneration phase.** After 8825 the model switches target to
  `session_context.cpp` and degenerates on `establishCapacity` / `budget.capacityTokens`
  searches with drifting `after_line` pagination values (23:24 → 23:40), plus repeating exact
  triples (`establishCapacity`, context_lines 4, limit 14, after_line 2896 at seq 9075/9151/
  9179 among others).
- **Termination.** The repetition guard finally fired at seq 9230 (23:40:32, see §4.7), and
  the operator manually interrupted at seq 9284 (23:44:02, user message "find what you are
  looking for?"). The model acknowledged the circling (seq 9285–9286) and proceeded with real
  work (`file_write`). As of the last read (seq 9290, 23:46:17) the session was no longer
  looping.

An earlier degeneration phase also exists (18:11–18:45, seq 2793–3500: repeating
`establishCapacity` pagination searches), which likewise evaded every detector — consistent
with the mechanism analysis in §4.

---

## 3. Answers to the eight investigation questions

### 3.1 Complete invocation arguments and results
Established in §2.1 for the visible seven, and §2.2 for the full extent. The two patterns and
their results are exhaustively characterized: `providerSelection.defaultProvider` always
returns `0 matches returned.` (the string does not occur in the file); `providerSelection`
always returns the identical 14-match set at identical byte offsets (the target file never
changed during the loop).

### 3.2 Onset and total duration
Onset: strict alternation from 18:57:28 (seq 3761), emergent from ~18:55. Duration of the
unattended providerSelection phase: ~4 h 19 m (to 23:16:39). The degenerative behaviour
continued in modified form until the operator interrupted it at 23:44:02 — total degenerative
behaviour ≈ 5 h 46 m if measured from first degenerative search (18:11) or ≈ 4 h 47 m from
the strict phase.

### 3.3 Total invocation count and estimated context consumption
- 1,267 invocations in the strict phase; 5,065 committed records in that seq window.
- Prompt tokens: 489,485 at seq 3875 (19:02) → 715,915 at seq 8827 (23:16:39) — **+226,430
  prompt tokens during the providerSelection phase alone**; → 760,041 at seq 9282 (23:43:55).
- Message count: 2,705 → 6,416 → 6,757 (`currentMessages` in measurement events).
- Engine-side projection (`context_projections`): active revision 5721 at 23:43:48,
  `capacity_tokens` = 1,048,576, `consumed_tokens` = 745,191, `budget_tokens` = 0,
  `item_count` = 6,756 — still growing at last read.
- The seven visible calls alone contributed roughly 1.2–1.6k tokens to context (two
  ~630-character presentations ≈ 160 tokens each, five tiny presentations, plus per-call
  message framing); the loop as a whole is the ~226k-token consumption above.
- Provider caching absorbed nearly all of it: `prefillTokens` stayed at 16–309 per iteration
  against ~760k cached tokens, so the loop was computationally cheap per iteration — which is
  precisely why nothing externally visible slowed or stopped it.

### 3.4 Whether results were delivered to the model
**Yes, every one.** Each inference event commits
`deliveredToolResultIds: ["infer-session-…-<prevSeq>:tool:0"]` with `succeeded: true`, and
`prefixPreserved: true` / `firstDivergence: "none"` with `commonPrefixMessages` equal to
`previousMessages`. Independent corroboration: the model's next-call arguments track its
previous call (the drifting `limit` values are perturbations of the immediately preceding
invocation), which is only possible if the previous call/result pair actually reached the
model. Delivery was not the failure.

### 3.5 Whether meaningful progress occurred between calls
**None.** Evidence:
- Assistant response content is empty throughout the strict phase (tool-call-only
  completions); the model produced no prose, no disposition, no new information.
- Results are byte-identical across repetitions (identical line numbers and byte offsets —
  the target file never changed; the searched string never existed).
- The engine's own progress measurement reports `progressReported: false`,
  `progressTotal: 0`, `progressCache: 0`, `progressProcessed: 0` on every iteration for
  hours.
- One searched pattern (`providerSelection.defaultProvider`) returned 0 matches on every one
  of its ~628 invocations: the model was searching for a string that does not exist in the
  file, repeatedly, for four hours.

### 3.6 Whether invocation arguments or result content varied
- **Arguments varied superficially only.** The pattern alternates between two fixed patterns;
  `context_lines` is fixed per pattern; `limit` drifts monotonically on every call
  (+2/+4/+6/+12 irregular steps — sampling drift, not meaningful parameter change). Each
  invocation therefore has a **unique canonical argument identity**.
- **Result content did not vary** within each pattern (byte-identical presentations).
This is the crux of §4: the repetition is semantically exact while syntactically drifting.

### 3.7 Which existing repetition detectors evaluated these operations, and why none intervened

**(a) `ToolRepetitionGuard` (the exact-repetition admission guard) — evaluated on every
invocation, never intercepted.** Every tool invocation passes the admission boundary
(`engine/src/tool_workers.cpp:217-312`, state `worker::ADMIT`): the worker submits
`SessionStore::fetchRepetitionWindow` (the session's last 20 actual executions —
`session::defaultRepetitionLookback = 20`, `engine/include/alice/engine/session.h:573`) and
consults `ToolRepetitionGuard::decide` (`engine/src/tool_repetition.cpp:405-461`). The
decision intercepts only when **three** executions within the window share the proposal's
**exact canonical argument identity** (`canonicalArguments` = compact JSON over *all*
arguments, including `limit`) **and** their three committed results are equivalent.
Failure cause, established from the committed arguments:
- the drifting `limit` gives every invocation a unique canonical identity, so matching
  executions within any 20-execution window number at most 1–2, never 3 — the
  `matching.size() != repetitionThreshold` early return (tool_repetition.cpp:431-433) always
  fires;
- the alternation of the two patterns additionally breaks any run of consecutive identical
  calls.
The guard is an **exact-identity** detector; near-identical repetition with numeric drift and
pattern alternation evades it by construction. The guard is not malfunctioning: it fired
correctly elsewhere in this same session — seq 1098 and 3459 (`bash.run` ×3) and seq 9230
(`file.search` ×3, §4.7) — and its corrective instructions were committed and delivered.

**(b) Read-fragmentation detection — out of scope by design.**
`decideReadFragmentation` recognises only `file.read` and recognized single-source Bash reads
(`sourceAcquisitionOf`, tool_repetition.cpp:285-332). `file.search` establishes no source
acquisition, so the detection never triggers for these operations; it is advisory-only anyway.
Operator configuration (`~/.alice/alice.json`) confirms only the fragmentation policy is
configured (enabled, minimumCalls 3, maximumLineSpan 42); no exact-repetition tuning exists.

**(c) Mission Commander supervisory intervention — never generated in this phase.**
The corrective `mission_instruction` is established only from a guard interception occurrence
(`publishIntervention` → `commander->observeRepetitionIntervention`). Since `decide` never
returned `intercepted` during the providerSelection phase, no occurrence was published and no
instruction was committed. Verified: the session's `mission_instruction` records carry
`provenance: "repetition-intervention"` only at seq 1098, 3459 and 9231 — none in the
8649–8673 range or the strict phase.

**(d) Commander non-progress / unsuccessful-attempt bound — not triggered.**
The commander's safety bound counts *unsuccessful continuation attempts*
(`engine/include/alice/engine/mission_commander.h:184`). The loop kept producing successful
tool calls every iteration, so from the commander's authoritative view the session was
actively working; its observation cadence (200 ms) saw continuous record activity. No
suspension fired.

**(e) Context management — capacity never reached.**
`capacity_tokens` = 1,048,576 with `consumed_tokens` reaching 745,191 and `budget_tokens` = 0;
the provider accepted ~760k prompt tokens. Reconstruction/handoff thresholds were never
crossed, so the existing context-pressure machinery had nothing to act on. The context bound
is the only mechanism that would eventually stop unbounded growth, and it is set far above
where the degeneration operated.

**(f) No stream/reasoning periodicity guard exists in the native engine.**
The legacy-host repetition recovery (`docs/Moriarty_Repetition_Recovery.md`) applies exact/
periodic detection to generated text and reasoning and **explicitly excludes tool arguments
and tool results from repetition analysis**. The native engine has no ported equivalent
(grep across `engine/src` finds no periodicity/quarantine detector outside demo code). So no
text-level detector evaluated these tool-call completions either — and the completions here
are empty-content tool calls, which such a detector would not treat as reasoning repetition
anyway.

### 3.8 Whether any intervention was generated but ignored, excluded from context, or never delivered
- **During the providerSelection phase (the operator-observed loop): none was generated at
  all.** Zero refusal tool-results exist in the database before seq 9230 (verified by content
  query). Nothing was ignored or dropped — the detection threshold was simply never met (§3.7a).
- **During the later `establishCapacity` phase: an intervention WAS generated, delivered and
  initially heeded.** Seq 9227's invocation was refused before execution
  (seq 9230 tool_result: truthful refusal content, payload
  `{"status":"refused","data":{"intervention":"tool-repetition-refused"}}`), and the Mission
  Commander committed the corrective supervisory instruction at seq 9231
  (`provenance: "repetition-intervention"`, operation `file.search`, repetitionCount 3).
  The next inference (seq 9232) shows the model acknowledging it — "I'll stop searching — I
  have the established picture…" — and proceeding with `file_read`/`file_write`/`bash.run`.
  So delivery works when detection fires.
- **The intervention's effect was temporary.** Degeneration resumed at seq 9244 with fresh
  drifting arguments (a new canonical-identity space), evaded the guard again, and ran until
  the operator's manual interruption at seq 9284 broke it.
- **One delivery-degradation coupling to note:** when the engine-scope submission queue is at
  its bound, the admission retrieval submission fails and `ToolWorker` proceeds to
  `worker::EXECUTE` **without guard evaluation** (`tool_workers.cpp:227-234`: "the invocation
  proceeds and the failure is reported by its absence"). Queue saturation therefore silently
  disables the repetition guard for the affected invocation. In this incident the guard would
  not have intercepted anyway (§3.7a), but the coupling is real and is documented in §6.

---

## 4. The coincident interface diagnostic

### 4.1 What the diagnostic is, exactly
- `session.history` is the web-dashboard capability (`engine/src/session_capabilities.cpp:4631+`)
  invoked by the conversation and sessions widgets
  (`engine/web/js/widgets/conversation.js:224,343`; `sessions.js:108,210`).
- The rejection originates at the database submission boundary:
  `DatabaseScope::submit` refuses when `queue_.size() >= capacity_` with message
  `scope 'engine' submission queue is at its bound (64)` (`engine/src/database.cpp:217-221`;
  capacity `defaultSubmissionCapacity = 64`, `engine/include/alice/engine/database.h:202`,
  used by production startup `engine/src/production_startup.cpp:200`). The failure text is
  prefixed `submission refused: ` (`database.cpp:64`).
- The dashboard surfaces it through `app.invoke`'s notice formatting
  (`engine/web/js/app.js:129-140`: `operation + ": " + error.message`), producing exactly the
  observed string. So the diagnostic is the UI reporting a refused `session.history`
  submission — a symptom of engine-scope queue saturation, not a defect of the history
  capability itself.

### 4.2 Consumption architecture (why the queue can saturate)
- **One serial worker** consumes the queue (`DatabaseScope::runWorker`, `database.cpp:562-658`);
  every operation executes sequentially on that thread.
- Completions are retained per submitter owner and consumed by
  `takeCompletedFor` (`database.cpp:248-263`); retained completions are bounded and oldest
  entries are dropped (`retainCompleted`, `database.cpp:660-673`) — bounded, nothing blocks.
- Rejection at the bound is **fail-fast with no backpressure and no retry**: submitters observe
  the failure and handle it individually (UI reports it; pollers treat it as a failed
  observation; the repetition admission boundary proceeds unguarded).
- Engine-side history pollers each hold at most one outstanding observation and never abandon
  queued work (`agent_loop.cpp:965-1030`, pollingInterval 100 ms, `agent_loop.h:71`;
  `execution_monitor.h:117` 250 ms; `mission_commander.cpp:493-545`, observationInterval 200
  ms). They resubmit only after their previous observation settles, so they cannot storm the
  queue by themselves.

### 4.3 Submitter load during the repetition
While the loop ran, the engine-scope queue was fed continuously by:
- per-iteration WAS persistence of invocation/result/response/event records and per-inference
  context-projection commits (context revisions grew to 5,721 — roughly one revision per
  3–10 s throughout the loop);
- one repetition-window admission retrieval per tool invocation (1,267 invocations);
- the three history pollers (agent loop 100 ms, deadline monitor 250 ms, commander 200 ms),
  each re-fetching 256-record windows;
- context-construction submissions per revision (incremental `fetchHistory` with limit 0 —
  unbounded — `session_context.cpp:3496-3511`; full `fetchContextSource(sessionId, 0, …)` —
  whole-session scan — `session_context.cpp:3539`, `session.cpp:2856-2906` when not
  incremental);
- UI notification-driven refresh: every committed change publishes change notifications
  (`database.cpp:584-621`), and each notification drives conversation incremental retrieval,
  NOW/activity and agent-status refresh (`app.js:425-470`). The loop committed ~5 records every
  ~10 s for hours, so notifications arrived continuously for the entire incident.

### 4.4 Notification-driven refresh and request coalescing — verified sound
The dashboard coalesces correctly: `refreshOnNotify` retains an indication arriving during an
in-flight refresh and honours it on completion (`app.js:143-145+`); `fetchIncremental` keeps a
single in-flight retrieval and defers via `incrementalPending`
(`conversation.js:317-328`); failures are reported, not retried in a loop
(`conversation.js:382-394`). A single dashboard tab cannot flood the queue. Outstanding engine
history requests are awaited, never abandoned and resubmitted (`agent_loop.cpp:1010-1017`).
So the UI and pollers are **not** the primary saturator.

### 4.5 The cost factor: history growth makes serial consumption lag
The loop itself inflated the retrieval costs that the serial worker must absorb:
- this session's `session_records` grew past 9,000 rows; the database holds 77,436 rows with
  ~390 MB of committed content+payload (542 MB file);
- `fetchHistory` / `fetchHistoryWindow` order by a **non-indexable expression**
  (`ORDER BY CASE WHEN origin_at_ms > 0 THEN origin_at_ms ELSE CAST(strftime('%s',
  recorded_at)…) END`, `session.cpp:1475-1477,1561-1563`), so window queries sort the session's
  matched rows every time; `fetchHistoryWindow` with `OFFSET` re-scans and re-sorts up to
  offset+limit rows per window (`session.cpp:1567-1593`);
- the UI's initial load pages the whole history in 256-record windows
  (`conversation.js:61,219-274`) — dozens of sequential heavy sort-and-skip queries over the
  bloated history whenever the operator selects this session;
- the unbounded incremental `fetchHistory(limit 0)` and full `fetchContextSource` scans become
  progressively more expensive as the history grows.
With consumption slowed by these queries, the continuous submission load (§4.3) outpaces the
serial worker, the queue reaches its 64 bound, and the next submissions — including the
operator's dashboard `session.history` — are refused. The observed diagnostic is the visible
tip of that saturation.

### 4.6 Causal relationship: downstream of the repetition, not an independent defect
Assessment, with its evidentiary limit stated honestly:
- **Mechanistically related.** The repetition is a sustained load generator: continuous
  commits, continuous notifications driving refreshes, continuous poller activity, and a
  history that grows every iteration, inflating every retrieval the serial worker must run.
  Queue exhaustion is plausibly downstream of that load, aggravated by per-window sort cost —
  not an independent resource-limit defect. Raising the capacity bound would not address the
  bottleneck (serial consumption), and would only postpone refusal.
- **Evidentiary limit.** The bound rejection is fail-fast and is **not committed anywhere**
  (no record, no counter), so the database holds no timestamped evidence of when saturation
  occurred; the coincidence rests on the operator's observation plus the load analysis above.
  This absence of truthful rejection accounting is itself a finding (§5, proposal 3).
- **Secondary coupling.** Under saturation, repetition-admission retrievals fail and the guard
  is silently bypassed for those invocations (`tool_workers.cpp:227-234`) — the two symptoms
  can therefore reinforce each other even though neither requires the other to exist.

---

## 5. Why the existing mechanisms failed — summary before any modification

1. The exact-repetition guard worked exactly as designed; its **identity definition**
   (all arguments, exact canonical match, three matches in a 20-execution window, equivalent
   results) does not cover semantically identical repetition with numeric `limit` drift and
   pattern alternation — the actual degeneration shape observed here.
2. The fragmentation detector is scoped to source acquisitions and never sees `file.search`.
3. The commander intervention is event-driven from interception; with no interception there is
   no event, and its non-progress bound sees continuous successful tool activity.
4. Context management's capacity (1,048,576 tokens) sits far above the operating point
   (~760k prompt tokens), so no reconstruction pressure ever developed.
5. The native engine has no text-stream periodicity detector; the loop's completions are
   empty-content tool calls, which such a detector would not classify as reasoning repetition.
6. The queue bound is a fail-fast capacity check over a serial consumer whose per-operation
   cost grew with the loop-inflated history; rejection accounting is absent, so saturation is
   invisible except through one UI notice.

No mechanism was broken, missing or misconfigured in this incident. Each failed to cover the
observed shape — and the shapes (drifted near-identical tool calls; zero-progress multi-hour
activity; retrieval cost growth under continuous load) are precisely what the existing
mechanisms were not defined to see.

---

## 6. Proposed directions (held for operator acceptance — investigation only, nothing changed)

No new detector, no new subsystem, no increased limit is proposed. The proposals extend the
semantics of existing mechanisms:

1. **Repetition guard identity semantics.** Within the existing
   `ToolRepetitionGuard::decide` boundary, treat pagination/size knobs (`limit`, `after_line`,
   `offset`) as incidental — excluded from canonical argument identity — when the committed
   result presentations of the matching executions are equivalent. The three-execution bound,
   the lookback retrieval, the refusal persistence and the supervisor-instruction delivery all
   remain untouched; only the identity comparison widens. This would have intercepted the
   providerSelection alternation at its third exact-result repetition instead of after four
   hours. (Alternatively or additionally: count matching executions by canonical
   (operation, path, pattern) with result equivalence — the same boundary, same policies.)
2. **Use the already-reported zero-progress measurements.** The engine already commits
   `progressReported: false` / `progressTotal: 0` per inference for hours. Feeding that
   existing measurement into the commander's existing non-progress accounting (which currently
   only counts unsuccessful continuations) would give the existing supervisory mechanism a
   truthful signal for "active but not progressing" sessions — without a new detector.
3. **Truthful rejection accounting at the submission bound.** Commit (or expose through the
   existing diagnostics boundary) a counter/record for bound rejections, so queue saturation
   has authoritative timing instead of a single UI notice. Pair with reducing per-window cost:
   keyset pagination over the existing `UNIQUE (session_id, seq)` chronology instead of
   OFFSET-over-ordered-expression windowing, so UI history loads and poller retrievals stop
   re-sorting the whole session history per window. Capacity stays at 64; consumption, not the
   bound, is the bottleneck.
4. **Admission-bypass visibility.** The silent unguarded-execution path when the admission
   retrieval cannot be submitted (`tool_workers.cpp:227-234`) should be reportable through the
   existing truthful-absence conventions (it already reports by absence; making that absence
   observable would close the coupling in §4.6).

**Mission 13 non-interference:** all proposals above touch tool-repetition, diagnostics and
retrieval semantics only; the pending Mission 13 commander-disposition correction for this
same session remains untouched, and acceptance ordering between the two held corrections is
an operator decision.

---

## 7. Evidence appendix (committed-record anchors)

- Strict-phase extent: seq 3761–8825, 18:57:28→23:16:39 UTC; 5,065 records; 1,267 invocations.
- Visible seven: seq 8649/8653/8657/8661/8665/8669/8673 (arguments and results in §2.1).
- Prompt-token growth: 489,485 (seq 3875) → 715,915 (seq 8827) → 760,041 (seq 9282);
  `currentMessages` 2,705 → 6,416 → 6,757; `prefillTokens` 16–309 throughout.
- Progress measurement: `progressReported:false, progressTotal:0` on every iteration event.
- Delivery: `deliveredToolResultIds` on every inference event; `prefixPreserved:true`.
- Guard firings elsewhere in the same session: seq 1098, 3459 (`bash.run` ×3), seq 9230
  (`file.search` ×3) with committed refusal result and seq 9231 supervisor instruction;
  model acknowledgment at seq 9232.
- Operator interruption: seq 9284 user message 23:44:02; acknowledgment seq 9285–9286.
- Queue bound source: `database.cpp:217-221` (bound message), `database.h:202` (capacity 64),
  `session_capabilities.cpp:4631+` (session.history), `app.js:129-140` (notice formatting).
- Consumption architecture: `database.cpp:562-673` (serial worker, retained completions),
  `agent_loop.cpp:950-1031`, `execution_monitor.cpp:99+`, `mission_commander.cpp:493-545`
  (outstanding-awaiting pollers), `conversation.js:185-400` and `app.js:425-470`
  (notification-driven refresh with coalescing).
- Retrieval cost factors: `session.cpp:1448-1620` (non-indexable ORDER BY, OFFSET windows),
  `session.cpp:2856-2906` (full context-source scan), `session_context.cpp:3496-3539`.
- Admission bypass under saturation: `tool_workers.cpp:217-234`.
- Database state at read time: 77,436 `session_records` rows, ~390 MB content+payload,
  542 MB database file; engine pid 17952 still running.

---

## 8. Corrections implemented (held uncommitted for operator acceptance)

The restrictions were honored: no arbitrary tool-call or execution-time limits, no new
independent supervision subsystem, no increased queue capacity, no forced context
reconstruction, no weakened regression tests, no unrelated architectural changes, no Mission 13
modifications. The committed Mission Commander disposition and durable Resume semantics remain
untouched.

### 8.1 Stage 1 — Repetition detection (`tool_repetition.h`, `tool_repetition.cpp`)

The existing `ToolRepetitionGuard` was extended, not replaced. Argument identity is split:

- **Meaningful acquisition identity** (`canonicalMeaningfulArguments` /
  `canonicalMeaningfulArgumentsJson`): path, pattern and the genuinely identifying members,
  canonicalized exactly as before (compact JSON, dictionary key order, numeric normalization).
- **Incidental retrieval and presentation parameters** (`limit`, `after_line`, `offset`,
  `context_lines`): excluded from identity. Their actual semantics are accounted by the existing
  result-equivalence check over committed result evidence: a parameter variation that genuinely
  retrieved previously unseen information changes the committed result, and the proposal is
  never intercepted.

`decide()` matches executions by meaningful identity. The three-execution bound, the
twenty-execution lookback, refusal persistence and supervisor-instruction delivery are untouched.
Legitimate pagination, expanding retrieval, source modification and genuinely different searches
each commit different results and remain permitted; repeated acquisitions that commit identical
results are intercepted even when their incidental parameters drift.

### 8.2 Stage 2 — Supervisory non-progress accounting (`mission_commander.h/.cpp`)

Semantics established first: `progressReported`/`progressTotal` are **provider prefill progress
telemetry** (`provider_connection.cpp:714-718`; the Strata/llama.cpp-compatible `prompt_progress`
contract). They are optional, and their absence says nothing about mission progress. They are
**not** incorporated — missing provider telemetry is never interpreted as stagnation. The
accounting uses only committed record evidence.

A complete tool invocation is registered with its meaningful acquisition identity. Its progress
standing is decided by its correlated committed result: content identical to the most recent
acquisition of that identity is **not** progress — the run is accounted as repeated activity that
acquired no meaningful new evidence and recorded truthfully in the bounded diagnostic collection
(`non-progress repetition observed`); genuinely different content is progress and resets the run.
Superficial argument changes cannot reset detection, because identity excludes incidental
parameters. A refused acquisition commits no acquisition: its standing is deliberately neither
progress nor repetition (the intervention marker short-circuits the decision). The existing
continuation non-progress counter, suspension and disposition mechanisms are reused unchanged;
`consecutiveNoNewEvidenceCount` is exposed on `CommanderStatus`. First-time acquisitions still
stand as progress at execution — the existing semantics are preserved.

### 8.3 Stage 3 — Admission integrity (`tool_workers.h/.cpp`)

The silent bypass is corrected. When the admission retrieval cannot be submitted (queue at its
bound) or its observation fails, the worker stands in a **bounded, paced deferral** (five
attempts, 250 ms pacing — a deferral bound, not a tool-call or execution-time limit): no busy
retry, no recursive queue submission. A requested cancellation ends the deferral immediately,
preserving operator-control responsiveness. Once the attempts are exhausted the invocation
proceeds and its committed result metadata carries the truthful additive marker
`"repetitionAdmission":"unobserved"` — the bypass is never silent.

### 8.4 Stage 4 — Database retrieval and accounting (`session.cpp`, `database.h/.cpp`,
`diagnostic.h/.cpp`, `production_startup.cpp`)

- Additive, idempotent chronology expression index:
  `session_records_chronology ON session_records(session_id, CASE WHEN origin_at_ms > 0 THEN
  origin_at_ms ELSE CAST(strftime('%s', recorded_at) AS INTEGER) * 1000 END, seq)` — exactly the
  expression the retrieval orders by. The documented chronological contract is preserved: event
  order is never silently substituted by commit order. It is created at startup by
  `initializeSessionSchema`; committed information is never rewritten or deleted.
- Refused-submission accounting: `submissionRejectionCount_` counted at the bound, exposed via
  `submissionRejectionCount()` / `submissionCapacity()`, and published through the existing
  `EngineDiagnostics` boundary as `DatabaseScopeDiagnosticRecord` (occupancy, completions,
  dropped completions, refusals, capacity). The observations are in-memory under the scope's own
  mutex — readable without any queue submission, so diagnostics remain available under
  saturation. Capacity stays at 64.

### 8.5 Stage 5 — Regression and verification (results in §9)

### 8.6 Stage 6 — Progressive intervention (`mission_commander.h/.cpp`, `tool_workers.h/.cpp`,
`tool_repetition.h`)

The existing intervention, instruction-delivery and tool-result-presentation mechanisms are
reused unchanged; the repetition detector is not redesigned. The Mission Commander now
escalates progressively across repeated interceptions of the same repetition evidence:

- **Occurrence identity.** The occurrence identity includes the intercepted invocation
  identity, so an exact duplicate notification is still coalesced, while continued
  repetition — a different intercepted invocation of the same evidence — is distinguished
  and counted per evidence identity. The evidence identity itself (operation plus the
  preceding matching invocation identities in committed order) is preserved.
- **Level 1 (Warning).** The first interception delivers the existing warning: the
  supervisor-authored corrective instruction (`repetitionCorrectiveInstruction`) naming the
  repeated operation, its repetition count and the required corrective action, committed
  through the existing instruction delivery mechanism.
- **Level 2 (Direct).** Continued repetition escalates to a situation-specific direct
  corrective instruction explaining what the model should do differently: the
  repeated-file-read, fragmented-read and repeated-search variants
  (`repeatedFileReadDirectInstruction`, `fragmentedReadDirectInstruction`,
  `repeatedSearchDirectInstruction`), selected by the repeated operation; the generic
  corrective stands for any other operation.
- **Level 3 (Corrective).** Continued repetition further escalates: the redundant
  model-facing tool response is replaced by the explicit corrective presentation
  (`repetitionCorrectivePresentation`) through the existing presentation mechanism — the
  refused result's committed `presentation` metadata, which the context projection already
  uses as the model-facing content. The authoritative record is never altered: the
  original truthful refusal content and intervention evidence stay committed in WAS.
- **Level accounting.** The refusal result metadata carries `interventionLevel` (1–3) and
  the committed supervisor instruction payload carries it too; `CommanderStatus` exposes
  the current level and the bounded recovery history.
- **Recovery.** A genuinely different acquisition — a committed result that differs from
  the most recent acquisition of its meaningful identity — demonstrates new evidence: the
  escalation clears, the intervention counts reset and the recovery is recorded
  (`InterventionRecovery`) truthfully. A refused acquisition is neither progress nor
  repetition and never clears the escalation.

The escalation is independent of the Auto-continue setting and of the commander's
availability: with no registry or no commander the interception itself still proceeds.

---

## 9. Verification results (actual)

**Before/after retrieval measurement on representative retained history** — a safe `.backup`
replica of the live 542 MB database carrying the session-0aw4tk history (9,000+ rows):

| Query | Before (plan / cost) | After (plan / cost) |
|---|---|---|
| UI deep window (OFFSET 4608, LIMIT 257) | SEARCH session_id index + **TEMP B-TREE sort** / **34.4 ms** | SEARCH `session_records_chronology`, **no sort** / **0.14 ms** (~240×) |
| UI early window (OFFSET 0) | TEMP B-TREE / 5.5 ms | index / 0.025 ms (~220×) |
| Poller `fetchHistory` (seq > 8000, LIMIT 256) | TEMP B-TREE / 1.06 ms | index / 0.28 ms (~3.8×) |
| Chronological keyset variant (`expr > ?`) | not planned | SEARCH `session_id=? AND expr>?` — index-usable |
| Index creation (one-time migration) | — | 0.65 s on the replica |

**New focused checks (all pass, real exit 0):**

- `repetition-meaningful-identity` — incidental-parameter exclusion, meaningful difference,
  key-order independence, committed-text agreement with the protocol identity, unparseable
  absence, nested-level exclusion.
- `repetition-0aw4tk-replay` — the authoritative real-world regression case: a compact
  deterministic replay of the observed alternating sequence (committed records seq 3877 onward).
  It demonstrates the **original** exact-identity semantics never intercepted (every call carries
  a unique exact canonical identity — the exact-match count never reached three within any
  window), and the **corrected** guard intercepts at the **seventh** invocation: six calls are
  permitted before intervention in the recorded failure sequence, and the interception
  references the three preceding matching acquisitions oldest-first.
- `repetition-legitimate-pagination-permitted` — new-page pagination, expanding retrieval and
  post-modification searches are never intercepted; drifted-argument acquisitions with identical
  committed results are intercepted.
- `repetition-admission-deferral-under-saturation` — the queue saturated at its bound (blocking
  operation + 64 fillers): occupancy observable at the bound, refusals accounted, the invocation
  settled without hanging, and the committed result carries the truthful
  `"repetitionAdmission":"unobserved"` marker.
- `repetition-admission-deferral-recovers` — the deferral recovers once saturation clears: the
  repeated acquisition is intercepted normally after deferred admission, never executed, no
  unobserved marker, truthful intervention marker present.
- `commander-non-progress-repetition` — repeated identical-result acquisitions are accounted as
  no-new-evidence activity (count two), the continuation counter stands untouched at zero, the
  diagnostic is recorded; a genuinely different acquisition resets the run.
- `agent-loop-repetition-progressive-intervention` — end-to-end demonstration of all three
  intervention levels and recovery: three equivalent acquisitions execute, three continued
  repetitions are intercepted and escalate Warning → Direct → Corrective; the level-3
  refusal's model-facing response is the corrective presentation while the original refusal
  evidence stays committed in WAS; three supervisor instructions are committed, one per
  level; a genuinely different acquisition clears the escalation and records the recovery.
- `database-submission-rejection-accounting` — the refusal names the bound, is accounted
  monotonic, and occupancy and accounting remain observable under saturation.
- `database-chronology-index-and-window-integrity` — the index exists in the committed schema;
  the window query plan uses the index with no temporary sort; retained history whose commit
  order deliberately differs from its generation order (including a no-origin record) is
  presented in the documented chronology by window pagination without gaps or duplicates, and
  the unbounded retrieval carries the same chronology.

**Complete suites (actual):**

- Native: `cmake --build engine/build -j16` clean; `ctest --test-dir engine/build -j16` —
  **487 tests, exit 0** (all passed; includes the pre-existing repetition end-to-end checks
  `agent-loop-tool-repetition-interception`, `agent-loop-tool-repetition-interleaved`,
  `agent-loop-repetition-corrective-disabled/-auto-continue`, `commander-repetition-corrective`
   and `history-observation-awaits-saturated-scope`). The updated `commander-repetition-corrective`
   demonstrates duplicate coalescing alongside continued-repetition escalation, and the new
   `agent-loop-repetition-progressive-intervention` demonstrates all three levels and recovery.
- Web: `node --test engine/web/tests/*.mjs` — **210 tests, 210 pass, 0 fail, exit 0**
  (including the `conversation_history_window_test` chronology and continuation checks).

No regression test was weakened: existing expectations were preserved — exact repetition still
intercepts at three matches, a changed result still prevents interception, and first-time
acquisitions still stand as progress at execution.

The existing coalescing expectation was updated to the progressive semantics, not weakened:
an exact duplicate notification still coalesces, while a different intercepted invocation of
the same evidence now escalates the intervention instead of coalescing — that is the new
intervention behaviour the correction establishes.

---

## 10. Remaining limitations (truthful)

1. **The guard's identity is conservative.** Incidental-parameter exclusion covers exactly
   `limit`, `after_line`, `offset` and `context_lines`. A degeneration that drifts a *meaningful*
   member (e.g., the search pattern itself) still evades the guard — the recorded incident did
   not, but the shape is possible.
2. **Non-progress accounting is supervisory accounting, not a stopper.**
   `consecutiveNoNewEvidenceCount` makes the accounting truthful and records it; the existing
   continuation/suspension mechanisms act only where continuations are decided. An actively
   looping session is stopped by the admission guard (Stage 1), not by the commander.
3. **Deferral bound is a constant.** Five attempts × 250 ms is a documented deferral bound, not
   an operator-tunable setting; sustained saturation beyond it proceeds unguarded with the
   truthful marker rather than hanging.
4. **Queue saturation timing remains unrecorded historically.** Refusal accounting is new; the
   original incident's saturation has no committed timestamp (fail-fast refusal, §4.6). Future
   incidents are observable through the diagnostic record.
5. **Keyset pagination in chronological composite space is index-usable but not adopted.** The
   existing offset-based window contract is preserved — the protocol's `nextOffset` semantics are
   unchanged; the index removes the per-window sort, which was the actual cost factor.
6. **The running engine is the old build.** The index is added at the next startup after
   acceptance and rebuild (one-time ~0.65 s migration measured on the replica); the live
   database was not touched by this work.

**Git state:** all corrections are held uncommitted for operator acceptance. Changed files:
`engine/include/alice/engine/tool_repetition.h`, `engine/src/tool_repetition.cpp`,
`engine/include/alice/engine/mission_commander.h`, `engine/src/mission_commander.cpp`,
`engine/include/alice/engine/tool_workers.h`, `engine/src/tool_workers.cpp`,
`engine/include/alice/engine/database.h`, `engine/src/database.cpp`, `engine/src/session.cpp`,
`engine/include/alice/engine/diagnostic.h`, `engine/src/diagnostic.cpp`,
`engine/src/production_startup.cpp`, `engine/CMakeLists.txt`,
`engine/tests/tool_repetition_test.cpp`, `engine/tests/mission_commander_test.cpp`, `engine/tests/database_test.cpp`,
`engine/tests/agent_loop_checks.h`, `engine/tests/agent_loop_test.cpp`,
`engine/tests/agent_loop_repetition_test.cpp`, and this report. Nothing was committed, tagged or pushed.