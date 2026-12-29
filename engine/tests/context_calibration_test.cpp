/**
 * Focused native verification for provider-calibrated context presentation
 * (Mission 11 delivery-liveness follow-up).
 *
 * The discrepancy corrected here: the context widget displayed uncalibrated
 * engine estimates while the candidate evaluation used the provider-measured
 * occupancy. The correction normalizes the estimated category counts onto the
 * provider measurement inside the existing engine context subsystem:
 *
 *   scale = measuredPromptTokens / estimatedPromptTokens
 *
 * The calibrated category counts are estimates of the distribution and sum
 * exactly to the displayed total; the raw estimates and the provider
 * measurement are preserved for diagnostics. Calibration is invalidated when
 * the provider, model or other relevant tokenization assumptions change, and
 * an estimate is never claimed as a provider measurement.
 *
 * One executable, dispatched by check name so each verification area has its
 * own CTest entry and its own real exit code. No database, thread, network or
 * live inference is involved: the production ContextBuilder, ContextManager
 * and session capability run over synthesized authoritative records.
 */

#include <cmath>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "alice/engine/change_notification.h"
#include "alice/engine/database.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/session_capabilities.h"
#include "alice/engine/session_context.h"
#include "alice/engine/state_machine_list.h"

using namespace alice::engine;
using namespace alice::engine::database;
using namespace alice::engine::notifications;
using namespace alice::engine::session;
using namespace alice::engine::context;

namespace
{

int failures = 0;

void require(bool condition, const std::string& description)
{
    if (condition)
    {
        std::cout << "  OK: " << description << '\n';
        return;
    }

    ++failures;
    std::cout << "  FAIL: " << description << '\n';
}

// A boundary probe: no request is ever in flight, so promotion safety holds.
class AlwaysSafeProbe final : public InferenceBoundaryProbe
{
public:
    bool requestBoundarySafe(const std::string&) const override { return true; }
};

std::int64_t sumOf(const std::vector<ContextCategoryAccounting>& categories)
{
    std::int64_t total = 0;

    for (const ContextCategoryAccounting& category : categories)
        total += category.tokens;

    return total;
}

double percentageSum(const std::vector<ContextCategoryAccounting>& categories)
{
    double total = 0.0;

    for (const ContextCategoryAccounting& category : categories)
        total += category.percentage;

    return total;
}

SessionRecord record(std::int64_t seq, const std::string& kind, const std::string& role,
                     const std::string& content)
{
    SessionRecord entry;
    entry.id = "rec-" + std::to_string(seq);
    entry.sessionId = "calibration-session";
    entry.seq = seq;
    entry.kind = kind;
    entry.role = role;
    entry.content = content;
    return entry;
}

std::vector<SessionRecord> directionRecords(std::int64_t count)
{
    std::vector<SessionRecord> records;

    for (std::int64_t index = 1; index <= count; ++index)
    {
        records.push_back(record(index, session::recordUserMessage, "user",
                                 "direction " + std::to_string(index) + " of the session"));
        records.push_back(record(index * 2, session::recordAssistantResponse, "assistant",
                                 "acknowledgement " + std::to_string(index)));
    }

    return records;
}

struct Fixture
{
    StateMachineList machines;
    SessionReadinessStore storeReadiness;
    NowTracker nowTracker;
    AlwaysSafeProbe probe;
    std::shared_ptr<ContextManager> manager;
    ContextBudget budget;
};

void assemble(Fixture& fixture)
{
    fixture.budget.configuredBudgetTokens = 1000000;
    fixture.budget.generationReserveTokens = 4096;
    fixture.budget.estimateMarginTokens = 512;

    fixture.manager = std::make_shared<ContextManager>(
        fixture.machines, nullptr, engineScopeName, fixture.storeReadiness,
        &fixture.nowTracker, &fixture.probe, ContextSelectionPolicy());
}

const std::string sessionId = "calibration-session";

// Establish the active context and its raw estimated accounting.
std::shared_ptr<InferenceContext> establishActive(Fixture& fixture, std::int64_t directionCount)
{
    const ContextBuildResult built = ContextBuilder::build(
        sessionId, directionRecords(directionCount), {}, {},
        fixture.manager->policyForConstruction(), fixture.budget, false, "");

    std::int64_t revision = 0;
    std::string owner;

    require(built.succeeded &&
            fixture.manager->incorporateConstruction(sessionId, built,
                                                    ConstructionPlacement::Promote,
                                                    revision, owner, 0),
            "the active context is established at its measured revision");

    return fixture.manager->activeContext(sessionId);
}

// Record a provider measurement correlated to the active projection.
void measure(Fixture& fixture, const std::shared_ptr<InferenceContext>& active,
             std::int64_t promptTokens, const std::string& provider, const std::string& model)
{
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    MeasuredRequestUsage usage;
    usage.requestId = "infer-calibration-1";
    usage.lineage = active->lineage();
    usage.contextRevision = active->revision();
    usage.promptTokens = promptTokens;
    usage.cachedTokens = -1;
    usage.estimatedContextTokens = active->consumedEstimatedTokens();
    usage.estimatedPromptTokens = raw.occupiedTokens;
    usage.provider = provider;
    usage.model = model;

    fixture.manager->noteProviderSelection(sessionId, provider, model);
    fixture.manager->recordMeasuredUsage(sessionId, usage);
}

// ---------------------------------------------------------------------------

void checkMeasurementGreater()
{
    std::cout << "calibration-measurement-greater-than-estimate\n";

    Fixture fixture;
    assemble(fixture);
    const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    require(raw.occupiedTokens > 0, "the raw estimated occupancy is accounted");

    // The provider measurement is greater than the estimated occupancy: the
    // displayed occupancy is calibrated upward to the measurement.
    measure(fixture, active, raw.occupiedTokens * 2, "strata", "qwen");

    const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);

