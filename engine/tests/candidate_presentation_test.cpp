/**
 * Focused native verification for candidate evaluation and presentation
 * independence from promotion conditions (Mission 11 delivery-liveness
 * follow-up).
 *
 * The defect corrected here: a genuine optimized candidate was mirrored away
 * (zero reported reduction) whenever it was stale or the evaluation reported
 * the promotion decision, coupling candidate presentation to promotion
 * conditions. The correction presents a genuine candidate whenever it exists
 * and the evaluation is not below the threshold, independently of whether
 * promotion is advantageous; a stale candidate is retained and reported with
 * its truthful freshness, never mirrored away. Evaluation and promotion are
 * distinct decisions: preserving the provider's prompt cache is a reason not
 * to promote, never a reason not to calculate or present a candidate.
 *
 * One executable, dispatched by check name so each verification area has its
 * own CTest entry and its own real exit code. The production ContextBuilder,
 * ContextManager and session capability run over synthesized authoritative
 * records: the candidate is genuinely smaller through the existing selection
 * policies while the active context and its provider prompt cache are
 * deliberately retained. No database, thread, network or live inference, no
 * additional inference request, no arbitrary timer and no polling loop.
 */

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

class AlwaysSafeProbe final : public InferenceBoundaryProbe
{
public:
    bool requestBoundarySafe(const std::string&) const override { return true; }
};

const std::string sessionId = "candidate-presentation-session";

SessionRecord invocation(std::int64_t seq, const std::string& id, const std::string& operation)
{
    SessionRecord entry;
    entry.id = id;
    entry.sessionId = sessionId;
    entry.seq = seq;
    entry.kind = session::recordToolInvocation;
    entry.role = "assistant";
    entry.payload = "{\"operation\":\"" + operation + "\",\"arguments\":\"{}\"}";
    return entry;
}

SessionRecord toolResult(std::int64_t seq, const std::string& id, const std::string& parentId,
                         const std::string& content)
{
    SessionRecord entry;
    entry.id = id;
    entry.sessionId = sessionId;
    entry.seq = seq;
    entry.kind = session::recordToolResult;
    entry.role = "tool";
    entry.parentId = parentId;
    entry.content = content;
    return entry;
}

SessionRecord message(std::int64_t seq, const std::string& kind, const std::string& role,
                      const std::string& content)
{
    SessionRecord entry;
    entry.id = "msg-" + std::to_string(seq);
    entry.sessionId = sessionId;
    entry.seq = seq;
    entry.kind = kind;
    entry.role = role;
    entry.content = content;
    return entry;
}

// A large diagnostic observation; its content makes the excluded count a
// meaningful token reduction.
std::string diagnosticContent()
{
    return "diagnostic observation " + std::string(1800, 'x');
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

// The authoritative records: an early diagnostic exchange (seq 1–3) and a
// twelve-record recent window (seq 4–15) ending in a later diagnostic result.
// The freshly built candidate excludes the early diagnostic results through
// the existing obsolete-diagnostic policy, so it is genuinely smaller than the
// incrementally extended active context.
std::vector<SessionRecord> baseRecords()
{
    return {
        invocation(1, "inv-1", "diagnostic.run"),
        toolResult(2, "res-1", "inv-1", diagnosticContent()),
        toolResult(3, "res-2", "inv-1", diagnosticContent()),
    };
}

std::vector<SessionRecord> windowRecords()
{
    std::vector<SessionRecord> records;

    for (std::int64_t seq = 4; seq <= 13; ++seq)
        records.push_back(message(seq, seq % 2 == 0 ? session::recordAssistantResponse
                                                   : session::recordUserMessage,
                                 seq % 2 == 0 ? "assistant" : "user",
                                 "exchange " + std::to_string(seq)));

    records.push_back(invocation(14, "inv-3", "diagnostic.run"));
    records.push_back(toolResult(15, "res-3", "inv-3", diagnosticContent()));

    return records;
}

// Establish the incrementally extended active context and the genuinely
// smaller freshly built candidate.
std::shared_ptr<InferenceContext> establishPair(Fixture& fixture)
{
    const std::vector<SessionRecord> base = baseRecords();
    const std::vector<SessionRecord> window = windowRecords();

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, base, {}, {}, fixture.manager->policyForConstruction(),
        fixture.budget, false, "");

    std::int64_t revision = 0;
    std::string owner;

    require(built.succeeded &&
            fixture.manager->incorporateConstruction(sessionId, built,
                                                    ConstructionPlacement::Promote,
                                                    revision, owner, 0),
            "the active context is established");

    const std::shared_ptr<InferenceContext> active = fixture.manager->activeContext(sessionId);
    require(active != nullptr, "the active context exists");

    const ContextBuildResult extended = ContextBuilder::extend(
        sessionId, *active, window, fixture.budget, {});

    require(extended.succeeded &&
            fixture.manager->incorporateConstruction(sessionId, extended,
                                                    ConstructionPlacement::Active,
                                                    revision, owner, 0),
            "the active context is incrementally extended over the recent window");

    std::vector<SessionRecord> all = base;
    all.insert(all.end(), window.begin(), window.end());

    const ContextBuildResult candidate = ContextBuilder::build(
        sessionId, all, {}, {}, fixture.manager->policyForConstruction(),
        fixture.budget, false, "");

    fixture.manager->incorporateConstruction(sessionId, candidate,
                                            ConstructionPlacement::Candidate,
                                            revision, owner, 0);

    return fixture.manager->activeContext(sessionId);
}

