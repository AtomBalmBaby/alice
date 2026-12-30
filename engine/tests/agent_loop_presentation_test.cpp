//
// Universal model-facing result presentation and external capability
// presentation: the concise presentation reaches the provider exactly through
// the actual request body, the structured serialization is never transmitted
// alongside it, the complete structured result remains queryable in WAS, and an
// external capability supplies its intended presentation over the real protocol
// path.
//
// Every check runs the actual production state machines through the production
// interfaces over the shared fixture harness declared in agent_loop_checks.h.
//

#include "agent_loop_checks.h"

namespace agentLoopChecks
{
// The universal model-facing presentation reaches the provider through the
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
// ---------------------------------------------------------------------------
// Mission 12, Stage 2: the managed-Bash output presentation is bounded
// independently of durable retention. A reproducible multi-megabyte stdout is
// captured and retained up to the durable bound, the discarded count is reported
// truthfully, and the model-facing presentation carries a bounded preview with
// an explicit indication of omitted output. The provider-bound request carries
// only that bounded presentation: the raw retained output is never duplicated
// into the inference request, and the durable retained bytes stay retrievable.
// ---------------------------------------------------------------------------
void checkBashPresentationBounded()
{
    std::cout << "agent-loop-bash-presentation-bounded\n";

    const std::string root = scratchRoot("bash-presentation-bounded");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    std::vector<ScriptedToolCall> calls;

    // A reproducible multi-megabyte stdout fixture, and a nonzero-exit command
    // whose stderr diagnostic must remain accessible.
    calls.push_back(ScriptedToolCall{ "call-big", "bash_run",
                                     std::string("{\"command\":\"seq 1 200000\"}") });
    calls.push_back(ScriptedToolCall{ "call-fail", "bash_run",
                                     std::string("{\"command\":\"ls /alice-mission-12-absent\"}") });

    server.pushScript(multiToolCallScript(calls));
    server.pushScript(finalTextScript("Both commands were reported."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-12-bash-presentation";

    require(fixture.createSession(sessionId), "the session was created");

    require(fixture.makeConnection(sessionId) != nullptr,
            "the provider connection was admitted for independent execution");

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Produce a large output and report both commands.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    require(fixture.drive([&] {
        return server.connectionsHandled() >= 2 &&
               fixture.deliveredCount(sessionId) >= 2 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 120000), "the cycle completed and the loop returned to waiting");

    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 2, "exactly two inference requests were submitted");

    if (bodies.size() == 2)
    {
        const std::vector<Value> second = requestMessages(bodies[1]);

        auto toolContent = [&second](const std::string& callId) {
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

        const std::string large = toolContent("call-big");
        const std::string failure = toolContent("call-fail");

        require(hasToolResult(second, "call-big") && hasToolResult(second, "call-fail"),
                "both command results were delivered with their invocation identities");

        // The multi-megabyte stdout receives a bounded model-facing presentation.
        std::size_t deliveredLines = 0;

        for (char character : large)
            if (character == '\n')
                ++deliveredLines;

        require(!large.empty() && deliveredLines < 2000,
                "the multi-megabyte stdout is presented within a bounded preview"
                " whose line count is far below the retained stream's");

        require(large.find("\n1\n2\n3\n") != std::string::npos,
                "the preview carries the command's actual beginning");

        require(large.find("stdout omitted:") != std::string::npos,
                "the omitted output is indicated explicitly and truthfully");

        require(large.find("bytes produced") != std::string::npos &&
                large.find("retained") != std::string::npos &&
                large.find("presented") != std::string::npos &&
                large.find("discarded") != std::string::npos,
                "produced, retained, presented and discarded counts are all reported");

        require(large.find("Actual exit status: 0") != std::string::npos,
                "the actual exit status is reported");

        require(large.find("Retained output retrieval") != std::string::npos &&
                large.find("Retained output search") != std::string::npos,
                "the applicable retained-stream retrieval and search capabilities are"
                " named");

        // The raw retained output is never duplicated into the provider-bound
        // request: the structured serialization is not transmitted alongside it.
        require(large.find("\"output\"") == std::string::npos &&
                large.find("stdoutDiscarded") == std::string::npos,
                "the structured serialization is never transmitted alongside the"
                " presentation");

        // The nonzero-exit command keeps its actual status and its stderr
        // diagnostic accessible.
        require(failure.find("Actual exit status: 2") != std::string::npos,
                "the actual nonzero exit status is preserved");

        require(failure.find("stderr preview:") != std::string::npos,
                "the stderr diagnostic is presented accessibly");
        // The measured model-facing cost of each presented stream, reported
        // rather than estimated.
        std::cout << "  measured provider-bound tool content bytes: large-output="
                  << large.size() << " nonzero-exit=" << failure.size() << '\n';
    }

    // Durable retention is independent of presentation: the committed evidence
    // keeps the whole retained stream and reports the discarded count.
    require(fixture.waitForRecordCount(sessionId, recordToolResult, 2, 30000),
            "both command results were committed");

    std::size_t retainedLines = 0;
    std::size_t retainedBytes = 0;
    std::int64_t discardedBytes = 0;
    bool discardedReported = false;
    bool boundedPresentation = false;

    for (const SessionRecord& record : fixture.recordsOf(sessionId, recordToolResult))
    {
        json::Document document;
        std::string parseMessage;

        if (!json::Document::parse(record.content, document, parseMessage))
            continue;

        const json::Node* output = document.root().member("output");

        if (output == nullptr)
            continue;

        std::string stdoutData;

        if (!output->asString(stdoutData, parseMessage))
            continue;

        for (char character : stdoutData)
            if (character == '\n')
                ++retainedLines;

        const json::Node* discarded = document.root().member("stdoutDiscarded");

        if (discarded != nullptr)
        {
            std::int64_t reported = 0;

            if (discarded->asInteger(reported, parseMessage))
            {
                if (reported > 0)
                {
                    discardedReported = true;
                    discardedBytes = reported;
                    retainedBytes = stdoutData.size();
                }
            }
        }

        // The committed presentation is bounded independently of the retained
        // stream it describes.
        json::Document payload;

        if (json::Document::parse(record.payload, payload, parseMessage) &&
            payload.root().member("data") != nullptr)
        {
            const json::Node* data = payload.root().member("data");

            if (data->member("presentation") != nullptr)
            {
                std::string presentation;

                if (data->member("presentation")->asString(presentation, parseMessage) &&
                    !presentation.empty() && presentation.size() < 16384)
                    boundedPresentation = true;
            }
        }
    }

    require(retainedLines > 10000,
            "the durable retained stream is far larger than the presented preview");
    // The measured durable retention of the large fixture, reported rather
    // than estimated: produced, retained and discarded byte counts and the
    // retained line count.
    std::cout << "  measured durable retention: produced="
              << (retainedBytes + discardedBytes)
              << " retained=" << retainedBytes
              << " discarded=" << discardedBytes
              << " retained lines=" << retainedLines << '\n';
    require(discardedReported,
            "the discarded byte count is reported truthfully");
    require(boundedPresentation,
            "the model-facing presentation is bounded independently of retention");

    shutDown(fixture);
    cleanup(root);
}

// Mission 12, Stage 2: retained-output search over a large retained stream by
// execution identity. The presented page is bounded, the truthful total over
// the whole retained stream is reported, continuation advances by line, and no
// command is re-executed to retrieve or search its output.
void checkBashRetainedSearch()
{
    std::cout << "agent-loop-bash-retained-search\n";

    const std::string root = scratchRoot("bash-retained-search");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    std::vector<ScriptedToolCall> calls;

    // The reproducible multi-megabyte fixture, with a second command so the
    // committed cycle is the established shape this fixture is verified with.
    calls.push_back(ScriptedToolCall{ "call-big", "bash_run",
                                     std::string("{\"command\":\"seq 1 200000\"}") });
    calls.push_back(ScriptedToolCall{ "call-fail", "bash_run",
                                     std::string("{\"command\":\"ls /alice-mission-12-absent\"}") });

    server.pushScript(multiToolCallScript(calls));
    server.pushScript(finalTextScript("Both commands were reported."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-12-retained-search";

    require(fixture.createSession(sessionId), "the session was created");

    require(fixture.makeConnection(sessionId) != nullptr,
            "the provider connection was admitted for independent execution");

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Produce a large output and report both commands.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    require(fixture.drive([&] {
        return server.connectionsHandled() >= 2 &&
               fixture.deliveredCount(sessionId) >= 2 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 120000), "the cycle completed and the loop returned to waiting");

    require(fixture.waitForRecordCount(sessionId, recordToolResult, 2, 30000),
            "both command results were committed");

    // The large-output execution is identified by its own committed facts,
    // never assumed from its position among the records.
    std::string invocationId;

    for (const SessionRecord& record : fixture.recordsOf(sessionId, recordToolResult))
    {
        json::Document document;
        std::string parseMessage;

        if (!json::Document::parse(record.content, document, parseMessage))
            continue;

        const json::Node* output = document.root().member("output");
        const json::Node* discarded = document.root().member("stdoutDiscarded");

        if (output == nullptr || discarded == nullptr)
            continue;

        std::string stdoutData;
        std::int64_t discardedBytes = 0;

        if (!output->asString(stdoutData, parseMessage))
            continue;

        if (!discarded->asInteger(discardedBytes, parseMessage))
            continue;

        if (stdoutData.size() > 100000 && discardedBytes > 0)
        {
            invocationId = record.parentId;
            break;
        }
    }

    require(!invocationId.empty(),
            "the large-output execution is identified by its own committed"
            " evidence, with a reported discarded count");

    if (invocationId.empty())
    {
        shutDown(fixture);
        cleanup(root);
        return;
    }

    // A bounded search page with the truthful total over the whole retained
    // stream. It never re-executes the command.
    InvocationRequest searchRequest;
    searchRequest.operation = "bash.execution.output.grep";
    searchRequest.receiver = invocationId;

    Value searchArguments = Value::object();
    searchArguments.setMember("executionId", Value::text(invocationId));
    searchArguments.setMember("stream", Value::text("stdout"));
    searchArguments.setMember("literal", Value::text("5000"));
    searchArguments.setMember("limit", Value::integer(3));
    searchRequest.arguments = std::move(searchArguments);
    searchRequest.correlationId = "mission-12:retained-search";
    searchRequest.sessionId = sessionId;

    ProtocolError searchError;
    InvocationOutcome searchOutcome;

    require(fixture.capabilities.invoke(searchRequest, searchOutcome, searchError),
            "the retained-output search was dispatched");
    require(searchOutcome.succeeded, "the retained-output search succeeded");
    require(searchOutcome.resultType == "bash_output_search",
            "the search names its result type");

    std::int64_t matchCount = -1;
    std::int64_t totalMatches = -1;
    std::int64_t afterLine = -1;
    std::int64_t discardedBytes = -1;

    const Value* countMember = searchOutcome.result.member("matchCount");
    const Value* totalMember = searchOutcome.result.member("totalMatches");
    const Value* cursorMember = searchOutcome.result.member("afterLine");
    const Value* discardedMember = searchOutcome.result.member("discardedBytes");

    require(countMember != nullptr && countMember->asInteger(matchCount) && matchCount == 3,
            "the presented page is bounded to the requested match count");
    require(totalMember != nullptr && totalMember->asInteger(totalMatches) && totalMatches > 3,
            "the truthful total over the whole retained stream exceeds the page");
    require(cursorMember != nullptr && cursorMember->asInteger(afterLine) && afterLine > 0,
            "the search reports its continuation cursor");
    require(discardedMember != nullptr && discardedMember->asInteger(discardedBytes) &&
            discardedBytes > 0,
            "the search reports the discarded bytes truthfully");

    require(searchOutcome.presentation.find("matching lines of") != std::string::npos &&
            searchOutcome.presentation.find("presented.") != std::string::npos,
            "the search presentation carries truthful accounting");

    require(searchOutcome.presentation.find("More matching lines are available")
            != std::string::npos,
            "the bounded page states that more matching lines are available");

    require(searchOutcome.presentation.find("afterLine=") != std::string::npos,
            "the search presentation carries the actionable continuation");

    require(searchOutcome.presentation.find("not retrievable") != std::string::npos,
            "the search presentation states that discarded bytes are not retrievable");

    // The presented page is bounded independently of the retained stream.
    require(searchOutcome.presentation.size() < 8192,
            "the search presentation stays bounded regardless of the stream size");

    // Continuation advances by line and does not repeat the earlier page.
    InvocationRequest continuationRequest;
    continuationRequest.operation = "bash.execution.output.grep";
    continuationRequest.receiver = invocationId;

    Value continuationArguments = Value::object();
    continuationArguments.setMember("executionId", Value::text(invocationId));
    continuationArguments.setMember("stream", Value::text("stdout"));
    continuationArguments.setMember("literal", Value::text("5000"));
    continuationArguments.setMember("limit", Value::integer(3));
    continuationArguments.setMember("after_line", Value::integer(afterLine));
    continuationRequest.arguments = std::move(continuationArguments);
    continuationRequest.correlationId = "mission-12:retained-continuation";
    continuationRequest.sessionId = sessionId;

    ProtocolError continuationError;
    InvocationOutcome continuationOutcome;

    require(fixture.capabilities.invoke(continuationRequest, continuationOutcome,
                                       continuationError),
            "the continuation search was dispatched");
    require(continuationOutcome.succeeded, "the continuation search succeeded");

    const Value* rows = continuationOutcome.result.member("matches");

    require(rows != nullptr && rows->isArray() && rows->size() > 0,
            "the continuation page carries matching lines");

    if (rows != nullptr && rows->isArray() && rows->size() > 0)
    {
        std::int64_t firstLine = 0;

        const Value* first = rows->element(0);

        require(first != nullptr && first->member("line") != nullptr &&
                first->member("line")->asInteger(firstLine),
                "the continuation row carries its line number");

        require(firstLine > afterLine,
                "continuation resumes after the previous page's last matching line");
    }

    shutDown(fixture);
    cleanup(root);
}
// Mission 12, Stage 2: retained-output pagination correctness on a small
// deterministic fixture. The scan runs to the end of the retained stream in
// order to account for the aggregate total, and that scan position must never
// advance the pagination cursor beyond unpresented matches: continuation resumes
// exactly after the last presented match, so no matching line is skipped past
// the page. The fixture is deliberately small; large-output fixtures belong to
// the retention, presentation and performance boundary checks.
void checkBashRetainedPagination()
{
    std::cout << "agent-loop-bash-retained-pagination\n";

    const std::string root = scratchRoot("bash-retained-pagination");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    // Deterministic fixture: seq 1 12 produces the twelve lines 1..12. The
    // literal "1" matches exactly lines 1, 10, 11 and 12 — four matching lines.
    // A companion command keeps the committed cycle the established shape these
    // managed-Bash checks are verified with.
    std::vector<ScriptedToolCall> calls;

    calls.push_back(ScriptedToolCall{ "call-seq", "bash_run",
                                     std::string("{\"command\":\"seq 1 12\"}") });
    calls.push_back(ScriptedToolCall{ "call-companion", "bash_run",
                                     std::string("{\"command\":\"echo pagination-companion\"}") });

    server.pushScript(multiToolCallScript(calls));
    server.pushScript(finalTextScript("Pagination acknowledged."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-12-retained-pagination";

    require(fixture.createSession(sessionId), "the session was created");

    require(fixture.makeConnection(sessionId) != nullptr,
            "the provider connection was admitted for independent execution");

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Run a command and report its result.",
                                    "fixture-intent", "fixture-model"),
            "the direction was submitted");

    require(fixture.drive([&] {
        return server.connectionsHandled() >= 2 &&
               fixture.deliveredCount(sessionId) >= 2 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 60000), "the cycle completed and the loop returned to waiting");

    require(fixture.waitForRecordCount(sessionId, recordToolResult, 2, 30000),
            "both command results were committed");

    // The fixture execution is identified by its own committed output, never by
    // its position among the records.
    std::string invocationId;

    for (const SessionRecord& record : fixture.recordsOf(sessionId, recordToolResult))
    {
        json::Document document;
        std::string parseMessage;

        if (!json::Document::parse(record.content, document, parseMessage))
            continue;

        const json::Node* output = document.root().member("output");

        if (output == nullptr)
            continue;

        std::string stdoutData;

        if (!output->asString(stdoutData, parseMessage))
            continue;

        std::size_t lines = 0;

        for (char character : stdoutData)
            if (character == '\n')
                ++lines;

        if (lines == 12)
        {
            invocationId = record.parentId;
            break;
        }
    }

    require(!invocationId.empty(),
            "the deterministic fixture execution is identified by its own"
            " committed output");

    if (invocationId.empty())
    {
        shutDown(fixture);
        cleanup(root);
        return;
    }


    // The first page: bounded to two presented matching lines, with the truthful
    // total over the whole retained stream.
    InvocationRequest firstRequest;
    firstRequest.operation = "bash.execution.output.grep";
    firstRequest.receiver = invocationId;

    Value firstArguments = Value::object();
    firstArguments.setMember("executionId", Value::text(invocationId));
    firstArguments.setMember("stream", Value::text("stdout"));
    firstArguments.setMember("literal", Value::text("1"));
    firstArguments.setMember("limit", Value::integer(2));
    firstRequest.arguments = std::move(firstArguments);
    firstRequest.correlationId = "mission-12:pagination-first";
    firstRequest.sessionId = sessionId;

    ProtocolError firstError;
    InvocationOutcome firstOutcome;

    require(fixture.capabilities.invoke(firstRequest, firstOutcome, firstError),
            "the first page was dispatched");
    require(firstOutcome.succeeded, "the first page succeeded");

    std::int64_t matchCount = -1;
    std::int64_t totalMatches = -1;
    std::int64_t scannedLines = -1;
    std::int64_t cursor = -1;

    const Value* countMember = firstOutcome.result.member("matchCount");
    const Value* totalMember = firstOutcome.result.member("totalMatches");
    const Value* scannedMember = firstOutcome.result.member("scannedLines");
    const Value* cursorMember = firstOutcome.result.member("afterLine");

    require(countMember != nullptr && countMember->asInteger(matchCount) && matchCount == 2,
            "the first page presents exactly the requested two matching lines");
    require(totalMember != nullptr && totalMember->asInteger(totalMatches) && totalMatches == 4,
            "the truthful total is four matching lines, not the presented page");
    require(scannedMember != nullptr && scannedMember->asInteger(scannedLines) &&
            scannedLines == 12,
            "the whole retained stream was scanned for the aggregate total");

    // The decisive invariant: the cursor is the last PRESENTED match (line 10),
    // never the last scanned or last matched line. If aggregate scanning advanced
    // it, continuation past line 12 would find nothing.
    require(cursorMember != nullptr && cursorMember->asInteger(cursor) && cursor == 10,
            "the pagination cursor is the last presented match, independent of"
            " the scan position");

    bool complete = true;
    const Value* completeMember = firstOutcome.result.member("complete");

    require(completeMember != nullptr && completeMember->asBoolean(complete) && !complete,
            "a bounded page does not report completion");

    require(firstOutcome.presentation.find("4 matching lines of 12 scanned")
            != std::string::npos,
            "the page states the truthful accounting rather than the page count");

    // Continuation resumes exactly after the last presented match.
    InvocationRequest secondRequest;
    secondRequest.operation = "bash.execution.output.grep";
    secondRequest.receiver = invocationId;

    Value secondArguments = Value::object();
    secondArguments.setMember("executionId", Value::text(invocationId));
    secondArguments.setMember("stream", Value::text("stdout"));
    secondArguments.setMember("literal", Value::text("1"));
    secondArguments.setMember("limit", Value::integer(2));
    secondArguments.setMember("after_line", Value::integer(cursor));
    secondRequest.arguments = std::move(secondArguments);
    secondRequest.correlationId = "mission-12:pagination-second";
    secondRequest.sessionId = sessionId;

    ProtocolError secondError;
    InvocationOutcome secondOutcome;

    require(fixture.capabilities.invoke(secondRequest, secondOutcome, secondError),
            "the continuation page was dispatched");
    require(secondOutcome.succeeded, "the continuation page succeeded");

    const Value* rows = secondOutcome.result.member("matches");

    require(rows != nullptr && rows->isArray() && rows->size() == 2,
            "the continuation page presents the two remaining matching lines"
            " that scanning alone would have skipped");

    if (rows != nullptr && rows->isArray() && rows->size() >= 2)
    {
        std::int64_t firstLine = -1;
        std::int64_t secondLine = -1;

        const Value* first = rows->element(0);
        const Value* second = rows->element(1);

        require(first != nullptr && first->member("line") != nullptr &&
                first->member("line")->asInteger(firstLine) && firstLine == 11,
                "continuation resumes at the line immediately after the page");

        require(second != nullptr && second->member("line") != nullptr &&
                second->member("line")->asInteger(secondLine) && secondLine == 12,
                "the remaining matching lines are presented in order");
    }

    std::int64_t secondTotal = -1;
    const Value* secondTotalMember = secondOutcome.result.member("totalMatches");

    require(secondTotalMember != nullptr && secondTotalMember->asInteger(secondTotal) &&
            secondTotal == 4,
            "the continuation still reports the truthful total over the stream");

    std::cout << "  measured pagination: page one presented 2 of 4 matching lines"
              << " scanned " << scannedLines << " lines; cursor=" << cursor << '\n';

    shutDown(fixture);
    cleanup(root);
}


}