    require(accounting.calibrationEstablished,
            "the calibration is established against the same provider and model");
    require(accounting.calibrationScale == 2.0,
            "the scale is measuredPromptTokens / estimatedPromptTokens");
    require(accounting.basis == "measured" &&
                accounting.projectedTokens == raw.occupiedTokens * 2,
            "the displayed occupancy is the provider measurement");
    require(accounting.measuredPromptTokens == raw.occupiedTokens * 2 &&
                accounting.estimatedAtMeasurementTokens == raw.occupiedTokens,
            "the provider measurement and the engine estimate are both preserved");
    require(accounting.occupiedTokens == raw.occupiedTokens &&
                accounting.categories.size() == raw.categories.size(),
            "the raw estimates are preserved for diagnostics");
    require(sumOf(accounting.calibratedCategories) == accounting.projectedTokens,
            "the calibrated categories sum exactly to the displayed total");
    require(percentageSum(accounting.calibratedCategories) > 99.9 &&
                percentageSum(accounting.calibratedCategories) <= 100.1,
            "the calibrated percentages describe the displayed total");
    require(accounting.calibratedCategories[0].tokens >
                raw.categories[0].tokens ||
            accounting.calibratedCategories.back().tokens > raw.categories.back().tokens,
            "the greater measurement normalizes the distribution upward");
}

void checkMeasurementSmaller()
{
    std::cout << "calibration-measurement-smaller-than-estimate\n";

    Fixture fixture;
    assemble(fixture);
    const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    require(raw.occupiedTokens > 1, "the raw estimated occupancy is accounted");

    // The provider measurement is smaller than the estimated occupancy: the
    // displayed occupancy is calibrated downward to the measurement.
    measure(fixture, active, raw.occupiedTokens / 2, "strata", "qwen");

    const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);

    require(accounting.calibrationEstablished && accounting.calibrationScale == 0.5,
            "the scale is measuredPromptTokens / estimatedPromptTokens below one");
    require(accounting.projectedTokens == raw.occupiedTokens / 2 &&
                accounting.basis == "measured",
            "the displayed occupancy is the provider measurement");
    require(sumOf(accounting.calibratedCategories) == accounting.projectedTokens,
            "the calibrated categories sum exactly to the displayed total");

    for (const ContextCategoryAccounting& category : accounting.calibratedCategories)
        require(category.tokens >= 0,
                "a calibrated category is never negative (" + category.category + ")");
}

