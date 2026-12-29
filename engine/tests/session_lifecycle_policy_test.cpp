//
// session_lifecycle_policy_test.cpp — focused verification of the pure
// policies behind the automatic session context lifecycle and provider prefix
// continuity.
//
// Each check is a deterministic unit over a pure function or a pure builder:
// the restart restoration decision, the durable lifecycle/selection/
// authorization records, the provider-facing prefix comparison, the stable
// ordering of synthetic TODO items across incremental extension, and the
// provider-facing token estimate. No thread, database, network service or
// provider is involved.
//

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "alice/engine/agent_restoration.h"
#include "alice/engine/json.h"
#include "alice/engine/prefix_continuity.h"
#include "alice/engine/protocol.h"
#include "alice/engine/session.h"
#include "alice/engine/session_context.h"

using namespace alice::engine;
using namespace alice::engine::agent;
using namespace alice::engine::context;
using namespace alice::engine::inference;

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

RestorationInputs restartInputs(const std::string& previousState)
{
    RestorationInputs inputs;
    inputs.lifecycleFound = !previousState.empty();
    inputs.lifecycle.state = previousState;
    inputs.lifecycle.engineInstance = "instance-earlier";
    inputs.priorHistory = true;
    inputs.currentInstance = "instance-now";
    return inputs;
}

void checkRestorationDecision()
{
    std::cout << "lifecycle-restoration-decision\n";

    {
        RestorationInputs inputs;
        inputs.currentInstance = "instance-now";
        const RestorationDecision decision = decideRestoration(inputs);
        require(!decision.restoration && decision.run,
                "a new session without history or lifecycle runs and is not a restoration");
    }

    {
        RestorationInputs inputs = restartInputs(lifecyclePaused);
        inputs.lifecycle.engineInstance = inputs.currentInstance;
        const RestorationDecision decision = decideRestoration(inputs);
        require(!decision.restoration && !decision.run,
                "re-establishment within the same instance keeps an operator pause");
    }

    {
        const RestorationDecision decision = decideRestoration(restartInputs(lifecycleRunning));
        require(decision.restoration && !decision.run && !decision.consumeAuthorization,
                "a running session restores paused by default (resumeOnEngineRestart=false)");
    }

    {
        RestorationInputs inputs = restartInputs(lifecycleRunning);
        inputs.resumeOnEngineRestart = true;
        const RestorationDecision decision = decideRestoration(inputs);
        require(decision.restoration && decision.run && !decision.runRequiresAuthorization,
                "resumeOnEngineRestart=true preserves a running session");
    }

    {
        RestorationInputs inputs = restartInputs(lifecycleRunning);
        inputs.authorizationAvailable = true;
        const RestorationDecision decision = decideRestoration(inputs);
        require(decision.run && decision.consumeAuthorization && decision.runRequiresAuthorization,
                "a one-time authorization permits running only through its consumption");
    }

    {
        RestorationInputs inputs = restartInputs(lifecyclePaused);
        inputs.authorizationAvailable = true;
        inputs.resumeOnEngineRestart = true;
        const RestorationDecision decision = decideRestoration(inputs);
        require(!decision.run, "operator withholding (pause) is never overridden by policy or authorization");
        require(decision.consumeAuthorization,
                "a pending authorization is consumed by this restart and never carried to a later one");
    }

    {
        RestorationInputs inputs = restartInputs(lifecycleStopped);
        inputs.authorizationAvailable = true;
        inputs.resumeOnEngineRestart = true;
        const RestorationDecision decision = decideRestoration(inputs);
        require(!decision.run, "a stopped session is never resumed");
    }

    {
        const RestorationDecision decision = decideRestoration(restartInputs(""));
        require(decision.restoration && decision.previousState == "unknown" && !decision.run,
                "history without a recorded lifecycle restores paused and reports the state as unknown");
    }

    {
        RestorationInputs inputs = restartInputs(lifecycleRunning);
        inputs.operatorEstablished = true;
        require(decideRestoration(inputs).run,
                "a loop established by an explicit operator action runs");

        inputs = restartInputs(lifecyclePaused);
        inputs.operatorEstablished = true;
        require(!decideRestoration(inputs).run,
                "an explicit operator action other than Resume leaves an operator pause standing");
    }
}

