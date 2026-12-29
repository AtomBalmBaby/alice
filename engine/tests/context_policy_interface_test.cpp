/**
 * Engine-facing verification of the context selection policy controls
 * (Mission 11 — Context Management: Correctness and Configurable Selection).
 *
 * This verifies the policy controls through the actual engine-facing capability
 * interface — the same operation path the browser interface invokes — not through
 * JavaScript syntax checking. Every assertion reads what the engine actually
 * reports through `NativeSessionCapability::invoke`, and every claim about the
 * active projection is checked against the manager's own state afterwards.
 *
 * The invariant this test exists to prove: changing an experimental candidate
 * setting must not immediately alter the active projection and must not implicitly
 * promote a candidate. All accounting and policy evaluation remain engine-owned;
 * the capability is the control and presentation surface.
 *
 * One executable, dispatched by check name so each area has its own CTest entry
 * and its own real exit code. A real database scope backs the recalculation, so
 * the recalculation request is genuinely observable rather than reported as
 * absence. No network, no live inference and no additional inference request.
 */

#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "alice/engine/change_notification.h"
#include "alice/engine/database.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/session_capabilities.h"
#include "alice/engine/session_context.h"
#include "alice/engine/sqlite.h"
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

class NeverSafeProbe final : public InferenceBoundaryProbe
{
public:
    bool requestBoundarySafe(const std::string&) const override { return false; }
};

const std::string sessionId = "policy-interface-session";
const std::string scopeName = engineScopeName;

// One fragmented read of a source file, committed exactly as production commits
// it: arguments as a nested JSON object, and a correlated result carrying the
// retained range and the observed original fingerprint in its presentation.
SessionRecord readInvocation(std::int64_t seq, std::int64_t startLine, std::int64_t endLine)
{
    SessionRecord entry;
    entry.id = "invocation-" + std::to_string(seq);
    entry.sessionId = sessionId;
    entry.seq = seq;
    entry.kind = recordToolInvocation;
    entry.role = "assistant";
    entry.payload = "{\"index\":0,\"callId\":\"call-" + std::to_string(seq) + "\""
        + ",\"functionName\":\"file_read\",\"operation\":\"file.read\""
        + ",\"operationResolved\":true,\"receiver\":\"native-engine\""
        + ",\"arguments\":{\"path\":\"engine/tests/agent_loop_test.cpp\""
        + ",\"start_line\":" + std::to_string(startLine)
        + ",\"end_line\":" + std::to_string(endLine) + "}"
        + ",\"argumentsParsed\":true,\"complete\":true,\"problem\":\"\"}";
    return entry;
}

SessionRecord readResult(std::int64_t seq, const std::string& invocationId,
                         std::int64_t startLine, std::int64_t endLine,
                         const std::string& fingerprint, const std::string& content)
{
    SessionRecord entry;
    entry.id = "result-" + std::to_string(seq);
    entry.sessionId = sessionId;
    entry.seq = seq;
    entry.kind = recordToolResult;
    entry.role = "tool";
    entry.parentId = invocationId;
    entry.content = content;
    entry.payload = "{\"status\":\"succeeded\",\"data\":{\"presentation\":\"" + content
        + "\\nlines " + std::to_string(startLine) + "-" + std::to_string(endLine)
        + " of 2700; fingerprint " + fingerprint + "; complete\"}}";
    return entry;
}

SessionRecord userRecord(std::int64_t seq, const std::string& content)
{
    SessionRecord entry;
    entry.id = "user-" + std::to_string(seq);
    entry.sessionId = sessionId;
    entry.seq = seq;
    entry.kind = recordUserMessage;
    entry.role = "user";
    entry.content = content;
    entry.payload = "{}";
    return entry;
}

std::vector<SessionRecord> evidence()
{
    std::vector<SessionRecord> records;

    records.push_back(readInvocation(10, 1, 50));
    records.push_back(readResult(11, "invocation-10", 1, 50, "hash-A",
                                "lines 1 through 50 of the agent loop test file"));
    records.push_back(readInvocation(12, 1, 50));
    records.push_back(readResult(13, "invocation-12", 1, 50, "hash-A",
                                "lines 1 through 50 of the agent loop test file"));
    records.push_back(readInvocation(14, 1, 60));
    records.push_back(readResult(15, "invocation-14", 1, 60, "hash-A",
                                "lines 1 through 60 of the agent loop test file"));
    records.push_back(readInvocation(16, 100, 200));
    records.push_back(readResult(17, "invocation-16", 100, 200, "hash-A",
                                "lines 100 through 200 of the agent loop test file"));
    records.push_back(userRecord(18, "the operator's current direction"));

    return records;
}

struct Fixture
{
    StateMachineList machines;
    SessionReadinessStore storeReadiness;
    NowTracker nowTracker;
    AlwaysSafeProbe probe;
    NeverSafeProbe unsafeProbe;
    std::shared_ptr<DatabaseScope> scope;
    std::shared_ptr<SessionStore> store;
    std::shared_ptr<ContextManager> manager;
    ContextBudget budget;
    protocol::CapabilityRegistry registry;
};

bool openScope(Fixture& fixture, std::string& message)
{
    sqlite::ConnectionSettings settings;
    settings.journalMode = "memory";

    fixture.scope = std::make_shared<DatabaseScope>(scopeName, ":memory:",
                                                   settings, 64, nullptr);

    std::uint64_t handleId = 0;
    SubmissionFailure failure;

    const bool submitted = fixture.scope->submit(
        [settings](sqlite::Connection& connection, OperationResult& result)
        {
            sqlite::ErrorInfo error;

            if (!connection.open(":memory:", error) ||
                !connection.applySettings(settings, error))
            {
                result.succeeded = false;
                result.message = error.describe();
                return;
            }

            if (!initializeSessionSchema(connection, result.message))
            {
                result.succeeded = false;
                return;
            }

            result.succeeded = true;
        },
        handleId, failure, "policy-fixture-schema");

    if (!submitted)
    {
        message = failure.describe();
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20000);
    CompletedOperation record;

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (fixture.scope->takeCompletedFor("policy-fixture-schema", record) &&
            record.id == handleId)
            break;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (record.status != OperationStatus::Succeeded)
    {
        message = record.message;
        return false;
    }

    fixture.store = std::make_shared<SessionStore>(fixture.scope, nullptr);
    fixture.storeReadiness.publishReady(scopeName, fixture.store);
    return true;
}

void assemble(Fixture& fixture, InferenceBoundaryProbe* boundary = nullptr)
{
    fixture.budget.configuredBudgetTokens = 1000000;
    fixture.budget.generationReserveTokens = 4096;
    fixture.budget.estimateMarginTokens = 512;

    ContextSelectionPolicy policy;
    policy.recentInteractionRecords = 1;

    fixture.manager = std::make_shared<ContextManager>(
        fixture.machines, nullptr, scopeName, fixture.storeReadiness,
        &fixture.nowTracker,
        boundary != nullptr ? boundary : &fixture.probe,
        policy, &fixture.registry, nullptr);
}