void checkExactAgreement()
{
    std::cout << "calibration-exact-agreement\n";

    Fixture fixture;
    assemble(fixture);
    const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    // Exact agreement: scale one; the calibrated breakdown equals the raw
    // estimated breakdown and the displayed total is the measurement.
    measure(fixture, active, raw.occupiedTokens, "strata", "qwen");

    const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);

    require(accounting.calibrationEstablished && accounting.calibrationScale == 1.0,
            "exact agreement yields scale one");
    require(accounting.projectedTokens == raw.occupiedTokens &&
                accounting.projectedTokens == accounting.measuredPromptTokens,
            "measurement and estimate agree exactly");

    bool identical = accounting.calibratedCategories.size() == raw.categories.size();

    for (std::size_t index = 0; identical && index < raw.categories.size(); ++index)
        identical = accounting.calibratedCategories[index].category == raw.categories[index].category &&
                     accounting.calibratedCategories[index].tokens == raw.categories[index].tokens;

    require(identical, "exact agreement leaves the estimated distribution unchanged");
    require(sumOf(accounting.calibratedCategories) == accounting.projectedTokens,
            "the calibrated categories sum exactly to the displayed total");
}

void checkRoundingConsistency()
{
    std::cout << "calibration-category-rounding-consistency\n";

    Fixture fixture;
    assemble(fixture);
    const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    require(raw.occupiedTokens > 3, "the raw estimated occupancy is accounted");

    // A non-integral scale forces rounding: the residual is distributed so the
    // displayed categories sum exactly to the displayed total.
    measure(fixture, active, raw.occupiedTokens + raw.occupiedTokens / 3, "strata", "qwen");

    const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);

    require(accounting.calibrationEstablished,
            "the calibration is established for the fractional scale");
    require(sumOf(accounting.calibratedCategories) == accounting.projectedTokens,
            "rounded categories sum exactly to the displayed total");
    require(accounting.projectedTokens == accounting.measuredPromptTokens,
            "the displayed total is the provider measurement");

    for (const ContextCategoryAccounting& category : accounting.calibratedCategories)
        require(category.tokens >= 0,
                "a rounded category is never negative (" + category.category + ")");

    require(std::fabs(percentageSum(accounting.calibratedCategories) - 100.0) < 0.1,
            "the rounded percentages describe the displayed total");
}

void checkMissingMeasurement()
{
    std::cout << "calibration-missing-measurement\n";

    Fixture fixture;
    assemble(fixture);
    establishActive(fixture, 6);

    const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);

    require(!accounting.measurementAvailable,
            "a missing provider measurement is reported as absence");
    require(!accounting.calibrationEstablished,
            "no calibration is claimed without a provider measurement");
    require(accounting.basis == "estimated" &&
                accounting.projectedTokens == accounting.occupiedTokens,
            "the raw estimate is displayed as an estimate, never as a measurement");
    require(accounting.calibratedCategories.empty(),
            "no calibrated breakdown is invented without a measurement");
}

void checkChangedRevision()
{
    std::cout << "calibration-changed-revision\n";

    Fixture fixture;
    assemble(fixture);
    const std::shared_ptr<InferenceContext> active = establishActive(fixture, 4);
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    measure(fixture, active, raw.occupiedTokens * 2, "strata", "qwen");

    // The context changes since the measurement: incremental maintenance
    // appends records in the same lineage at a newer revision.
    const std::shared_ptr<InferenceContext> measured = fixture.manager->activeContext(sessionId);
    const ContextBuildResult extended = ContextBuilder::extend(
        sessionId, *measured, directionRecords(8), fixture.budget, {});

    std::int64_t revision = 0;
    std::string owner;

    require(extended.succeeded &&
            fixture.manager->incorporateConstruction(sessionId, extended,
                                                    ConstructionPlacement::Active,
                                                    revision, owner, 0),
            "the context is incrementally extended at a newer revision");

    const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);

    require(accounting.measurementApplies,
            "the measurement anchors the append-only extension of the measured revision");
    require(accounting.calibrationEstablished &&
                accounting.estimatedDeltaTokens > 0 &&
                accounting.calibratedDeltaTokens ==
                    static_cast<std::int64_t>(std::llround(
                        static_cast<double>(accounting.estimatedDeltaTokens) *
                        accounting.calibrationScale)),
            "the estimated growth since the measurement is calibrated");
    require(accounting.basis == "measured+estimated" &&
                accounting.projectedTokens ==
                    accounting.measuredPromptTokens + accounting.calibratedDeltaTokens,
            "the displayed occupancy is the measured baseline plus calibrated estimated growth");
    require(sumOf(accounting.calibratedCategories) == accounting.projectedTokens,
            "the calibrated categories sum exactly to the displayed total");
    require(accounting.occupiedTokens > raw.occupiedTokens,
            "the raw estimates remain preserved and have grown with the appended records");
}