void checkLifecycleRecords()
{
    std::cout << "lifecycle-metadata-records\n";

    std::string message;

    LifecycleRecord lifecycle{ lifecycleRunning, "instance-a", 1234 };
    LifecycleRecord parsedLifecycle;
    require(parseLifecycleRecord(serializeLifecycleRecord(lifecycle), parsedLifecycle, message) &&
                parsedLifecycle.state == lifecycleRunning &&
                parsedLifecycle.engineInstance == "instance-a" &&
                parsedLifecycle.updatedAtMillis == 1234,
            "the lifecycle record round-trips");

    ProviderSelectionRecord selection{ "strata", "qwen3-coder" };
    ProviderSelectionRecord parsedSelection;
    require(parseProviderSelectionRecord(serializeProviderSelectionRecord(selection), parsedSelection,
                                         message) &&
                parsedSelection.provider == "strata" && parsedSelection.model == "qwen3-coder",
            "the provider selection record round-trips");

    RestartAuthorization authorization;
    authorization.state = authorizationAuthorized;
    authorization.authorizedByInstance = "instance-a";
    authorization.authorizedAtMillis = 77;
    RestartAuthorization parsedAuthorization;
    require(parseRestartAuthorization(serializeRestartAuthorization(authorization), parsedAuthorization,
                                      message) &&
                parsedAuthorization.state == authorizationAuthorized &&
                parsedAuthorization.authorizedByInstance == "instance-a",
            "the restart authorization record round-trips");

    LifecycleRecord malformed;
    require(!parseLifecycleRecord("{not json", malformed, message) && !message.empty(),
            "a malformed lifecycle record is refused with a reason, never guessed");
}

CanonicalMessage message(MessageRole role, const std::string& content)
{
    CanonicalMessage result;
    result.role = role;
    result.content = content;
    return result;
}

std::vector<protocol::Value> toolDefinitions(const std::vector<std::string>& names)
{
    std::vector<protocol::Value> tools;

    for (const std::string& name : names)
    {
        protocol::Value tool = protocol::Value::object();
        tool.setMember("name", protocol::Value::text(name));
        tools.push_back(tool);
    }

    return tools;
}

void checkPrefixComparison()
{
    std::cout << "prefix-continuity-comparison\n";

    SamplingParameters sampling;
    sampling.temperature = 0.2;
    const std::vector<protocol::Value> tools = toolDefinitions({ "file_read", "bash_run" });

    std::vector<CanonicalMessage> first = {
        message(MessageRole::System, "instructions"),
        message(MessageRole::User, "direction"),
        message(MessageRole::Assistant, "")
    };
    first.back().toolCallId = "call-1";
    first.back().toolName = "file_read";
    first.back().toolArguments = "{\"path\":\"a\"}";

    std::vector<CanonicalMessage> second = first;
    CanonicalMessage result = message(MessageRole::Tool, "contents of a");
    result.toolCallId = "call-1";
    second.push_back(result);

    const RequestShape firstShape = describeRequest(first, tools, sampling, "model");
    const RequestShape secondShape = describeRequest(second, tools, sampling, "model");

    PrefixComparison comparison = comparePrefix(firstShape, secondShape);
    require(comparison.prefixPreserved && comparison.firstDivergence == "none" &&
                comparison.commonPrefixMessages == 3 && comparison.currentMessages == 4,
            "append-only extension preserves the whole previous request");

    std::vector<CanonicalMessage> rewritten = second;
    rewritten[1].content = "direction, re-presented";
    comparison = comparePrefix(secondShape, describeRequest(rewritten, tools, sampling, "model"));
    require(!comparison.prefixPreserved && comparison.firstDivergence == "message 1 (user)" &&
                comparison.commonPrefixMessages == 1,
            "a changed historical message is reported at its exact index and role");

    std::vector<CanonicalMessage> representedResult = second;
    representedResult[3].toolCallId = "call-1-other";
    comparison = comparePrefix(secondShape, describeRequest(representedResult, tools, sampling, "model"));
    require(comparison.firstDivergence == "message 3 (tool)",
            "a changed presentation of a delivered tool result is a divergence");

    comparison = comparePrefix(
        secondShape, describeRequest(second, toolDefinitions({ "bash_run", "file_read" }), sampling, "model"));
    require(!comparison.prefixPreserved && comparison.toolsChanged && comparison.firstDivergence == "tools",
            "reordered tool definitions are reported before any message divergence");

    SamplingParameters changed = sampling;
    changed.reasoningBudgetTokens = 2048;
    comparison = comparePrefix(secondShape, describeRequest(second, tools, changed, "model"));
    require(comparison.settingsChanged && comparison.firstDivergence == "settings" &&
                comparison.commonPrefixMessages == 4,
            "a changed inference setting is distinguished from message continuity");

    comparison = comparePrefix(secondShape, firstShape);
    require(!comparison.prefixPreserved && comparison.firstDivergence == "truncated",
            "a request shorter than its predecessor is reported as truncated");
}