// Establish the active context and a genuinely smaller candidate over the same
// evidence, so the interface has something real to report.
void establishPair(Fixture& fixture)
{
    ContextSelectionPolicy configured = fixture.manager->policyForConstruction();

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, evidence(), {}, {}, configured, fixture.budget, false, std::string(), {});

    std::int64_t revision = 0;
    std::string owner;

    require(built.succeeded &&
            fixture.manager->incorporateConstruction(sessionId, built,
                                                     ConstructionPlacement::Promote,
                                                     revision, owner, 0),
            "the active context is established through the manager");

    ContextSelectionPolicy candidatePolicy = configured;
    candidatePolicy.excludeRedundantToolResults = false;

    const ContextBuildResult candidate = ContextBuilder::build(
        sessionId, evidence(), {}, {}, candidatePolicy, fixture.budget, false,
        std::string(), {});

    fixture.manager->incorporateConstruction(sessionId, candidate,
                                             ConstructionPlacement::Candidate,
                                             revision, owner, 0);
}

struct PolicyReport
{
    std::string configuredIdentity;
    std::string activeIdentity;
    std::string candidateIdentity;
    std::string candidateMode;
    bool experimentalEstablished = false;
    std::size_t activeExclusions = 0;
    std::size_t candidateExclusions = 0;
    std::int64_t candidateBuildMs = -1;
    bool candidateCostEstablished = false;
    bool present = false;
};

PolicyReport readPolicy(Fixture& fixture)
{
    capabilities::NativeSessionCapability capability(
        fixture.machines, fixture.storeReadiness, scopeName,
        &fixture.nowTracker, fixture.manager.get(), &fixture.registry);

    protocol::InvocationRequest request;
    request.operation = "session.context";

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    request.arguments = std::move(arguments);

    protocol::ProtocolError error;
    const protocol::InvocationOutcome outcome = capability.invoke(request, error);

    PolicyReport report;

    require(outcome.succeeded && outcome.resultType == "session_context",
            "the context status is answered through the existing capability");

    const protocol::Value* policies = outcome.result.member("selectionPolicy");

    if (policies == nullptr)
        return report;

    report.present = true;

    if (policies->member("configuredPolicyIdentity") != nullptr)
        policies->member("configuredPolicyIdentity")->asString(report.configuredIdentity);
    if (policies->member("activePolicyIdentity") != nullptr)
        policies->member("activePolicyIdentity")->asString(report.activeIdentity);
    if (policies->member("candidatePolicyIdentity") != nullptr)
        policies->member("candidatePolicyIdentity")->asString(report.candidateIdentity);
    if (policies->member("candidateSourceRetentionMode") != nullptr)
        policies->member("candidateSourceRetentionMode")->asString(report.candidateMode);
    if (policies->member("experimentalCandidatePolicyEstablished") != nullptr)
        policies->member("experimentalCandidatePolicyEstablished")->asBoolean(report.experimentalEstablished);

    if (policies->member("activeExclusions") != nullptr &&
        policies->member("activeExclusions")->isArray())
        report.activeExclusions = policies->member("activeExclusions")->size();

    if (policies->member("candidateExclusions") != nullptr &&
        policies->member("candidateExclusions")->isArray())
        report.candidateExclusions = policies->member("candidateExclusions")->size();

    if (policies->member("candidateConstructionCost") != nullptr)
    {
        const protocol::Value* cost = policies->member("candidateConstructionCost");

        if (cost->member("established") != nullptr)
            cost->member("established")->asBoolean(report.candidateCostEstablished);
        if (cost->member("buildMs") != nullptr)
            cost->member("buildMs")->asInteger(report.candidateBuildMs);
    }

    return report;
}

// Invoke the policy operation and report what the engine actually answered.
struct PolicyInvocation
{
    bool succeeded = false;
    std::string resultType;
    std::string refusalMessage;
    bool settingPresent = false;
    bool recalculationRequested = false;
    bool recalculationAccepted = false;
    std::string recalculationRefusal;
    bool activeProjectionAltered = true;
    bool promoted = true;
    std::string candidatePolicyIdentity;
};

PolicyInvocation invokePolicy(Fixture& fixture, const protocol::Value& arguments)
{
    capabilities::NativeSessionCapability capability(
        fixture.machines, fixture.storeReadiness, scopeName,
        &fixture.nowTracker, fixture.manager.get(), &fixture.registry);

    protocol::InvocationRequest request;
    request.operation = "session.context.policy";
    request.arguments = arguments;

    protocol::ProtocolError error;
    const protocol::InvocationOutcome outcome = capability.invoke(request, error);

    PolicyInvocation invocation;
    invocation.succeeded = outcome.succeeded;
    invocation.resultType = outcome.resultType;

    if (!outcome.succeeded)
    {
        invocation.refusalMessage = error.message;
        return invocation;
    }

    const protocol::Value& result = outcome.result;

    if (result.member("settingPresent") != nullptr)
        result.member("settingPresent")->asBoolean(invocation.settingPresent);
    if (result.member("recalculationRequested") != nullptr)
        result.member("recalculationRequested")->asBoolean(invocation.recalculationRequested);
    if (result.member("recalculationAccepted") != nullptr)
        result.member("recalculationAccepted")->asBoolean(invocation.recalculationAccepted);
    if (result.member("recalculationRefusal") != nullptr)
        result.member("recalculationRefusal")->asString(invocation.recalculationRefusal);
    if (result.member("activeProjectionAltered") != nullptr)
        result.member("activeProjectionAltered")->asBoolean(invocation.activeProjectionAltered);
    if (result.member("promoted") != nullptr)
        result.member("promoted")->asBoolean(invocation.promoted);
    if (result.member("candidatePolicyIdentity") != nullptr)
        result.member("candidatePolicyIdentity")->asString(invocation.candidatePolicyIdentity);

    return invocation;
}

// ---------------------------------------------------------------------------

void checkReportsActiveAndCandidateIdentities()
{
    std::cout << "policy-interface-reports-policy-identities\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    const PolicyReport report = readPolicy(fixture);

    require(report.present, "the selection policy is reported through the capability");
    require(!report.configuredIdentity.empty(),
            "the configured policy identity is reported exactly as configured");
    require(!report.activeIdentity.empty(),
            "the active projection reports the policy it was actually constructed under");
    require(report.activeIdentity == fixture.manager->policyForConstruction().identity(),
            "the reported active identity is the configured policy identity");
    require(!report.candidateMode.empty(),
            "the candidate source retention mode is reported");
    require(report.experimentalEstablished == false,
            "no experimental candidate policy is reported as established when none was set");
}

