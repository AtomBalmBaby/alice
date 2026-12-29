//
// Focused native verification for the Mission 11.1 agentic execution cycle:
// settled results as history, incomplete tool calls, failed requests, the
// slow-provider single-request gate, multiple-invocation settlement, pause and
// failed-request outstanding preservation, supervisory-instruction delivery,
// independent concurrent sessions, request-identity uniqueness, existing-session
// instructions and the complete recovery cycle.
//
// Every check runs the actual production state machines through the production
// interfaces over the shared fixture harness declared in agent_loop_checks.h.
//

#include "agent_loop_checks.h"

namespace agentLoopChecks
{
// A fresh loop over an existing conversation never re-reports results its
// prior settled requests already carried as awaiting the operator's delivery
// decision: settled results are history. Only a result committed after the
// last settled position is an outstanding delivery obligation, and it is
// delivered automatically while the loop is not paused.
void checkSettledResultsAreHistory()
{
    std::cout << "agent-loop-settled-results-are-history\n";

    const std::string root = scratchRoot("settled-results-history");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-6-settled-history";

    require(fixture.createSession(sessionId), "the session was created");

    // An interrupted prior process left a committed tool result that a settled
    // request already carried, its outcome event, and a further result
    // committed after the settled position.
    require(fixture.commitRecord(sessionId, "infer-" + sessionId + "-1:tool:0",
                                recordToolResult, "tool", "infer-" + sessionId + "-1",
                                sessionId + ":tool:0", "settled result",
                                "{\"status\":\"succeeded\"}"),
            "the carried tool result was committed");
    require(fixture.commitRecord(sessionId, "infer-" + sessionId + "-1:event",
                                recordEvent, "", "infer-" + sessionId + "-1", "", "",
                                "{\"succeeded\":true,\"finishReason\":\"stop\","
                                "\"deliveredToolResultIds\":[\""
                                + sessionId + ":tool:0\"]}"),
            "the carrying request's outcome event was committed");
    require(fixture.commitRecord(sessionId, sessionId + ":tool:1",
                                recordToolInvocation, "assistant", "infer-" + sessionId + "-2",
                                "", "file_read",
                                "{\"index\":1,\"callId\":\"call-1\",\"functionName\":\"file_read\","
                                "\"operation\":\"file.read\",\"operationResolved\":true,"
                                "\"receiver\":\"native-engine\",\"arguments\":{\"path\":\""
                                + root + "/note.txt\"},\"argumentsParsed\":true,"
                                "\"complete\":true,\"problem\":\"\"}"),
            "the uncarried result has a corresponding tool invocation");
    require(fixture.commitRecord(sessionId, "infer-" + sessionId + "-2:tool:1",
                                recordToolResult, "tool", "infer-" + sessionId + "-2",
                                sessionId + ":tool:1", "uncarried result",
                                "{\"status\":\"succeeded\"}"),
            "the result after the settled position was committed");
    require(fixture.commitRecord(sessionId, "infer-" + sessionId + "-2:event",
                                recordEvent, "", "infer-" + sessionId + "-2", "", "",
                                "{\"succeeded\":true,\"finishReason\":\"stop\","
                                "\"deliveredToolResultIds\":[]}"),
            "a later settled request explicitly names no tool result it carried");

    server.pushScript(finalTextScript("Continued over the existing conversation."));

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "a fresh agent loop was admitted over the existing conversation");

    // Pause gates automatic delivery, so the observation is inspected before
    // any arrangement can settle the outstanding result.
    loop->pause();

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the fresh loop completed its initial authoritative scan");

    const AgentStatus afterScan = loop->status();

    require(afterScan.pendingResultIds.size() == 1 &&
            afterScan.pendingResultIds.front() == sessionId + ":tool:1",
            "only the result after the settled position awaits a delivery decision;");

    require(afterScan.pendingResultCount == 0,
            "no withheld result is reported as awaiting the operator's decision");

    loop->resume();

