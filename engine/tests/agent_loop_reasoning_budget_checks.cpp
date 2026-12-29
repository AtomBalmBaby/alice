//
// Native agent-loop verification: session-level reasoning budget regression
// checks (Mission 11 source decomposition). Extracted unchanged from the
// consolidated agent-loop verification file: the session's budget setting
// travels with every arranged request, is validated against the ladder, is
// applied without an engine restart, and is honoured only by a provider that
// actually takes a count. No check is weakened.
//

#include "support/agent_loop_fixture.h"
#include "support/agent_loop_check_support.h"

namespace agent_loop_reasoning_budget_checks
{

using namespace alice::engine::testsupport;
// Mission 13.3: session-level reasoning budget regression checks.
// ---------------------------------------------------------------------------

// The session's budget setting travels with every arranged request, is
// validated against the ladder, is applied without an engine restart, and is
// honoured only by a provider that actually takes a count.

void checkReasoningBudgetRequestParameters()
{
    std::cout << "agent-loop-reasoning-budget-request-parameters\n";

    const std::string root = scratchRoot("reasoning-budget-parameters");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(finalTextScript("First response."));
    server.pushScript(finalTextScript("Second response."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-13-3-budget-parameters";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&] { return loop->initialScanComplete(); }, 10000),
            "the loop completed its initial authoritative scan");

    // No budget selected: Auto. No budget is asked for.
    require(loop->submitUserMessage("First request under Auto.", "fixture-intent", "fixture-model"),
            "the first operator direction was submitted");

    // The connection is counted at accept time, before its request body is
    // read, so the wait also requires the recorded body: the check must never
    // observe a served connection whose body has not landed yet.
    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 1 &&
               !server.requestBodies().empty() &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "the first request was served");

    const std::vector<std::string> bodies = server.requestBodies();

    require(!bodies.empty(), "the first inference request was recorded");

    if (!bodies.empty())
    {
        json::Document document;
        std::string parseMessage;

        require(json::Document::parse(bodies[0], document, parseMessage),
                "the first request body parses");

        const json::Node* budget = document.root().member("reasoning_budget_tokens");

        require(budget == nullptr,
                "no budget is asked for under Auto: the request carries no reasoning_budget_tokens");
    }

    // Set the ladder rung Medium (4096). Applied immediately, no restart.
    std::string refusal;

    require(loop->setReasoningBudgetTokens(provider::reasoningBudgetMedium, refusal),
            "the Medium rung was accepted");

    require(loop->submitUserMessage("Second request under Medium.", "fixture-intent", "fixture-model"),
            "the second operator direction was submitted");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 2 &&
               server.requestBodies().size() >= 2 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "the second request was served");

    const std::vector<std::string> after = server.requestBodies();

    require(after.size() >= 2, "the second inference request was recorded");

    if (after.size() >= 2)
    {
        json::Document document;
        std::string parseMessage;

        require(json::Document::parse(after[1], document, parseMessage),
                "the second request body parses");

        const json::Node* budget = document.root().member("reasoning_budget_tokens");

        std::int64_t budgetTokens = 0;
        std::string nodeMessage;

        require(budget != nullptr && budget->asInteger(budgetTokens, nodeMessage)
                && budgetTokens == provider::reasoningBudgetMedium,
                "the request carries reasoning_budget_tokens=4096 for the Medium rung");
    }

    // The status reports the setting as held.
    require(fixture.statusReports(loop, provider::reasoningBudgetMedium),
            "the loop status reports the Medium rung");

    shutDown(fixture);
    cleanup(root);
}

void checkReasoningBudgetOffLadderRefused()
{
    std::cout << "agent-loop-reasoning-budget-off-ladder-refused\n";

    const std::string root = scratchRoot("reasoning-budget-off-ladder");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(finalTextScript("Response."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-13-3-budget-off-ladder";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&] { return loop->initialScanComplete(); }, 10000),
            "the loop completed its initial authoritative scan");

    // A value off the ladder is refused with its reason, never coerced and
    // never substituted; the setting stays Auto.
    std::string refusal;

    require(!loop->setReasoningBudgetTokens(5000, refusal),
            "an off-ladder value is refused");
    require(!refusal.empty(), "the refusal carries its reason");
    require(!loop->reasoningBudgetTokens().has_value(),
            "the refused value left the setting at Auto");

    require(fixture.statusReports(loop, std::nullopt),
            "the status reports Auto after the refusal");

    shutDown(fixture);
    cleanup(root);
}

void checkReasoningBudgetUnsupportedProvider()
{
    std::cout << "agent-loop-reasoning-budget-unsupported-provider\n";

    const std::string root = scratchRoot("reasoning-budget-unsupported");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(finalTextScript("Response."));

    AgentFixture fixture;

    require(fixture.assembleWith(fixtureProvidersWithoutBudget(server.port()), root),
            "the fixture engine assembled with a provider that takes no count");

    const std::string sessionId = "mission-13-3-budget-unsupported";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&] { return loop->initialScanComplete(); }, 10000),
            "the loop completed its initial authoritative scan");

    std::string refusal;

    require(loop->setReasoningBudgetTokens(provider::reasoningBudgetHigh, refusal),
            "the High rung was accepted for the session");

    require(loop->submitUserMessage("Request under a provider that takes no count.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    // The connection is counted at accept time, before its request body is
    // read, so the wait also requires the recorded body.
    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 1 &&
               !server.requestBodies().empty() &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "the request was served");

    const std::vector<std::string> bodies = server.requestBodies();

    require(!bodies.empty(), "the inference request was recorded");

    if (!bodies.empty())
    {
        json::Document document;
        std::string parseMessage;

        require(json::Document::parse(bodies[0], document, parseMessage),
                "the request body parses");

        const json::Node* budget = document.root().member("reasoning_budget_tokens");

        require(budget == nullptr,
                "a provider that takes no count is never sent a budget");
    }

    shutDown(fixture);
    cleanup(root);
}

}

void checkReasoningBudgetRequestParameters() { agent_loop_reasoning_budget_checks::checkReasoningBudgetRequestParameters(); }
void checkReasoningBudgetOffLadderRefused() { agent_loop_reasoning_budget_checks::checkReasoningBudgetOffLadderRefused(); }
void checkReasoningBudgetUnsupportedProvider() { agent_loop_reasoning_budget_checks::checkReasoningBudgetUnsupportedProvider(); }