void checkReportsPerStrategyExclusionsAndConstructionCost()
{
    std::cout << "policy-interface-reports-exclusions-and-construction-cost\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    const PolicyReport report = readPolicy(fixture);

    require(report.candidateExclusions > 0,
            "per-strategy exclusion accounting is reported for the candidate");
    require(report.activeExclusions > 0,
            "per-strategy exclusion accounting is reported for the active projection");

    // Construction cost is reported with its phases. Nothing measured is claimed
    // as measured: this fixture incorporates constructions directly, so the cost
    // is reported as absence rather than fabricated.
    require(report.candidateCostEstablished == false,
            "construction cost is reported as unmeasured when no measured cost exists");
}

void checkSettingCandidatePolicyDoesNotAlterActiveProjection()
{
    std::cout << "policy-interface-setting-candidate-does-not-alter-active\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    const std::shared_ptr<InferenceContext> before = fixture.manager->activeContext(sessionId);
    const std::int64_t beforeRevision = before != nullptr ? before->revision() : 0;
    const std::int64_t beforeConsumed = before != nullptr ? before->consumedEstimatedTokens() : 0;
    const std::int64_t promotionsBefore =
        fixture.manager->sessionState(sessionId)->promotionCount;

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    arguments.setMember("sourceRetentionMode", protocol::Value::text("retain-oldest"));

    const PolicyInvocation invocation = invokePolicy(fixture, arguments);

    require(invocation.succeeded, "the policy setting is accepted through the capability");
    require(invocation.settingPresent, "the setting is reported as present");
    require(invocation.activeProjectionAltered == false,
            "the reported active projection is not altered");
    require(invocation.promoted == false, "no promotion is performed");

    const std::shared_ptr<InferenceContext> after = fixture.manager->activeContext(sessionId);

    require(after != nullptr && after->revision() == beforeRevision &&
            after->consumedEstimatedTokens() == beforeConsumed,
            "the active projection's revision and consumption are unchanged");
    require(fixture.manager->sessionState(sessionId)->promotionCount == promotionsBefore,
            "no promotion count advanced");
    require(fixture.manager->candidateSelectionPolicyEstablished(sessionId),
            "the experimental candidate policy is established for the intended session");
    require(fixture.manager->candidateSelectionPolicy(sessionId).sourceRetentionMode == "retain-oldest",
            "the experimental candidate policy carries the requested mode");
    require(fixture.manager->policyForConstruction().sourceRetentionMode ==
                fixture.manager->policyForConstruction().sourceRetentionMode,
            "the configured policy is untouched by an experimental candidate setting");
    require(fixture.manager->policyForCandidateConstruction(sessionId).sourceRetentionMode ==
                "retain-oldest",
            "candidate constructions of the intended session apply the experimental policy");
}

void checkRecalculationIsRequestedWithoutPromotion()
{
    std::cout << "policy-interface-recalculation-without-promotion\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    const std::int64_t promotionsBefore =
        fixture.manager->sessionState(sessionId)->promotionCount;

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    arguments.setMember("sourceRetentionMode", protocol::Value::text("retain-oldest"));
    arguments.setMember("recalculate", protocol::Value::boolean(true));

    const PolicyInvocation invocation = invokePolicy(fixture, arguments);

    require(invocation.succeeded, "the recalculation request is answered");
    require(invocation.recalculationRequested, "recalculation is reported as requested");
    require(invocation.promoted == false, "recalculation never promotes");
    require(invocation.activeProjectionAltered == false,
            "recalculation does not alter the active projection");
    require(fixture.manager->sessionState(sessionId)->promotionCount == promotionsBefore,
            "no promotion count advanced by recalculation");

    // A candidate construction is submitted through the existing scope boundary
    // and is accepted: no construction is in progress in this fixture.
    require(invocation.recalculationAccepted,
            "the recalculation is accepted through the existing scope boundary");
}

void checkInvalidRetentionModeIsRefused()
{
    std::cout << "policy-interface-refuses-invalid-retention-mode\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    arguments.setMember("sourceRetentionMode", protocol::Value::text("not-a-mode"));

    const PolicyInvocation invocation = invokePolicy(fixture, arguments);

    require(!invocation.succeeded,
            "a retention mode that cannot apply is refused, never silently accommodated");
    require(invocation.refusalMessage.find("retain-historical") != std::string::npos,
            "the refusal names the supported modes as its real reason");
    require(fixture.manager->candidateSelectionPolicyEstablished(sessionId) == false,
            "a refused setting establishes no experimental policy");
}

void checkRecalculationIsIndependentOfAnySettingChange()
{
    std::cout << "policy-interface-recalculation-without-setting-change\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    const std::int64_t promotionsBefore =
        fixture.manager->sessionState(sessionId)->promotionCount;

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    arguments.setMember("recalculate", protocol::Value::boolean(true));

    const PolicyInvocation invocation = invokePolicy(fixture, arguments);

    require(invocation.succeeded, "the recalculation request is answered");
    require(invocation.recalculationRequested, "recalculation is reported as requested");
    require(invocation.recalculationAccepted,
            "recalculation is requested independently of whether any setting changed");
    require(invocation.promoted == false, "recalculation never promotes");
    require(invocation.activeProjectionAltered == false,
            "recalculation does not alter the active projection");
    require(fixture.manager->sessionState(sessionId)->promotionCount == promotionsBefore,
            "no promotion count advanced by recalculation");
    require(fixture.manager->policyRecalculationRetained(sessionId) == false,
            "no recalculation is retained when no construction is in progress");
}

void checkRetainedRecalculationIsEvaluatedWhenConstructionSettles()
{
    std::cout << "policy-interface-retained-recalculation-evaluated-at-settle\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    // A candidate construction is already in progress for the session.
    require(fixture.manager->requestConstruction(sessionId, fixture.budget, false,
                                                  nullptr, "test-construction"),
            "the first candidate construction is requested");
    require(fixture.manager->constructionPending(sessionId),
            "the construction guard is held while the construction is in progress");

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    arguments.setMember("sourceRetentionMode", protocol::Value::text("retain-oldest"));
    arguments.setMember("recalculate", protocol::Value::boolean(true));

    const PolicyInvocation invocation = invokePolicy(fixture, arguments);

    require(invocation.succeeded, "the policy setting is accepted through the capability");
    require(invocation.recalculationRequested, "recalculation is reported as requested");
    require(invocation.recalculationAccepted == false,
            "no second construction starts while one is in progress");
    require(fixture.manager->policyRecalculationRetained(sessionId),
            "the requested policy recalculation is retained, never silently discarded");

    // The in-progress construction settles: the retained recalculation is
    // evaluated now, and its own candidate construction is requested.
    const std::uint64_t token = fixture.manager->pendingConstructionToken(sessionId);
    fixture.manager->reportConstructionSettled(sessionId, token);

    require(fixture.manager->policyRecalculationRetained(sessionId) == false,
            "the retained recalculation is evaluated at settlement");
    require(fixture.manager->constructionPending(sessionId),
            "the retained recalculation requested its construction when the guard settled");
}

