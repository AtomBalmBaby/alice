#ifndef ALICE_ENGINE_SESSION_CONTEXT_H
#define ALICE_ENGINE_SESSION_CONTEXT_H

//
// Inference context management for the Alice native engine (Mission 10,
// §§3–6).
//
// The inference context is a disposable working projection of persistent
// session information; it is not the authoritative storage of that
// information. This module constructs model-facing projections from the
// authoritative session records, enforces routine budget limits, maintains an
// active context and an independently constructed candidate context, and
// evaluates economic automatic compaction. Context construction is independent
// of provider serialization, model tool syntax, dashboard presentation,
// physical storage details and the current inference execution state. No
// second authoritative conversation-history store exists, and reconstruction
// never deletes or overwrites authoritative historical records.
//
// Budget enforcement is normal operation, not exceptional recovery. Where
// exact token counting is unavailable, estimates are identified as estimates
// and a conservative margin is used. The operator's configured budget controls
// reconstruction behaviour; it does not change the provider's physical limit.
//
// Automatic compaction is proactive optimization distinct from routine budget
// enforcement: whether replacing the active context is economically
// advantageous before reaching starvation. No knowledge of provider cache
// behaviour that is not actually available is claimed, and no mandatory
// model-generated summarization or reranker dependency exists.
//

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "alice/engine/change_notification.h"
#include "alice/engine/inference_provider.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"

namespace alice::engine::configuration
{
// The existing configuration store. Forward-declared here; its full definition
// is used only where capacity establishment resolves configuration.
class ConfigurationStore;
}


namespace alice::engine::context
{

// ---------------------------------------------------------------------------
// Budget representation. The five quantities are kept distinct.
// ---------------------------------------------------------------------------

struct ContextBudget
{
    // Provider/model physical capacity, when established. Absence is absence.
    std::optional<std::int64_t> capacityTokens;

    // Operator-configured context budget. It controls reconstruction behaviour;
    // it does not change the provider's actual physical context limit.
    std::int64_t configuredBudgetTokens = 0;

    // Reserved generation budget kept free for the response.
    std::int64_t generationReserveTokens = 4096;

    // Conservative margin applied because counting is estimated.
    std::int64_t estimateMarginTokens = 512;

    // The effective input ceiling: the lesser of the configured budget and the
    // known capacity, minus the generation reserve and the estimation margin.
    // Zero means nothing was established and no enforcement is possible; that
    // is reported, never silently accommodated.
    std::int64_t effectiveInputCeiling() const;

    // The request overhead the projection does not carry: model-facing tool
    // definitions and the common instruction the request encodes beside the
    // selected content. Zero when none was estimated.
    std::int64_t requestOverheadTokens = 0;

    // The provider calibration scale applied to the estimate when calibration
    // is established: measured prompt tokens over estimated prompt tokens.
    // Zero when no calibration stands.
    double admissionCalibrationScale = 0.0;

    // The ceiling selected content may reach: the admission ceiling less the
    // request overhead, divided by the calibration scale when calibration is
    // established, so projected consumption — content plus overhead, calibrated
    // — stays within the admission ceiling. This is the quantity the
    // construction's fit enforcement applies; the admission ceiling itself is
    // reported separately and never conflated with it.
    std::int64_t effectiveContentCeiling() const;
};

// ---------------------------------------------------------------------------
// Token estimation. Exact token counting is not available in the engine; this
// is an explicitly identified estimate with a conservative ratio, never a
// measured count.
// ---------------------------------------------------------------------------

struct TokenEstimator
{
    // Approximate characters per token used by the conservative estimate.
    static constexpr double charactersPerToken = 3.5;

    // Whether consumption figures are estimates rather than measurements.
    static constexpr bool countingIsEstimate = true;

    static std::int64_t estimate(const std::string& text);
};

// ---------------------------------------------------------------------------
// Context items and provenance. The origin of included information is tracked
// so the context manager can explain what has been included, excluded or
// replaced. Excluded information remains accessible through the database.
// ---------------------------------------------------------------------------

enum class ItemOrigin
{
    Included,
    Excluded
};

struct ContextItem
{
    std::string recordId;
    std::int64_t seq = 0;
    std::string kind;
    std::string role;
    std::string requestId;
    std::string parentId;
    std::string content;
    std::string payload;
    // The intended operation the model stated for a committed tool invocation,
    // carried as committed information. Empty when the record states none: a
    // missing purpose is never fabricated and never affects selection.
    std::string purpose;
    // Canonical source identity facts for a source-acquisition item. They are
    // established from the invocation's own committed arguments and the
    // correlated result's own reported facts; none is invented, and authoritative
    // WAS records are never modified by any of this.
    std::string sourcePath;
    // The actually retained source range, 1-based inclusive. False when the
    // acquisition states no range: a whole-source read. Absence is absence and
    // is never inferred as a range.
    bool sourceRangeEstablished = false;
    std::int64_t sourceRangeStartLine = 0;
    std::int64_t sourceRangeEndLine = 0;
    // The observed original source fingerprint exactly as the acquisition
    // reported it. Empty when none was reported; a replacement fingerprint is
    // never disclosed here.
    std::string sourceFingerprint;


    std::int64_t estimatedTokens = 0;

    ItemOrigin origin = ItemOrigin::Included;

    // Why and under which category the information was excluded. Empty for
    // included information.
    std::string exclusionCategory;
    std::string exclusionReason;
};

// Deterministic selection policy. Practical filtering precedes any elaborate
// ranking; no ranking algorithm is introduced before a demonstrated need.
struct ContextSelectionPolicy
{
    // The most recent this-many records are always retained as relevant recent
    // interaction.
    std::int64_t recentInteractionRecords = 12;

    bool excludeSupersededFileReads = true;
    bool excludeRedundantToolResults = true;
    bool excludeRepeatedDirectoryListings = true;
    bool excludeObsoleteDiagnostics = true;
    bool excludeSettledHistoricalReasoning = true;
    bool excludeHistoricalSourceSnapshots = true;
    bool excludeConsolidatedSourceRanges = true;