    const bool reachedWaiting = fixture.drive(
    [&]
    {
        return server.connectionsHandled() >= 1 &&
               fixture.deliveredCount(sessionId) >= 1 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 60000);

    require(reachedWaiting, "the outstanding result was delivered and the loop returned to waiting");

    // The obligation is settled by the settled request's own committed outcome
    // evidence, so its settlement is awaited through real observation of the
    // authoritative records rather than assumed the moment the request was
    // served or accepted into the outgoing queue.
    const bool obligationSettled = fixture.drive([&]
    {
        return loop->status().pendingResultIds.empty();
    }, 30000);

    require(obligationSettled,
            "the delivered result's obligation is settled; nothing remains awaiting decision");

    require(fixture.waitForRecordCount(sessionId, recordEvent, 3, 10000),
            "the resumed provider request committed its outcome event");

    const std::vector<SessionRecord> eventsAfterResume =
        fixture.recordsOf(sessionId, recordEvent);

    bool explicitDeliveryRecorded = false;
    for (const SessionRecord& event : eventsAfterResume)
        if (event.payload.find("\"deliveredToolResultIds\":[\""
                              + sessionId + ":tool:1\"]") != std::string::npos)
            explicitDeliveryRecorded = true;

    require(explicitDeliveryRecorded,
            "the settled provider request explicitly records the tool-result identity it carried");

    shutDown(fixture);
    cleanup(root);
}


// A model-generated invocation whose argument text never completes into valid
// JSON. It must be preserved in WAS as incomplete with its available
// arguments, identity and problem, and must never be executed.
void checkIncompleteToolCall()
{
    std::cout << "agent-loop-incomplete-tool-call\n";

    const std::string root = scratchRoot("incomplete-tool");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    ResponseScript script;

    script.chunks.push_back(sseRecord(
        "{\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call-trunc\","
        "\"function\":{\"name\":\"file_write\",\"arguments\":\"{\\\"path\\\":\"}}]}}]}"));
    script.chunks.push_back(sseRecord("{\"choices\":[{\"finish_reason\":\"length\"}]}"));
    script.chunks.push_back(sseRecord("[DONE]"));

    server.pushScript(std::move(script));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-3-incomplete";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Write the file.", "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    const bool settled = fixture.drive(
        [&]
        {
            return fixture.countRecords(sessionId, recordToolInvocation) >= 1 &&
                   fixture.countRecords(sessionId, recordEvent) >= 1 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(settled, "the incomplete invocation settled without execution");

    require(fixture.countRecords(sessionId, recordToolInvocation) == 1,
            "the incomplete invocation was committed exactly once");

    const std::vector<SessionRecord> invocations =
        fixture.recordsOf(sessionId, recordToolInvocation);

    if (!invocations.empty())
    {
        const std::string& payload = invocations.front().payload;

        require(payload.find("\"complete\":false") != std::string::npos,
                "the incomplete invocation is recorded as incomplete, never executable");
        require(payload.find("not complete or well-formed JSON") != std::string::npos,
                "the failure reason is committed with the call");
        require(payload.find("\"callId\":\"call-trunc\"") != std::string::npos &&
                payload.find("\"functionName\":\"file_write\"") != std::string::npos,
                "the call identity is preserved in the record");
        require(payload.find("availableArguments") != std::string::npos &&
                payload.find("{\\\"path\\\":") != std::string::npos,
                "the available argument text is preserved in the record");
    }

    require(fixture.countRecords(sessionId, recordToolResult) == 0,
            "an incomplete invocation is never executed: no result exists");

    require(fixture.countRecords(sessionId, recordEvent) == 1,
            "the request settled exactly once");

    require(fixture.submittedCount(sessionId) == 1 && fixture.deliveredCount(sessionId) == 1,
            "the request was queued and delivered exactly once");

    require(loop->status().state == loop::WAIT,
            "the loop settled and returned to waiting; the session remains recoverable");

    shutDown(fixture);
    cleanup(root);
}

// A request whose stream ends without a terminal event or finish reason.
// It settles as a truthful failure, leaves no impossible delivery obligation,
// and the session remains recoverable.
void checkFailedRequest()
{
    std::cout << "agent-loop-failed-request\n";

    const std::string root = scratchRoot("failed-request");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    // An empty response: the stream ends with nothing received.
    server.pushScript(ResponseScript{});

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-3-failed";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Produce a response.", "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    const bool settled = fixture.drive(
        [&]
        {
            return fixture.countRecords(sessionId, recordEvent) >= 1 &&
                   server.connectionsHandled() >= 1 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(settled, "the failed request settled and the loop returned to waiting");

    const std::vector<SessionRecord> events = fixture.recordsOf(sessionId, recordEvent);

    require(events.size() == 1, "the failed request settled exactly once");

    if (!events.empty())
        require(events.front().payload.find("\"succeeded\":false") != std::string::npos,
                "the failure is committed truthfully, never invented as success");

    require(fixture.countRecords(sessionId, recordToolInvocation) == 0,
            "no tool invocation was committed for the failed request");

    require(fixture.submittedCount(sessionId) == 1 && fixture.deliveredCount(sessionId) == 1,
            "the failed request was queued and delivered exactly once, never duplicated");

    // The session remains recoverable: a subsequent direction progresses
    // autonomously to completion without further intervention.
    server.pushScript(finalTextScript("Recovered after failure."));

    require(loop->submitUserMessage("Continue after the failure.", "fixture-intent", "fixture-model"),
            "a new direction was submitted to the recovered session");

    const bool recovered = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.deliveredCount(sessionId) >= 2 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(recovered, "normal autonomous progression continued after the failure");

    require(fixture.waitForRecordCount(sessionId, recordAssistantResponse, 2, 10000),
            "the recovery settlement committed its records");
    bool recoveryResponse = false;

    for (const SessionRecord& record : fixture.recordsOf(sessionId, recordAssistantResponse))
        if (record.content == "Recovered after failure.")
            recoveryResponse = true;

    require(recoveryResponse, "the recovery produced its assistant response");

    shutDown(fixture);
    cleanup(root);
}

// Mission 5: the slow-provider scheduling gate. While one inference request
// stands outstanding — queued, executing or settling — no further inference
// request is constructed for the same session, and information committed in
// the meantime (operator directions and supervisory instructions) remains
// pending and is delivered together in the next eligible request. The actual
// provider-facing request bodies demonstrate the delivery, not merely internal
// queue accounting.
void checkSlowProviderSingleRequestGate()
{
    std::cout << "agent-loop-slow-provider-single-request\n";

    const std::string root = scratchRoot("slow-provider-single-request");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    // The first response is deliberately slow: the request stands outstanding
    // across several loop polling opportunities while it executes.
    server.pushScript(delayedScript(
        { sseRecord("{\"choices\":[{\"delta\":{\"content\":\"slow answer\"},"
                    "\"finish_reason\":\"stop\"}]}"),
          sseRecord("[DONE]") },
        std::chrono::milliseconds(600)));
    server.pushScript(finalTextScript("Second answer."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-5-slow-gate";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&] { return loop->initialScanComplete(); }, 10000),
            "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("First direction.", "fixture-intent", "fixture-model"),
            "the first operator direction was submitted");

    // The first request is served and stands outstanding while the slow
    // provider responds.
    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 1 &&
               server.requestBodies().size() >= 1 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "the first request was served");

    // Directions submitted while the request stands outstanding remain pending.
    require(loop->submitUserMessage("Direction during the outstanding request.",
                                    "fixture-intent", "fixture-model"),
            "the direction submitted during the outstanding request was accepted");
    require(fixture.waitForRecordCount(sessionId, recordUserMessage, 2, 10000),
            "the direction was committed while the request was outstanding");

    // The loop must not generate a further inference request for this session
    // while the first request stands outstanding, and the outstanding identity
    // is reported.
    AgentStatus duringOutstanding = loop->status();
    require(!duringOutstanding.outstandingRequestId.empty(),
            "the outstanding inference request identity is reported");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 2 &&
               server.requestBodies().size() >= 2 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "the next request was served after the outstanding request settled");

    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 2,
            "exactly two inference requests were served: the slow request and one subsequent request");

    if (bodies.size() == 2)
    {
        const std::vector<Value> second = requestMessages(bodies[1]);

        require(hasUserMessage(second, "First direction."),
                "the second request carries the first direction");
        require(hasUserMessage(second, "Direction during the outstanding request."),
                "the direction committed during the outstanding request is delivered together "
                "with the earlier eligible information in the next request");
    }

    // The outstanding standing is retired only when the session's authoritative
    // records carry that request's committed outcome event and the loop observes
    // it, so the retirement is awaited through real observation rather than
    // assumed the moment the response was served.
    const bool standingRetired = fixture.drive([&]
    {
        return loop->status().outstandingRequestId.empty();
    }, 30000);

    require(standingRetired,
            "no inference request stands outstanding once the cycle settled");

    shutDown(fixture);
    cleanup(root);
}

// Mission 5: multiple tool invocations from one model response all settle
// before the subsequent inference request is constructed, and their results
// are delivered together in that one request, preserving tool-call
// correlation in the actual provider-facing body.
void checkMultipleInvocationsSettleBeforeNextRequest()
{
    std::cout << "agent-loop-multiple-invocations-settle\n";

    const std::string root = scratchRoot("multiple-invocations-settle");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string pathA = root + "/pair-a.txt";
    const std::string pathB = root + "/pair-b.txt";

    Value argumentsA = Value::object();
    argumentsA.setMember("path", Value::text(pathA));
    argumentsA.setMember("content", Value::text("pair a"));

    Value argumentsB = Value::object();
    argumentsB.setMember("path", Value::text(pathB));
    argumentsB.setMember("content", Value::text("pair b"));

    server.pushScript(multiToolCallScript(
        { ScriptedToolCall{ "call-pair-a", "file_write", argumentsA.serialize() },
          ScriptedToolCall{ "call-pair-b", "file_write", argumentsB.serialize() } }));
    server.pushScript(finalTextScript("Both writes completed."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-5-multi-invocation";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&] { return loop->initialScanComplete(); }, 10000),
            "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Write both files, then confirm.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.deliveredCount(sessionId) >= 2 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the multiple-invocation cycle completed and the loop returned to waiting");

    require(fixture.waitForRecordCount(sessionId, recordToolInvocation, 2, 10000),
            "both tool invocations were committed");
    require(fixture.countRecords(sessionId, recordToolInvocation) == 2,
            "exactly two tool invocations were committed, none duplicated");
    require(fixture.countRecords(sessionId, recordToolResult) == 2,
            "both tool results were committed");

    require(std::filesystem::exists(pathA) && std::filesystem::exists(pathB),
            "both writes produced their real file side effects");

    // Exactly two inference requests: the tool-call turn and the settlement
    // turn. The second request carries both tool results together, each with
    // its own tool-call identity, in the actual provider-facing body.
    require(server.requestBodies().size() == 2,
            "exactly two inference requests were served: no request was constructed "
            "before both tool invocations settled");

    if (server.requestBodies().size() == 2)
    {
        const std::vector<Value> second = requestMessages(server.requestBodies()[1]);

        require(hasToolResult(second, "call-pair-a"),
                "the subsequent request carries the first tool result with its call identity");
        require(hasToolResult(second, "call-pair-b"),
                "the subsequent request carries the second tool result with its call identity, "
                "delivered together with the first");
    }

    shutDown(fixture);
    cleanup(root);
}

// Mission 5: pause and resume preserve outstanding information. A direction
// committed while paused remains pending and is delivered together with the
// information that was already eligible when delivery resumes; nothing is
// dropped, purged or falsely settled across the pause.
void checkPausePreservesOutstandingInformation()
{
    std::cout << "agent-loop-pause-preserves-outstanding\n";

    const std::string root = scratchRoot("pause-preserves-outstanding");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(finalTextScript("First answer."));
    server.pushScript(finalTextScript("Second answer."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-5-pause-preserve";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&] { return loop->initialScanComplete(); }, 10000),
            "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("First direction.", "fixture-intent", "fixture-model"),
            "the first direction was submitted");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 1 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "the first request settled");

    // Pause, then submit a direction: it is committed and remains outstanding.
    loop->pause();

    require(loop->submitUserMessage("Direction during the pause.",
                                    "fixture-intent", "fixture-model"),
            "the direction was submitted while paused");
    require(fixture.waitForRecordCount(sessionId, recordUserMessage, 2, 10000),
            "the direction was committed while paused");

    for (int pass = 0; pass < 20; ++pass)
    {
        fixture.machines.processOnce();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    require(server.connectionsHandled() == 1,
            "pause gated inference delivery: no request was served while paused");

    loop->resume();

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 2 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "resume delivered the preserved outstanding information");

    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 2, "exactly two inference requests were served");

    if (bodies.size() == 2)
    {
        const std::vector<Value> second = requestMessages(bodies[1]);

        require(hasUserMessage(second, "Direction during the pause."),
                "the direction committed during the pause reached the next eligible request");
    }

    shutDown(fixture);
    cleanup(root);
}

// Mission 5: a failed request does not falsely settle outstanding delivery
// obligations. The failed request retires its own outstanding standing, but a
// direction committed while it was outstanding is not dropped: it is delivered
// in the next eligible request through the ordinary path.
void checkFailedRequestPreservesOutstandingInformation()
{
    std::cout << "agent-loop-failed-request-preserves-outstanding\n";

    const std::string root = scratchRoot("failed-request-preserves");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    // An empty response: the request fails truthfully.
    server.pushScript(ResponseScript{});
    server.pushScript(finalTextScript("Answer after the failure."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-5-failed-preserve";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&] { return loop->initialScanComplete(); }, 10000),
            "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Produce a response.", "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 1 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "the failed request settled truthfully");

    // A direction committed while the failed request stood outstanding is
    // preserved: the failure never falsely settles its delivery obligation.
    require(loop->submitUserMessage("Direction after the failure.",
                                    "fixture-intent", "fixture-model"),
            "the direction was submitted after the failure");
    require(fixture.waitForRecordCount(sessionId, recordUserMessage, 2, 10000),
            "the direction was committed");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 2 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "the preserved direction progressed to the next eligible request");

    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 2, "exactly two inference requests were served");

    if (bodies.size() == 2)
    {
        const std::vector<Value> second = requestMessages(bodies[1]);

        require(hasUserMessage(second, "Direction after the failure."),
                "the direction preserved across the failed request was delivered");
    }

    shutDown(fixture);
    cleanup(root);
}

// Mission 5: a supervisory instruction committed while a tool execution and its
// inference cycle stand outstanding remains pending. It reaches the next
// eligible request together with the completed tool result through one ordinary
// request: the Mission Commander establishes the instruction and the AgentLoop
// remains the sole authority for arranging its delivery. The delivery is
// demonstrated in the actual provider-facing body, preserving the instruction's
// role and the tool result's call correlation.
void checkSupervisoryInstructionReachesNextRequest()
{
    std::cout << "agent-loop-supervisory-instruction-pending\n";

    const std::string root = scratchRoot("supervisory-instruction-pending");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/supervised.txt";

    // The argument JSON is escaped for embedding inside the SSE delta string,
    // exactly as the established scripted-invocation fixtures carry it.
    const std::string writeArguments =
        std::string("{\\\"path\\\":\\\"") + path + "\\\",\\\"content\\\":\\\"supervised\\\"}";

    const std::string instructionText =
        "Supervisor direction: native file_search is the preferred mechanism for "
        "source discovery.";

    server.pushScript(toolCallScript("call-supervised", "file_write", writeArguments));
    server.pushScript(finalTextScript("Instruction acknowledged."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-5-supervisory";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&] { return loop->initialScanComplete(); }, 10000),
            "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Write the file, then confirm.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 1 &&
               fixture.countRecords(sessionId, recordToolInvocation) >= 1 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 30000), "the model's tool invocation was served and committed");

    // The supervisory instruction is committed through the existing persistence
    // boundary while the tool execution and its inference cycle stand
    // outstanding. Nothing is delivered immediately and no supervisory gate is
    // bypassed: the instruction remains outstanding information for the next
    // eligible delivery boundary.
    require(fixture.commitRecord(sessionId, "mission-5-supervisory-instruction",
                                recordMissionInstruction, "supervisor", "", "",
                                instructionText, "{}"),
            "the supervisory instruction was committed while delivery was outstanding");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.countRecords(sessionId, recordMissionInstruction) >= 1 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 30000);