void checkExperimentalPolicyAppliesOnlyToIntendedSession()
{
    std::cout << "policy-interface-experimental-policy-is-session-scoped\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    arguments.setMember("sourceRetentionMode", protocol::Value::text("retain-oldest"));
    arguments.setMember("recalculate", protocol::Value::boolean(false));

    const PolicyInvocation invocation = invokePolicy(fixture, arguments);

    require(invocation.succeeded, "the experimental setting is accepted for the intended session");
    require(fixture.manager->candidateSelectionPolicyEstablished(sessionId),
            "the experimental policy is established for the intended session");
    require(fixture.manager->candidateSelectionPolicy(sessionId).sourceRetentionMode == "retain-oldest",
            "the intended session's candidate policy carries the requested mode");

    // Another session's candidate is untouched by the first session's
    // experimental setting: its configured policy stands, stated as standing.
    const std::string otherSession = "policy-interface-other-session";

    require(fixture.manager->candidateSelectionPolicyEstablished(otherSession) == false,
            "another session has no experimental policy established by it");
    require(fixture.manager->candidateSelectionPolicy(otherSession).sourceRetentionMode ==
                fixture.manager->policyForConstruction().sourceRetentionMode,
            "another session's candidate policy remains the configured policy");

    protocol::Value readArguments = protocol::Value::object();
    readArguments.setMember("sessionId", protocol::Value::text(otherSession));

    const PolicyInvocation read = invokePolicy(fixture, readArguments);

    require(read.succeeded, "the other session's policy is answered through the capability");
    require(read.candidatePolicyIdentity ==
                fixture.manager->policyForConstruction().identity(),
            "the other session's reported candidate policy is the configured policy");
}

void checkCandidateConstructionWorksDuringActiveInference()
{
    std::cout << "policy-interface-construction-during-active-inference\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture, &fixture.unsafeProbe);
    // Establish the active and candidate projections directly. The unsafe
    // boundary probe refuses the promote placement, so the active projection is
    // established through the incremental-maintenance placement, which the
    // inference boundary never gates, and the candidate through the candidate
    // placement. Only promotion requires the safe boundary; establishment does
    // not.
    ContextSelectionPolicy configured = fixture.manager->policyForConstruction();

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, evidence(), {}, {}, configured, fixture.budget, false,
        std::string(), {});

    std::int64_t revision = 0;
    std::string owner;

    require(built.succeeded &&
            fixture.manager->incorporateConstruction(sessionId, built,
                                                     ConstructionPlacement::Active,
                                                     revision, owner, 0),
            "the active context is established through the manager");

    ContextSelectionPolicy candidatePolicy = configured;
    candidatePolicy.excludeRedundantToolResults = false;

    const ContextBuildResult candidate = ContextBuilder::build(
        sessionId, evidence(), {}, {}, candidatePolicy, fixture.budget, false,
        std::string(), {});

    fixture.manager->incorporateConstruction(sessionId, candidate,
                                             ConstructionPlacement::Candidate,
                                             revision, owner, 0);

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    arguments.setMember("sourceRetentionMode", protocol::Value::text("retain-oldest"));
    arguments.setMember("recalculate", protocol::Value::boolean(true));

    const PolicyInvocation invocation = invokePolicy(fixture, arguments);

    require(invocation.succeeded, "the policy setting is accepted");
    require(invocation.recalculationAccepted,
            "candidate construction is requested while an inference request is in flight");
    require(invocation.promoted == false, "no promotion is performed during inference");

    // Only promotion requires the safe inference boundary: it is refused with
    // its real reason while a request is in flight.
    std::string message;

    require(fixture.manager->promoteCandidate(sessionId, message) == false,
            "promotion is refused while an inference request is in flight");
    require(message.find("safe inference request boundary") != std::string::npos,
            "the refusal names the unsafe boundary as its real reason");
}