void checkPrefixTracker()
{
    std::cout << "prefix-continuity-tracker\n";

    PrefixContinuityTracker& tracker = PrefixContinuityTracker::instance();
    SamplingParameters sampling;
    const std::vector<protocol::Value> tools = toolDefinitions({ "file_read" });

    const std::vector<CanonicalMessage> one = { message(MessageRole::User, "one") };
    const std::vector<CanonicalMessage> two = { message(MessageRole::User, "one"),
                                                message(MessageRole::Assistant, "two") };

    PrefixComparison comparison =
        tracker.observe("policy-test|session-a|provider|model", describeRequest(one, tools, sampling, "model"));
    require(!comparison.previousAvailable && comparison.firstDivergence == "no previous request",
            "the first request of a session/provider/model has nothing to compare");

    comparison = tracker.observe("policy-test|session-b|provider|model",
                                 describeRequest(two, tools, sampling, "model"));
    require(!comparison.previousAvailable, "another session is tracked independently");

    comparison = tracker.observe("policy-test|session-a|provider|model",
                                 describeRequest(two, tools, sampling, "model"));
    require(comparison.previousAvailable && comparison.prefixPreserved,
            "the consecutive request of the same session is compared with its predecessor");
}

session::SessionRecord record(std::int64_t seq, const std::string& kind, const std::string& role,
                              const std::string& content)
{
    session::SessionRecord result;
    result.id = "record-" + std::to_string(seq);
    result.sessionId = "policy-session";
    result.seq = seq;
    result.kind = kind;
    result.role = role;
    result.content = content;
    result.payload = "{}";
    return result;
}

std::vector<std::string> todoOrder(const InferenceContext& context)
{
    std::vector<std::string> order;

    for (const ContextItem& item : context.items())
        if (item.kind == "todo")
            order.push_back(item.recordId);

    return order;
}

