//
// Native agent-loop verification: universal result presentation responsibility
// group (Mission 11 source decomposition). Extracted unchanged from the
// consolidated agent-loop verification file: the universal model-facing
// presentation reaches the provider through the actual request body — the
// concise presentation exactly, the authoritative structured serialization
// never alongside it — and an external capability supplies its intended
// concise model-facing presentation through the universal contract over the
// real protocol path. No check is weakened.
//

#include "support/agent_loop_fixture.h"
#include "support/agent_loop_check_support.h"

namespace agent_loop_presentation_checks
{

using namespace alice::engine::testsupport;
// actual request body: the concise presentation exactly, the authoritative
// structured serialization never alongside it; the complete structured result
// remains queryable in WAS; a rebuilt historical context preserves the
// presentation; a capability without an explicit presentation retains the
// compatible serialized fallback.
void checkUniversalResultPresentation()
{
    std::cout << "agent-loop-universal-result-presentation\n";

    const std::string root = scratchRoot("universal-result-presentation");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    // The search and read fixture: two matching lines and one non-matching line. The root is created here so the fixture exists before any cycle.
    {
        std::filesystem::create_directories(root);
        std::ofstream notesFile(root + "/notes.txt");
        notesFile << "findme here\nfindme there\nother line\n";
    }

    // One model response carrying three tool calls: search, read and write.
    // The search and read results carry their presentations; the write result
    // carries none and retains the compatible fallback.
    std::vector<ScriptedToolCall> calls;
    calls.push_back(ScriptedToolCall{"call-search-1", "file_search",
                                     std::string("{\"path\":\"notes.txt\",\"pattern\":\"findme\"}")});
    calls.push_back(ScriptedToolCall{"call-read-1", "file_read",
                                     std::string("{\"path\":\"notes.txt\"}")});
    calls.push_back(ScriptedToolCall{"call-write-1", "file_write",
                                     std::string("{\"path\":\"out.txt\",\"content\":\"written\"}")});

    server.pushScript(multiToolCallScript(calls));
    server.pushScript(finalTextScript("Search, read and write completed."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    // The file-search capability registered for this cycle over the fixture's
    // own machines and registry.
    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;

    NativeFileSearchCapability searchCapability(fixture.machines, searchSettings);

    ProtocolError registrationError;

    require(fixture.capabilities.registerLocal("native-engine", searchCapability.declaration(),
                                              &searchCapability, registrationError),
            "the file-search capability registered for the cycle");

    const std::string sessionId = "universal-presentation-cycle";

    require(fixture.createSession(sessionId), "the session was created");

    require(fixture.makeConnection(sessionId) != nullptr,
            "the provider connection was admitted for independent execution");

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Search for the notes, read them back and write the confirmation.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.deliveredCount(sessionId) >= 2 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the cycle completed and the loop returned to waiting");

    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 2, "exactly two inference requests were submitted");

    if (bodies.size() == 2)
    {
        const std::vector<Value> second = requestMessages(bodies[1]);

        // The tool message content carried for one call identity.
        auto toolContent = [&second](const std::string& callId)
        {
            std::string content;

            for (const Value& requestMessage : second)
            {
                std::string role;
                std::string id;

                if (requestMessage.member("role") != nullptr)
                    requestMessage.member("role")->asString(role);
                if (requestMessage.member("tool_call_id") != nullptr)
                    requestMessage.member("tool_call_id")->asString(id);

                if (role == "tool" && id == callId &&
                    requestMessage.member("content") != nullptr)
                    requestMessage.member("content")->asString(content);
            }

            return content;
        };

        const std::string searchContent = toolContent("call-search-1");
        const std::string readContent = toolContent("call-read-1");
        const std::string writeContent = toolContent("call-write-1");

        require(hasToolResult(second, "call-search-1") &&
                hasToolResult(second, "call-read-1") &&
                hasToolResult(second, "call-write-1"),
                "the request carries all three committed tool results");

        // The search presentation: each filename only as necessary, each
        // matching line exactly once, and never the structured array alongside.
        std::size_t filenameOccurrences = 0;

        for (std::size_t at = 0;
             (at = searchContent.find("notes.txt", at)) != std::string::npos; at += 1)
            ++filenameOccurrences;

        require(filenameOccurrences == 1, "the searched filename appears exactly once");

        require(searchContent.find("1: findme here") != std::string::npos &&
                searchContent.find("2: findme there") != std::string::npos,
                "each matching line appears exactly once as line-numbered content");

        require(searchContent.find("2 matches returned.") != std::string::npos,
                "the truthful match summary is carried");

        require(searchContent.find("match_count") == std::string::npos &&
                searchContent.find("\"matches\"") == std::string::npos,
                "the structured matches array is never transmitted alongside the presentation");

        require(bodies[1].find("match_count") == std::string::npos,
                "the actual request body never carries the structured serialization");

        // The read presentation: the source content exactly once.
        std::size_t lineOccurrences = 0;

        for (std::size_t at = 0;
             (at = readContent.find("findme here", at)) != std::string::npos; at += 1)
            ++lineOccurrences;

        require(lineOccurrences == 1, "the read source content is delivered exactly once");

        require(readContent.find("fingerprint") != std::string::npos &&
                readContent.find("complete") != std::string::npos,
                "the read presentation carries the actionable facts and completeness state");

        require(readContent.find("content_hash") == std::string::npos,
                "the read structured serialization is never transmitted");

        // The compatible fallback: a capability without an explicit presentation
        // retains the serialized authoritative result.
        require(!writeContent.empty() && writeContent.front() == '{' &&
                writeContent.find("\"path\"") != std::string::npos,
                "the capability without an explicit presentation retains the serialized fallback");
    }

    // The complete structured results remain queryable through WAS.
    require(fixture.waitForRecordCount(sessionId, recordToolResult, 3, 10000),
            "the three tool results were committed");

    bool structuredSearchRetained = false;

    for (const SessionRecord& record : fixture.recordsOf(sessionId, recordToolResult))
    {
        json::Document document;
        std::string parseMessage;

        if (!json::Document::parse(record.content, document, parseMessage))
            continue;

        const json::Node* count = document.root().member("match_count");

        if (count == nullptr)
            continue;

        std::int64_t matchCount = 0;
        count->asInteger(matchCount, parseMessage);

        const json::Node* rows = document.root().member("matches");

        if (matchCount == 2 && rows != nullptr && rows->isArray() &&
            rows->children().size() == 2)
            structuredSearchRetained = true;
    }

    require(structuredSearchRetained,
            "the complete structured search result remains queryable through WAS");

    // The rebuilt historical context preserves the concise presentation.
    const ContextBuildResult rebuilt = ContextBuilder::build(sessionId,
                                                              fixture.recordsOf(sessionId, std::string()),
                                                              std::vector<TodoRecord>(),
                                                              std::vector<HandoffRecord>(),
                                                              ContextSelectionPolicy(),
                                                              ContextBudget(), false, std::string());

    require(rebuilt.succeeded, "the historical context rebuilt from the committed records");

    bool presentationPreserved = false;

    for (const CanonicalMessage& message : rebuilt.context.canonicalMessages())
        if (message.role == MessageRole::Tool && message.toolCallId == "call-search-1")
            if (message.content.find("matches returned.") != std::string::npos &&
                message.content.find("match_count") == std::string::npos)
                presentationPreserved = true;

    require(presentationPreserved,
            "the rebuilt historical context preserves the concise presentation");

    shutDown(fixture);
    cleanup(root);
}

// An external capability supplies its intended concise model-facing
// presentation through the universal contract over the real protocol path,
// and the provider request carries exactly that presentation.
void checkExternalCapabilityPresentation()
{
    std::cout << "agent-loop-external-capability-presentation\n";

    const std::string root = scratchRoot("external-capability-presentation");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(toolCallFixtureScript("call-ext-1", "extprobe_probe",
                                           std::string("{\"path\":\"probe.txt\"}")));
    server.pushScript(finalTextScript("The external probe was answered."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");
    require(fixture.protocolReady(), "the protocol listener is ready");

    ProtocolParticipantClient participant;

    require(participant.connect(fixture.protocolPort(), message), "the participant connected");

    // Engine-wide scope: no declared workspace.
    participant.announce("participant-ext", std::string());
    participant.declare("participant-ext", std::string(),
                        { participantOperationDeclaration("extprobe", "participant-ext-host", "probe", false) });

    // The participant's intended concise model-facing presentation.
    participant.setPresentation("External probe complete: 3 items measured.");

    participant.startServing();

    require(fixture.drive([&]
    {
        return fixture.protocolContext->sessionForParticipant("participant-ext") != nullptr;
    }, 10000), "the participant is attached for routing");

    const std::string sessionId = "external-presentation-cycle";

    require(fixture.createSession(sessionId), "the session was created");

    require(fixture.makeConnection(sessionId) != nullptr,
            "the provider connection was admitted for independent execution");

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Run the external probe and report the result.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.deliveredCount(sessionId) >= 2 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the external cycle completed and the loop returned to waiting");

    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 2, "exactly two inference requests were submitted");

    if (bodies.size() == 2)
    {
        const std::vector<Value> second = requestMessages(bodies[1]);

        bool presentationDelivered = false;

        for (const Value& requestMessage : second)
        {
            std::string role;
            std::string id;
            std::string content;

            if (requestMessage.member("role") != nullptr)
                requestMessage.member("role")->asString(role);
            if (requestMessage.member("tool_call_id") != nullptr)
                requestMessage.member("tool_call_id")->asString(id);
            if (requestMessage.member("content") != nullptr)
                requestMessage.member("content")->asString(content);

            if (role == "tool" && id == "call-ext-1" &&
                content == "External probe complete: 3 items measured.")
                presentationDelivered = true;
        }

        require(presentationDelivered,
                "the external capability's presentation reached the provider request exactly");
    }

    participant.disconnect();

    shutDown(fixture);
    cleanup(root);
}

}

void checkUniversalResultPresentation() { agent_loop_presentation_checks::checkUniversalResultPresentation(); }
void checkExternalCapabilityPresentation() { agent_loop_presentation_checks::checkExternalCapabilityPresentation(); }