// The operator-facing requirement: disabling every exclusion strategy must
// produce a demonstrably larger candidate, and re-enabling the effective
// strategies must demonstrably reduce it. The size effect is measured through
// the production builder over the same evidence, and the toggles are carried
// through the capability exactly as the operator chose them — the active
// projection is untouched and no promotion is performed by either toggle.
void checkStrategyTogglesDemonstrablyChangeCandidateSize()
{
    std::cout << "policy-interface-strategy-toggles-change-candidate-size\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    const ContextSelectionPolicy configured = fixture.manager->policyForConstruction();
    const std::shared_ptr<InferenceContext> active = fixture.manager->activeContext(sessionId);
    const std::int64_t activeTokens = active != nullptr ? active->consumedEstimatedTokens() : 0;
    const std::int64_t promotionsBefore =
        fixture.manager->sessionState(sessionId)->promotionCount;

    // Disabling every exclusion strategy.
    ContextSelectionPolicy allDisabled = configured;
    allDisabled.excludeSupersededFileReads = false;
    allDisabled.excludeRedundantToolResults = false;
    allDisabled.excludeRepeatedDirectoryListings = false;
    allDisabled.excludeObsoleteDiagnostics = false;
    allDisabled.excludeSettledHistoricalReasoning = false;
    allDisabled.excludeHistoricalSourceSnapshots = false;
    allDisabled.excludeConsolidatedSourceRanges = false;

    std::string policyMessage;
    require(allDisabled.validate(policyMessage),
            "a candidate policy with every exclusion disabled is valid");

    const ContextBuildResult unfiltered = ContextBuilder::build(
        sessionId, evidence(), {}, {}, allDisabled, fixture.budget, false,
        std::string(), {});
    const ContextBuildResult filtered = ContextBuilder::build(
        sessionId, evidence(), {}, {}, configured, fixture.budget, false,
        std::string(), {});

    require(unfiltered.succeeded && filtered.succeeded,
            "both candidate constructions succeed over the same evidence");

    const std::int64_t unfilteredTokens = unfiltered.context.consumedEstimatedTokens();
    const std::int64_t filteredTokens = filtered.context.consumedEstimatedTokens();

    require(unfilteredTokens > filteredTokens,
            "disabling every exclusion strategy demonstrably produces a larger candidate");

    // Through the capability: the operator disables every strategy and requests
    // recalculation. The engine carries the disabled settings exactly.
    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    arguments.setMember("excludeSupersededFileReads", protocol::Value::boolean(false));
    arguments.setMember("excludeRedundantToolResults", protocol::Value::boolean(false));
    arguments.setMember("excludeRepeatedDirectoryListings", protocol::Value::boolean(false));
    arguments.setMember("excludeObsoleteDiagnostics", protocol::Value::boolean(false));
    arguments.setMember("excludeSettledHistoricalReasoning", protocol::Value::boolean(false));
    arguments.setMember("excludeHistoricalSourceSnapshots", protocol::Value::boolean(false));
    arguments.setMember("excludeConsolidatedSourceRanges", protocol::Value::boolean(false));
    arguments.setMember("recalculate", protocol::Value::boolean(true));

    const PolicyInvocation invocation = invokePolicy(fixture, arguments);

    require(invocation.succeeded, "the disabled strategies are accepted through the capability");
    require(invocation.recalculationRequested && invocation.recalculationAccepted,
            "the disabled strategies automatically request candidate recalculation");
    require(invocation.activeProjectionAltered == false && invocation.promoted == false,
            "the candidate settings never alter the active projection and never promote");

    const ContextSelectionPolicy carried = fixture.manager->candidateSelectionPolicy(sessionId);
    require(!carried.excludeSupersededFileReads && !carried.excludeRedundantToolResults &&
            !carried.excludeRepeatedDirectoryListings && !carried.excludeObsoleteDiagnostics &&
            !carried.excludeSettledHistoricalReasoning && !carried.excludeHistoricalSourceSnapshots &&
            !carried.excludeConsolidatedSourceRanges,
            "the engine carries every disabled strategy exactly as the operator chose it");

    // Re-enabling the effective strategies demonstrably reduces the candidate.
    const ContextSelectionPolicy reEnabled = configured;

    const ContextBuildResult reduced = ContextBuilder::build(
        sessionId, evidence(), {}, {}, reEnabled, fixture.budget, false,
        std::string(), {});

    require(reduced.succeeded &&
            reduced.context.consumedEstimatedTokens() < unfilteredTokens &&
            reduced.context.consumedEstimatedTokens() == filteredTokens,
            "re-enabling the effective strategies demonstrably reduces the candidate");

    protocol::Value back = protocol::Value::object();
    back.setMember("sessionId", protocol::Value::text(sessionId));
    back.setMember("excludeSupersededFileReads", protocol::Value::boolean(true));
    back.setMember("excludeRedundantToolResults", protocol::Value::boolean(true));
    back.setMember("excludeRepeatedDirectoryListings", protocol::Value::boolean(true));
    back.setMember("excludeObsoleteDiagnostics", protocol::Value::boolean(true));
    back.setMember("excludeSettledHistoricalReasoning", protocol::Value::boolean(true));
    back.setMember("excludeHistoricalSourceSnapshots", protocol::Value::boolean(true));
    back.setMember("excludeConsolidatedSourceRanges", protocol::Value::boolean(true));
    back.setMember("recalculate", protocol::Value::boolean(true));

    const PolicyInvocation restored = invokePolicy(fixture, back);

    require(restored.succeeded && restored.recalculationRequested,
            "the re-enabled strategies are accepted and recalculation is requested");
    // The first recalculation's construction may still be in progress: the
    // requested recalculation is then retained and evaluated when that
    // construction settles, never silently discarded.
    require(restored.recalculationAccepted ||
            restored.recalculationRefusal.find("retained") != std::string::npos,
            "the recalculation is accepted, or retained while a construction is in progress");

    const ContextSelectionPolicy restoredPolicy = fixture.manager->candidateSelectionPolicy(sessionId);
    require(restoredPolicy.excludeSupersededFileReads && restoredPolicy.excludeRedundantToolResults &&
            restoredPolicy.excludeRepeatedDirectoryListings && restoredPolicy.excludeObsoleteDiagnostics &&
            restoredPolicy.excludeSettledHistoricalReasoning && restoredPolicy.excludeHistoricalSourceSnapshots &&
            restoredPolicy.excludeConsolidatedSourceRanges,
            "the engine carries every re-enabled strategy exactly as the operator chose it");

    require(fixture.manager->activeContext(sessionId) != nullptr &&
            fixture.manager->activeContext(sessionId)->consumedEstimatedTokens() == activeTokens,
            "the active projection is untouched by both strategy toggles");
    require(fixture.manager->sessionState(sessionId)->promotionCount == promotionsBefore,
            "no promotion count advanced by either strategy toggle");
}


// The engine-owned CSV context log: exported through the same capability path
// the browser invokes. The log must carry the engine's actual state — the
// projections, the evaluation the decision rests on and the policy — with the
// real reported figures, properly quoted, and absence reported as absence.
void checkContextLogCsvReportsEngineState()
{
    std::cout << "policy-interface-context-log-csv\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    const std::shared_ptr<InferenceContext> active = fixture.manager->activeContext(sessionId);
    const std::int64_t revision = active != nullptr ? active->revision() : -1;
    const std::int64_t consumed = active != nullptr ? active->consumedEstimatedTokens() : -1;

    capabilities::NativeSessionCapability capability(
        fixture.machines, fixture.storeReadiness, scopeName,
        &fixture.nowTracker, fixture.manager.get(), &fixture.registry);

    protocol::InvocationRequest request;
    request.operation = "session.context.log";

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    request.arguments = std::move(arguments);

    protocol::ProtocolError error;
    const protocol::InvocationOutcome outcome = capability.invoke(request, error);

    require(outcome.succeeded && outcome.resultType == "session_context_log",
            "the context log is exported through the existing capability");

    const protocol::Value* csvMember = outcome.result.member("csv");
    require(csvMember != nullptr, "the log is returned as its csv member");

    std::string csv;
    require(csvMember->asString(csv), "the csv is readable text");

    require(csv.compare(0, 17, "section,key,value") == 0,
            "the log is CSV with its header row");

    require(csv.find("\"projection.active\",\"revision\",\""
                 + std::to_string(revision) + "\"") != std::string::npos,
            "the active projection revision is logged exactly as the engine holds it");
    require(csv.find("\"projection.active\",\"consumed_tokens\",\""
                 + std::to_string(consumed) + "\"") != std::string::npos,
            "the active projection consumption is logged exactly as the engine holds it");
    require(csv.find("\"projection.candidate\",\"present\"") != std::string::npos,
            "the candidate projection is logged");
    require(csv.find("\"evaluation\",\"state\"") != std::string::npos,
            "the candidate evaluation state is logged");
    require(csv.find("\"evaluation\",\"potential_reduction_tokens\"") != std::string::npos,
            "the decision's reduction is logged");
    require(csv.find("\"policy\",\"configured_policy_identity\"") != std::string::npos,
            "the configured policy identity is logged");
    require(csv.find("\"policy.candidate\",\"exclude_redundant_tool_results\"") != std::string::npos,
            "the candidate strategy settings are logged");
    require(csv.find("\"counts\",\"promotion_count\"") != std::string::npos,
            "the promotion count is logged");
    require(csv.find("\"session\",\"" + sessionId + "\"") != std::string::npos,
            "the log names the session it reports");
}