struct StatusResult
{
    bool mirrors = true;
    std::int64_t reduction = -1;
    bool candidateStale = false;
    bool present = false;
};

StatusResult sessionContext(Fixture& fixture, protocol::CapabilityRegistry& registry)
{
    capabilities::NativeSessionCapability capability(
        fixture.machines, fixture.storeReadiness, engineScopeName,
        &fixture.nowTracker, fixture.manager.get(), &registry);

    protocol::InvocationRequest request;
    request.operation = "session.context";

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    request.arguments = std::move(arguments);

    protocol::ProtocolError invokeError;
    StatusResult status;
    const protocol::InvocationOutcome outcome = capability.invoke(request, invokeError);

    require(outcome.succeeded && outcome.resultType == "session_context",
            "the context status is answered through the existing capability");

    if (outcome.result.member("candidateStale") != nullptr)
        outcome.result.member("candidateStale")->asBoolean(status.candidateStale);

    const protocol::Value* evaluation = outcome.result.member("candidateEvaluation");

    if (evaluation != nullptr && evaluation->member("candidateMirrorsActive") != nullptr)
        evaluation->member("candidateMirrorsActive")->asBoolean(status.mirrors);

    if (evaluation != nullptr && evaluation->member("potentialReductionTokens") != nullptr)
        evaluation->member("potentialReductionTokens")->asInteger(status.reduction);

    status.present = outcome.result.member("candidate") != nullptr &&
                     !outcome.result.member("candidate")->isNull();

    return status;
}

// ---------------------------------------------------------------------------

void checkPresentedAboveThreshold()
{
    std::cout << "candidate-presented-above-threshold\n";

    Fixture fixture;
    assemble(fixture);
    establishPair(fixture);

    const std::int64_t promotions = fixture.manager->sessionState(sessionId)->promotionCount;

    const ContextAccounting active = fixture.manager->accounting(sessionId, false);
    const ContextAccounting candidate = fixture.manager->accounting(sessionId, true);

    require(candidate.occupiedTokens > 0 && candidate.occupiedTokens < active.occupiedTokens,
            "the freshly built candidate is genuinely smaller than the active context");

    // The evaluation is at or above the threshold: the genuine candidate is
    // presented, not mirrored, and its reduction is reported.
    CandidateEvaluationState evaluation;
    evaluation.state = "evaluated";
    evaluation.thresholdPercent = 60;
    evaluation.activeRevision = fixture.manager->activeContext(sessionId)->revision();
    evaluation.evaluationCount = 1;
    evaluation.reason = "candidate revision evaluated; promotion is a distinct decision";
    fixture.manager->recordCandidateEvaluation(sessionId, evaluation);

    protocol::CapabilityRegistry registry;
    const StatusResult status = sessionContext(fixture, registry);

    require(!status.mirrors, "the genuine candidate is presented, not mirrored");
    require(status.reduction == active.projectedTokens - candidate.projectedTokens &&
                status.reduction > 0,
            "the candidate's potential reduction is reported independently of promotion");
    require(fixture.manager->activeContext(sessionId)->revision() > 0 &&
                fixture.manager->sessionState(sessionId)->promotionCount == promotions,
            "the active context and its provider prompt cache are deliberately retained");
}

