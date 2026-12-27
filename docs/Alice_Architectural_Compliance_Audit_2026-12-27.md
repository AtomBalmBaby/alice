# ALICE — Architectural compliance audit
**Date:** 2026-12-27 (Toronto)  
**Baseline:** [`main@c480eeec33e44cbe4d00da25f25e6877819b87ba`](https://github.com/AtomBalmBaby/alice/commit/c480eeec33e44cbe4d00da25f25e6877819b87ba), Mission 8 / search hotfix  
**Disposition:** Independent read-only source audit, first pass; findings held for operator prioritization. No changes to Alice, no local Jarvis inference, no build or runtime tests executed by this auditor.

## 1. Executive assessment

The native engine has a credible architectural foundation: a headless C++ engine, an independent capability registry, separate state-machine infrastructure, SQLite-owned WAS, transient NOW, a native agent loop, and independently hosted inference. However, several implementation details violate explicit design rules, particularly the no-blocking rule, truthful retained evidence, and administrator-selected resource policy. This is not a recommendation to rewrite the engine.

The most consequential new discoveries are:

1. **The production deadline policy is not actually shared.** The configured policy reaches Bash but not the independent session deadline monitor; a public setter exists and has no production callers. A disabled (zero) deadline is treated as immediate expiry by the monitor.
2. **Search's bounded increment isn't bounded to one file.** The progress method loops through remaining candidates in a single scheduling opportunity. Enumeration is also not incrementally scheduled.
3. **Truncated file reads can falsely claim completeness and a whole-document fingerprint.** With the defaults, a file larger than 4 MiB reaches the exact bound and stops before checking EOF, then receives `complete:true`.
4. **Bash evidence retrieval and Git status contain synchronous waits.** The original no-blocking design explicitly anticipated this category of failure.
5. **Universal composition is not a new design idea.** The existing hierarchical design already requires it, including no intermediate inference, result compatibility, reference validation, and non-atomic partial outcomes.
6. **The original ALICE security and platform milestones remain open.** Current trusted-local development functionality must not be mistaken for a project sandbox or authenticated federated platform.

The first five points are source findings, not new runtime measurements. The sixth is a milestone/assurance gap, not a demand to add approvals to Mission 9.

## 2. Scope, authority, and document register

The GitHub snapshot was pinned before inspection. 61 nonempty first-party Markdown documents (including historical reports) were retrieved; Markdown headings were inventoried. 104 maintained native source/header files, 24 C++ test files, 23 web JavaScript files and CMake were retrieved for targeted inspection and inventory. These figures describe the corpus, not an assertion that every requirement or line was independently verified. The full five platform documents below were specifically covered; ROADMAP contains no content at this revision.

| Document | Audit role |
|---|---|
| [DESIGN-PRINCIPLES.md](https://github.com/AtomBalmBaby/alice/blob/c480eeec33e44cbe4d00da25f25e6877819b87ba/docs/DESIGN-PRINCIPLES.md) | Governing principles. §3 chosen policy not artificial ceilings, §4 project as unit of intent, §5 human authority, §6 model independence, §7 replaceable contracts, §8 reuse, §11 truthful observability, §13 decision discipline. |
| [ARCHITECTURE.md](https://github.com/AtomBalmBaby/alice/blob/c480eeec33e44cbe4d00da25f25e6877819b87ba/docs/ARCHITECTURE.md) | Platform baseline draft 0.1. §§2–8 separate identities, services, policy and environments; §5 typed capability descriptors; §§9–10 application/surface semantics; §13 audit; §15 recovery; §17 actual platform gates M0–M5; §18 candidate ADRs; §19 merge checklist. |
| [SECURITY.md](https://github.com/AtomBalmBaby/alice/blob/c480eeec33e44cbe4d00da25f25e6877819b87ba/docs/SECURITY.md) | Threat model and minimum assurance requirements. §§3–5 privilege, revocation, credential broker; §§7–9 transport/isolation/threats; §§10–11 audit and security acceptance. |
| [VISION.md](https://github.com/AtomBalmBaby/alice/blob/c480eeec33e44cbe4d00da25f25e6877819b87ba/docs/VISION.md) | Product direction: not another IDE or inference engine; shared human/agent computing environments, independent applications and models, explicit persistence and authority. Long-term goals are not all current-mission deliverables. |
| [ROADMAP.md](https://github.com/AtomBalmBaby/alice/blob/c480eeec33e44cbe4d00da25f25e6877819b87ba/docs/ROADMAP.md) | **Empty, 0 bytes**. ARCHITECTURE §17 contains the only platform milestone sequence in this set. |
| [Moriarty_0.2.0_Native_Engine_Specification.md](https://github.com/AtomBalmBaby/alice/blob/c480eeec33e44cbe4d00da25f25e6877819b87ba/docs/Moriarty_0.2.0_Native_Engine_Specification.md) | Detailed native engine contract. Explicitly supersedes earlier conflicting engine proposals (line 11). §§3–7 are the key operational requirements; §17 verification and architectural invariants. |
| [Native_Coding_Conventions.md](https://github.com/AtomBalmBaby/alice/blob/c480eeec33e44cbe4d00da25f25e6877819b87ba/docs/native-engine/Native_Coding_Conventions.md) | Normative implementation conventions: ordinary switch, state-owned progression, independent instances, no redundant lifecycle flags, boundary discipline. |
| [Moriarty_Hierarchical_Design.md](https://github.com/AtomBalmBaby/alice/blob/c480eeec33e44cbe4d00da25f25e6877819b87ba/docs/Moriarty_Hierarchical_Design.md) | Governing capability semantics. §7 composition, §8 JSON and sparse delivery, §9 evidence/context, §13 conformance. |
| [Moriarty_Context_Management_and_Evidence_Reuse_Design.md](https://github.com/AtomBalmBaby/alice/blob/c480eeec33e44cbe4d00da25f25e6877819b87ba/docs/Moriarty_Context_Management_and_Evidence_Reuse_Design.md) | Retention, observations, range retrieval, validity, pruning, deduplication, favourites. Includes historical TypeScript-specific implementation references; not proof of Alice implementation. |
| Moriarty_Managed_Run_Command_Design.md; Moriarty_Managed_Bash_Implementation_Reference.md; Mission 6/7 | Original Bash requirements, observed Moriarty behaviour, and explicit Alice-specific operator dispositions. |
| Assignments 02–10 and pre-alice missions | Detailed native-engine foundation, implementation history, evidence and known outstanding work. Not separate competing present-day design authority. |
| Missions 3, 4, 7, 8; bug reports | Accepted scope and implementation claims to verify against production code. |
| INTENT.md; ADR-0012; TWINNY_EVIDENCE_MANIFESTO.md | Prior task intent and evidence requirements; reconcile against native engine and approved operator changes rather than porting old implementation mechanisms blindly. |

**Document precedence recommendation (not a unilateral design change):** use ALICE principles/vision/architecture/security as platform rules; the native engine specification and coding conventions as implementation constraints; domain designs for capability contracts; later explicit operator dispositions to resolve conflicts. Historical implementation reports record what was claimed or observed. A passing historical test does not waive a normative requirement. Where the documents themselves conflict, record the conflict and obtain a decision.

Two distinctions: the platform's milestone M0–M5 sequence is not the same as Alice's ongoing numbered native capability missions; and the native SQLite WAS design is not contradicted simply by the broader platform's proposed optional PostgreSQL metadata/credential adapter.

## 3. Confirmed deviations and gaps

Priority here is a recommendation: P0 = data integrity, liveness, or trust boundary; P1 = significant operational correctness or efficiency; P2 = design debt or scoped feature. Status labels: deviation, partial, missing, unspecified, superseded. All source paths below are relative to the pinned commit; line ranges are one-based.

### A01 — P0 — Configured deadline policy not passed to the session monitor
**Status: deviation.** Native spec §5; pre-alice Mission 16 §2: execution and independent monitor use one policy. `engine/src/production_startup.cpp:416–434` loads the policy and assigns it to `bashSettings.deadlinePolicy`. At 568–581 it constructs/registers NativeSessionCapability, but never calls its setter. `engine/src/session_capabilities.cpp:1194–1198,1234–1235,1346–1348` uses its own policy for AgentLoop/monitor and defines the setter. Searching the retrieved production source/header corpus found only declaration and definition of that setter. Defaults happen to coincide; configuration overrides do not.
**Acceptance:** configure a non-default override in actual production startup and observe identical worker, status and monitor deadlines.

### A02 — P0 — Disabled deadlines expire immediately in independent monitor
**Status: deviation.** `engine/include/alice/engine/execution_deadlines.h:35–46` explicitly defines zero as no deadline. `engine/src/execution_monitor.cpp:191–216` computes origin + duration and requests cancellation when reached, without excluding zero. Once policy wiring is fixed, this is especially consequential. **Acceptance:** zero policy remains unbounded; positive overrides expire independently; elapsed and restart semantics tested.

### A03 — P1 — File limits are implementation defaults presented as effective operational ceilings
**Status: deviation/unspecified policy.** DESIGN-PRINCIPLES §3; native spec §§5–6, §16 configurable restrictions. `engine/include/alice/engine/native_capabilities.h:140–153,530–546,778–787`: read/write 4 MiB, list 4096, edits 256, workers 32, chunks 64 KiB, timeout 30 seconds. Production startup 311–345,359–399 constructs file settings without reading operator overrides. Separate hardcoded search scan/match/directory bounds at `native_capabilities.cpp:5216–5218`. These are not all bad values: chunk size is a scheduling quantum, concurrency is admission policy, delivery is framing/context policy, and actual memory/storage constraints are valid. Missing is an authoritative policy selection, rationale and truthful recoverability. File operation deadlines also differ from the nominal shared monitor policy.
**Acceptance:** centrally configured and surfaced effective policy; transfer a large file with bounded memory and a small result; distinguish resource, scheduling, retention, delivery and deadline independently.

### A04 — P0 — File read completeness and fingerprint are false at the exact byte ceiling
**Status: deviation.** Mission 3 §§1–2, native spec §§3,7.2, evidence design §§3–5. `native_capabilities.cpp:4377,4426–4450,4454–4521`: with default 4 MiB/64 KiB, a larger file stops when accumulated size equals bound, without EOF probe; `truncatedByBound` only compares accumulated size with the truncated string size. Thus a normal ASCII prefix at the exact bound can return complete=true, prefix hash and prefix line count labelled as whole-document values. A requested range beyond the prefix can return empty or incomplete data. This is arithmetic/control-flow evidence, not a live reproduction by this auditor.
**Acceptance:** 4 MiB minus one, exactly 4 MiB, larger files, UTF-8 boundary, final unterminated line, late ranges; compare exact full hash and total lines to independent known fixture. If partial acquisition is allowed, distinguish full-document size/hash from captured coverage.

### A05 — P1 — File path identity is not canonicalized consistently
**Status: deviation.** Mission 3 and Mission 8 promise canonical paths. `native_capabilities.cpp:2867–2869,4314–4318` resolves relative paths lexically and uses absolute paths unchanged; search uses weakly_canonical at 5735. `session.cpp:1503–1518` compares exact stored path and hash in the prior-issuance query. Aliases, symlinks, absolute dot components can therefore cause inconsistent identity and lookup; this is separate from authorization and shouldn't be resolved by unsafe arbitrary path following.
**Acceptance:** stable documented source identity across authorized aliases, explicit symlink policy, project/OS boundary enforcement and exact provenance.

### A06 — P0 — File manipulation does whole-operation synchronous work inside one state
**Status: deviation.** Mission 8 §1 claims bounded increments; native spec §5 forbids blocking scheduler or unrelated work. `native_capabilities.cpp:2688–2734` reads whole files in a loop, 3099–3150 builds and writes entire patched document, 3376–3495 reads whole source even for rename/copy, 3512–3560 enumerates an entire directory. At 3662–3695 cancellation/deadline are checked before executeOperation, not across that long operation. Creating a worker is not proof of asynchronous isolation; production creates these workers in the shared StateMachineList (registry admits at capability invocation). Existing atomic edit planning should be retained.
**Acceptance:** run slow/large operations concurrent with unrelated state machines and cancellation; prove bounded or genuinely isolated work, correct settlement and no incomplete atomic replacement.

### A07 — P0 — Native search progress does not yield after one candidate
**Status: deviation.** Mission 4 says bounded increments; native spec §5. `native_capabilities.cpp:6176–6220` comments one candidate per opportunity, but while-loop calls searchFile repeatedly until all candidates or a result/error bound; no per-file return. 5945–5991 also reads a complete bounded prefix and regex-scans it synchronously; 5813–5877 walks the tree in one call. No timeout checks inside those I/O/regex loops. A regex may require unbounded time relative to a scheduling turn even on a bounded input.
**Acceptance:** instrument scheduler responsiveness/cancellation while scanning thousands of files and difficult inputs; persist traversal/file position; isolate or bound matching work.

### A08 — P1 — Search cutoff and continuation do not cover all omitted input
**Status: deviation.** Mission 4 and search hotfix claim truthful complete/truncated and continuation. `native_capabilities.cpp:5813–5877` checks visited < 4096 only in outer loop, increments only admitted files, may overshoot during one directory, and does not set truncated on abandoning pending directories. 5945–5960 scans each file only to its prefix; cursor is line-based, but subsequent calls reread the same bounded prefix (5921–5985) and rebuild the same candidate list (5881–5918). Files or tail content beyond these limits cannot necessarily be reached by continuation. Partial read errors also need review (5963–5970). Direction: retain hotfix's binary and scoped ignore filtering and serialized result bound, but distinguish actual search coverage and resumable traversal from output paging.
**Acceptance:** tail after 8 MiB; >4096 files spanning directories; one huge directory; unreadable subtree; deterministic continuation without skips/repeats; report scan incompleteness independently of output clipping. Check exact-cap EOF as a separate regression.

### A09 — P0 — Bash evidence retrieval performs a synchronous wait
**Status: deviation.** Native spec §§3,5; Mission 7 §4 and §7. `native_capabilities.cpp:1087–1133` observeStoreOperation loops for up to five seconds, yields and sleeps, called at 1238–1247 and 1370–1379 from capability result/status retrieval. Comment claims scheduling path never blocked, but direct protocol invocations call registry synchronously at `protocol_session.cpp:1830`; agent's ToolWorker also calls registry synchronously at `tool_workers.cpp:292–305` (agent workers are independently threaded, which narrows but doesn't eliminate direct-client path risk). Use existing deferred submission and settlement rather than inventing another data service.
**Acceptance:** deliberately delay database read; unrelated direct protocol calls and sessions remain responsive; no blocking poll; same committed bytes delivered without rerunning a command.

### A10 — P0 — Git status is a separate blocking process-capture implementation
**Status: deviation.** Native spec §5 and pre-alice Mission 16 consolidated execution. `native_capabilities.cpp:4845–4946` forks with blocking pipes, poll, drains each descriptor using blocking read until EOF, and waitpid(...,0). The outer 10 s deadline does not protect blocking inner reads or final drain/reap. 4984–5028 invokes multiple captures inline. Risk: slow child, asymmetric streams or descendants keeping pipes open delay unrelated work; actual hang not reproduced here. Avoid a new third process lifecycle authority; reuse shared process execution/monitor appropriately (Git status need not use a persistent shell).
**Acceptance:** fake child stalls, large stderr/stdout, descendant keeps pipe open, cancellation, and independent client responsiveness, with truthful deadline/outcome.

### A11 — P1 — Delivery settlement repeats all historical result identities
**Status: deviation.** Mission 5 acceptance distinguishes inclusion from successful delivery; native spec §15/§17 states durable facts distinctly. `agent_loop.cpp:1094–1110` includes every projected tool identity, not just unsettled delivery obligations. `provider_connection.cpp:676` copies them to completion; `session.cpp:964–982` commits the whole array each time. `agent_loop.cpp:892` already maintains settled identities. Live operator example: 520 unique IDs occupying 25,205 serialized bytes in a single event. Cumulative growth can become quadratic when context retains historic calls. **Important:** outcome events are excluded from model projection (`session_context.cpp:680–699`), so this is proven WAS/storage/transport overhead, not direct evidence of extra model prompt tokens.
**Acceptance:** distinguish full context membership/audit provenance from newly fulfilled obligations. Keep failed obligations outstanding, preserve replay/restart/withhold/delete semantics, and test successive requests with hundreds of prior results.

### A12 — P0 — Oversized WAS record prevents history loading and session copy
**Status: deviation.** Native spec §7.2 and Mission 12 event-driven loading require coherent recoverable WAS. `session_capabilities.cpp:25–33,2850–2890` caps serialized history windows, but if a single record exceeds the cap, returns stalled with unchanged nextOffset. `engine/web/js/widgets/conversation.js:254–255,362–363` throws; sessions.js:222–223 throws in retrieval. A previously observed live session displayed exactly this failure. The underlying DB contents are not necessarily lost.
**Acceptance:** metadata + bounded payload fragments addressable by record identity, history traversal can pass the large record, explicit complete retrieval/export independent of browser clipboard, restart preserved. Keep frame limits; do not paper over by increasing them.

### A13 — P1 — Source Control hides all untracked changes
**Status: deviation.** DESIGN-PRINCIPLES §11 and ARCHITECTURE §13 require truthful observable outcomes. `native_capabilities.cpp:5040–5110` includes ?? in changed and count but intentionally excludes ? from stage/unstaged arrays. `engine/web/js/widgets/source-control.js:79–98` only renders staged and unstaged. This exactly explains operator's five changed files / one visible item screenshot. An additional source review concern: porcelain -z rename/copy has multiple path records; simple parser advances one entry per record and needs a regression.
**Acceptance:** mixed staged/unstaged/untracked, rename/copy, spaces and unusual names; changed count equals unique path inventory; every path visible with correct category. Pure UI fix can use existing changed array for untracked entries; rename parsing is a separate testable issue.

### A14 — P1 — NOW captures tool generation but its phase selection is wrong
**Status: partial/deviation.** Native spec §7.2, §19 diagnostics. `provider_connection.cpp:606–615` forwards tool-start/arguments/settled; `session.cpp:3307–3321` accumulates fragments; `session_capabilities.cpp:2303–2336` serializes them. The basic infrastructure exists. `engine/web/js/widgets/content-subject.js:91–109` checks any historical response/thinking content before checking tool calls, despite comment asserting tool generation supersedes both. Evolving request presentation provides no dedicated per-tool progress widget; current_activity.js selects a request and delegates. No need to implement a second telemetry authority.
**Acceptance:** real/synthetic stream reasoning -> response -> generating file_write -> settled; simultaneous calls independently represented, received byte count and elapsed time, indeterminate progress when total unknown. Investigate provider usage separately; an operator screenshot of 59 completion tokens versus Strata's 8k+ generated tokens does not identify the reporting defect alone.

### A15 — P1 — Live Bash NOW is not exported to consumers
**Status: partial/deviation.** Native spec §7.2 and mission 7 §4, known limitation. `tool_workers.cpp:947–955` calls commandOutput; `session.cpp:3394–3444` accumulates bounded output but does not publish an occurrence in that method. `session_capabilities.cpp:2259–2346` serializes requests/tool calls, not SessionNow.commandOutputs. Existing event path therefore cannot deliver live command streams merely by adding a renderer. Also partial increment clipping and exceeding command inventory aren't independently counted in commandOutput, despite truthful-drop comment.
**Acceptance:** bounded sequenced stdout/stderr updates and live consumption on the same NOW interface, truthful lost coverage, no model/WAS record for each chunk, independent session addressing, retire on settlement.

### A16 — P1 — Lifecycle conventions are not uniformly applied
**Status: deviation in confirmed switch cases; flags require semantic review.** Coding conventions §§2,4.1. `FileManipulationWorker::execute` in native_capabilities.cpp:3662–3695 and ToolWorker::execute in tool_workers.cpp:280–345 have switch-exiting breaks inside the case bodies without site justification. FileReadWorker has only four specific states plus three common states, but declares settled_ at header:870 and uses it at cpp:4524–4539,4593–4623. Determine whether the flag is a distinct correlated emission/idempotency fact or merely a redundant lifecycle proxy before removing it. Similar settled_ variables exist in other workers; not all flags are defects. Do not mechanically replace orthogonal cancel requests or legitimate recorded outcome facts.
**Acceptance:** state responsibilities and transitions visible in dashboard, audit unreachable states/duplicate flags individually, prove one settlement on cancel, external shutdown/error and replay. Preserve state-machine independence.

### A17 — P1 — Forced shutdown window is measured in scheduler passes
**Status: deviation.** Native spec §5 forbids treating pass count as elapsed time. `production_startup.cpp:62–65,735–742` sets 20 ms cadence and 600 stopping passes. Actual time depends on each pass's workload; presently a nominal 12 s sleep duration plus work is not a wall-clock deadline. Shutdown order also requests DB shutdown with consumers still settling (652–674); this is a test hypothesis, not an established lost commit.
**Acceptance:** monotonic grace deadline/configured policy independent of scheduler load; demonstrate result persistence and cleanup when active workers, database operations, and transport disconnect coincide.

### A18 — P1 — Composition and evidence references are already approved design goals, not speculative expansion
**Status: missing at baseline; current Mission 9 in progress outside this snapshot.** Hierarchical design §7 lines 218–230 expressly requires chains consuming prior typed results, no intermediate inference, partial outcome truthfulness, scoped references, no implicit atomicity and bounded execution resources. §8 requires sparse delivery and complete retained evidence. Registry supports operation resolution and receiver identity (`protocol_capabilities.cpp:648–681`), model adapter flattens and supplies resource selector fields (`model_tool_adapter.cpp:280–337,437–452`); no generic typed result binding/composition pipeline established in the pinned production corpus. Bash policy refusal of shell pipes and chaining remains different from safe composition of registered capabilities.
**Acceptance:** current revised Mission 9 plus explicit raw-content transfer, scope revalidation at each stage, independent correlations, final-only delivery, no replay of successful mutations.

### A19 — P1 — Evidence reuse and indexing remain incomplete
**Status: partial/missing.** Evidence design §§3–9; TWINNY manifesto §§4–8; hierarchical design §§8–9. `session.cpp:96–185,1185–1250` has committed result identity and indexed correlated lookup; `session.cpp:1477–1524` exact historical fingerprint query. Bash reads retained output without re-execution. However raw file-read result is numbered presentation only (native_capabilities.cpp:4493–4521), no independent exact byte snapshot; native search is explicitly unindexed (production_startup.cpp:381–385). No global evidence query/range/search, scoped project-wide observation index, freshness/invalidation graph or universal reusable result references found in this baseline. Existing context projection is real; do not relabel it as evidence storage. Full-text/FTS is optional, not a requirement to start. A clipboard, if introduced later, can be references rather than duplicate payloads.
**Acceptance:** exact retained observations independent of delivery limits, range/search by reference without re-execution, current/historical distinction, scope across sessions, no recursively duplicating evidence, recoverable context references. Test huge content, stale source, deletion, denied reference and unavailable content. Defer favourites/redaction choices documented as unresolved.

### A20 — P1 — File stale-fingerprint recovery is an explicit design tension
**Status: resolved by Mission 10 (operator-controlled policy).** Original evidence design §6 calls for source revalidation before mutation; ARCHITECTURE §9.1 revisions/conflicts. Mission 8 §3 explicitly allows stale previously issued same-session/path fingerprints with warning. Mission 10 resolves the tension by making stale-fingerprint recovery an explicit operator-controlled policy through `file.allowStaleFingerprintRecovery` in the engine-wide configuration (`~/.alice/alice.json`). When enabled (the default, preserving the operator's accepted Mission 8 policy), the existing WAS-validated recovery is retained with an explicit warning. When disabled, the supplied fingerprint must match the current file and a stale fingerprint is refused with actionable recovery guidance, never silently recovered. Unknown fingerprints remain subject to the existing rejection rules in both modes. The policy is read once at startup and is never silently changed. See `docs/native-engine/Mission_10_Engine_Configuration.md` §7.
**Acceptance:** insertion/deletion before target after prior read, stale hash from another path/session, ambiguous anchors, explicit operator-approved conflict behaviour.

### A21 — P0 for untrusted deployment — Project association does not establish an OS security boundary
**Status: missing platform milestone, accepted trusted-local development scope.** DESIGN-PRINCIPLES §§3–6, VISION §5, ARCHITECTURE §§4–8 and SECURITY §§1–3,7–11. Native path operations use workspace-relative resolution and accept absolute paths (native_capabilities.cpp:2867–2869,4314–4318,695); transport header explicitly says loopback defaults are transport, not authentication/authorization (tcp_transport.h:29–32,75–90). Browser Host/Origin checks (web_session.cpp:739–757) are positive, but not principal authorization. Project registration canonicalizes workspace root (project_registry.cpp:132–169); that is routing, not filesystem isolation. Do not represent this as a sandbox, authenticated remote service, or project-scoped grant enforcement. Mission 6 §1 explicitly excludes interactive Bash approval for Mission 7 and leaves future authorization separate; lack of approval prompts is not a Mission 7 defect.
**Acceptance:** record trusted-local mode and effective authority truthfully; actual OS enforcement and authenticated policy at platform trust boundaries before untrusted or remote exposure. Follow SECURITY §11 actual enforcement gates; use existing OS/service mechanisms, not prompt-based permission checks. No recommendation to add approval popups to current mission.

### A22 — P2 — Source organization and missing enforcement
**Status: pending operator convention; uncommitted convention is not in mirrored baseline.** Proposed rule <2000 lines mandatory, <1500 preferred. Source architecture should follow independently progressing responsibilities rather than line-number quotas. See inventory in §5. Do not make current builds fail globally before the existing debt is cleared. Baseline exceptions can be explicit temporarily, with a ratchet for new or touched files if approved.

### A23 — P1 — Roadmap and design decisions are not connected to actual readiness
**Status: missing documentation.** ROADMAP.md is empty; ARCHITECTURE §17 defines larger platform gates M0–M5 and §18 lists open ADRs. DESIGN-PRINCIPLES §13 calls for consequential choices to be documented as ADRs. The tree has an empty decisions/0001-native-core.md and a substantive ADR-0012. Existing completed assignment reports are valuable evidence but not one current requirements register. Keep existing documents; link to their authoritative sections, scope, code evidence, acceptance tests, decision and status. Distinguish platform security/release milestones from current native development missions.
**Acceptance:** operator-approved roadmap/readiness matrix; no historical doc rewritten to conceal earlier findings.

## 4. Foundations to preserve (positive evidence, not complete live certification)

| Requirement | Source evidence / status |
|---|---|
| Independent state machines and generic progression (native spec §§4–6) | StateMachineList::processOnce advances each registered instance (state_machine_list.cpp:56–69); ThreadedRegistry uses independent jthreads (threaded_registry.cpp:29–61). Partial compliance: A06–10, A16–17. |
| One registry for native/external capability resolution (architecture §5) | protocol_capabilities.cpp:225–341 validates duplicate operation declarations; production_startup.cpp:343–399 registers distinct file capabilities without namespace replacement. Mission 7 repair retained. |
| SQL authoritative operational history (native spec §3) | session.cpp:85–185 schema with stable IDs, correlation and parent index; tool_workers.cpp:410–438 records result via existing store. Context is separate and excludes outcome events. Evidence retention incomplete, A11/12/19. |
| One outstanding inference per session and successful commit settlements | agent_loop.cpp:864–914,959–989,1152–1159. Do not remove gate while fixing repeated IDs. |
| Native inference, UI and model independence (VISION §§6–10) | Standalone startup and provider connection, registry and web client; model adapter preserves provider-facing structured names. No need to route execution through VSCodium or browser. Wider agent gateway/federation open. |
| Persistent shell semantics and distinct streams (Mission 7) | persistent_shell.cpp and NativeBashCapability wired in production; retained evidence read by correlated ID. Operator-approved shell restrictions and explicit no-interactive-approval disposition remain; separate security milestone open. |
| Operator authority and observable task control | session_capabilities.cpp agent.pause/resume/stop/cancel operations and mission_commander.cpp:631–660,1069–1122 explicit disposition interpretation. Automatic continuation is separate from AgentLoop delivery, not proof of progress. Live safety/authorization distinct. |
| Event-driven UI contract | production_startup.cpp activity/session notifiers and app.js:432–437 uses notifications for NOW. Avoid replacing with periodic whole-session polling. Fix A12–15 on existing contracts. |
| Read-only source discovery hotfix | Search uses scoped ignore rules, default binary heuristic and serialized result bounds (native_capabilities.cpp:5838–5869,5972–5976,6055–6108). Preserve these while fixing traversal/work budgeting. |

## 5. Source-size inventory

Measured from fetched text lines, excluding generated/third-party files. At least 6 maintained native implementation files and 8 test files meet/exceed the new 2,000-line ceiling. 22 source/test files including those exceed or meet the 1,500-line preferred boundary. Source file counts are not evidence of architectural coupling by themselves.

| Native source | Lines | Test source | Lines |
|---|---:|---|---:|
| native_capabilities.cpp | 6619 | agent_loop_test.cpp | 6698 |
| session.cpp | 3526 | native_capabilities_test.cpp | 4760 |
| session_capabilities.cpp | 3235 | session_test.cpp | 3755 |
| protocol_session.cpp | 2238 | transport_test.cpp | 3173 |
| notification_demo.cpp | 2204 | mission_commander_test.cpp | 2993 |
| session_context.cpp | 2046 | inference_test.cpp | 2990 |
| protocol.cpp | 1999 | change_notification_test.cpp | 2985 |
| inference_capabilities.cpp | 1989 | source_edit_test.cpp | 2688 |
| mission_commander.cpp | 1855 | protocol_test.cpp | 1908 |
| tcp_transport.cpp | 1712 | state_machine_test.cpp | 1614 |
| project_registry.cpp | 1516 | database_test.cpp | 1523 |

Count above includes 11 native and 11 test files at or above preferred (22 total). The new convention should be applied once accepted. Keep test identities and assertions intact. Do not regenerate unchanged source through inference; use mechanical exact-range composition and build one coherent subsystem at a time.

## 6. Original platform roadmap: provisional readiness crosswalk

From ARCHITECTURE §17, not a new numbered mission sequence. State shown is source-evidenced partial readiness or not established, not a formal milestone pass.

| Platform gate | State at Mission 8 mirror | Remaining evidence |
|---|---|---|
| M0 headless foundation | Partial: headless native engine, registry, typed protocol and diagnostics present | Authenticated local control, administrator CLI and actual allowed/denied enforcement/trace acceptance. |
| M1 isolated runtime | Not established: filesystem project routing and native process execution exist | OS-backed isolated runtime, resource journal, lifecycle and surviving environment reconciliation. |
| M2 shared graphical surface | Not established | Mature surface adapter, logical human/agent pointers, trusted input arbitration and human takeover. Current workbench is not an agent-operated application surface. |
| M3 agent gateway | Partial: native agent runtime, typed capability discovery, cancellation, model adapter | External agent gateway, authenticated principal/task, capability grant/filtering, revocation at actual enforcement boundary. |
| M4 application semantics | Not established | Live application adapter, document revision and conflict, truthful undo/transaction guarantees, correlated visual outcome. |
| M5 remote node prototype | Not established | Authenticated encrypted transport, enrollment, scoped delegation, revocation, partition/reconciliation, no privilege laundering. |

Security §11 conditions all claims of isolation. Credential brokerage, independent trust services, secure export, authenticated peer identities and actual resource enforcement are foundational future platform work rather than reasons to derail the trusted-local composition mission. Existing native TCP loopback and origin checks are not a substitute for those gates. No conclusion on broader deployment's security or external client repositories was made.

## 7. Recommended plan and operator decisions

1. **Immediate targeted corrections:** A01/A02 deadline policy; A04 truthful file read; A07/A08 search work and continuation; A10 Git process capture; A12 oversized history; A13 source control presentation. A06/A09 share established nonblocking patterns; keep their correction scoped and test independently. Prioritize according to operational blocker, not this table's order.
2. **Current Mission 9:** retain its narrow universal composition objective; reference existing Hierarchical §7 rather than invent a new language. Include raw exact content, no intermediate model delivery, fail-closed references, and explicit partial settlement. Do not introduce clipboard storage until evidence references need it.
3. **Evidence and retrieval:** A19 retention/coverage, project-aware authorized references and retrieval, then derived indexing and freshness. Fix context growth by preventing unnecessary reproduction/rereads, not by silently cutting data. A11 delivery delta accounting and A14/A15 NOW observability can proceed independently.
4. **Resource policy:** A03 establish explicit per-layer policy and rationale; remove unsupported arbitrary ceilings through streaming/paging and actual quotas. Real frames, memory, storage, concurrency and deadlines still require bounds. A17 shutdown must measure time not passes.
5. **Decomposition resume:** A22 use composition and one subsystem per verified tranche. Establish baseline token/time/operation counts; compare before/after rather than calling movement complete just because files exist.
6. **Security and platform readiness:** A21 and §6. Require operator decisions on trusted-local mode, initial runtime/isolation, authenticated local/remote transport, credential boundary and authorization model before claims of isolated or multi-user operation.
7. **Documentation:** A23 populate roadmap and approved requirements register; preserve historical docs intact and use explicit ADRs. Resolve the known policy tension A20 with the operator. The initial platform goals should remain visible even when current development centres on coding-agent capability parity. **A20 resolved by Mission 10** through the operator-controlled `file.allowStaleFingerprintRecovery` policy (see `docs/native-engine/Mission_10_Engine_Configuration.md` §7).

## 8. Verification limitations and proposed second pass

- This is independent static analysis of the immutable mirror, not the live working tree, current Mission 9 changes, or a build executed on Jarvis. No regression pass count is claimed. Reports of previous 368 native/145 web passes are historical operator/mission reports.
- The corpus was retrieved in full where available, but inspected by responsibility and targeted references; no exhaustive function-by-function assurance, security penetration test, external deployment configuration review, test assertion audit, or complete requirement-by-requirement trace of all historical TypeScript designs is claimed.
- The dedicated follow-up should inspect database transaction boundaries, cross-session routing/authorization, persistence and restart races, resource leaks, provider streaming/usage semantics, model-facing catalog conformance and actual test coverage against operator-approved invariants. The native spec §§17–19 and ARCHITECTURE §19 are useful acceptance checklists.
- Do not implement fixes from the report without operator scope/acceptance. No changes, commits, tags, pushes or uploads were made to the repository.

**Concluding principle:** ALICE should not limit the legitimate work by arbitrary values, smuggle security decisions into prompts, create new authorities for each capability, or misstate what is retained and what happened. Use actual operating-system, storage, protocol and policy boundaries; express work in independent, observable transitions; let the model reason instead of mechanically reproducing data.