void checkTodoOrderStable()
{
    std::cout << "context-todo-order-stable\n";

    // Enough TODOs that an unstable sort reorders items sharing a sequence
    // position, the condition that changed the provider-facing prefix.
    std::vector<session::TodoRecord> todos;
    for (int index = 0; index < 48; ++index)
    {
        session::TodoRecord todo;
        todo.id = "todo-" + std::to_string(index);
        todo.sessionId = "policy-session";
        todo.seq = index + 1;
        todo.title = "work item " + std::to_string(index);
        todo.status = "pending";
        todos.push_back(todo);
    }

    std::vector<session::SessionRecord> records;
    for (int index = 1; index <= 40; ++index)
        records.push_back(record(index, index % 2 == 1 ? session::recordUserMessage
                                                        : session::recordAssistantResponse,
                                 index % 2 == 1 ? "user" : "assistant",
                                 "message " + std::to_string(index)));

    ContextBudget budget;
    budget.capacityTokens = 1000000;

    const ContextBuildResult built = ContextBuilder::build("policy-session", records, todos, {},
                                                           ContextSelectionPolicy(), budget, false, "");
    require(built.succeeded, "the context with many TODOs was built");

    std::vector<std::string> expected;
    for (const session::TodoRecord& todo : todos)
        expected.push_back(todo.id);

    require(todoOrder(built.context) == expected, "TODO items keep their established order on construction");

    InferenceContext current = built.context;
    std::vector<CanonicalMessage> previous = current.canonicalMessages();

    for (int step = 0; step < 4; ++step)
    {
        const std::int64_t seq = 41 + step * 2;
        const std::vector<session::SessionRecord> added = {
            record(seq, session::recordUserMessage, "user", "follow-up " + std::to_string(step)),
            record(seq + 1, session::recordAssistantResponse, "assistant", "answer " + std::to_string(step))
        };

        const ContextBuildResult extended = ContextBuilder::extend("policy-session", current, added, budget);
        require(extended.succeeded, "the context was extended with step " + std::to_string(step));

        require(todoOrder(extended.context) == expected,
                "TODO items keep their order across extension step " + std::to_string(step));

        const std::vector<CanonicalMessage> next = extended.context.canonicalMessages();
        const PrefixComparison comparison =
            comparePrefix(describeRequest(previous, {}, SamplingParameters(), "m"),
                          describeRequest(next, {}, SamplingParameters(), "m"));
        require(comparison.prefixPreserved,
                "extension step " + std::to_string(step) + " preserves the provider-facing prefix (" +
                    comparison.firstDivergence + ")");

        current = extended.context;
        previous = next;
    }
}

void checkProviderFacingEstimate()
{
    std::cout << "context-provider-facing-estimate\n";

    // A tool result whose stored payload envelope is far larger than the
    // content the provider receives is estimated from the content.
    ContextItem result;
    result.kind = session::recordToolResult;
    result.content = std::string(350, 'r');
    result.payload = "{\"status\":\"succeeded\",\"output\":\"" + std::string(3500, 'p') + "\"}";
    require(estimateProviderFacingTokens(result) == TokenEstimator::estimate(result.content),
            "a tool result is estimated from its provider-facing content, not its stored payload");

    ContextItem invocation;
    invocation.kind = session::recordToolInvocation;
    invocation.recordId = "invocation-1";
    invocation.content = "file_read";
    invocation.payload = "{\"callId\":\"call-9\",\"functionName\":\"file_read\",\"arguments\":{\"path\":\"x\"},"
                         "\"operation\":\"file.read\",\"padding\":\"" + std::string(2000, 'z') + "\"}";
    const std::int64_t expected = TokenEstimator::estimate("file_read") +
                                  TokenEstimator::estimate("{\"path\":\"x\"}") +
                                  TokenEstimator::estimate("call-9");
    require(estimateProviderFacingTokens(invocation) == expected,
            "a tool invocation is estimated from its transmitted name, arguments and call identity");

    ContextItem evidence;
    evidence.kind = session::recordEvidence;
    evidence.content = std::string(1000, 'e');
    require(estimateProviderFacingTokens(evidence) == 0,
            "information that is never transmitted to the provider is not counted");
}

}

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        std::cerr << "usage: engine_session_lifecycle_policy_test <check>\n";
        return 2;
    }

    const std::string check = argv[1];

    if (check == "lifecycle-restoration-decision")
        checkRestorationDecision();
    else if (check == "lifecycle-metadata-records")
        checkLifecycleRecords();
    else if (check == "prefix-continuity-comparison")
        checkPrefixComparison();
    else if (check == "prefix-continuity-tracker")
        checkPrefixTracker();
    else if (check == "context-todo-order-stable")
        checkTodoOrderStable();
    else if (check == "context-provider-facing-estimate")
        checkProviderFacingEstimate();
    else
    {
        std::cerr << "unknown check: " << check << '\n';
        return 2;
    }

    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