void checkProviderModelChange()
{

    Fixture fixture;
    assemble(fixture);
    const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    measure(fixture, active, raw.occupiedTokens * 2, "strata", "qwen");

    require(fixture.manager->accounting(sessionId, false).calibrationEstablished,
            "the calibration is established for the measured provider and model");

    // A model change invalidates the calibration: the measurement no longer
    // anchors this projection and no calibrated figure is claimed.
    fixture.manager->noteProviderSelection(sessionId, "strata", "qwen-next");

    const ContextAccounting modelChanged = fixture.manager->accounting(sessionId, false);

    require(!modelChanged.calibrationEstablished && !modelChanged.measurementApplies &&
                modelChanged.basis == "estimated" &&
                modelChanged.projectedTokens == modelChanged.occupiedTokens,
            "a model change invalidates the calibration");
    require(modelChanged.measurementAvailable &&
                modelChanged.measuredProvider == "strata" &&
                modelChanged.measuredModel == "qwen",
            "the measurement itself remains reported for diagnostics");

    // A provider change invalidates the calibration the same way.
    fixture.manager->noteProviderSelection(sessionId, "skynet", "qwen");

    const ContextAccounting providerChanged = fixture.manager->accounting(sessionId, false);

    require(!providerChanged.calibrationEstablished && !providerChanged.measurementApplies &&
                providerChanged.basis == "estimated",
            "a provider change invalidates the calibration");

    // A measurement carrying no recorded selection identity cannot confirm the
    // same tokenization regime: it anchors as before but never calibrates.
    Fixture legacy;
    assemble(legacy);
    const std::shared_ptr<InferenceContext> legacyActive = establishActive(legacy, 6);
    const ContextAccounting legacyRaw = legacy.manager->accounting(sessionId, false);

    MeasuredRequestUsage usage;
    usage.requestId = "infer-legacy-1";
    usage.lineage = legacyActive->lineage();
    usage.contextRevision = legacyActive->revision();
    usage.promptTokens = legacyRaw.occupiedTokens * 2;
    usage.cachedTokens = -1;
    usage.estimatedContextTokens = legacyActive->consumedEstimatedTokens();
    usage.estimatedPromptTokens = legacyRaw.occupiedTokens;

    legacy.manager->recordMeasuredUsage(sessionId, usage);

    const ContextAccounting legacyAccounting = legacy.manager->accounting(sessionId, false);

    require(legacyAccounting.measurementApplies && !legacyAccounting.calibrationEstablished &&
                legacyAccounting.projectedTokens ==
                    legacyAccounting.measuredPromptTokens + legacyAccounting.estimatedDeltaTokens,
            "an unidentifiable measurement anchors without calibrating");
}