    require(reachedWaiting, "the cycle progressed to the next eligible delivery boundary");

    require(std::filesystem::exists(path),
            "the tool execution produced its real file side effect");

    // Exactly two inference requests: the tool-call turn and one settlement turn
    // carrying every eligible record together. The instruction committed during
    // execution generated no independent inference cycle of its own.
    require(server.requestBodies().size() == 2,
            "exactly two inference requests were served: the instruction committed "
            "during execution generated no independent inference cycle");

    if (server.requestBodies().size() == 2)
    {
        const std::vector<Value> second = requestMessages(server.requestBodies()[1]);

        require(hasToolResult(second, "call-supervised"),
                "the completed tool result reached the next eligible request with its "
                "tool-call identity");
        require(hasMessageWithContent(second, "system", instructionText),
                "the supervisory instruction reached the same request together with the "
                "completed tool result, preserving its supervisory role");
        require(hasUserMessage(second, "Write the file, then confirm."),
                "the operator direction is carried in the delivered context");
    }

    shutDown(fixture);
    cleanup(root);
}

// Mission 5: independent sessions remain capable of concurrent progression. One
// session's inference request standing outstanding gates only that session;
// another session progresses through its own loop, its own outgoing queue and its
// own provider connection without waiting for the outstanding request to settle.
// Session A's provider response is deliberately slow, so its request stands
// outstanding across the whole of session B's cycle.
void checkIndependentSessionsConcurrentProgress()
{
    std::cout << "agent-loop-independent-sessions-concurrent\n";

    const std::string root = scratchRoot("independent-sessions-concurrent");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(delayedScript(
        { sseRecord("{\"choices\":[{\"delta\":{\"content\":\"A answer\"},"
                    "\"finish_reason\":\"stop\"}]}"),
          sseRecord("[DONE]") },
        std::chrono::milliseconds(2500)));
    server.pushScript(finalTextScript("B progressed."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionIdA = "mission-5-concurrent-a";
    const std::string sessionIdB = "mission-5-concurrent-b";

    require(fixture.createSession(sessionIdA), "session A was created");
    require(fixture.createSession(sessionIdB), "session B was created");

    fixture.makeConnection(sessionIdA);

    std::shared_ptr<AgentLoop> loopA = fixture.makeLoop(sessionIdA);

    require(loopA != nullptr, "the first independent agent loop was admitted");

    require(fixture.drive([&] { return loopA->initialScanComplete(); }, 10000),
            "loop A completed its initial scan");

    require(loopA->submitUserMessage("Answer slowly.", "fixture-intent", "fixture-model"),
            "direction A submitted");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 1 &&
               static_cast<StateValue>(loopA->currentState()) == loop::WAIT;
    }, 30000), "session A's request was served and stands outstanding");

    require(!loopA->status().outstandingRequestId.empty(),
            "session A's inference request stands outstanding across the slow response");

    // Session B is admitted and progresses while session A's request has not yet
    // settled: one session's outstanding request never gates another session.
    fixture.makeConnection(sessionIdB);

    std::shared_ptr<AgentLoop> loopB = fixture.makeLoop(sessionIdB);

    require(loopB != nullptr, "the second independent agent loop was admitted");

    require(fixture.drive([&] { return loopB->initialScanComplete(); }, 10000),
            "loop B completed its initial scan");

    require(loopB->submitUserMessage("Progress independently.",
                                    "fixture-intent", "fixture-model"),
            "direction B submitted");

    const bool bProgressed = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.countRecords(sessionIdB, recordAssistantResponse) >= 1;
        }, 10000);

    require(bProgressed, "the independent session progressed to its own settlement");

    require(fixture.countRecords(sessionIdA, recordAssistantResponse) == 0,
            "session A's slow response had not settled when the independent session "
            "completed: the outstanding request gated only its own session");

    require(!loopA->status().outstandingRequestId.empty(),
            "session A's request still stands outstanding while session B progressed");

    // Session A settles through its own ordinary path, once and not duplicated.
    require(fixture.waitForRecordCount(sessionIdA, recordAssistantResponse, 1, 30000),
            "session A settled its slow request");

    require(fixture.waitForRecordCount(sessionIdA, recordEvent, 1, 10000),
            "session A's outcome event was committed through the ordinary path");

    require(server.requestBodies().size() == 2,
            "exactly two inference requests were served: one per session");

    shutDown(fixture);
    cleanup(root);
}
// Request identities stay unique across recreation, including interrupted
// sessions: a fresh loop never reuses an identity the committed history
// already carries.
void checkRequestIdentityUniqueness()
{
    std::cout << "agent-loop-request-identity-uniqueness\n";

    const std::string root = scratchRoot("identity-uniqueness");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-3-identity";

    require(fixture.createSession(sessionId), "the session was created");

    // An interrupted prior process left committed records carrying its own
    // request identity.
    require(fixture.commitRecord(sessionId, "infer-" + sessionId + "-1:response",
                                 recordAssistantResponse, "assistant",
                                 "infer-" + sessionId + "-1", "", "prior response", "{}"),
            "the interrupted session's assistant response was committed");
    require(fixture.commitRecord(sessionId, "infer-" + sessionId + "-1:event",
                                 recordEvent, "", "infer-" + sessionId + "-1", "", "",
                                 "{\"succeeded\":true,\"finishReason\":\"stop\"}"),
            "the interrupted session's outcome event was committed");

    server.pushScript(finalTextScript("Unique identity after recreation."));

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the fresh loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Continue uniquely.", "fixture-intent", "fixture-model"),
            "a new direction was submitted to the recreated session");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 1 &&
                   fixture.deliveredCount(sessionId) >= 1 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the recreated loop progressed autonomously to waiting");

    require(fixture.waitForRecordCount(sessionId, recordEvent, 2, 10000),
            "the interrupted and the recreated settlements each committed");
    const std::vector<SessionRecord> events = fixture.recordsOf(sessionId, recordEvent);

    require(events.size() == 2, "the interrupted and the recreated settlements each committed once");

    const std::string prefix = "infer-" + sessionId + "-";

    bool interruptedFound = false;
    bool recreatedFound = false;

    for (const SessionRecord& event : events)
    {
        if (event.requestId == "infer-" + sessionId + "-1")
            interruptedFound = true;
        else if (identitySequence(event.requestId, prefix) > 1)
            recreatedFound = true;
    }

    require(interruptedFound && recreatedFound,
            "the interrupted identity and the recreated identity are distinct and both committed");

    require(fixture.submittedCount(sessionId) == 1,
            "the recreated request was queued exactly once; its identity was never reused");

    shutDown(fixture);
    cleanup(root);
}