    // --- Configurable source retention modes (mutually exclusive) ------------
    //
    // retain-historical:
    //   Retain every historical source acquisition exactly as committed and
    //   apply no supersession exclusion. Every retained historical acquisition
    //   is labelled historical; none is ever presented as current source.
    // retain-oldest:
    //   Retain the oldest acquisition of each canonical source identity and
    //   exclude a later acquisition whose retained range overlaps it. The
    //   retained oldest snapshot may describe an older source version, so it is
    //   labelled historical and never presented as current.
    // consolidate-overlapping:
    //   Retain the smallest set of retained ranges whose union covers the same
    //   source lines: an acquisition whose retained range is fully covered by
    //   another retained acquisition of the same canonical identity is excluded
    //   without duplicate bytes. This is the design-sanctioned consolidation
    //   mechanism; the originals remain unchanged.
    // replace-superseded:
    //   Retain only acquisitions observing the latest observed source version of
    //   a canonical identity and exclude earlier-version acquisitions as
    //   historical snapshots. It never resolves the current source itself:
    //   source resolution remains an explicit, authorized model request.
    // replace-fresh:
    //   Genuinely distinct from every historical exclusion strategy: it does not
    //   re-select among committed acquisitions — it acquires each eligible source
    //   file fresh through the existing file.read capability, commits that fresh
    //   acquisition to WAS with its current fingerprint, and replaces the
    //   historical source acquisitions in the candidate with that fresh evidence.
    //   Historical observations explicitly required by the mission are preserved,
    //   all history remains available in WAS, the active projection is untouched
    //   until promotion, and an established fresh acquisition is reused while its
    //   fingerprint remains current. No summarization, no inference, no history
    //   deletion, and no secondary filesystem reader beside the capability.
    std::string sourceRetentionMode = "consolidate-overlapping";

    // Promotion pressure: the utilization percentage of the effective ceiling at
    // which replacing the active context counts as budget pressure, and the
    // recent-promotion bound beyond which a small benefit does not justify
    // invalidating caches again. Exposed through alice.json rather than fixed.
    std::int64_t promotionPressurePercent = 90;
    std::int64_t promotionChurnBound = 3;

    bool validate(std::string& message) const;
    // True when the named mode is one of the established modes.
    static bool knownRetentionMode(const std::string& mode);
    // A stable identity of this policy, for operator presentation, comparison and
    // truthful reporting of which policy a projection was actually constructed
    // under. It states the configured policy exactly and never a default that was
    // not applied.
    std::string identity() const;
};

// An explicit, actionable failure: essential information that cannot fit the
// effective budget is reported, never silently exceeded.
struct ContextBuildFailure
{
    bool essentialInformationCannotFit = false;
    std::string message;

    bool occurred() const { return essentialInformationCannotFit || !message.empty(); }
};
// ---------------------------------------------------------------------------
// Measured construction cost, with its phases kept separate.
//
// scheduleMs: submission admission delay, from the construction request to
//   admission of the authoritative-source retrieval.
// retrievalMs: the authoritative database retrieval itself.
// buildMs: deterministic projection construction over the retrieved records.
// persistenceMs: projection-summary persistence observation.
// totalMs: the whole construction execution.
//
// Each phase is measured or reported as unmeasured. A phase that did not occur
// stays zero and is never estimated in its place, and no phase is conflated with
// another. compactionMs is the total of the phases compaction economics charges
// for; scheduling delay is reported separately and never folded into it.
// ---------------------------------------------------------------------------
struct ConstructionCost
{
    bool scheduleMeasured = false;
    std::int64_t scheduleMs = 0;
    bool retrievalMeasured = false;
    std::int64_t retrievalMs = 0;
    bool buildMeasured = false;
    std::int64_t buildMs = 0;
    bool persistenceMeasured = false;
    std::int64_t persistenceMs = 0;
    bool totalMeasured = false;
    std::int64_t totalMs = 0;
    std::int64_t compactionMs() const { return retrievalMs + buildMs + persistenceMs; }
};

// ---------------------------------------------------------------------------
// Per-strategy exclusion accounting: what one strategy actually excluded and
// the estimated tokens it saved. Savings are estimates, never measured, and are
// reported per strategy so a combination cannot double-count them.
// ---------------------------------------------------------------------------
struct ExclusionStatistics
{
    std::string strategy;
    bool applied = false;
    std::int64_t excludedRecords = 0;
    std::int64_t excludedEstimatedTokens = 0;
};

// The context object: one model-facing projection of session information.
// ---------------------------------------------------------------------------

class InferenceContext
{
public:
    InferenceContext() = default;

    const std::string& sessionId() const { return sessionId_; }
    std::int64_t revision() const { return revision_; }
    void setRevision(std::int64_t revision) { revision_ = revision; }

    // The greatest authoritative record sequence this projection incorporates.
    // Incremental maintenance appends records beyond it without reconstructing
    // the entire context on every inference request.
    std::int64_t coveredSeq() const { return coveredSeq_; }
    void setCoveredSeq(std::int64_t seq) { coveredSeq_ = seq; }

    const std::string& kind() const { return kind_; }
    void setKind(const std::string& kind) { kind_ = kind; }

    const std::string& handoffId() const { return handoffId_; }
    void setHandoffId(const std::string& handoffId) { handoffId_ = handoffId; }

    const std::vector<ContextItem>& items() const { return items_; }
    const std::vector<ContextItem>& excluded() const { return excluded_; }

    std::int64_t consumedEstimatedTokens() const { return consumedEstimatedTokens_; }
    void setConsumedEstimatedTokens(std::int64_t tokens) { consumedEstimatedTokens_ = tokens; }

    bool tokenEstimated() const { return tokenEstimated_; }
    void setTokenEstimated(bool estimated) { tokenEstimated_ = estimated; }