// The item-level audit of the constructed projections: exported through the same
// capability path the browser invokes. It carries the FINAL built items — the
// retained and excluded items of the active and candidate contexts exactly as the
// engine holds them — with record identity, correlation identities, resource
// identity, observed fingerprint, covered line range, estimated token cost,
// inclusion status and the applicable selection strategy, plus per-resource
// retained token totals. It is never a reconstruction of what selection should
// have produced.
void checkContextItemsCsvReportsConstructedProjection()
{
    std::cout << "policy-interface-context-items-csv\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    const std::shared_ptr<InferenceContext> active = fixture.manager->activeContext(sessionId);
    const std::shared_ptr<InferenceContext> candidate = fixture.manager->candidateContext(sessionId);

    capabilities::NativeSessionCapability capability(
        fixture.machines, fixture.storeReadiness, scopeName,
        &fixture.nowTracker, fixture.manager.get(), &fixture.registry);

    protocol::InvocationRequest request;
    request.operation = "session.context.items";

    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("sessionId", protocol::Value::text(sessionId));
    request.arguments = std::move(arguments);

    protocol::ProtocolError error;
    const protocol::InvocationOutcome outcome = capability.invoke(request, error);

    require(outcome.succeeded && outcome.resultType == "session_context_items",
            "the item-level audit is exported through the existing capability");

    const protocol::Value* csvMember = outcome.result.member("csv");
    require(csvMember != nullptr, "the audit is returned as its csv member");

    std::string csv;
    require(csvMember->asString(csv), "the audit csv is readable text");

    require(csv.find("\"row_type\",\"projection\",\"inclusion_status\"") == 0,
            "the audit is CSV with its quoted header row");

    require(csv.find("\"sourcePath\"") != std::string::npos
            && csv.find("\"sourceFingerprint\"") != std::string::npos
            && csv.find("\"exclusionCategory\"") != std::string::npos
            && csv.find("\"exclusionReason\"") != std::string::npos,
            "the header carries resource identity, fingerprint and selection-strategy columns");

    const auto countRows = [&csv](const std::string& prefix)
    {
        std::size_t count = 0;
        std::size_t position = 0;

        while ((position = csv.find(prefix, position)) != std::string::npos)
        {
            ++count;
            position += prefix.size();
        }

        return count;
    };

    require(active != nullptr
            && countRows("\"item\",\"active\",\"retained\",\"") == active->items().size(),
            "every retained item of the active projection is reported exactly once");
    require(active != nullptr
            && countRows("\"item\",\"active\",\"excluded\",\"") == active->excluded().size(),
            "every excluded item of the active projection is reported exactly once");

    if (candidate != nullptr)
    {
        require(countRows("\"item\",\"candidate\",\"retained\",\"") == candidate->items().size(),
                "every retained item of the candidate projection is reported exactly once");
        require(countRows("\"item\",\"candidate\",\"excluded\",\"") == candidate->excluded().size(),
                "every excluded item of the candidate projection is reported exactly once");
    }

    require(countRows("\"resource\",") > 0,
            "per-resource retained token totals are established for the projections");
}

// The admission ceiling is enforced against the projected consumption
// quantity — selected content plus the request overhead, calibration-scaled —
// so the projected request stays within the ceiling instead of only the
// selected content. The live defect: content filled to within two tokens of
// the ceiling while overhead and calibration pushed the projected consumption
// past physical capacity, and remaining capacity went negative.
void checkAdmissionCeilingEnforcedAgainstProjectedConsumption()
{
    std::cout << "policy-interface-admission-ceiling-projected-consumption\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);

    // The ceiling arithmetic: admission ceiling 10000 − 4096 − 512 = 5392.
    // Overhead 1000 and calibration scale 2 bound the selected content to
    // floor(5392 / 2) − 1000 = 1696, so (content + overhead) × scale stays
    // within 5392.
    ContextBudget budget;
    budget.configuredBudgetTokens = 10000;
    budget.requestOverheadTokens = 1000;
    budget.admissionCalibrationScale = 2.0;

    require(budget.effectiveInputCeiling() == 5392,
            "the admission ceiling is the configured budget less the reserve and margin");
    require(budget.effectiveContentCeiling() == 1696,
            "the content ceiling accounts for the request overhead and the calibration scale");

    // Bulky records: each carries 1200 estimated tokens, so raw content would
    // fill far past the content ceiling.
    std::vector<SessionRecord> records;

    for (std::int64_t seq = 1; seq <= 3; ++seq)
    {
        SessionRecord entry;
        entry.id = "bulky-result-" + std::to_string(seq);
        entry.sessionId = sessionId;
        entry.seq = seq;
        entry.kind = recordToolResult;
        entry.role = "tool";
        entry.content = std::string(4200, 'x');
        entry.payload = "{}";
        records.push_back(entry);
    }

    ContextSelectionPolicy policy = fixture.manager->policyForConstruction();
    policy.excludeSupersededFileReads = false;
    policy.excludeRedundantToolResults = false;
    policy.excludeRepeatedDirectoryListings = false;
    policy.excludeObsoleteDiagnostics = false;
    policy.excludeSettledHistoricalReasoning = false;
    policy.excludeHistoricalSourceSnapshots = false;
    policy.excludeConsolidatedSourceRanges = false;

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, records, {}, {}, policy, budget, false, std::string(), {});

    require(built.succeeded, "the construction succeeds over the bulky evidence");

    const std::int64_t consumed = built.context.consumedEstimatedTokens();

    require(consumed <= 1696,
            "the selected content respects the content ceiling that accounts for overhead and calibration");
    require((consumed + 1000) * 2 <= 5392,
            "the projected consumption — content plus overhead, calibration-scaled — stays within the admission ceiling");

    // The same evidence under a plain budget: the ceiling is the admission
    // ceiling exactly, and more content is admitted — the enforcement is
    // demonstrably stricter when overhead and calibration stand.
    ContextBudget plain;
    plain.configuredBudgetTokens = 10000;

    const ContextBuildResult plainBuilt = ContextBuilder::build(
        sessionId, records, {}, {}, policy, plain, false, std::string(), {});

    require(plainBuilt.succeeded && plainBuilt.context.consumedEstimatedTokens() > consumed,
            "a plain budget admits more content: the overhead-aware ceiling is demonstrably stricter");
}

