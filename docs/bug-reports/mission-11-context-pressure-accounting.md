# Mission 11 — Context Pressure Accounting Investigation

**Affected session:** `session-1798435201031-dfpcgd`  
**Incident cutoff examined:** WAS sequence 2067  
**Date:** 2026-12-28  
**Relationship:** Follow-up to the accepted Agent Loop delivery-stall report.

The live production session advanced beyond the accepted cutoff during the
follow-up window. Those later records were left untouched and are outside the
frozen sequence-2067 accounting below.

## Conclusion

The session exhausted Alice's estimated context admission ceiling because
incremental context maintenance retained almost every historical tool result,
did not re-optimize repeated observations, and incorrectly charged evidence and
some other non-transmitted records against the model budget.

At revision 471:

- Alice estimated 519,505 tokens of context consumption.
- The next provider request reported 362,226 prompt tokens.
- Alice's context estimate exceeded the provider report by 157,279 tokens
  (43.4%).
- 420,572 estimated tokens (81.0% of Alice's context estimate) were historical
  tool results.
- 60,244 tokens (11.6%) were committed evidence records that
  `InferenceContext::canonicalMessages()` never transmitted.
- Exact repeated file reads retained 29,502 extra estimated tokens.
- Eighteen composition parent results retained 6,487 result tokens, in addition
  to their 60,244 estimated tokens of constituent evidence.

Revision 479 retained 519,674 estimated tokens, only six tokens below the
519,680 effective admission ceiling. It omitted 25 records from the projection
for `budget_ceiling`, including eight tool results and six tool invocations.
Those omitted results were still authoritative WAS obligations.

## Requested revision accounting

`consumed_tokens` below is the persisted `context_projections` value. The
provider value is from the corresponding `assistant_response` payload for the
same outgoing inference request. The sequences were reconstructed from the
n-th committed inference outcome; for revision N, the active context covered
the WAS position immediately before that request's generated response records.

| Rev | Covered seq | Alice estimate | Provider prompt | Difference | Included items |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 425 | 226,176 | 163,555 | 62,621 (38.3%) | 314 |
| 200 | 891 | 296,225 | 209,931 | 86,294 (41.1%) | 678 |
| 300 | 1,294 | 354,286 | 259,848 | 94,438 (36.4%) | 979 |
| 400 | 1,717 | 482,343 | 331,825 | 150,518 (45.4%) | 1,297 |
| 471 | 2,021 | 519,505 | 362,226 | 157,279 (43.4%) | 1,528 |
| 479 | 2,062 | 519,674 | 362,363 | 157,311 (43.4%) | 1,535 |

The persisted Alice estimate was reproduced exactly through revision 471 by
the checked-in estimator:

- content: `ceil(byte length / 3.5)`
- payload contribution: `floor(estimate(serialized payload) / 2)`
- tool result content: committed model-facing presentation when present.

## Per-record-kind breakdown

Counts and tokens below are the included context items at each revision.

| Revision | assistant response | evidence | mission instruction | tool invocation | tool result | user message |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 99 / 2,270 | 4 / 1,650 | 0 / 0 | 105 / 5,834 | 105 / 214,804 | 1 / 1,618 |
| 200 | 199 / 4,050 | 68 / 20,713 | 0 / 0 | 205 / 11,402 | 205 / 258,442 | 1 / 1,618 |
| 300 | 299 / 5,812 | 68 / 20,713 | 1 / 195 | 305 / 17,185 | 305 / 308,763 | 1 / 1,618 |
| 400 | 399 / 7,854 | 86 / 56,288 | 3 / 585 | 404 / 23,157 | 404 / 392,841 | 1 / 1,618 |
| 471 | 470 / 9,180 | 102 / 60,244 | 5 / 975 | 475 / 26,916 | 475 / 420,572 | 1 / 1,618 |
| 479 | 475 / 9,261 | 102 / 60,244 | 5 / 975 | 477 / 27,004 | 475 / 420,572 | 1 / 1,618 |

At revision 479, 25 additional committed records were excluded:

| Kind | Excluded count | Estimated tokens |
| --- | ---: | ---: |
| tool result | 8 | 2,660 |
| evidence | 8 | 18,971 |
| tool invocation | 6 | 582 |
| assistant response | 3 | 119 |

## Internal and non-transmitted information

### Outcome events and cumulative delivery identities

Outcome events are skipped by incremental `ContextBuilder::extend()` and by
the immediate incident active context. They did not consume prompt admission
tokens.

Their `deliveredToolResultIds` arrays did, however, create substantial WAS,
transport, and history-loading cost:

- 479 committed events through sequence 2067.
- 5,661,798 bytes of event payload.
- Last pre-fix event payload: 23,088 bytes.

The immediate correction now records only newly discharged delivery
obligations in outcome evidence instead of every historically projected tool
identity.

This array had **no direct prompt-token contribution** at the affected
revision. It is nevertheless an accounting and transport defect because
identity evidence grew cumulatively.

### Thinking records

Thinking is runtime/model-output information committed in WAS but is not
rendered by `canonicalMessages()`. Incremental maintenance already skipped it
at the incident. A full reconstruction could nevertheless classify recent
thinking as an essential window item and charge it while never transmitting
it. The correction excludes non-transmitted thinking from both full and
incremental admission.

### Composition and engine evidence

The 110 committed evidence records are engine operational evidence. They
include composition constituent invocation/result correlation. They are
authoritative and remain in WAS, but `canonicalMessages()` did not transmit
them.

At revision 471, 102 of these records consumed 60,244 estimated tokens. The
immediate correction retains them in WAS, advances the covered sequence over
them, and does not account them as model input.

## Why provider prompt and Alice estimate differ

Three confirmed effects explain the difference:

1. **Admission estimate conservatism.** Alice uses 3.5 characters per token.
   Provider-reported tokenization is substantially lower for the source and
   result corpus.
2. **Non-transmitted evidence overcount.** Revision 471 charged 60,244 tokens
   that generated no canonical provider message.
3. **Different scopes.** Alice's `consumed_tokens` is a model-input projection,
   while the provider reports serialized prompt usage. The latter has its own
   tokenizer and serialization. Alice separately accounts tool definitions and
   common instructions in occupied-capacity diagnostics.

No provider prompt exceeded the provider's physical 524,288-token capacity.
The failure was Alice's conservative admission policy, amplified by false
internal accounting and lack of incremental re-optimization.

## Repeated reads, historical results, and composition

### File reads

At revision 471:

- 251 `file.read` invocations.
- 11,033 estimated tokens in read invocation metadata.
- 236,206 estimated tokens in read results.
- 28 exact repeated argument groups.
- 55 extra exact repeated calls.
- 29,502 estimated tokens retained for those extras:
  - 2,428 invocation tokens;
  - 27,074 result tokens.

The full reconstruction selector can remove superseded read invocations and
redundant result fingerprints, but incremental maintenance did not perform that
re-optimization. It only appended records until budget overflow.

### Historical tool results

At revision 471, all 475 committed historical tool results remained in the
active context, consuming 420,572 tokens. This is 81.0% of the estimated active
context.

Successful results were correct execution history, but historical context
membership did not distinguish "relevant historical information" from "an
undelivered obligation that must survive projection." The latter must remain
essential; ordinary settled history is eligible for existing compaction
policies.

### Composition

At revision 471:

- 18 `compose.execute` parent invocations consumed 2,165 tokens.
- Their parent results consumed 6,487 tokens.
- Associated composition evidence consumed part of the 60,244-token evidence
  total.

Composition evidence was internal correlation and reuse evidence, not provider
input. The parent result remained a normal model-facing delivery obligation.
Composition itself was not shown to cause duplicated execution.

## Effective capacity: 524,288 instead of 1,048,576

Two configured local endpoints report different capacities for the same model
identity:

| Endpoint | Reported model capacity |
| --- | ---: |
| Jarvis (`localhost`) | 1,048,576 |
| Skynet (`skynet`) | 524,288 |

The affected session's durable projection records consistently carry 524,288.
That exact value came from the 524,288-capable endpoint's model discovery. It
was not produced by Alice halving a 1,048,576 value.

A secondary defect made the source ambiguous: discovered capacity was keyed
only by `model.id`, so endpoints that use the same model string could overwrite
or substitute each other's capacity. The immediate correction scopes model
capacity by provider identity plus model identity. The old one-argument API is
retained for tests/callers that establish an explicit model-only capacity.

No durable session record in this incident identifies the selected provider,
so the evidence proves the exact discovered capacity value but cannot prove the
operator's historical endpoint selection from WAS alone.

## Corrected candidate assessment for this session

A static reproduction of the corrected existing selector, with all model
non-input record kinds removed and the nine incident delivery identities
protected as essential invocation/result pairs, produces:

- 1,165 included items.
- 428,084 estimated tokens.
- 91,596 tokens below the 519,680 ceiling.
- All nine unresolved delivery identities retained as model-valid
  invocation/result relationships.
- 294 ordinary historical records excluded through existing
  `redundant_tool_result` and `superseded_file_read` policies.

This confirms that the existing candidate infrastructure can produce a valid
smaller context for the accepted incident state once delivery obligations are
declared essential and non-transmitted evidence is removed from admission.
It does not demonstrate a provider execution against the production session;
the protected recovery path is verified by a purpose-specific real
AgentLoop/provider fixture regression.

## Compliance-audit implications

The architectural audit's A11 finding correctly states that cumulative
delivery-ID arrays are WAS/storage/transport overhead, not model prompt
content. A19 correctly states that evidence reuse/indexing remain incomplete.

This investigation adds that engine `evidence` records were also charged to
context admission although the canonical projection omitted them. The
immediate correction removes that false accounting; it does not claim that the
evidence range/search/reuse design is implemented.

## Verification

Purpose-specific regressions cover:

- internal events/evidence not consuming context admission;
- provider-plus-model capacity scoping;
- a context-excluded eligible result blocking inference;
- a delivery-protected candidate recovering the result;
- one obligation per `deliveredToolResultIds` settlement;
- durable withholding and no identical failed reconstruction retry.