void checkStaleRetainedTruthfully()
{
    std::cout << "candidate-stale-retained-truthfully\n";

    Fixture fixture;
    assemble(fixture);
    establishPair(fixture);

    // A committed change marks the candidate stale through the production
    // delivery-obligation path; it is retained, not discarded.
    fixture.manager->requireDeliveryResults(sessionId, { "inv-3" });

    CandidateEvaluationState evaluation;
    evaluation.state = "evaluated";
    evaluation.thresholdPercent = 60;
    evaluation.activeRevision = fixture.manager->activeContext(sessionId)->revision();
    evaluation.evaluationCount = 1;
    fixture.manager->recordCandidateEvaluation(sessionId, evaluation);

    const std::shared_ptr<InferenceContext> candidate = fixture.manager->candidateContext(sessionId);
    require(candidate != nullptr, "the last valid candidate is retained during recalculation");

    protocol::CapabilityRegistry registry;
    const StatusResult status = sessionContext(fixture, registry);

    require(status.candidateStale, "the candidate's freshness is reported truthfully");
    require(!status.mirrors, "a stale candidate is retained and presented, never mirrored away");
    require(status.reduction > 0, "the stale candidate's reduction is still reported");
    require(status.present, "the candidate composition is presented");
}

void checkMirrorsBelowThreshold()
{
    std::cout << "candidate-mirrors-below-threshold\n";

    Fixture fixture;
    assemble(fixture);
    establishPair(fixture);

    CandidateEvaluationState evaluation;
    evaluation.state = "below-threshold";
    evaluation.thresholdPercent = 60;
    evaluation.activeRevision = fixture.manager->activeContext(sessionId)->revision();
    evaluation.reason = "utilization is below the evaluation threshold; the candidate mirrors "
                        "the active context";
    fixture.manager->recordCandidateEvaluation(sessionId, evaluation);

    protocol::CapabilityRegistry registry;
    const StatusResult status = sessionContext(fixture, registry);

    require(status.mirrors, "below the threshold the candidate mirrors the active context");
    require(status.reduction == 0, "below the threshold no potential reduction is reported");
}