    const std::vector<std::string>& excludedCategories() const { return excludedCategories_; }
    void setExcludedCategories(std::vector<std::string> categories)
    {
        excludedCategories_ = std::move(categories);
    }
    // Per-strategy exclusion accounting of this projection: what each strategy
    // actually excluded and the estimated tokens it saved.
    const std::vector<ExclusionStatistics>& exclusionStatistics() const { return exclusionStatistics_; }
    void setExclusionStatistics(std::vector<ExclusionStatistics> statistics)
    {
        exclusionStatistics_ = std::move(statistics);
    }

    std::int64_t constructionMs() const { return constructionMs_; }
    void setConstructionMs(std::int64_t ms) { constructionMs_ = ms; }
    // The selection policy identity this projection was actually constructed
    // under. It states the configured policy exactly; it is never a policy that
    // was assumed rather than applied.
    const std::string& policyIdentity() const { return policyIdentity_; }
    void setPolicyIdentity(const std::string& identity) { policyIdentity_ = identity; }

    // The measured construction cost of this projection, with its phases kept
    // separate. Absence of a measurement stays absence and is never estimated.
    const ConstructionCost& constructionCost() const { return constructionCost_; }
    void setConstructionCost(const ConstructionCost& cost) { constructionCost_ = cost; }

    const ContextBudget& budget() const { return budget_; }
    void setBudget(const ContextBudget& budget) { budget_ = budget; }

    std::chrono::system_clock::time_point builtAt() const { return builtAt_; }
    void setBuiltAt(std::chrono::system_clock::time_point builtAt) { builtAt_ = builtAt; }

    // The projection lineage: established by a full construction and kept by
    // incremental (append-only) extension. Two projections of one lineage
    // share their provider-facing prefix, so a provider measurement of an
    // earlier revision anchors the accounting of a later one.
    const std::string& lineage() const { return lineage_; }
    void setLineage(const std::string& lineage) { lineage_ = lineage; }

    // The canonical projection for provider adapters. Provider adapters remain
    // responsible for converting this into the representation their model
    // understands; nothing here names a provider or a tool syntax.
    std::vector<inference::CanonicalMessage> canonicalMessages() const;

    // The remaining headroom under this context's budget.
    std::int64_t remainingHeadroom() const;

private:
    friend class ContextBuilder;

    std::string sessionId_;
    std::int64_t revision_ = 0;
    std::int64_t coveredSeq_ = 0;
    std::string kind_;
    std::string handoffId_;

    std::vector<ContextItem> items_;
    std::vector<ContextItem> excluded_;

    std::int64_t consumedEstimatedTokens_ = 0;
    bool tokenEstimated_ = TokenEstimator::countingIsEstimate;

    std::vector<std::string> excludedCategories_;
    std::vector<ExclusionStatistics> exclusionStatistics_;
    std::int64_t constructionMs_ = 0;
    std::string policyIdentity_;
    ConstructionCost constructionCost_;

    ContextBudget budget_;
    std::chrono::system_clock::time_point builtAt_{};
    std::string lineage_;
};

// The provider-facing rendering of one context item, shared by
// canonicalMessages() and the token estimator. Absent for an item that is not
// transmitted to the provider.
std::optional<inference::CanonicalMessage> canonicalMessageFor(const ContextItem& item);

// The estimate of one item from its provider-facing rendering.
std::int64_t estimateProviderFacingTokens(const ContextItem& item);

// ---------------------------------------------------------------------------
// Deterministic context construction over authoritative records.
// ---------------------------------------------------------------------------

struct ContextBuildResult
{
    bool succeeded = false;
    std::string message;
    ContextBuildFailure failure;
    // Per-strategy exclusion accounting of this construction: what each strategy
    // actually excluded and the estimated tokens it saved.
    std::vector<ExclusionStatistics> exclusionStatistics;
    InferenceContext context;
};

class ContextBuilder
{
public:
    // Construct one context projection from authoritative records, session
    // TODOs and the latest handoff. Multiple independent contexts of the same
    // session can be constructed. Handoff-rooted construction places the
    // handoff report, required instructions, unresolved work, selected history
    // and current direction into the replacement context.
    static ContextBuildResult build(const std::string& sessionId,
                                    const std::vector<session::SessionRecord>& records,
                                    const std::vector<session::TodoRecord>& todos,
                                    const std::vector<session::HandoffRecord>& handoffs,
                                    const ContextSelectionPolicy& policy,
                                    const ContextBudget& budget,
                                    bool handoffRooted, const std::string& handoffId,
                                    const std::unordered_set<std::string>&
                                        requiredDeliveryIds = {});

    // Incremental maintenance of an existing projection: append authoritative
    // records committed after the projection's covered sequence. Stable message
    // ordering and the existing prefix are preserved for provider cache
    // retention; the essential latest direction must fit, and overflow ordinary
    // information is excluded with its category, never silently dropped.
    //
    // The same exclusion policies a full construction applies are applied to the
    // appended records, so the active context does not accumulate known-redundant
    // records that a rebuild would exclude. Excluding an appended record never
    // alters the existing provider-facing prefix, so cache retention is preserved.
    // An appended tool invocation and its correlated result are excluded together:
    // an invocation already emitted in the retained prefix cannot be withdrawn
    // without changing that prefix, so a result whose invocation is already
    // retained is retained with it and correlation integrity is never broken.
    static ContextBuildResult extend(const std::string& sessionId,
                                     const InferenceContext& active,
                                     const std::vector<session::SessionRecord>& newRecords,
                                     const ContextBudget& budget,
                                      const std::unordered_set<std::string>&
                                          requiredDeliveryIds = {},
                                      const ContextSelectionPolicy& policy =
                                          ContextSelectionPolicy());
};

// ---------------------------------------------------------------------------
// Economic automatic compaction evaluation.
// ---------------------------------------------------------------------------

struct CompactionFactor
{
    std::string name;
    std::string value;