// A new instruction submitted to an existing session initiates normal
// autonomous progression without repeated operator intervention.
void checkExistingSessionInstruction()
{
    std::cout << "agent-loop-existing-session-instruction\n";

    const std::string root = scratchRoot("existing-session");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(finalTextScript("First cycle complete."));
    server.pushScript(finalTextScript("Second cycle complete."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-3-existing";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("First instruction.", "fixture-intent", "fixture-model"),
            "the first direction was submitted");

    const bool firstDone = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 1 &&
                   fixture.deliveredCount(sessionId) >= 1 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(firstDone, "the first instruction progressed autonomously to waiting");

    require(loop->submitUserMessage("Second instruction.", "fixture-intent", "fixture-model"),
            "the second direction was submitted to the existing session");

    const bool secondDone = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.deliveredCount(sessionId) >= 2 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(secondDone, "the new instruction progressed autonomously without further intervention");

    require(fixture.submittedCount(sessionId) == 2 && fixture.deliveredCount(sessionId) == 2,
            "each instruction was queued and delivered exactly once");

    require(fixture.waitForRecordCount(sessionId, recordEvent, 2, 10000),
            "each instruction settlement committed its records");
    const std::vector<SessionRecord> events = fixture.recordsOf(sessionId, recordEvent);

    require(events.size() == 2, "each instruction settled exactly once");

    const std::string prefix = "infer-" + sessionId + "-";

    if (events.size() == 2)
        require(events.front().requestId != events.back().requestId &&
                identitySequence(events.front().requestId, prefix) > 0 &&
                identitySequence(events.back().requestId, prefix) > 0,
                "the successive request identities are unique");

    shutDown(fixture);
    cleanup(root);
}

// A complete autonomous multi-step tool cycle following recovery: the
// outstanding invocation is recovered and executed exactly once, and the
// cycle continues through the model-generated read and the final response
// without operator intervention.
void checkRecoveryCycle()
{
    std::cout << "agent-loop-recovery-cycle\n";

    const std::string root = scratchRoot("recovery-cycle");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-3-recovery-cycle";

    require(fixture.createSession(sessionId), "the session was created");

    // Phase one: an interrupted prior process left a complete tool invocation
    // with no committed result.
    const std::string invocationId = sessionId + ":tool:0";
    std::string fixtureMessage;
    const std::string payload = invocationFixturePayload(
        "call-recover", "file_write", "file.write",
        root + "/recovered-cycle.txt", "prior", fixtureMessage);

    if (payload.empty())
        std::cout << "  fixture construction failed: " << fixtureMessage << '\n';

    require(!payload.empty(), "the outstanding invocation fixture was constructed and validated");

    require(fixture.commitRecord(sessionId, invocationId, recordToolInvocation, "assistant",
                                 sessionId, "", "file_write", payload),
            "the outstanding invocation was committed");

    // Phase two: a fresh loop recovers the outstanding work autonomously and
    // continues a complete multi-step tool cycle without operator intervention.
    // The scripted read invocation is built through the engine's value
    // serializer, so the argument text is carried as the JSON string the
    // provider decodes; no hand-escaped quotation can corrupt the fixture.
    Value readArguments = Value::object();
    readArguments.setMember("path", Value::text(root + "/recovered-cycle.txt"));

    server.pushScript(toolCallFixtureScript("call-read-1", "file_read", readArguments.serialize()));
    server.pushScript(finalTextScript("Recovered multi-step cycle complete."));

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "a fresh agent loop was admitted over the durable session");

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the fresh loop completed its initial authoritative scan");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.deliveredCount(sessionId) >= 2 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting,
            "the recovered session completed its multi-step tool cycle and returned to waiting");

    require(std::filesystem::exists(root + "/recovered-cycle.txt"),
            "the recovered invocation was executed and produced its real side effect");
    require(fixture.readFileText(root + "/recovered-cycle.txt") == "prior",
            "the recovered execution carries its committed arguments exactly");

    require(fixture.countRecords(sessionId, recordToolInvocation) == 2,
            "the recovered invocation and the model-generated read were each committed once");
    require(fixture.countRecords(sessionId, recordToolResult) == 2,
            "both tool results were committed exactly once");

    require(fixture.waitForRecordCount(sessionId, recordAssistantResponse, 2, 10000),
            "both resolved inference outcomes were committed");
    require(fixture.countRecords(sessionId, recordAssistantResponse) == 2,
            "both resolved inference outcomes were committed");

    const std::vector<std::string> bodies = server.requestBodies();

    if (bodies.size() == 2)
    {
        const std::vector<Value> second = requestMessages(bodies[1]);

        require(hasAssistantToolCall(second, "call-read-1", "file_read"),
                "the post-recovery cycle carried the model-generated read invocation");
        require(hasToolResult(second, "call-read-1"),
                "the post-recovery cycle carried the read result with its call identity");
    }

    const std::vector<SessionRecord> events = fixture.recordsOf(sessionId, recordEvent);

    require(events.size() == 2, "each request settled exactly once");

    const std::string prefix = "infer-" + sessionId + "-";

    for (const SessionRecord& event : events)
        require(identitySequence(event.requestId, prefix) > 0,
                "every arranged request identity continues from the committed position");

    require(fixture.submittedCount(sessionId) == 2 && fixture.deliveredCount(sessionId) == 2,
            "no inference request was queued or delivered twice");

    shutDown(fixture);
    cleanup(root);
}


}