void checkCandidateCalibration()
{
    std::cout << "calibration-candidate-and-reduction\n";

    Fixture fixture;
    assemble(fixture);
    const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    measure(fixture, active, raw.occupiedTokens * 2, "strata", "qwen");

    const ContextAccounting activeAccounting = fixture.manager->accounting(sessionId, false);

    // A smaller independently constructed candidate: the same calibration
    // regime applies to its estimate.
    const ContextBuildResult built = ContextBuilder::build(
        sessionId, directionRecords(2), {}, {},
        fixture.manager->policyForConstruction(), fixture.budget, false, "");

    std::int64_t revision = 0;
    std::string owner;

    require(built.succeeded, "the candidate construction succeeded");

    // The candidate placement reports false because it does not replace the
    // active context; the projection itself is established.
    fixture.manager->incorporateConstruction(sessionId, built,
                                            ConstructionPlacement::Candidate,
                                            revision, owner, 0);

    require(fixture.manager->candidateContext(sessionId) != nullptr,
            "the candidate is established independently of the active context");

    const ContextAccounting candidateAccounting = fixture.manager->accounting(sessionId, true);

    require(candidateAccounting.calibrationEstablished &&
                candidateAccounting.calibrationScale == activeAccounting.calibrationScale,
            "the candidate carries the same calibration regime");
    require(candidateAccounting.projectedTokens ==
                static_cast<std::int64_t>(std::llround(
                    static_cast<double>(candidateAccounting.occupiedTokens) *
                    candidateAccounting.calibrationScale)),
            "the candidate estimate is calibrated with the same scale");
    require(sumOf(candidateAccounting.calibratedCategories) == candidateAccounting.projectedTokens,
            "the candidate categories sum exactly to the candidate displayed total");

    // The reported reduction is the difference of the two displayed
    // occupancies, through the existing status projection.
    protocol::CapabilityRegistry registry;
    capabilities::NativeSessionCapability capability(
        fixture.machines, fixture.storeReadiness, engineScopeName,
        &fixture.nowTracker, fixture.manager.get(), &registry);

    protocol::InvocationRequest request;
    request.operation = "session.context";

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    request.arguments = std::move(arguments);

    protocol::ProtocolError invokeError;
    const protocol::InvocationOutcome outcome = capability.invoke(request, invokeError);

    require(outcome.succeeded && outcome.resultType == "session_context",
            "the context status is answered through the existing capability");

    const protocol::Value* evaluation = outcome.result.member("candidateEvaluation");

    require(evaluation != nullptr, "the status carries the candidate evaluation");

    std::int64_t reduction = -1;

    if (evaluation != nullptr && evaluation->member("potentialReductionTokens") != nullptr)
        evaluation->member("potentialReductionTokens")->asInteger(reduction);

    require(reduction == activeAccounting.projectedTokens - candidateAccounting.projectedTokens,
            "the potential reduction is the calibrated difference of the displayed occupancies");
}

// Underestimation and overestimation: the provider measurement shifts the
// authoritative utilization relative to the raw estimate, in both directions.
void checkUnderAndOverEstimation()
{
    std::cout << "calibration-under-and-over-estimation\n";

    // Overestimation: the measurement is smaller than the estimate, so the
    // calibrated utilization is below the raw estimate.
    {
        Fixture fixture;
        assemble(fixture);
        const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
        const ContextAccounting raw = fixture.manager->accounting(sessionId, false);
        const std::int64_t capacity = raw.occupiedTokens * 4;

        fixture.manager->establishCapacity(sessionId, capacity);
        measure(fixture, active, raw.occupiedTokens / 2, "strata", "qwen");

        const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);
        const double rawUtilization =
            static_cast<double>(raw.occupiedTokens) * 100.0 / static_cast<double>(capacity);
        const double calibratedUtilization =
            static_cast<double>(accounting.projectedTokens) * 100.0 / static_cast<double>(capacity);

        require(accounting.projectedTokens == raw.occupiedTokens / 2,
                "overestimation: the calibrated occupancy is the provider measurement");
        require(calibratedUtilization < rawUtilization,
                "overestimation: the calibrated utilization is below the raw estimate");
    }

    // Underestimation: the measurement is larger, so the calibrated utilization
    // is above the raw estimate.
    {
        Fixture fixture;
        assemble(fixture);
        const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
        const ContextAccounting raw = fixture.manager->accounting(sessionId, false);
        const std::int64_t capacity = raw.occupiedTokens * 4;

        fixture.manager->establishCapacity(sessionId, capacity);
        measure(fixture, active, raw.occupiedTokens * 2, "strata", "qwen");

        const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);
        const double rawUtilization =
            static_cast<double>(raw.occupiedTokens) * 100.0 / static_cast<double>(capacity);
        const double calibratedUtilization =
            static_cast<double>(accounting.projectedTokens) * 100.0 / static_cast<double>(capacity);

        require(accounting.projectedTokens == raw.occupiedTokens * 2,
                "underestimation: the calibrated occupancy is the provider measurement");
        require(calibratedUtilization > rawUtilization,
                "underestimation: the calibrated utilization is above the raw estimate");
    }
}