    // Measured information the provider actually reported, versus an estimate
    // or a fixture value. The distinction is carried in the contract itself.
    bool measured = false;
};

struct CompactionInputs
{
    std::int64_t activeConsumedTokens = 0;
    bool activeMeasured = false;

    // Projected per-interaction growth, when estimable.
    std::optional<std::int64_t> growthPerInteractionTokens;
    bool growthEstimated = true;

    std::int64_t candidateConsumedTokens = 0;
    bool candidateMeasured = false;

    // Prefill throughput, measurable only when the provider reported it.
    std::optional<std::int64_t> prefillTokensPerSecond;
    bool prefillMeasured = false;

    // Provider-reported prefix cache reuse, when actually reported. Absent
    // cache behaviour is never claimed.
    std::optional<std::int64_t> measuredCacheReuseTokens;

    std::optional<std::int64_t> expectedRemainingInteractions;
    bool remainingEstimated = true;

    std::int64_t effectiveCeiling = 0;
    std::int64_t generationReserve = 0;

    // Cost of constructing or promoting the candidate.
    std::int64_t candidateConstructionCostMs = 0;
    bool constructionCostMeasured = false;

    // Recent promotion count, so repeated promotion that would invalidate
    // useful inference caches is avoided.
    std::int64_t recentPromotionCount = 0;
    // The configured promotion pressure and churn bound this evaluation applies.
    // Absence of a configured value leaves the documented default standing.
    std::int64_t promotionPressurePercent = 90;
    std::int64_t promotionChurnBound = 3;
};

struct CompactionDecision
{
    bool promote = false;
    std::string reasoning;
    std::vector<CompactionFactor> factors;
};

class CompactionEvaluator
{
public:
    // Recent promotions beyond which a small benefit does not justify
    // invalidating caches again.
    static constexpr std::int64_t promotionChurnBound = 3;

    static CompactionDecision evaluate(const CompactionInputs& inputs);
};

// ---------------------------------------------------------------------------
// The inference boundary probe. Promotion occurs only at a safe inference
// request boundary: an in-flight inference request keeps its original context.
// ---------------------------------------------------------------------------

class InferenceBoundaryProbe
{
public:
    virtual ~InferenceBoundaryProbe() = default;

    // True when no inference request for this session is in flight, so its
    // submitted context is not mutated underneath an active request.
    virtual bool requestBoundarySafe(const std::string& sessionId) const = 0;
};

// ---------------------------------------------------------------------------
// The engine-owned fresh source acquisition boundary.
//
// One whole-file acquisition of one canonical source, with its current
// fingerprint and truthful completeness. Production binds this boundary to the
// existing file.read capability — its own bounded read path — so no secondary
// filesystem reader exists beside it. An acquisition that cannot be made is
// reported truthfully; nothing is invented about it.
// ---------------------------------------------------------------------------

class FreshSourceAcquirer
{
public:
    virtual ~FreshSourceAcquirer() = default;

    struct Result
    {
        std::string content;
        std::string fingerprint;
        std::int64_t totalLines = 0;
        bool complete = false;
    };

    // Acquire one source file whole: its content, current fingerprint and
    // completeness. A refusal is reported with its real reason.
    virtual bool acquire(const std::string& path, Result& result, std::string& message) = 0;
};

// One established fresh acquisition of one canonical source, committed to WAS.
struct FreshSourceAcquisition
{
    std::string path;
    std::string fingerprint;
    std::string invocationId;
    std::string resultId;
    std::int64_t seq = 0;
};

// ---------------------------------------------------------------------------
// Truthful context accounting. Measured values, estimates and unavailable
// information are distinguished; model-facing tool definitions and the common
// instruction are included when the catalog is available.
// ---------------------------------------------------------------------------

struct ContextCategoryAccounting
{
    std::string category;
    std::int64_t tokens = 0;
    std::int64_t records = 0;
    // Share of the occupied total, supplied by the engine; the presentation
    // never recomputes composition itself.
    double percentage = 0.0;
};

struct ContextAccounting
{
    // Provider/model physical capacity, established through the existing
    // configuration and discovery mechanisms. Absence stays absence.
    bool capacityEstablished = false;
    std::int64_t capacityTokens = 0;

    // Occupied tokens: the projection's items plus the model-facing tool
    // definitions and common instruction when those are reported.
    std::int64_t occupiedTokens = 0;
    std::int64_t contextTokens = 0;
    std::int64_t toolDefinitionTokens = 0;
    std::int64_t commonInstructionTokens = 0;
    bool toolDefinitionsReported = false;
    bool commonInstructionsReported = false;

    std::int64_t generationReserveTokens = 0;
    std::int64_t estimateMarginTokens = 0;

    // Remaining available capacity under the established capacity. A false
    // capacityEstablished reports that nothing was established.
    std::int64_t remainingCapacityTokens = 0;

    // The effective admission budget: the ceiling information may actually reach.
    // It is distinct from the occupied tokens and from the provider's physical
    // context capacity, and the three are never conflated. Zero reports that
    // nothing was established, so no enforcement is possible.
    std::int64_t effectiveAdmissionTokens = 0;

    bool countingIsEstimate = TokenEstimator::countingIsEstimate;

    std::vector<ContextCategoryAccounting> categories;
    // Per-strategy exclusion accounting for this projection: what each strategy
    // actually excluded and the estimated tokens it saved. Reported separately so
    // a combination of strategies cannot double-count its savings.
    std::vector<ExclusionStatistics> exclusions;
    // The selection policy identity this projection was constructed under.
    std::string policyIdentity;