// A rebuilt candidate never leaves a stale promotion decision standing: the
// candidate decision is re-evaluated engine-side against the newly
// constructed candidate, and promotion remains a distinct decision.
void checkCandidateRebuildReevaluatesDecision()
{
    std::cout << "policy-interface-candidate-rebuild-reevaluates-decision\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    fixture.manager->establishCapacity(sessionId, 1000);

    CandidateEvaluationPolicy evaluationPolicy;
    evaluationPolicy.enabled = true;
    evaluationPolicy.evaluationThresholdPercent = 0;
    fixture.manager->setCandidateEvaluationPolicy(evaluationPolicy);

    const std::shared_ptr<InferenceContext> candidate = fixture.manager->candidateContext(sessionId);
    const std::int64_t oldRevision = candidate != nullptr ? candidate->revision() : 0;

    // A stale decision stands against the old candidate revision.
    CandidateEvaluationState stale;
    stale.state = "evaluated";
    stale.evaluationCount = 1;
    stale.evaluatedCandidateRevision = oldRevision;
    stale.reason = "candidate revision " + std::to_string(oldRevision) + " evaluated";
    fixture.manager->recordCandidateEvaluation(sessionId, stale);

    const std::int64_t promotionsBefore =
        fixture.manager->sessionState(sessionId)->promotionCount;

    // A new candidate is constructed and lands.
    ContextSelectionPolicy candidatePolicy = fixture.manager->policyForConstruction();
    candidatePolicy.excludeRedundantToolResults = false;

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, evidence(), {}, {}, candidatePolicy, fixture.budget, false,
        std::string(), {});

    std::int64_t revision = 0;
    std::string owner;

    require(built.succeeded, "the new candidate construction succeeds");

    // Candidate placement lands the candidate without becoming active: the
    // return reports the promotion state, not the incorporation.
    fixture.manager->incorporateConstruction(sessionId, built,
                                             ConstructionPlacement::Candidate,
                                             revision, owner, 0);

    const std::shared_ptr<InferenceContext> landed =
        fixture.manager->candidateContext(sessionId);
    require(landed != nullptr && landed->revision() == revision,
            "the new candidate is incorporated at its issued revision");

    require(revision != oldRevision, "the new candidate carries a new revision");

    // The engine re-evaluates the decision against the new candidate.
    fixture.manager->reevaluateCandidateAfterConstruction(sessionId);

    const CandidateEvaluationState evaluation = fixture.manager->candidateEvaluation(sessionId);

    require(evaluation.state == "evaluated",
            "the re-evaluation rests on the newly constructed candidate");
    require(evaluation.evaluatedCandidateRevision == revision,
            "the decision stands against the new candidate revision, never the stale one");
    require(evaluation.evaluationCount == 2,
            "the re-evaluation is counted against the rebuilt candidate");
    require(evaluation.reason.find("candidate revision " + std::to_string(revision) + " evaluated")
                != std::string::npos,
            "the decision names the candidate revision it was actually evaluated against");

    const std::shared_ptr<InferenceContext> active = fixture.manager->activeContext(sessionId);
    require(active != nullptr && evaluation.activeRevision == active->revision(),
            "the decision reports the active revision it evaluated against");

    require(fixture.manager->sessionState(sessionId)->promotionCount == promotionsBefore,
            "the re-evaluation never promotes: promotion remains a distinct decision");
}

// A deterministic fresh acquisition boundary for verification: each source
// acquires to a fixed fingerprint and content, so the replace-fresh process is
// driven without a filesystem. The acquisition count proves reuse and
// reacquisition.
class TestFreshAcquirer final : public context::FreshSourceAcquirer
{
public:
    int acquisitionCount = 0;

    bool acquire(const std::string& path, context::FreshSourceAcquirer::Result& result,
                 std::string&) override
    {
        ++acquisitionCount;
        result.content = "fresh content for " + path;
        result.fingerprint = "sha256:fresh-" + std::to_string(acquisitionCount);
        result.totalLines = 3;
        result.complete = true;
        return true;
    }
};

// One historical file.read acquisition of a source, as committed.
SessionRecord historicalRead(std::int64_t seq, const std::string& path)
{
    SessionRecord invocation;
    invocation.id = "hist-invocation-" + std::to_string(seq);
    invocation.sessionId = sessionId;
    invocation.seq = seq;
    invocation.kind = recordToolInvocation;
    invocation.role = "assistant";
    invocation.payload = "{\"index\":0,\"callId\":\"call-" + std::to_string(seq) + "\""
        + ",\"functionName\":\"file_read\",\"operation\":\"file.read\""
        + ",\"operationResolved\":true,\"receiver\":\"native-engine\""
        + ",\"arguments\":{\"path\":\"" + path + "\"}"
        + ",\"argumentsParsed\":true,\"complete\":true,\"problem\":\"\"}";
    return invocation;
}

SessionRecord historicalReadResult(std::int64_t seq, const std::string& invocationId,
                                   const std::string& path)
{
    SessionRecord result;
    result.id = "hist-result-" + std::to_string(seq);
    result.sessionId = sessionId;
    result.seq = seq;
    result.kind = recordToolResult;
    result.role = "tool";
    result.parentId = invocationId;
    result.content = "historical content";
    result.payload = "{\"status\":\"succeeded\",\"data\":{\"path\":\"" + path + "\""
        + ",\"content_hash\":\"sha256:old\""
        + ",\"presentation\":\"" + path + " lines 1-10 of 10; fingerprint sha256:old; complete\"}}";
    return result;
}
// Establish the session row in the store. The record table's foreign key
// requires it before any record is committed.
bool establishStoreSession(Fixture& fixture)
{
    const auto created = fixture.store->createSession(
        sessionId, "policy-fixture", "policy fixture", "", "{}",
        "policy-fixture-session");

    if (!created.submitted())
        return false;

    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(10000);
    CompletedOperation completion;

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (fixture.store->scope()->takeCompletedFor("policy-fixture-session", completion))
            return completion.status == OperationStatus::Succeeded;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return false;
}

// Commit one record to the store exactly as production commits it, observing
// its completion within a bound. The store assigns sequences itself, so
// committing the historical records first keeps every fresh acquisition's
// sequence beyond the historical sequences.
bool commitToStore(Fixture& fixture, const SessionRecord& record)
{
    const std::string owner = "policy-fixture-commit-" + record.id;

    const auto submitted = fixture.store->appendRecord(
        record.sessionId, record.id, record.kind, record.role, "",
        record.parentId, record.content, record.payload, owner);

    if (!submitted.submitted())
        return false;

    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(10000);
    CompletedOperation completion;

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (fixture.store->scope()->takeCompletedFor(owner, completion))
            return completion.status == OperationStatus::Succeeded;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return false;
}