// Multiple consecutive active context revisions and candidate evaluations: the
// genuine candidate is retained while the active revision advances, is not
// reverted to mirroring, is replaced atomically by a newer valid candidate, and
// its freshness is reported truthfully throughout.
void checkRetainedAcrossRevisions()
{
    std::cout << "candidate-retained-across-revisions\n";

    Fixture fixture;
    assemble(fixture);

    const std::vector<SessionRecord> base = baseRecords();
    const std::vector<SessionRecord> window = windowRecords();
    std::int64_t revision = 0;
    std::string owner;

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, base, {}, {}, fixture.manager->policyForConstruction(),
        fixture.budget, false, "");
    require(built.succeeded &&
            fixture.manager->incorporateConstruction(sessionId, built,
                                                    ConstructionPlacement::Promote,
                                                    revision, owner, 0),
            "the active context is established");

    const std::shared_ptr<InferenceContext> activeBase = fixture.manager->activeContext(sessionId);
    const ContextBuildResult extended = ContextBuilder::extend(
        sessionId, *activeBase, window, fixture.budget, {});
    require(extended.succeeded &&
            fixture.manager->incorporateConstruction(sessionId, extended,
                                                    ConstructionPlacement::Active,
                                                    revision, owner, 0),
            "the active context is incrementally extended");

    const std::int64_t firstActiveRevision = fixture.manager->activeContext(sessionId)->revision();
    const std::int64_t promotions = fixture.manager->sessionState(sessionId)->promotionCount;

    std::vector<SessionRecord> all = base;
    all.insert(all.end(), window.begin(), window.end());
    const ContextBuildResult candidateOne = ContextBuilder::build(
        sessionId, all, {}, {}, fixture.manager->policyForConstruction(),
        fixture.budget, false, "");
    fixture.manager->incorporateConstruction(sessionId, candidateOne,
                                            ConstructionPlacement::Candidate,
                                            revision, owner, 0);
    const std::int64_t firstCandidateRevision =
        fixture.manager->candidateContext(sessionId)->revision();

    CandidateEvaluationState evaluation;
    evaluation.state = "evaluated";
    evaluation.thresholdPercent = 60;
    evaluation.evaluationCount = 1;
    fixture.manager->recordCandidateEvaluation(sessionId, evaluation);

    protocol::CapabilityRegistry registry;
    StatusResult status = sessionContext(fixture, registry);
    require(!status.mirrors && status.reduction > 0 && !status.candidateStale,
            "the first genuine candidate is presented with its reduction");

    // The active context advances to a later revision; the candidate is retained.
    const std::vector<SessionRecord> later =
    {
        message(16, session::recordUserMessage, "user", "a later direction"),
        message(17, session::recordAssistantResponse, "assistant", "acknowledgement"),
    };
    const std::shared_ptr<InferenceContext> activeExtended =
        fixture.manager->activeContext(sessionId);
    const ContextBuildResult extendedLater = ContextBuilder::extend(
        sessionId, *activeExtended, later, fixture.budget, {});
    require(extendedLater.succeeded &&
            fixture.manager->incorporateConstruction(sessionId, extendedLater,
                                                    ConstructionPlacement::Active,
                                                    revision, owner, 0),
            "the active context advances to a later revision");
    require(fixture.manager->activeContext(sessionId)->revision() > firstActiveRevision,
            "the active context revision advanced");

    fixture.manager->requireDeliveryResults(sessionId, { "inv-9" });

    status = sessionContext(fixture, registry);
    require(fixture.manager->candidateContext(sessionId) != nullptr &&
                fixture.manager->candidateContext(sessionId)->revision() == firstCandidateRevision,
            "the candidate is retained while the active revision advances");
    require(!status.mirrors, "the candidate is not reverted to mirroring merely because the "
                                "active revision advanced");
    require(status.candidateStale, "the retained candidate's staleness is reported truthfully");

    // A newer valid candidate replaces it atomically.
    std::vector<SessionRecord> allLater = all;
    allLater.insert(allLater.end(), later.begin(), later.end());
    const ContextBuildResult candidateTwo = ContextBuilder::build(
        sessionId, allLater, {}, {}, fixture.manager->policyForConstruction(),
        fixture.budget, false, "");
    fixture.manager->incorporateConstruction(sessionId, candidateTwo,
                                            ConstructionPlacement::Candidate,
                                            revision, owner, 0);
    evaluation.evaluationCount = 2;
    fixture.manager->recordCandidateEvaluation(sessionId, evaluation);

    require(fixture.manager->candidateContext(sessionId)->revision() > firstCandidateRevision,
            "the newer valid candidate replaces the previous one atomically");

    status = sessionContext(fixture, registry);
    require(!status.mirrors && !status.candidateStale && status.reduction > 0,
            "the newer candidate is presented fresh with its reduction");
    require(fixture.manager->sessionState(sessionId)->promotionCount == promotions,
            "no evaluation promoted or discarded the active context");
}

}

int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : std::string();

    if (check == "candidate-presented-above-threshold")
        checkPresentedAboveThreshold();
    else if (check == "candidate-stale-retained-truthfully")
        checkStaleRetainedTruthfully();
    else if (check == "candidate-mirrors-below-threshold")
        checkMirrorsBelowThreshold();
    else if (check == "candidate-retained-across-revisions")
        checkRetainedAcrossRevisions();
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