    // Provider-measured anchoring. The provider-reported prompt tokens of the
    // last completed request are authoritative for that request's projection.
    // When this projection is an append-only extension of the measured one
    // (same lineage), the same provider and model, projectedTokens is the
    // measurement plus the calibrated estimated growth since; otherwise the
    // accounting is estimate-only.
    //   basis: "measured", "measured+estimated" or "estimated".
    std::string basis = "estimated";
    bool measurementAvailable = false;
    bool measurementApplies = false;
    std::int64_t measuredPromptTokens = 0;
    std::int64_t measuredCachedTokens = -1;
    std::int64_t measuredContextRevision = 0;
    std::string measuredRequestId;
    // The provider/model selection identity the measured request was arranged
    // with. Empty when the measurement carries no recorded selection identity.
    std::string measuredProvider;
    std::string measuredModel;
    // The engine's own estimate of that same request's prompt, for comparison.
    std::int64_t estimatedAtMeasurementTokens = 0;
    std::int64_t estimatedDeltaTokens = 0;
    std::int64_t projectedTokens = 0;

    // Provider-calibrated presentation. When a provider measurement of the
    // same provider and model anchors this projection, the displayed occupancy
    // and the category breakdown are proportionally normalized to the measured
    // prompt tokens: scale = measuredPromptTokens / estimatedPromptTokens.
    // The raw estimates above are preserved for diagnostics; the calibrated
    // category counts are estimates of the distribution and are never claimed
    // as individually measured token counts. Calibration is invalidated when
    // the provider, model or other relevant tokenization assumptions change.
    bool calibrationEstablished = false;
    double calibrationScale = 0.0;
    std::string calibrationProvider;
    std::string calibrationModel;
    std::int64_t calibratedDeltaTokens = 0;
    std::vector<ContextCategoryAccounting> calibratedCategories;
};

// One provider-reported measurement, correlated to the request and the
// context revision and lineage it carried.
struct MeasuredRequestUsage
{
    std::string requestId;
    std::string lineage;
    // The provider/model selection identity the request was arranged with.
    // Empty when the request carried no resolved selection identity: an
    // unknown identity cannot confirm the same tokenization regime and never
    // calibrates a projection.
    std::string provider;
    std::string model;
    std::int64_t contextRevision = 0;
    std::int64_t promptTokens = 0;
    std::int64_t cachedTokens = -1;
    // The engine's estimates at arrangement: the context items alone and the
    // whole prompt (items, tool definitions and common instruction).
    std::int64_t estimatedContextTokens = 0;
    std::int64_t estimatedPromptTokens = 0;
};

// Automatic candidate evaluation policy (alice.json context.candidateEvaluation).
struct CandidateEvaluationPolicy
{
    bool enabled = true;
    std::int64_t evaluationThresholdPercent = 60;
};

// The automatic candidate evaluation state reported for one session.
struct CandidateEvaluationState
{
    // disabled, awaiting-context, awaiting-capacity, below-threshold,
    // evaluating, evaluated, failed
    std::string state = "awaiting-context";
    std::int64_t thresholdPercent = 0;
    double utilizationPercent = 0.0;
    std::int64_t activeRevision = 0;
    std::int64_t evaluationCount = 0;
    std::int64_t inputSeq = 0;
    // The candidate revision this evaluation actually rests on. Zero when the
    // evaluation rests on no candidate: a decision never stands against a
    // candidate revision it was not evaluated against.
    std::int64_t evaluatedCandidateRevision = 0;
    std::string reason;
};

// ---------------------------------------------------------------------------
// The context manager: active and candidate contexts, revision tracking,
// stale detection, promotion and economic evaluation.
// ---------------------------------------------------------------------------

// Where a constructed projection actually lands. The persisted projection
// description carries this truthful placement, never an assumed one.
enum class ConstructionPlacement
{
    // The projection becomes the independently constructed candidate.
    Candidate,

    // The projection replaces the active context at a safe inference boundary.
    Promote,

    // Incremental maintenance: the projection replaces the active context with
    // an appended revision. Each outgoing request carries an immutable revision.
    Active
};

struct SessionContextState
{
    std::shared_ptr<InferenceContext> active;
    std::shared_ptr<InferenceContext> candidate;

    // The candidate was built before information committed since its
    // construction, so required intervening information is not incorporated.
    bool candidateStale = false;
    // The monotonic count of times this session's candidate became stale. Each
    // transition into staleness is one re-arm of automatic evaluation: a
    // construction that makes the candidate fresh does not re-arm it, so a
    // construction cycle never oscillates into repeated evaluation.
    std::int64_t candidateStalenessEpoch = 0;

    std::int64_t candidateBuiltAtMs = 0;

    CompactionDecision lastDecision;
    bool hasLastDecision = false;

    std::int64_t promotionCount = 0;
    std::int64_t rebuildCount = 0;
    std::int64_t exclusionActivityCount = 0;

    // The most recent explicit construction failure, reported truthfully.
    std::string lastConstructionFailure;

    // The most recent projection persistence failure, reported truthfully. The
    // persisted summary row describes a projection; it is never a complete
    // projection and never authoritative history.
    std::string lastProjectionFailure;

    // Revisions are issued monotonically per session, so an active
    // reconciliation and a candidate never share a revision.
    std::int64_t lastIssuedRevision = 0;

    CandidateEvaluationState candidateEvaluation;

    // The provider/model selection the session's agent loop currently uses.
    // Calibration validity is decided against it: a changed selection
    // invalidates the calibration of an earlier measurement.
    std::string selectedProvider;
    std::string selectedModel;

    bool hasMeasurement = false;
    MeasuredRequestUsage lastMeasurement;
};

namespace contextMgr
{

// Implementation-specific states of the context manager.
enum State : StateValue
{
    // Register interest in committed changes, then observe indications. A
    // notification says information changed; the manager retrieves the
    // authoritative records itself. Returns promptly while idle.
    OBSERVE = 0x0100,

    // Report and settle.
    SHUTDOWN = 0x0101
};

}

class ContextManager final : public StateMachine
{
public:
    static constexpr std::size_t defaultNotificationBatch = 32;