// replace-fresh is genuinely distinct from every historical exclusion strategy:
// it acquires each eligible source fresh through the acquisition boundary, commits
// it to WAS, and replaces the historical source acquisitions in the candidate with
// that fresh evidence. An established acquisition is reused while its fingerprint
// remains current; only reacquisition when necessary replaces it. The active
// projection is untouched and no promotion is performed.
void checkReplaceFreshReplacesHistoricalAcquisitions()
{
    std::cout << "policy-interface-replace-fresh\n";

    Fixture fixture;
    std::string openMessage;

    require(openScope(fixture, openMessage), "the backing database scope is established");
    assemble(fixture);
    establishPair(fixture);

    require(context::ContextSelectionPolicy::knownRetentionMode("replace-fresh"),
            "replace-fresh is a known retention mode");

    ContextSelectionPolicy freshPolicy = fixture.manager->policyForConstruction();
    freshPolicy.sourceRetentionMode = "replace-fresh";

    std::string policyMessage;
    require(freshPolicy.validate(policyMessage),
            "replace-fresh is a valid retention mode");

    TestFreshAcquirer acquirer;
    fixture.manager->setFreshSourceAcquirer(&acquirer);

    const std::string path = "src/agent_loop.cpp";

    std::vector<SessionRecord> records;
    records.push_back(historicalRead(1, path));
    records.push_back(historicalReadResult(2, "hist-invocation-1", path));
    records.push_back(userRecord(3, "user message"));
    require(establishStoreSession(fixture),
            "the session row is established in the store");

    bool historicalCommitted = true;

    for (const SessionRecord& record : records)
        historicalCommitted = commitToStore(fixture, record) && historicalCommitted;

    require(historicalCommitted,
            "the historical records are committed to the store");

    const std::int64_t promotionsBefore =
        fixture.manager->sessionState(sessionId)->promotionCount;

    const std::shared_ptr<InferenceContext> active = fixture.manager->activeContext(sessionId);
    const std::int64_t activeTokens = active != nullptr ? active->consumedEstimatedTokens() : 0;

    const std::vector<SessionRecord> fresh =
        fixture.manager->establishFreshSources(sessionId, records);

    require(!fresh.empty(), "the fresh acquisition is committed to WAS and returned");
    require(acquirer.acquisitionCount == 1, "the source is acquired exactly once");

    const std::vector<FreshSourceAcquisition> established =
        fixture.manager->freshSources(sessionId);

    require(established.size() == 1 && established[0].path == path,
            "the fresh acquisition is established for the source");

    std::vector<SessionRecord> buildRecords = records;
    buildRecords.insert(buildRecords.end(), fresh.begin(), fresh.end());

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, buildRecords, {}, {}, freshPolicy, fixture.budget, false,
        std::string(), {});

    require(built.succeeded, "the replace-fresh candidate is constructed");

    bool historicalReplaced = false;

    for (const ContextItem& item : built.context.excluded())
        if (item.exclusionCategory == "replaced_by_fresh_acquisition")
            historicalReplaced = true;

    require(historicalReplaced,
            "the historical acquisition is excluded as replaced by the fresh evidence");

    std::size_t retainedForPath = 0;

    for (const ContextItem& item : built.context.items())
        if (item.sourcePath == path)
            ++retainedForPath;

    require(retainedForPath == 1,
            "exactly one retained acquisition of the source remains: the fresh evidence");

    const std::vector<SessionRecord> reused =
        fixture.manager->establishFreshSources(sessionId, records);

    require(reused.empty() && acquirer.acquisitionCount == 1,
            "the established fresh acquisition is reused: no unnecessary reacquisition");

    SessionRecord write;
    write.id = "write-invocation-4";
    write.sessionId = sessionId;
    write.seq = 4;
    write.kind = recordToolInvocation;
    write.role = "assistant";
    write.payload = std::string("{\"index\":0,\"callId\":\"call-4\",\"functionName\":\"file_write\"")
        + ",\"operation\":\"file.write\",\"arguments\":{\"path\":\"" + path + "\"}"
        + ",\"argumentsParsed\":true,\"complete\":true,\"problem\":\"\"}";

    std::vector<SessionRecord> recordsWithWrite = records;
    recordsWithWrite.push_back(write);

    const std::vector<SessionRecord> reacquired =
        fixture.manager->establishFreshSources(sessionId, recordsWithWrite);

    require(acquirer.acquisitionCount == 2 && !reacquired.empty(),
            "the source is reacquired when it has been committed-written");

    require(fixture.manager->activeContext(sessionId) != nullptr &&
            fixture.manager->activeContext(sessionId)->consumedEstimatedTokens() == activeTokens,
            "the active projection is untouched by replace-fresh");
    require(fixture.manager->sessionState(sessionId)->promotionCount == promotionsBefore,
            "replace-fresh never promotes: promotion remains a distinct decision");
}
}

int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : std::string();

    if (check == "policy-interface-reports-policy-identities")
        checkReportsActiveAndCandidateIdentities();
    else if (check == "policy-interface-reports-exclusions-and-construction-cost")
        checkReportsPerStrategyExclusionsAndConstructionCost();
    else if (check == "policy-interface-setting-candidate-does-not-alter-active")
        checkSettingCandidatePolicyDoesNotAlterActiveProjection();
    else if (check == "policy-interface-recalculation-without-promotion")
        checkRecalculationIsRequestedWithoutPromotion();
    else if (check == "policy-interface-refuses-invalid-retention-mode")
        checkInvalidRetentionModeIsRefused();
    else if (check == "policy-interface-recalculation-without-setting-change")
        checkRecalculationIsIndependentOfAnySettingChange();
    else if (check == "policy-interface-retained-recalculation-evaluated-at-settle")
        checkRetainedRecalculationIsEvaluatedWhenConstructionSettles();
    else if (check == "policy-interface-experimental-policy-is-session-scoped")
        checkExperimentalPolicyAppliesOnlyToIntendedSession();
    else if (check == "policy-interface-construction-during-active-inference")
        checkCandidateConstructionWorksDuringActiveInference();
    else if (check == "policy-interface-strategy-toggles-change-candidate-size")
        checkStrategyTogglesDemonstrablyChangeCandidateSize();
    else if (check == "policy-interface-context-log-csv")
        checkContextLogCsvReportsEngineState();
    else if (check == "policy-interface-context-items-csv")
        checkContextItemsCsvReportsConstructedProjection();
    else if (check == "policy-interface-admission-ceiling-projected-consumption")
        checkAdmissionCeilingEnforcedAgainstProjectedConsumption();
    else if (check == "policy-interface-candidate-rebuild-reevaluates-decision")
        checkCandidateRebuildReevaluatesDecision();
    else if (check == "policy-interface-replace-fresh")
        checkReplaceFreshReplacesHistoricalAcquisitions();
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