//
// Native agent-loop verification: tool repetition intervention responsibility
// group (Mission 11 source decomposition). Extracted unchanged from the
// consolidated agent-loop verification file: the repetition guard intercepts a
// redundant call before execution and its corrective warning reaches the model
// through the ordinary delivery path; the lookback-window guard triggers for
// interleaved matches; the Mission Commander commits the supervisor-authored
// corrective instruction with Auto-continue both enabled and disabled; and the
// read-fragmentation detection delivers its advisory corrective instruction.
// Every check runs the actual production state machines. No check is weakened.
//

#include "support/agent_loop_fixture.h"
#include "support/agent_loop_check_support.h"

namespace agent_loop_repetition_checks
{

using namespace alice::engine::testsupport;
// Tool repetition intervention end to end.
//
// The model requests one tool call four consecutive times with unchanged
// output. The first three execute through the real capability and return
// equivalent results; the fourth is intercepted before execution; the
// corrective warning reaches the model through the ordinary tool-result
// delivery path, and the model then settles. The guard is established with
// the loop: the loop itself contains no repetition detection logic.
// ---------------------------------------------------------------------------

void checkToolRepetitionInterception()
{
    std::cout << "agent-loop-tool-repetition-interception\n";

    const std::string root = scratchRoot("tool-repetition");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/note.txt";

    {
        std::ofstream file(path);
        file << "hello from the agent";
    }

    Value readArgumentsValue = Value::object();
    readArgumentsValue.setMember("path", Value::text(path));

    // The argument text serialized through the engine's own value serializer,
    // exactly as the working fixture checks build it: the serializer escapes
    // for the wire and the adapter decodes it once into valid JSON.
    const std::string readArguments = readArgumentsValue.serialize();

    // Four consecutive identical calls, then the model settles.
    server.pushScript(toolCallFixtureScript("call-read-1", "file_read", readArguments));
    server.pushScript(toolCallFixtureScript("call-read-2", "file_read", readArguments));
    server.pushScript(toolCallFixtureScript("call-read-3", "file_read", readArguments));
    server.pushScript(toolCallFixtureScript("call-read-4", "file_read", readArguments));
    server.pushScript(finalTextScript("The redundant call was intercepted."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-repetition-e2e";

    require(fixture.createSession(sessionId), "the session was created");

    std::shared_ptr<ProviderConnection> connection = fixture.makeConnection(sessionId);

    require(connection != nullptr, "the provider connection was admitted for independent execution");

    // The repetition guard is established with the loop.
    alice::engine::workers::ToolRepetitionGuard guard(nullptr);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId, &guard);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Read the note four times and then confirm.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    require(fixture.drive([&]
    {
        return loop->initialScanComplete() && server.connectionsHandled() >= 1;
    }, 10000), "the loop observed the committed direction and submitted the first inference");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 5 &&
                   fixture.deliveredCount(sessionId) >= 5 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the agentic cycle completed and the loop returned to waiting");

    if (!reachedWaiting)
    {
        const AgentStatus diagnosticStatus = loop->status();
        std::cout << "  DIAG: state=" << loop->describeState(diagnosticStatus.state)
                  << " paused=" << diagnosticStatus.paused
                  << " stopped=" << diagnosticStatus.stopped
                  << " connections=" << server.connectionsHandled()
                  << " delivered=" << fixture.deliveredCount(sessionId)
                  << " submitted=" << fixture.submittedCount(sessionId)
                  << " invocations=" << fixture.countRecords(sessionId, recordToolInvocation)
                  << " results=" << fixture.countRecords(sessionId, recordToolResult)
                  << " capabilityInvocations=" << fixture.fileReadCapability->invocationCount()
                  << " pendingResults=" << diagnosticStatus.pendingResultIds.size()
                  << " pendingInvocations=" << diagnosticStatus.pendingInvocationIds.size()
                  << " intervention=" << diagnosticStatus.interventionReason << '\n';
        const std::vector<SessionRecord> diagnosticInvocations =
            fixture.recordsOf(sessionId, recordToolInvocation);

        for (const SessionRecord& invocation : diagnosticInvocations)
            std::cout << "  DIAG invocation: id=" << invocation.id
                      << " payload=" << invocation.payload << '\n';
    }

    // Three equivalent calls executed; the fourth was intercepted without execution.
    require(fixture.fileReadCapability->invocationCount() == 3,
            "exactly three capability invocations were executed; the fourth was not");

    require(fixture.countRecords(sessionId, recordToolInvocation) == 4,
            "all four invocations were committed, including the refused one");

    require(fixture.waitForRecordCount(sessionId, recordToolResult, 4, 10000),
            "four results were committed");

    const std::vector<SessionRecord> results = fixture.recordsOf(sessionId, recordToolResult);

    require(results.size() == 4, "four tool results are committed exactly once");

    if (results.size() == 4)
    {
        bool refusedFound = false;
        bool refusalContentFound = false;
        bool warningInjected = false;

        for (const SessionRecord& result : results)
            if (result.payload.find("\"status\":\"refused\"") != std::string::npos)
            {
                refusedFound = true;

                // The correction: the refused invocation's correlated result
                // carries the truthful refusal content, never a repetition
                // warning injected into it.
                if (result.content.find("This invocation was not executed") != std::string::npos)
                    refusalContentFound = true;

                if (result.content.find("WARNING: You have performed the same tool call")
                        != std::string::npos)
                    warningInjected = true;
            }

        require(refusedFound, "the fourth result was committed as a truthful refusal");
        require(refusalContentFound, "the fourth result carries the truthful refusal content");
        require(!warningInjected, "no repetition warning was injected into the tool-result content");
    }

    // The refused invocation's result reaches the model through the ordinary
    // tool-result path with its truthful content; no repetition warning is
    // embedded in any delivered tool-role message.
    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 5, "exactly five inference requests were submitted");

    if (bodies.size() == 5)
    {
        const std::vector<Value> fifth = requestMessages(bodies[4]);

        bool refusalDelivered = false;
        bool warningDelivered = false;

        for (const Value& requestMessage : fifth)
        {
            std::string role;
            std::string content;

            if (requestMessage.member("role") != nullptr)
                requestMessage.member("role")->asString(role);
            if (requestMessage.member("content") != nullptr)
                requestMessage.member("content")->asString(content);

            if (role == "tool" && content.find("This invocation was not executed") != std::string::npos)
                refusalDelivered = true;

            if (content.find("WARNING: You have performed the same tool call") != std::string::npos)
                warningDelivered = true;
        }

        require(refusalDelivered,
                "the fifth inference request carries the truthful refusal result through the ordinary tool-result path");
        require(!warningDelivered,
                "no repetition warning is embedded in any delivered message content");
    }

    // The last outcome's commitment is observed within its bounded window
    // before the durable count is asserted: the connection settles and commits
    // asynchronously, so the loop's waiting state alone does not establish that
    // every resolved outcome has become a durable record.
    require(fixture.waitForRecordCount(sessionId, recordAssistantResponse, 5, 10000),
            "the five resolved inference outcomes were committed as assistant responses");

    require(fixture.submittedCount(sessionId) == 5 && fixture.deliveredCount(sessionId) == 5,
            "no inference request was queued or delivered twice");

    require(loop->status().state == loop::WAIT, "the published state describes waiting");

    shutDown(fixture);
    cleanup(root);
}

// Three matching calls interleaved with an unrelated execution still trigger
// the lookback-window guard: matching executions need not be consecutive.
// The fifth matching call is intercepted before execution; every earlier call
// executed and the model then settles.
void checkToolRepetitionInterleaved()
{
    std::cout << "agent-loop-tool-repetition-interleaved\n";

    const std::string root = scratchRoot("tool-repetition-interleaved");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string notePath = root + "/note.txt";
    const std::string otherPath = root + "/other.txt";

    {
        std::ofstream noteFile(notePath);
        noteFile << "note content";
        std::ofstream otherFile(otherPath);
        otherFile << "other content";
    }

    Value noteArgumentsValue = Value::object();
    noteArgumentsValue.setMember("path", Value::text(notePath));
    Value otherArgumentsValue = Value::object();
    otherArgumentsValue.setMember("path", Value::text(otherPath));

    const std::string noteArguments = noteArgumentsValue.serialize();
    const std::string otherArguments = otherArgumentsValue.serialize();

    // note, other, note, note, note — the fifth call matches the three most
    // recent note reads within the window even though they are not consecutive.
    server.pushScript(toolCallFixtureScript("call-1", "file_read", noteArguments));
    server.pushScript(toolCallFixtureScript("call-2", "file_read", otherArguments));
    server.pushScript(toolCallFixtureScript("call-3", "file_read", noteArguments));
    server.pushScript(toolCallFixtureScript("call-4", "file_read", noteArguments));
    server.pushScript(toolCallFixtureScript("call-5", "file_read", noteArguments));
    server.pushScript(finalTextScript("The redundant call was intercepted."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-repetition-interleaved";

    require(fixture.createSession(sessionId), "the session was created");

    std::shared_ptr<ProviderConnection> connection = fixture.makeConnection(sessionId);

    require(connection != nullptr, "the provider connection was admitted for independent execution");

    alice::engine::workers::ToolRepetitionGuard guard(nullptr);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId, &guard);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Read the note and the other file, then confirm.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    require(fixture.drive([&]
    {
        return loop->initialScanComplete() && server.connectionsHandled() >= 1;
    }, 10000), "the loop observed the committed direction and submitted the first inference");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 6 &&
                   fixture.deliveredCount(sessionId) >= 6 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the agentic cycle completed and the loop returned to waiting");

    // Four calls executed; the fifth matching call was intercepted before
    // execution: its three most recent matches lie inside the window.
    require(fixture.fileReadCapability->invocationCount() == 4,
            "exactly four capability invocations were executed; the fifth was not");

    require(fixture.countRecords(sessionId, recordToolInvocation) == 5,
            "all five invocations were committed, including the refused one");

    require(fixture.waitForRecordCount(sessionId, recordToolResult, 5, 10000),
            "five results were committed");

    const std::vector<SessionRecord> results = fixture.recordsOf(sessionId, recordToolResult);

    require(results.size() == 5, "five tool results are committed exactly once");

    if (results.size() == 5)
    {
        bool refusedFound = false;
        bool refusalContentFound = false;
        bool warningInjected = false;

        for (const SessionRecord& result : results)
            if (result.payload.find("\"status\":\"refused\"") != std::string::npos)
            {
                refusedFound = true;

                if (result.content.find("This invocation was not executed") != std::string::npos)
                    refusalContentFound = true;

                if (result.content.find("WARNING: You have performed the same tool call")
                        != std::string::npos)
                    warningInjected = true;
            }

        require(refusedFound, "the fifth result was committed as a truthful refusal");
        require(refusalContentFound, "the fifth result carries the truthful refusal content");
        require(!warningInjected, "no repetition warning was injected into the tool-result content");
    }

    // The refused invocation's result reaches the model through the ordinary
    // tool-result path with its truthful content; no repetition warning is
    // embedded in any delivered message.
    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 6, "exactly six inference requests were submitted");

    if (bodies.size() == 6)
    {
        const std::vector<Value> sixth = requestMessages(bodies[5]);

        bool refusalDelivered = false;
        bool warningDelivered = false;

        for (const Value& requestMessage : sixth)
        {
            std::string role;
            std::string content;

            if (requestMessage.member("role") != nullptr)
                requestMessage.member("role")->asString(role);
            if (requestMessage.member("content") != nullptr)
                requestMessage.member("content")->asString(content);

            if (role == "tool" && content.find("This invocation was not executed") != std::string::npos)
                refusalDelivered = true;

            if (content.find("WARNING: You have performed the same tool call") != std::string::npos)
                warningDelivered = true;
        }

        require(refusalDelivered,
                "the sixth inference request carries the truthful refusal result through the ordinary tool-result path");
        require(!warningDelivered,
                "no repetition warning is embedded in any delivered message content");
    }

    // The last outcome's commitment is observed within its bounded window
    // before the durable count is asserted: the connection settles and commits
    // asynchronously, so the loop's waiting state alone does not establish that
    // every resolved outcome has become a durable record.
    require(fixture.waitForRecordCount(sessionId, recordAssistantResponse, 6, 10000),
            "the six resolved inference outcomes were committed as assistant responses");

    require(fixture.submittedCount(sessionId) == 6 && fixture.deliveredCount(sessionId) == 6,
            "no inference request was queued or delivered twice");

    require(loop->status().state == loop::WAIT, "the published state describes waiting");

    shutDown(fixture);
    cleanup(root);
}

// ---------------------------------------------------------------------------
// Mission 15: end-to-end delivery of the corrective repetition intervention.
//
// The model requests one tool call four consecutive times with unchanged
// output. The first three execute; the fourth is intercepted before execution
// and its corrective warning is committed as the refusal result. The Mission
// Commander responds to the intervention occurrence by committing a
// supervisor-authored corrective mission instruction, which reaches the model
// through the ordinary eligible-information delivery path alongside the
// settled tool result — with the Auto-continue setting both enabled and
// disabled. The intervention never gates on the setting, never requires an
// operator message or a terminal assistant response, and duplicate
// notifications never generate multiple corrective instructions.
// ---------------------------------------------------------------------------

void checkRepetitionCorrectiveInstruction(bool autoContinue)
{
    std::cout << (autoContinue ? "agent-loop-repetition-corrective-auto-continue\n"
                               : "agent-loop-repetition-corrective-disabled\n");

    const std::string root = scratchRoot(autoContinue ? "tool-repetition-corrective-auto"
                                                      : "tool-repetition-corrective-disabled");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/note.txt";

    {
        std::ofstream file(path);
        file << "hello from the agent";
    }

    Value readArgumentsValue = Value::object();
    readArgumentsValue.setMember("path", Value::text(path));

    const std::string readArguments = readArgumentsValue.serialize();

    // Four consecutive identical calls, then the model settles. The extra
    // terminal scripts cover the auto-continue enabled case, where the
    // commander may establish ordinary continuation obligations after the
    // terminal settlement; the corrective intervention itself is asserted
    // exactly once regardless.
    server.pushScript(toolCallFixtureScript("call-read-1", "file_read", readArguments));
    server.pushScript(toolCallFixtureScript("call-read-2", "file_read", readArguments));
    server.pushScript(toolCallFixtureScript("call-read-3", "file_read", readArguments));
    server.pushScript(toolCallFixtureScript("call-read-4", "file_read", readArguments));
    server.pushScript(finalTextScript("The redundant call was intercepted."));
    server.pushScript(finalTextScript("Confirmed."));
    server.pushScript(finalTextScript("Confirmed again."));
    server.pushScript(finalTextScript("Done."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-repetition-corrective";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    // The Mission Commander of the session and its registry: the repetition
    // guard publishes the intervention occurrence through it.
    MissionCommanderRegistry commanders;

    std::mutex notificationMutex;
    std::vector<Value> notifications;

    auto notifier = [&](const Value& content) {
        std::lock_guard<std::mutex> lock(notificationMutex);
        notifications.push_back(content);
    };

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    MissionCommanderSettings commanderSettings;
    commanderSettings.observationInterval = std::chrono::milliseconds(20);

    std::shared_ptr<MissionCommander> commander =
        std::make_shared<MissionCommander>(sessionId, fixture.store, commanderSettings,
                                           loop, fixture.queueFor(sessionId),
                                           &fixture.nowTracker, nullptr, std::move(notifier));

    commanders.publish(sessionId, commander);

    fixture.workers.registerThread("mission-commander-" + sessionId, commander);

    // The Auto-continue setting under test. The corrective intervention is
    // independent of it: it never gates on the setting. Mission 21: Auto-continue
    // is enabled by default for new sessions, so the disabled variant persists
    // its preference explicitly.
    if (autoContinue)
        require(commander->setAutoContinue(true), "auto-continue was enabled and persisted");
    else
        require(commander->setAutoContinue(false), "the operator's disabled preference was persisted");

    // The repetition guard is established with the loop, publishing the
    // intervention occurrence to the session's commander.
    alice::engine::workers::ToolRepetitionGuard guard(&commanders);

    loop->setToolRepetitionGuard(&guard);

    require(loop->submitUserMessage("Read the note four times and then confirm.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    // Drive the agentic cycle to completion: the loop observes the committed
    // direction, dispatches the four invocations, the fourth is intercepted,
    // and the committed supervisory instruction is carried into a delivered
    // request alongside the settled refusal result.
    require(fixture.drive([&]
    {
        return loop->initialScanComplete() && server.connectionsHandled() >= 1;
    }, 10000), "the loop observed the committed direction and submitted the first inference");

    const bool cycleCompleted = fixture.drive([&]
    {
        return server.connectionsHandled() >= 5 &&
               fixture.deliveredCount(sessionId) >= 5 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 60000);

    require(cycleCompleted, "the agentic cycle completed and the loop returned to waiting");

    // This hotfix: the corrective intervention reaches the model through the
    // ordinary eligible-information delivery path as an explicit supervisory
    // instruction with its intended role and attribution — never a warning
    // embedded in a tool result. The settled refusal tool result is delivered
    // alongside it in the same request, with no concurrent inference request.
    bool instructionDelivered = false;
    bool refusalDelivered = false;
    bool sameRequest = false;
    bool warningEmbedded = false;

    for (const std::string& body : server.requestBodies())
    {
        const std::vector<Value> messages = requestMessages(body);

        bool requestInstruction = false;
        bool requestRefusal = false;

        for (const Value& requestMessage : messages)
        {
            std::string role;
            std::string content;

            if (requestMessage.member("role") != nullptr)
                requestMessage.member("role")->asString(role);
            if (requestMessage.member("content") != nullptr)
                requestMessage.member("content")->asString(content);

            if (role == "system" &&
                content.find("You are stuck in a repetitive tool execution loop") != std::string::npos)
                requestInstruction = true;

            if (role == "tool" &&
                content.find("This invocation was not executed") != std::string::npos)
                requestRefusal = true;

            if (content.find("WARNING: You have performed the same tool call") != std::string::npos)
                warningEmbedded = true;
        }

        if (requestInstruction)
            instructionDelivered = true;

        if (requestRefusal)
            refusalDelivered = true;

        if (requestInstruction && requestRefusal)
            sameRequest = true;
    }

    require(instructionDelivered,
            "the corrective supervisor instruction reached the model as an explicit system-role instruction");
    require(refusalDelivered,
            "the settled refusal tool result reached the model through the ordinary tool-result path");
    require(sameRequest,
            "the supervisory instruction was delivered alongside the outstanding tool result in the same request");
    require(!warningEmbedded,
            "no repetition warning was embedded in any delivered message content");

    // The delivered instruction identifies the repeated operation, its
    // repetition count and the required corrective action explicitly.
    bool instructionIdentifiesFacts = false;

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

            if (role == "system" &&
                content.find("You are stuck in a repetitive tool execution loop") != std::string::npos &&
                content.find("The repeated operation is \"file.read\"") != std::string::npos &&
                content.find("performed 3 times within the repetition lookback window") != std::string::npos &&
                content.find("Required corrective action:") != std::string::npos)
                instructionIdentifiesFacts = true;
        }
    }

    require(instructionIdentifiesFacts,
            "the delivered supervisory instruction identifies the repeated operation, its repetition count and the required corrective action");

    if (!cycleCompleted)
    {
        const AgentStatus diagnosticStatus = loop->status();
        std::cout << "  DIAG: state=" << loop->describeState(diagnosticStatus.state)
                  << " connections=" << server.connectionsHandled()
                  << " delivered=" << fixture.deliveredCount(sessionId)
                  << " intervention=" << diagnosticStatus.interventionReason << '\n';
    }

    // Three equivalent calls executed; the fourth was intercepted without execution.
    require(fixture.fileReadCapability->invocationCount() == 3,
            "exactly three capability invocations were executed; the fourth was not");

    require(fixture.countRecords(sessionId, recordToolInvocation) == 4,
            "all four invocations were committed, including the refused one");

    // Exactly one corrective instruction was committed for the intervention,
    // never duplicated, and it carries the supervisor role and provenance.
    const std::vector<SessionRecord> instructions = fixture.recordsOf(sessionId, recordMissionInstruction);

    std::size_t correctiveCount = 0;

    for (const SessionRecord& record : instructions)
        if (record.payload.find("\"provenance\":\"repetition-intervention\"") != std::string::npos)
            ++correctiveCount;

    require(correctiveCount == 1, "exactly one corrective instruction was committed for the intervention, none duplicated");

    for (const SessionRecord& record : instructions)
        if (record.payload.find("\"provenance\":\"repetition-intervention\"") != std::string::npos)
        {
            require(record.role == supervisorRole,
                    "the corrective instruction carries the supervisor role, never user authorship");
            require(record.id.rfind(obligationPrefix, 0) == 0,
                    "the corrective instruction identity carries the commander prefix");
            require(record.content.rfind(repetitionCorrectiveInstruction, 0) == 0,
                    "the corrective instruction states the supervisor-authored corrective direction");
            require(record.content.find("The repeated operation is \"file.read\"") != std::string::npos,
                    "the committed instruction identifies the repeated operation explicitly");
            require(record.content.find("performed 3 times within the repetition lookback window")
                        != std::string::npos,
                    "the committed instruction states the repetition count explicitly");
            require(record.content.find("Required corrective action:") != std::string::npos,
                    "the committed instruction states the required corrective action");
            require(record.payload.find("\"operation\":\"file.read\"") != std::string::npos,
                    "the committed instruction payload carries the repeated operation");
            require(record.payload.find("\"repetitionCount\":3") != std::string::npos,
                    "the committed instruction payload carries the repetition count");
        }

    // This hotfix: the established intervention is visible in NOW through the
    // existing observation boundary, carrying its intended role and attribution
    // and the facts it identifies — never a warning embedded in a tool result.
    const std::optional<SessionNow> now = fixture.nowTracker.snapshot(sessionId);

    require(now.has_value() && !now->interventions.empty(),
            "the established intervention is published into NOW");

    if (now.has_value())
        for (const NowIntervention& held : now->interventions)
        {
            require(held.kind == "repetition-intervention",
                    "the published intervention identifies the repetition intervention");
            require(held.role == supervisorRole,
                    "the published intervention carries the supervisor role, never operator authorship");
            require(held.content.rfind(repetitionCorrectiveInstruction, 0) == 0,
                    "the published intervention carries the supervisor-authored corrective direction");
            require(held.content.find("The repeated operation is \"file.read\"") != std::string::npos,
                    "the published intervention identifies the repeated operation");
            require(held.payload.find("\"provenance\":\"repetition-intervention\"") != std::string::npos,
                    "the published intervention carries the repetition-intervention provenance");
        }

    // The occurrence was published through the existing notification
    // infrastructure and the establishment is accounted exactly once.
    std::size_t establishmentNotifications = 0;

    {
        std::lock_guard<std::mutex> lock(notificationMutex);
        for (const Value& content : notifications)
        {
            std::string kind;
            if (const Value* member = content.member("kind"))
                member->asString(kind);
            if (kind == "corrective-instruction-established")
                ++establishmentNotifications;
        }
    }

    require(establishmentNotifications == 1,
            "exactly one corrective-instruction-established notification was published");

    const CommanderStatus status = commander->status();

    bool establishedRecordFound = false;

    for (const CommanderRecord& record : status.records)
        if (record.decision == "corrective instruction established" &&
            record.provenance == "repetition-intervention")
            establishedRecordFound = true;

    require(establishedRecordFound, "the commander records the corrective establishment");

    if (!autoContinue)
    {
        // The intervention is independent of the disabled setting: no
        // unattended continuation obligation was established around it.
        require(fixture.countRecords(sessionId, recordMissionInstruction) == 1,
                "no unattended continuation obligation was established while auto-continue is disabled");
        require(!status.autoContinue, "the setting stays disabled for this session");
    }

    require(fixture.submittedCount(sessionId) == fixture.deliveredCount(sessionId),
            "no inference request was queued or delivered twice");

    shutDown(fixture);
    cleanup(root);
}

// ---------------------------------------------------------------------------
// HOTFIX — Fragmented File Read Detection: end-to-end delivery.
//
// The model requests three consecutive file.read invocations against one file,
// each a small inclusive range (1-3, 4-6, 7-9), with different arguments. The
// combined inclusive span is nine lines, at or below the twenty-line maximum,
// so the read-fragmentation detection triggers. The detection is advisory: all
// three reads still execute and commit their real results — none is discarded,
// refused, expanded or gated, and no minimum read size is imposed. The Mission
// Commander responds to the detection occurrence by committing a
// supervisor-authored corrective mission instruction stating the read-request
// count, the canonical path and the combined line span, which reaches the model
// through the ordinary eligible-information delivery path. Duplicate
// notifications never generate multiple corrective instructions.
// ---------------------------------------------------------------------------

void checkReadFragmentationCorrective()
{
    std::cout << "agent-loop-read-fragmentation-corrective\n";

    const std::string root = scratchRoot("read-fragmentation-corrective");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/note.txt";

    {
        std::ofstream file(path);
        file << "line one\nline two\nline three\nline four\nline five\n";
    }

    // Three consecutive small-range reads against one file, each with distinct
    // arguments. Different arguments do not exempt the calls from detection.
    Value first = Value::object();
    first.setMember("path", Value::text(path));
    first.setMember("start_line", Value::integer(1));
    first.setMember("end_line", Value::integer(3));

    Value second = Value::object();
    second.setMember("path", Value::text(path));
    second.setMember("start_line", Value::integer(4));
    second.setMember("end_line", Value::integer(6));

    Value third = Value::object();
    third.setMember("path", Value::text(path));
    third.setMember("start_line", Value::integer(7));
    third.setMember("end_line", Value::integer(9));

    server.pushScript(toolCallFixtureScript("call-read-1", "file_read", first.serialize()));
    server.pushScript(toolCallFixtureScript("call-read-2", "file_read", second.serialize()));
    server.pushScript(toolCallFixtureScript("call-read-3", "file_read", third.serialize()));
    server.pushScript(finalTextScript("The fragmented reads were detected."));
    server.pushScript(finalTextScript("Confirmed."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-read-fragmentation";

    require(fixture.createSession(sessionId), "the session was created");

    // The Mission Commander of the session and its registry: the detection
    // occurrence is published through it. The provider connection is established
    // with the registry so the connection's own notifications reach it.
    MissionCommanderRegistry commanders;

    std::mutex notificationMutex;
    std::vector<Value> notifications;

    auto notifier = [&](const Value& content) {
        std::lock_guard<std::mutex> lock(notificationMutex);
        notifications.push_back(content);
    };

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    MissionCommanderSettings commanderSettings;
    commanderSettings.observationInterval = std::chrono::milliseconds(20);

    std::shared_ptr<MissionCommander> commander =
        std::make_shared<MissionCommander>(sessionId, fixture.store, commanderSettings,
                                           loop, fixture.queueFor(sessionId),
                                           &fixture.nowTracker, nullptr, std::move(notifier));

    commanders.publish(sessionId, commander);

    fixture.workers.registerThread("mission-commander-" + sessionId, commander);

    fixture.makeConnection(sessionId, &commanders);

    // The repetition guard is established with the loop, publishing the
    // detection occurrence to the session's commander. The default policy
    // (enabled, three calls, twenty-line span) applies.
    alice::engine::workers::ToolRepetitionGuard guard(&commanders);

    loop->setToolRepetitionGuard(&guard);

    require(loop->submitUserMessage("Read the note in three small ranges and then confirm.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    // Drive the agentic cycle to completion: the loop observes the committed
    // direction, dispatches the three reads, the third triggers the detection,
    // and the committed supervisory instruction is carried into a delivered
    // request alongside the settled read results.
    require(fixture.drive([&]
    {
        return loop->initialScanComplete() && server.connectionsHandled() >= 1;
    }, 10000), "the loop observed the committed direction and submitted the first inference");

    const bool cycleCompleted = fixture.drive([&]
    {
        return server.connectionsHandled() >= 4 &&
               fixture.deliveredCount(sessionId) >= 4 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 60000);

    require(cycleCompleted, "the agentic cycle completed and the loop returned to waiting");

    // The advisory detection: all three reads still execute and commit their
    // real results. None is discarded, refused, expanded or gated.
    require(fixture.fileReadCapability->invocationCount() == 3,
            "all three fragmented reads executed; none was refused or gated");

    require(fixture.countRecords(sessionId, recordToolInvocation) == 3,
            "all three invocations were committed, none refused");
    require(fixture.countRecords(sessionId, recordToolResult) == 3,
            "all three real read results were committed");

    // The committed results carry the real source content, never a refusal.
    std::size_t succeededResults = 0;
    std::size_t refusedResults = 0;

    for (const SessionRecord& record : fixture.recordsOf(sessionId, recordToolResult))
    {
        if (record.content.find("This invocation was not executed") != std::string::npos)
            ++refusedResults;
        else
            ++succeededResults;
    }

    require(succeededResults == 3 && refusedResults == 0,
            "the read results are the real source content; no read was refused");

    // The supervisory instruction reaches the model through the ordinary
    // eligible-information delivery path as an explicit system-role instruction,
    // never a warning embedded in a tool result.
    bool instructionDelivered = false;
    bool instructionIdentifiesFacts = false;
    bool warningEmbedded = false;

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

            if (role == "system" &&
                content.find("READ FRAGMENTATION DETECTED") != std::string::npos)
            {
                instructionDelivered = true;

                if (content.find("3 read requests") != std::string::npos &&
                    content.find(path) != std::string::npos &&
                    content.find("spanning only 9 lines") != std::string::npos)
                    instructionIdentifiesFacts = true;
            }

            if (content.find("WARNING: You have performed the same tool call") != std::string::npos)
                warningEmbedded = true;
        }
    }

    require(instructionDelivered,
            "the read-fragmentation supervisory instruction reached the model as an explicit system-role instruction");
    require(instructionIdentifiesFacts,
            "the delivered instruction states the read-request count, the canonical path and the combined line span");
    require(!warningEmbedded,
            "no repetition warning was embedded in any delivered message content");

    // Exactly one corrective instruction was committed for the detection, never
    // duplicated, and it carries the supervisor role, provenance and evidence.
    const std::vector<SessionRecord> instructions = fixture.recordsOf(sessionId, recordMissionInstruction);

    std::size_t correctiveCount = 0;

    for (const SessionRecord& record : instructions)
        if (record.payload.find("\"provenance\":\"read-fragmentation\"") != std::string::npos)
            ++correctiveCount;

    require(correctiveCount == 1,
            "exactly one read-fragmentation corrective instruction was committed, none duplicated");

    for (const SessionRecord& record : instructions)
        if (record.payload.find("\"provenance\":\"read-fragmentation\"") != std::string::npos)
        {
            require(record.role == supervisorRole,
                    "the corrective instruction carries the supervisor role, never user authorship");
            require(record.id.rfind(obligationPrefix, 0) == 0,
                    "the corrective instruction identity carries the commander prefix");
            require(record.content.rfind("READ FRAGMENTATION DETECTED", 0) == 0,
                    "the corrective instruction states the supervisor-authored corrective direction");
            require(record.content.find("3 read requests") != std::string::npos,
                    "the committed instruction states the read-request count explicitly");
            require(record.content.find(path) != std::string::npos,
                    "the committed instruction names the canonical file");
            require(record.content.find("spanning only 9 lines") != std::string::npos,
                    "the committed instruction states the combined line span");
            require(record.payload.find("\"callCount\":3") != std::string::npos,
                    "the committed instruction payload carries the read-request count");
            require(record.payload.find("\"lineSpan\":9") != std::string::npos,
                    "the committed instruction payload carries the combined line span");
        }

    // The established detection is visible in NOW through the existing
    // observation boundary, carrying its intended role and attribution.
    const std::optional<SessionNow> now = fixture.nowTracker.snapshot(sessionId);

    require(now.has_value() && !now->interventions.empty(),
            "the established detection is published into NOW");

    if (now.has_value())
        for (const NowIntervention& held : now->interventions)
        {
            require(held.kind == "read-fragmentation",
                    "the published intervention identifies the read-fragmentation detection");
            require(held.role == supervisorRole,
                    "the published intervention carries the supervisor role, never operator authorship");
            require(held.content.rfind("READ FRAGMENTATION DETECTED", 0) == 0,
                    "the published intervention carries the supervisor-authored corrective direction");
            require(held.payload.find("\"provenance\":\"read-fragmentation\"") != std::string::npos,
                    "the published intervention carries the read-fragmentation provenance");
        }

    // The occurrence was published through the existing notification
    // infrastructure and the establishment is accounted exactly once.
    std::size_t establishmentNotifications = 0;

    {
        std::lock_guard<std::mutex> lock(notificationMutex);
        for (const Value& content : notifications)
        {
            std::string kind;
            if (const Value* member = content.member("kind"))
                member->asString(kind);
            if (kind == "corrective-instruction-established")
                ++establishmentNotifications;
        }
    }

    require(establishmentNotifications == 1,
            "exactly one corrective-instruction-established notification was published");

    const CommanderStatus status = commander->status();

    bool establishedRecordFound = false;

    for (const CommanderRecord& record : status.records)
        if (record.decision == "corrective instruction established" &&
            record.provenance == "read-fragmentation")
            establishedRecordFound = true;

    require(establishedRecordFound, "the commander records the corrective establishment");

    require(fixture.submittedCount(sessionId) == fixture.deliveredCount(sessionId),
            "no inference request was queued or delivered twice");

    shutDown(fixture);
    cleanup(root);
}

}

void checkToolRepetitionInterception() { agent_loop_repetition_checks::checkToolRepetitionInterception(); }
void checkToolRepetitionInterleaved() { agent_loop_repetition_checks::checkToolRepetitionInterleaved(); }
void checkRepetitionCorrectiveInstruction(bool autoContinue) { agent_loop_repetition_checks::checkRepetitionCorrectiveInstruction(autoContinue); }
void checkReadFragmentationCorrective() { agent_loop_repetition_checks::checkReadFragmentationCorrective(); }