    ContextManager(StateMachineList& machines,
                   notifications::ChangeDispatcher* changeDispatcher,
                   std::string scopeName,
                   session::SessionReadinessStore& storeReadiness,
                   session::NowTracker* nowTracker,
                   InferenceBoundaryProbe* boundaryProbe,
                   ContextSelectionPolicy policy,
                   protocol::CapabilityRegistry* capabilityRegistry = nullptr,
                   configuration::ConfigurationStore* configurationStore = nullptr);

    ~ContextManager() override;

    ContextManager(const ContextManager&) = delete;
    ContextManager& operator=(const ContextManager&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    // The store this manager's constructions retrieve authoritative sources
    // through. Null when none is established.
        std::shared_ptr<session::SessionStore> store() const;

// The selection policy this manager's constructions apply.
ContextSelectionPolicy policyForConstruction() const;
    // Sets the selection policy every later construction applies. It is engine-owned
    // configuration; the browser is a control and presentation surface only.
    void setSelectionPolicy(const ContextSelectionPolicy& policy);

    // The experimental candidate selection policy of one session. It applies only
    // to that session's independently constructed candidates, never to the active
    // projection, and never to another session's candidate: changing an
    // experimental candidate setting does not alter the active projection, does
    // not implicitly promote a candidate, and reaches only the intended session.
    // Absence of an experimental policy leaves the configured policy standing,
    // which is stated rather than invented.
    void setCandidateSelectionPolicy(const std::string& sessionId,
                                     const ContextSelectionPolicy& policy);
    ContextSelectionPolicy candidateSelectionPolicy(const std::string& sessionId) const;
    bool candidateSelectionPolicyEstablished(const std::string& sessionId) const;

    // The policy a candidate construction of one session actually applies: the
    // established experimental policy, or the configured policy when none is
    // established.
    ContextSelectionPolicy policyForCandidateConstruction(const std::string& sessionId) const;

    // --- Policy-driven candidate recalculation ---------------------------------

    // The outcome of requesting candidate recalculation under the session's
    // current policy. Recalculation constructs a candidate only: the active
    // projection is untouched and no promotion is performed.
    enum class PolicyRecalculation
    {
        // A candidate construction was requested now.
        Requested,

        // A candidate construction for this session is already in progress: the
        // newest requested policy is retained and evaluated when that
        // construction settles. An operator change is never silently discarded.
        Retained,

        // The recalculation could not be requested at all: the backing store is
        // not ready. The refusal is reported, never silently accommodated.
        Refused
    };

    PolicyRecalculation requestPolicyRecalculation(const std::string& sessionId,
                                                  const ContextBudget& budget);

    // Whether a policy recalculation is retained for this session, awaiting the
    // settlement of its in-progress construction.
    bool policyRecalculationRetained(const std::string& sessionId) const;

    // Re-evaluates the candidate decision against the newly constructed
    // candidate: a rebuilt candidate never leaves a stale promotion decision
    // standing. Called when a construction lands a candidate; the evaluation
    // is recorded engine-side and promotion remains a separate decision.
    void reevaluateCandidateAfterConstruction(const std::string& sessionId);

    // --- On-demand operations, callable from any context -------------------

    // Construct a candidate (or the active context when promote is true) for
    // one session. The construction is submitted through the existing scope
    // boundary and progressed by an independent execution; it never pauses
    // otherwise productive engine activity.
    bool requestConstruction(const std::string& sessionId,
                             const ContextBudget& budget, bool promote,
                             protocol::InvocationEmitter* emitter,
                             std::string correlationId,
                             std::string handoffId = std::string());

    // The established provider/model context capacity for one session, through
    // the existing configuration and discovery mechanisms. Absence stays
    // absence; it is never fabricated.
    void establishCapacity(const std::string& sessionId, std::int64_t capacityTokens);

    std::optional<std::int64_t> establishedCapacity(const std::string& sessionId) const;

    // A discovered model's reported context capacity, keyed by model identity.
    void establishModelCapacity(const std::string& modelId, std::int64_t capacityTokens);
    void establishModelCapacity(const std::string& providerId,
                                const std::string& modelId,
                                std::int64_t capacityTokens);

    // The budget this manager's constructions apply for one session: the
    // caller's budget with the established capacity resolved when the caller
    // names none.
    ContextBudget budgetFor(const std::string& sessionId, const std::string& model) const;
    ContextBudget budgetFor(const std::string& sessionId,
                            const std::string& provider,
                            const std::string& model) const;

    // Incremental reconciliation of the active context with authoritative
    // records committed after its covered sequence. Returns false when no
    // active context exists or a construction for this session is already in
    // progress, so committed changes never cause indiscriminate continuous
    // reconstruction.
    bool requestReconciliation(const std::string& sessionId, const ContextBudget& budget,
                               protocol::InvocationEmitter* emitter,
                               std::string correlationId);

    // Delivery identities that the Agent Loop has not yet discharged. Context
    // construction protects both the invocation and result relationship; it
    // does not create a second delivery authority.
    void requireDeliveryResults(const std::string& sessionId,
                                const std::vector<std::string>& invocationIds);

    // Records that model input was committed for one session up to a sequence.
    // This is the loop's own authoritative observation of model input: a candidate
    // is marked stale only when it does not incorporate that sequence. It is
    // independent of notification delivery, so it still works when indications are
    // lost; the dispatcher's refresh report then marks staleness conservatively.
    void noteModelInputCommitted(const std::string& sessionId, std::int64_t seq);

    // Whether an indication's declared record kind is model-facing information.
    // Thinking, evidence records and outcome events are never transmitted to the
    // provider, so their commits cannot make a candidate wrong and do not
    // invalidate it. Task records are declared with a model-input kind, so
    // TODO-driven invalidation runs through the committed-change indication itself
    // rather than through a separate API standing in for functionality.

    // Whether a context construction for this session is already in progress.
    bool constructionPending(const std::string& sessionId) const;

    // The token of this session's in-progress construction guard, or zero when
    // none is in progress. Guard-ownership observation only.
    std::uint64_t pendingConstructionToken(const std::string& sessionId) const;

    // Truthful accounting for one projection of this session, including
    // model-facing tool definitions and the common instruction when the
    // catalog is available. Estimates are identified as estimates;
    // unavailable information is reported as unavailable.
    ContextAccounting accounting(const std::string& sessionId, bool candidate) const;

    // The active and candidate projections, when they exist.
    std::shared_ptr<InferenceContext> activeContext(const std::string& sessionId) const;
    std::shared_ptr<InferenceContext> candidateContext(const std::string& sessionId) const;

    // Promote the candidate at a safe inference request boundary after
    // establishing that required information committed since its construction
    // has been incorporated. Returns false with a report when promotion is not
    // safe, the candidate is stale, or it does not fit.
    bool promoteCandidate(const std::string& sessionId, std::string& message);

    // Evaluate whether replacing the active context is economically
    // advantageous. The inputs and reasoning are exposed; estimates are
    // distinguished from measured information.
    CompactionDecision evaluateCompaction(const std::string& sessionId);

    const SessionContextState* sessionState(const std::string& sessionId) const;

    // --- Automatic candidate evaluation --------------------------------------
    void setCandidateEvaluationPolicy(const CandidateEvaluationPolicy& policy);
    CandidateEvaluationPolicy candidateEvaluationPolicy() const;
    void recordCandidateEvaluation(const std::string& sessionId,
                                   const CandidateEvaluationState& evaluation);
    CandidateEvaluationState candidateEvaluation(const std::string& sessionId) const;

    // --- Provider-measured accounting ----------------------------------------
    // The provider-reported usage of a completed request, correlated to the
    // context revision and lineage that request carried.
    void recordMeasuredUsage(const std::string& sessionId, const MeasuredRequestUsage& usage);

    // The provider/model selection the session's agent loop currently uses,
    // noted by the loop. Calibration validity is decided against it.
    void noteProviderSelection(const std::string& sessionId,
                               const std::string& provider,
                               const std::string& model);

    // The engine's estimate of everything a request carries besides the
    // context items: tool definitions and the common instruction.
    std::int64_t estimatedRequestOverheadTokens(const std::string& sessionId) const;
    // The provider calibration scale the admission enforcement applies: the
    // measured prompt tokens over the estimated prompt tokens when a calibration
    // of the same provider and model stands; zero when none stands.
    double admissionCalibrationScale(const std::string& sessionId) const;
    // --- Fresh source acquisition (replace-fresh) ---------------------------
    //
    // The engine-owned fresh acquisition boundary: production binds it to the
    // existing file.read capability. Absence of an acquirer is reported, never
    // accommodated with a secondary reader.
    void setFreshSourceAcquirer(FreshSourceAcquirer* acquirer);

    // Establish the fresh acquisitions the replace-fresh candidate uses: for
    // each unique canonical source represented in the retrieved records, reuse
    // the established acquisition while its fingerprint remains current, and
    // reacquire and commit a fresh acquisition to WAS only when necessary. The
    // active projection is untouched; no history is deleted. It returns the
    // committed fresh records so the candidate construction builds over them.
    std::vector<session::SessionRecord> establishFreshSources(const std::string& sessionId,
                                                               const std::vector<session::SessionRecord>& records);

    // The established fresh acquisitions of one session, as committed.
    std::vector<FreshSourceAcquisition> freshSources(const std::string& sessionId) const;

    // Observable accounting for diagnostics. Counts, never contents.
    std::size_t observedNotificationCount() const;
    std::size_t staleCandidateCount() const;
    std::size_t promotionCount() const;
    std::size_t constructionCount() const;

    // Called by one of its own construction executions when a build settles.
    // The projection description is persisted with its truthful placement and
    // its persistence owner is reported for completion observation.
    bool incorporateConstruction(const std::string& sessionId,
                                 const ContextBuildResult& result,
                                 ConstructionPlacement placement,
                                 std::int64_t& revisionOut,
                                 std::string& projectionOwnerOut,
                                 std::uint64_t pendingToken,
                                 const ConstructionCost& cost = ConstructionCost());

    // Records the measured projection-persistence cost of the construction this
    // execution just completed. Persistence time is observed only after the
    // projection completion, so it is recorded separately from the construction
    // cost measured during the build. A phase that did not occur stays unmeasured.
    void noteConstructionPersistenceCost(const std::string& sessionId, bool becameActive,
                                          std::int64_t persistenceMs);

    // Called by one of its own construction executions when it settles, so the
    // pending-construction guard reflects actual progress.
    // Only the construction that owns the session's pending guard releases it:
    // an earlier construction still persisting its projection summary never
    // releases a later construction's guard.
    void reportConstructionSettled(const std::string& sessionId, std::uint64_t pendingToken);

    // Reports a projection persistence failure truthfully. The context remains
    // constructed in memory; the failure is reported, never accommodated.
    void reportProjectionFailure(const std::string& sessionId, const std::string& message);

protected:
    void execute() override;

private:
    void observeNotifications();

    struct RequestOverheadEstimate
    {
        bool toolDefinitionsReported = false;
        std::int64_t toolDefinitionTokens = 0;
        std::int64_t toolCount = 0;
        bool commonInstructionReported = false;
        std::int64_t commonInstructionTokens = 0;
    };

    RequestOverheadEstimate estimateRequestOverhead(const std::string& sessionId) const;

    StateMachineList& machines_;
    notifications::ChangeDispatcher* changeDispatcher_;
    notifications::SubscriptionId subscriptionId_ = notifications::subscriptionIdNone;
    std::string scopeName_;
        session::SessionReadinessStore& storeReadiness_;
    session::NowTracker* nowTracker_;
    InferenceBoundaryProbe* boundaryProbe_;
    ContextSelectionPolicy policy_;

    mutable std::mutex mutex_;
    std::unordered_map<std::string, SessionContextState> sessions_;

    protocol::CapabilityRegistry* capabilityRegistry_;
    configuration::ConfigurationStore* configurationStore_;

    std::unordered_map<std::string, std::int64_t> establishedCapacity_;
    std::unordered_map<std::string, std::int64_t> modelCapacities_;
    std::unordered_map<std::string, std::int64_t> providerModelCapacities_;
    // Releases the session's pending guard only for its owning construction.
    // Requires mutex_ held.
    void releasePending(const std::string& sessionId, std::uint64_t pendingToken);
    // Marks one session's candidate stale and counts the transition. Requires
    // mutex_ held. Each transition into staleness is one re-arm of automatic
    // evaluation, so a construction cycle does not oscillate into repetition.
    void markCandidateStale(SessionContextState& state);

    // Session -> the owning construction's token.
    std::unordered_map<std::string, std::uint64_t> pendingConstructions_;
    std::uint64_t nextPendingToken_ = 0;
    std::unordered_map<std::string, std::unordered_set<std::string>>
        requiredDeliveryIds_;

    // The engine-owned fresh acquisition boundary, bound in production to the
    // existing file.read capability. Null reports absence; no secondary reader.
    FreshSourceAcquirer* freshAcquirer_ = nullptr;

    // Session -> the established fresh acquisitions of its canonical sources,
    // as committed to WAS. An established acquisition is reused while its
    // fingerprint remains current; only reacquisition when necessary replaces it.
    std::unordered_map<std::string, std::vector<FreshSourceAcquisition>> freshAcquisitions_;

    std::size_t observedNotificationCount_ = 0;
    std::size_t promotionCount_ = 0;
    std::size_t constructionCount_ = 0;

    CandidateEvaluationPolicy candidateEvaluationPolicy_;
    // Each session's experimental candidate policy, and whether one was actually
    // established for that session. Absence stays absence: no experimental policy
    // is invented in its place, and one session's experimental setting never
    // reaches another session's candidate.
    std::unordered_map<std::string, ContextSelectionPolicy> candidateSelectionPolicies_;
    // Sessions whose newest requested policy recalculation is retained while a
    // candidate construction is already in progress, evaluated when that
    // construction settles so an operator change is never silently discarded.
    std::unordered_set<std::string> retainedPolicyRecalculations_;
};

// ---------------------------------------------------------------------------
// One context construction execution: an ordinary independently registered
// state machine. It submits the authoritative-source retrieval through the
// existing scope boundary, observes completion, constructs the projection in
// bounded work and reports the result. It never blocks a scheduling
// opportunity and never obstructs unrelated state machines.
// ---------------------------------------------------------------------------

namespace contextExecution
{

enum State : StateValue
{
    SUBMIT = 0x0100,
    AWAIT_SOURCE = 0x0101,
    BUILD = 0x0102,
    SETTLE = 0x0103,

