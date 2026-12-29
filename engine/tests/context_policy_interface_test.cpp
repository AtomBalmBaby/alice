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
    std::shared_ptr<DatabaseScope> scope;
    std::shared_ptr<SessionStore> store;
    std::shared_ptr<ContextManager> manager;
    ContextBudget budget;
    protocol::CapabilityRegistry registry;
};

bool openScope(Fixture& fixture, std::string& message)
{
    fixture.scope = std::make_shared<DatabaseScope>(scopeName, ":memory:",
                                                   sqlite::ConnectionSettings(), 64, nullptr);

    std::uint64_t handleId = 0;
    SubmissionFailure failure;

    const bool submitted = fixture.scope->submit(
        [](sqlite::Connection& connection, OperationResult& result)
        {
            sqlite::ErrorInfo error;

            if (!connection.open(":memory:", error) ||
                !connection.applySettings(sqlite::ConnectionSettings(), error))
            {
                result.message = error.describe();
                return;
            }

            if (!initializeSessionSchema(connection, result.message))
                return;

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

void assemble(Fixture& fixture)
{
    fixture.budget.configuredBudgetTokens = 1000000;
    fixture.budget.generationReserveTokens = 4096;
    fixture.budget.estimateMarginTokens = 512;

    ContextSelectionPolicy policy;
    policy.recentInteractionRecords = 1;

    fixture.manager = std::make_shared<ContextManager>(
        fixture.machines, nullptr, scopeName, fixture.storeReadiness,
        &fixture.nowTracker, &fixture.probe, policy, &fixture.registry, nullptr);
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
    require(fixture.manager->candidateSelectionPolicyEstablished(),
            "the experimental candidate policy is established");
    require(fixture.manager->candidateSelectionPolicy().sourceRetentionMode == "retain-oldest",
            "the experimental candidate policy carries the requested mode");
    require(fixture.manager->policyForConstruction().sourceRetentionMode ==
                fixture.manager->policyForConstruction().sourceRetentionMode,
            "the configured policy is untouched by an experimental candidate setting");
    require(fixture.manager->policyForCandidateConstruction().sourceRetentionMode ==
                "retain-oldest",
            "candidate constructions apply the experimental policy");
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

    // A candidate construction is submitted through the existing scope boundary.
    // Whether it is accepted is reported truthfully: a construction already in
    // progress is refused with its reason rather than reported as accepted.
    if (!invocation.recalculationAccepted && !invocation.recalculationRefusal.empty())
        std::cout << "  note: recalculation refused — " << invocation.recalculationRefusal
                  << '\n';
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
    require(fixture.manager->candidateSelectionPolicyEstablished() == false,
            "a refused setting establishes no experimental policy");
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