// The raw estimate and the calibrated utilization fall on opposite sides of a
// configured 60% evaluation threshold. The engine's candidate evaluation and
// promotion consume the authoritative calibrated occupancy, so the decision
// follows the calibrated side, not the raw estimate.
void checkThresholdCrossing()
{
    std::cout << "calibration-threshold-crossing\n";

    Fixture fixture;
    assemble(fixture);
    const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    // Raw estimate below 60%, calibrated (doubled measurement) above it.
    const std::int64_t capacity = raw.occupiedTokens * 3;
    fixture.manager->establishCapacity(sessionId, capacity);
    measure(fixture, active, raw.occupiedTokens * 2, "strata", "qwen");

    const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);
    const double rawUtilization =
        static_cast<double>(raw.occupiedTokens) * 100.0 / static_cast<double>(capacity);
    const double calibratedUtilization =
        static_cast<double>(accounting.projectedTokens) * 100.0 / static_cast<double>(capacity);

    require(rawUtilization < 60.0, "the raw estimate is below the 60% threshold");
    require(calibratedUtilization >= 60.0,
            "the calibrated utilization is above the 60% threshold");

    // The opposite crossing: raw estimate above 60%, calibrated (halved
    // measurement) below it.
    Fixture opposite;
    assemble(opposite);
    const std::shared_ptr<InferenceContext> activeOpposite =
        establishActive(opposite, 6);
    const ContextAccounting rawOpposite =
        opposite.manager->accounting(sessionId, false);
    const std::int64_t capacityOpposite = rawOpposite.occupiedTokens;

    opposite.manager->establishCapacity(sessionId, capacityOpposite);
    measure(opposite, activeOpposite, rawOpposite.occupiedTokens / 2, "strata", "qwen");

    const ContextAccounting accountingOpposite =
        opposite.manager->accounting(sessionId, false);
    const double rawUtilizationOpposite =
        static_cast<double>(rawOpposite.occupiedTokens) * 100.0 /
        static_cast<double>(capacityOpposite);
    const double calibratedUtilizationOpposite =
        static_cast<double>(accountingOpposite.projectedTokens) * 100.0 /
        static_cast<double>(capacityOpposite);

    require(rawUtilizationOpposite >= 60.0, "the raw estimate is above the 60% threshold");
    require(calibratedUtilizationOpposite < 60.0,
            "the calibrated utilization is below the 60% threshold");
}

// The promotion decision consumes the authoritative accounting: its active
// occupancy factor is the calibrated projection, not the raw estimate.
void checkCompactionUsesAuthoritativeAccounting()
{
    std::cout << "calibration-compaction-authoritative\n";

    Fixture fixture;
    assemble(fixture);
    const std::shared_ptr<InferenceContext> active = establishActive(fixture, 6);
    const ContextAccounting raw = fixture.manager->accounting(sessionId, false);

    measure(fixture, active, raw.occupiedTokens * 2, "strata", "qwen");

    const ContextAccounting accounting = fixture.manager->accounting(sessionId, false);
    const CompactionDecision decision = fixture.manager->evaluateCompaction(sessionId);

    std::int64_t factorTokens = -1;
    bool found = false;

    for (const CompactionFactor& factor : decision.factors)
        if (factor.name == "activeConsumedTokens")
        {
            found = true;
            factorTokens = std::stoll(factor.value);
        }

    require(found && factorTokens == accounting.projectedTokens,
            "the promotion decision consumes the authoritative calibrated occupancy");
    require(factorTokens != raw.occupiedTokens,
            "the decision occupancy is the provider measurement, not the raw estimate");
}

}

int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : std::string();

    if (check == "calibration-measurement-greater-than-estimate")
        checkMeasurementGreater();
    else if (check == "calibration-measurement-smaller-than-estimate")
        checkMeasurementSmaller();
    else if (check == "calibration-exact-agreement")
        checkExactAgreement();
    else if (check == "calibration-category-rounding-consistency")
        checkRoundingConsistency();
    else if (check == "calibration-missing-measurement")
        checkMissingMeasurement();
    else if (check == "calibration-changed-revision")
        checkChangedRevision();
    else if (check == "calibration-provider-model-change")
        checkProviderModelChange();
    else if (check == "calibration-candidate-and-reduction")
        checkCandidateCalibration();
    else if (check == "calibration-under-and-over-estimation")
        checkUnderAndOverEstimation();
    else if (check == "calibration-threshold-crossing")
        checkThresholdCrossing();
    else if (check == "calibration-compaction-authoritative")
        checkCompactionUsesAuthoritativeAccounting();
    else
    {
        std::cerr << "unknown check: " << check << '\n';
        return 2;
    }

    if (failures != 0)
    {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }

    return 0;
}