    // Submit the latest persisted projection summary retrieval when capacity
    // recovery is necessary. The summary row is a description, never a
    // complete context projection.
    RECOVER = 0x0104,

    // Observe the recovery completion and return promptly while waiting.
    AWAIT_RECOVERY = 0x0105,

    // Observe the projection persistence completion and report its failure.
    AWAIT_PROJECTION = 0x0106
};

}

class ContextConstructionExecution final : public StateMachine
{
public:
    ContextConstructionExecution(StateMachineList& machines,
                                 ContextManager& manager,
                                 std::string sessionId,
                                 ContextBudget budget,
                                 bool promote,
                                 protocol::InvocationEmitter* emitter,
                                 std::string correlationId,
                                 std::string handoffId,
                                 std::unordered_set<std::string> requiredDeliveryIds,
                                 std::uint64_t pendingToken,
                                 std::int64_t reconcileAfterSeq = -1);

    ~ContextConstructionExecution() override;

    ContextConstructionExecution(const ContextConstructionExecution&) = delete;
    ContextConstructionExecution& operator=(const ContextConstructionExecution&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    bool settled() const;

    // The explicit, actionable failure of this construction, when one occurred.
    const std::string& failureMessage() const;

protected:
    void execute() override;

private:
    StateMachineList& machines_;
    ContextManager& manager_;
    std::string sessionId_;
    ContextBudget budget_;
    bool promote_;
    protocol::InvocationEmitter* emitter_;
    std::string correlationId_;
    std::string handoffId_;

    session::Submitted<session::ContextSourceOutcome> source_;
    std::shared_ptr<session::SessionStore> store_;
    std::string owner_;

    std::chrono::steady_clock::time_point startedAt_{};
    // The measured phase instants of this construction execution. Each phase is
    // measured between its own observed transitions; a phase that did not occur
    // stays unmeasured and is never estimated in its place.
    std::chrono::steady_clock::time_point admittedAt_{};
    std::chrono::steady_clock::time_point sourceCompletedAt_{};
    std::chrono::steady_clock::time_point buildStartedAt_{};
    std::chrono::steady_clock::time_point projectionSubmittedAt_{};

    std::chrono::milliseconds ownTimeout_{ 30000 };

    bool settled_ = false;
    bool becameActive_ = false;
    std::int64_t builtRevision_ = 0;
    std::string failureMessage_;

    // Incremental reconciliation: the non-negative sequence this execution
    // retrieves authoritative records after. Negative means a full construction.
    std::int64_t reconcileAfterSeq_ = -1;
    std::uint64_t pendingToken_ = 0;
    std::unordered_set<std::string> requiredDeliveryIds_;

    // The authoritative records committed after the covered sequence, retrieved
    // for incremental reconciliation.
    session::Submitted<session::HistoryOutcome> history_;

    // Recovery of the established capacity from the latest persisted projection
    // summary, when recovery is necessary.
    session::Submitted<session::ProjectionFetchOutcome> recovery_;
    std::string recoveryOwner_;

    // Projection persistence observation.
    std::string projectionOwner_;
    bool projectionConfirmed_ = false;
    std::string projectionMessage_;
};

}

#endif // ALICE_ENGINE_SESSION_CONTEXT_H