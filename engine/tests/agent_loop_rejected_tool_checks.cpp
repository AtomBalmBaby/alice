//
// Native agent-loop verification: provider-rejected tool recovery
// responsibility group (Mission 11 source decomposition). Extracted unchanged
// from the consolidated agent-loop verification file: the provider refuses one
// model-generated tool call and reports that refusal through its response
// metadata; the provider connection preserves the rejection as provider-
// independent evidence in WAS, then notifies the session's Mission Commander,
// which commits a supervisor-authored corrective mission instruction naming the
// rejected tool and its reported reason. The rejected call is never executed
// and never dispatchable. No check is weakened.
//

#include "support/agent_loop_fixture.h"
#include "support/agent_loop_check_support.h"

namespace agent_loop_rejected_tool_checks
{

// Build one scripted response in which the provider reports a rejected tool

using namespace alice::engine::testsupport;
// invocation through its own response metadata and settles with ordinary text.
// The rejection is built through the engine's own value serializer, so no
// hand-escaped quotation can corrupt the fixture.
ResponseScript rejectedToolCallFixtureScript(const std::string& callId, const std::string& functionName,
                                             const std::string& reason, const std::string& argumentsText)
{
    Value rejection = Value::object();

    rejection.setMember("id", Value::text(callId));
    rejection.setMember("name", Value::text(functionName));
    rejection.setMember("reason", Value::text(reason));
    rejection.setMember("arguments", Value::text(argumentsText));

    Value delta = Value::object();
    delta.setMember("content", Value::text("I attempted an undeclared tool."));

    Value choice = Value::object();
    choice.setMember("delta", std::move(delta));
    choice.setMember("finish_reason", Value::text("stop"));

    Value root = Value::object();

    root.setMember("strata_rejected_tool_calls",
                   Value::array(std::vector<Value>{ std::move(rejection) }));
    root.setMember("choices", Value::array(std::vector<Value>{ std::move(choice) }));

    ResponseScript script;
    script.chunks.push_back(sseRecord(root.serialize()));
    script.chunks.push_back(sseRecord("[DONE]"));

    return script;
}

// ---------------------------------------------------------------------------
// Mission 21: end-to-end recovery from a provider-rejected tool invocation.
//
// The provider refuses one model-generated tool call and reports that refusal
// through its response metadata. The provider connection preserves the
// rejection as provider-independent evidence in WAS, then notifies the session's
// Mission Commander, which commits a supervisor-authored corrective mission
// instruction naming the rejected tool and its reported reason. The instruction
// reaches the model through the ordinary eligible-information delivery path.
// The rejected call is never executed and never dispatchable, the recovery is
// independent of the Auto-continue setting, and duplicate notifications never
// generate multiple corrective instructions.
// ---------------------------------------------------------------------------

void checkRejectedToolCallRecovery()
{
    std::cout << "agent-loop-rejected-tool-corrective\n";

    const std::string root = scratchRoot("rejected-tool-corrective");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(rejectedToolCallFixtureScript("call-rej", "undeclared_tool",
                                                   "the function is not declared",
                                                   "{\"path\":\"notes.txt\"}"));
    server.pushScript(finalTextScript("Recovered with a valid declared capability."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-rejected-tool-recovery";

    require(fixture.createSession(sessionId), "the session was created");

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    MissionCommanderRegistry commanders;

    std::mutex notificationMutex;
    std::vector<Value> notifications;

    auto notifier = [&](const Value& content) {
        std::lock_guard<std::mutex> lock(notificationMutex);
        notifications.push_back(content);
    };

    MissionCommanderSettings commanderSettings;
    commanderSettings.observationInterval = std::chrono::milliseconds(20);

    std::shared_ptr<MissionCommander> commander =
        std::make_shared<MissionCommander>(sessionId, fixture.store, commanderSettings,
                                           loop, fixture.queueFor(sessionId),
                                           &fixture.nowTracker, nullptr, std::move(notifier));

    commanders.publish(sessionId, commander);

    fixture.workers.registerThread("mission-commander-" + sessionId, commander);

    // The connection notifies the commander only after the rejection evidence
    // is committed, so it is admitted with the session's registry.
    fixture.makeConnection(sessionId, &commanders);

    // Mission 21: Auto-continue is enabled by default for new sessions; this
    // check persists the disabled preference explicitly so the recovery is
    // asserted independent of the setting and free of continuation churn.
    require(commander->setAutoContinue(false), "the operator's disabled preference was persisted");

    require(loop->submitUserMessage("Attempt the undeclared tool and recover.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    // The corrective instruction reaches the model through the ordinary
    // eligible-information delivery path: a delivered request carries the
    // The corrective instruction reaches the model through the ordinary
    // eligible-information delivery path, and the committed rejection evidence
    // names the rejected tool to the model in the same delivered context.
    const bool correctiveDelivered = fixture.drive([&]
    {
        bool instructionDelivered = false;
        bool evidenceDelivered = false;

        for (const std::string& body : server.requestBodies())
        {
            const std::vector<Value> messages = requestMessages(body);

            for (const Value& requestMessage : messages)
            {
                std::string role;
                std::string content;

                if (requestMessage.member("role") != nullptr)
                    requestMessage.member("role")->asString(role);

                if (requestMessage.member("content") != nullptr)
                    requestMessage.member("content")->asString(content);

                if (role != "system")
                    continue;

                if (content.find("Retry the intended operation using a valid declared capability")
                    != std::string::npos)
                    instructionDelivered = true;

                if (content.find("undeclared_tool") != std::string::npos)
                    evidenceDelivered = true;
            }

            if (instructionDelivered && evidenceDelivered)
                return true;
        }

        return false;
    }, 60000);

    require(correctiveDelivered,
            "the corrective supervisor instruction and the rejected tool's reported facts reached the model in one delivered inference request");

    if (!correctiveDelivered)
    {
        const AgentStatus diagnosticStatus = loop->status();
        std::cout << "  DIAG: state=" << loop->describeState(diagnosticStatus.state)
                  << " connections=" << server.connectionsHandled()
                  << " delivered=" << fixture.deliveredCount(sessionId) << '\n';
    }

    // The rejection is committed WAS evidence exactly once, carrying the
    // provider's own reported facts.
    const std::vector<SessionRecord> rejections =
        fixture.recordsOf(sessionId, recordRejectedToolInvocation);

    require(rejections.size() == 1, "the rejected invocation is preserved as exactly one WAS evidence record");

    for (const SessionRecord& record : rejections)
    {
        require(record.payload.find("\"functionName\":\"undeclared_tool\"") != std::string::npos,
                "the evidence names the rejected tool exactly as the provider reported it");
        require(record.payload.find("\"reason\":\"the function is not declared\"") != std::string::npos,
                "the evidence carries the provider's own reported reason");
        require(record.payload.find("\"eventId\":\"call-rej\"") != std::string::npos,
                "the evidence carries the stable rejection event identity");
    }

    // The rejected invocation was never executed and never committed as a
    // dispatchable invocation.
    require(fixture.countRecords(sessionId, recordToolInvocation) == 0,
            "the rejected invocation was never committed as an executable invocation");
    require(fixture.fileReadCapability->invocationCount() == 0,
            "no capability was executed for the rejected invocation");

    // Exactly one corrective instruction, carrying the supervisor role and its
    // own provenance, never duplicated and never labelled as another
    // intervention.
    const std::vector<SessionRecord> instructions = fixture.recordsOf(sessionId, recordMissionInstruction);

    std::size_t correctiveCount = 0;

    for (const SessionRecord& record : instructions)
        if (record.payload.find("\"provenance\":\"rejected-tool-call\"") != std::string::npos)
            ++correctiveCount;

    require(correctiveCount == 1,
            "exactly one corrective instruction was committed for the rejection, none duplicated");

    for (const SessionRecord& record : instructions)
        if (record.payload.find("\"provenance\":\"rejected-tool-call\"") != std::string::npos)
        {
            require(record.role == supervisorRole,
                    "the corrective instruction carries the supervisor role, never user authorship");
            require(record.content == rejectedToolCorrectiveInstruction,
                    "the corrective instruction states the supervisor-authored recovery direction");
        }

    // The occurrence was published through the existing notification
    // infrastructure and the establishment is accounted exactly once.
    std::size_t occurrenceNotifications = 0;
    std::size_t establishmentNotifications = 0;

    {
        std::lock_guard<std::mutex> lock(notificationMutex);

        for (const Value& content : notifications)
        {
            std::string kind;

            if (const Value* member = content.member("kind"))
                member->asString(kind);

            if (kind == "rejected-tool-call")
                ++occurrenceNotifications;
            else if (kind == "corrective-instruction-established")
                ++establishmentNotifications;
        }
    }

    require(occurrenceNotifications == 1, "the rejection occurrence was published once");
    require(establishmentNotifications == 1, "exactly one establishment notification was published");

    const CommanderStatus status = commander->status();

    bool establishedRecordFound = false;

    for (const CommanderRecord& record : status.records)
        if (record.decision == "corrective instruction established" &&
            record.provenance == "rejected-tool-call")
            establishedRecordFound = true;

    require(establishedRecordFound, "the commander records the corrective establishment under its own provenance");

    // The recovery establishes no continuation obligation while Auto-continue
    // is disabled, and no inference request was queued or delivered twice.
    require(fixture.countRecords(sessionId, recordMissionInstruction) == 1,
            "no unattended continuation obligation was established while auto-continue is disabled");
    require(!status.autoContinue, "the persisted disabled preference is respected");

    require(fixture.submittedCount(sessionId) == fixture.deliveredCount(sessionId),
            "no inference request was queued or delivered twice");

    shutDown(fixture);
    cleanup(root);
}

}

void checkRejectedToolCallRecovery() { agent_loop_rejected_tool_checks::checkRejectedToolCallRecovery(); }
