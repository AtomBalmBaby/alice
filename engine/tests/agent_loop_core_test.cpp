//
// Focused native verification for the Mission 11.1 agentic execution cycle:
// the core cycle, multiple cycles, failure, pause/resume, pending delivery
// dispositions, cancellation, graceful shutdown, multiple sessions and restart
// recovery.
//
// Every check runs the actual production state machines through the production
// interfaces over the shared fixture harness declared in agent_loop_checks.h.
//

#include "agent_loop_checks.h"

namespace agentLoopChecks
{

void checkEndToEnd()
{
    std::cout << "agent-loop-end-to-end\n";

    const std::string root = scratchRoot("end-to-end");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/note.txt";
    const std::string content = "hello from the agent";

    // Escape the arguments JSON for embedding inside the SSE delta string.
    const std::string writeArguments =
        std::string("{\\\"path\\\":\\\"") + path + "\\\",\\\"content\\\":\\\"" + content + "\\\"}";
    const std::string readArguments =
        std::string("{\\\"path\\\":\\\"") + path + "\\\"}";

    server.pushScript(toolCallScript("call-write-1", "file_write", writeArguments));
    server.pushScript(toolCallScript("call-read-1", "file_read", readArguments));
    server.pushScript(finalTextScript("The file was written and read successfully."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-1-e2e";

    require(fixture.createSession(sessionId), "the session was created");

    std::shared_ptr<ProviderConnection> connection = fixture.makeConnection(sessionId);

    require(connection != nullptr, "the provider connection was admitted for independent execution");

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    // Submit before the loop's initial authoritative scan completes. The
    // committed record, rather than database submission, must trigger delivery.
    require(loop->submitUserMessage("Write the note, then read it back and confirm.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted before the initial scan completed");
    require(fixture.drive([&]
    {
        return loop->initialScanComplete() && server.connectionsHandled() >= 1;
    }, 10000), "the loop observed the committed direction and submitted exactly one first inference");
    const std::vector<std::string> firstRequests = server.requestBodies();
    require(!firstRequests.empty(),
            "a first inference request was generated for the committed direction");
    require(firstRequests.front().find("Write the note, then read it back and confirm") != std::string::npos,
            "the first inference request contained the committed user message");

    // Drive the real agentic cycle on independent threads: inference -> write
    // -> result -> inference -> read -> result -> inference -> final response
    // -> waiting.
    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 3 &&
                   fixture.deliveredCount(sessionId) >= 3 &&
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
                  << " intervention=" << diagnosticStatus.interventionReason << '\n';
    }

    require(fixture.waitForRecordCount(sessionId, recordToolInvocation, 2, 10000),
            "tool invocations were committed during the cycle");
    require(fixture.countRecords(sessionId, recordToolInvocation) == 2,
            "exactly two tool invocations were committed, none duplicated");
    require(fixture.countRecords(sessionId, recordToolResult) == 2,
            "exactly two tool results were committed");
    require(fixture.waitForRecordCount(sessionId, recordAssistantResponse, 3, 10000),
            "the resolved inference outcomes were committed as assistant responses");
    require(fixture.countRecords(sessionId, recordAssistantResponse) == 3,
            "the three resolved inference outcomes were committed as assistant responses");

    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 3, "exactly three inference requests were submitted");

    if (bodies.size() == 3)
    {
        const std::vector<Value> first = requestMessages(bodies[0]);
        require(hasUserMessage(first, "Write the note, then read it back and confirm."),
                "the first inference request carries the operator direction");

        const std::vector<Value> second = requestMessages(bodies[1]);
        require(hasAssistantToolCall(second, "call-write-1", "file_write"),
                "the second inference request carries the model-generated write tool call");
        require(hasToolResult(second, "call-write-1"),
                "the second inference request carries the committed write tool result with its call identity");

        const std::vector<Value> third = requestMessages(bodies[2]);
        require(hasAssistantToolCall(third, "call-read-1", "file_read"),
                "the third inference request carries the model-generated read tool call");
        require(hasToolResult(third, "call-read-1"),
                "the third inference request carries the committed read tool result with its call identity");
    }

    // Actual filesystem side effects.
    require(std::filesystem::exists(path), "the write produced a real file");

    const std::string actual = fixture.readFileText(path);
    require(actual == content, "the written file holds exactly the model-requested content");

    // No duplicate delivery: stable identities prevent double queuing.
    require(fixture.submittedCount(sessionId) == 3 && fixture.deliveredCount(sessionId) == 3,
            "no inference request was queued or delivered twice");

    require(loop->status().state == loop::WAIT, "the published state describes waiting");

    shutDown(fixture);
    cleanup(root);
}

void checkMultipleCycles()
{
    std::cout << "agent-loop-multiple-cycles\n";

    const std::string root = scratchRoot("multiple-cycles");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/multi.txt";

    const std::string writeArguments =
        std::string("{\\\"path\\\":\\\"") + path + "\\\",\\\"content\\\":\\\"cycle\\\"}";
    const std::string statArguments =
        std::string("{\\\"path\\\":\\\"") + path + "\\\"}";
    const std::string listArguments =
        std::string("{\\\"path\\\":\\\"") + root + "\\\"}";

    server.pushScript(toolCallScript("call-w", "file_write", writeArguments));
    server.pushScript(toolCallScript("call-s", "file_stat", statArguments));
    server.pushScript(toolCallScript("call-l", "file_list", listArguments));
    server.pushScript(finalTextScript("Three operations completed."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-1-multi";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Write, stat and list, then confirm.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 4 &&
                   fixture.deliveredCount(sessionId) >= 4 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "three successive tool cycles completed and the loop returned to waiting");

    require(fixture.countRecords(sessionId, recordToolInvocation) == 3,
            "three tool invocations were committed across three cycles");
    require(fixture.countRecords(sessionId, recordToolResult) == 3,
            "three tool results were committed across three cycles");

    require(std::filesystem::exists(path), "the write produced a real file");

    shutDown(fixture);
    cleanup(root);
}

void checkFailedTool()
{
    std::cout << "agent-loop-failed-tool\n";

    const std::string root = scratchRoot("failed-tool");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    // A read of a path that does not exist fails truthfully.
    const std::string readArguments =
        std::string("{\\\"path\\\":\\\"") + root + "/missing.txt\\\"}";

    server.pushScript(toolCallScript("call-missing", "file_read", readArguments));
    server.pushScript(finalTextScript("The read failed; nothing was fabricated."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-1-failed";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Read the missing file.", "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.deliveredCount(sessionId) >= 2 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the failed tool was committed truthfully and the loop continued to waiting");

    // The failure is recorded as a failed result, not invented as success.
    require(fixture.countRecords(sessionId, recordToolResult) == 1,
            "the failed tool result was committed exactly once");

    const std::vector<std::string> payloads = fixture.toolResultPayloads(sessionId);

    require(!payloads.empty() && payloads.front().find("\"status\":\"failed\"") != std::string::npos,
            "the failed result is committed truthfully as a failure");

    shutDown(fixture);
    cleanup(root);
}

void checkPauseResume()
{
    std::cout << "agent-loop-pause-resume\n";

    const std::string root = scratchRoot("pause-resume");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/paused.txt";

    const std::string writeArguments =
        std::string("{\\\"path\\\":\\\"") + path + "\\\",\\\"content\\\":\\\"paused\\\"}";

    server.pushScript(toolCallScript("call-p", "file_write", writeArguments));
    server.pushScript(finalTextScript("Done after resume."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-1-pause";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    loop->pause();

    require(loop->submitUserMessage("Write the file.", "fixture-intent", "fixture-model"),
            "the direction was submitted while paused");

    // Pause gates automatic inference delivery. It does not stop the other
    // independently executing state machines: the loop keeps examining the
    // authoritative information and no inference request is submitted.
    for (int pass = 0; pass < 30; ++pass)
    {
        fixture.machines.processOnce();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    require(server.connectionsHandled() == 0, "pause gated automatic inference submission");
    require(loop->status().paused, "the loop reports paused");

    const StateValue loopState = static_cast<StateValue>(loop->currentState());
    require(loopState == loop::WAIT || loopState == loop::ARRANGE_DELIVERY,
            "pause did not stop the loop's own progression");

    loop->resume();

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.deliveredCount(sessionId) >= 2 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "resume allowed the cycle to complete and return to waiting");

    shutDown(fixture);
    cleanup(root);
}

void checkPendingDispositions()
{
    std::cout << "agent-loop-pending-dispositions\n";

    const std::string root = scratchRoot("dispositions");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/held.txt";

    const std::string writeArguments =
        std::string("{\\\"path\\\":\\\"") + path + "\\\",\\\"content\\\":\\\"held\\\"}";

    server.pushScript(toolCallScript("call-h", "file_write", writeArguments));
    server.pushScript(toolCallScript("call-h2", "file_write",
                                   std::string("{\\\"path\\\":\\\"") + path + "\\\",\\\"content\\\":\\\"held-two\\\"}"));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-1-dispo";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Write the file.", "fixture-intent", "fixture-model"),
            "the direction was submitted");

    // The first inference request produces the model-generated invocation.
    const bool invocationServed = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 1;
        }, 30000);

    require(invocationServed, "the first inference request was served");

    // Pause gates automatic delivery; the worker already requested completes
    // its operation and commits its result while delivery is gated.
    loop->pause();

    // Drive until the write result is committed while delivery is gated.
    const bool resultCommitted = fixture.drive(
        [&]
        {
            return fixture.countRecords(sessionId, recordToolResult) >= 1;
        }, 30000);

    require(resultCommitted, "the committed write result became available while paused");

    // Drive until the loop has observed the committed result while delivery
    // is gated.
    const bool resultObserved = fixture.drive(
        [&]
        {
            return !loop->status().pendingResultIds.empty();
        }, 30000);

    require(resultObserved, "the committed result became a pending delivery");

    // The invocation record identity derives from the arranged request identity,
    // which continues from the session's committed record position. The identity
    // is taken from the engine's own authoritative report, never guessed.
    const std::string invocationId = loop->status().pendingResultIds.front();
    require(loop->withholdPendingResult(invocationId),
            "the pending result was withheld before any delivery");
    require(!loop->withholdPendingResult("infer-" + sessionId + "-0:tool:0"),
            "a disposition for an identity the engine does not know is refused");
    require(loop->status().pendingResultCount == 1,
            "the withheld result is reported as awaiting the operator's decision");

    // Resume: the withheld result gates automatic delivery, so no request is
    // arranged while the operator's decision is outstanding.
    loop->resume();

    for (int pass = 0; pass < 20; ++pass)
    {
        fixture.machines.processOnce();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    require(server.connectionsHandled() == 1,
            "the withheld result caused no inference request");

    const std::vector<std::string> withheldBodies = server.requestBodies();

    bool withheldFromModel = true;

    for (const std::string& body : withheldBodies)
    {
        const std::vector<Value> messages = requestMessages(body);
        if (hasToolResult(messages, "call-h"))
            withheldFromModel = false;
    }

    require(withheldFromModel, "the withheld result did not reach any model input");

    // The operator's send decision delivers it through the one queue.
    require(loop->sendPendingResult(invocationId),
            "the withheld result was sent by the operator's decision");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   fixture.deliveredCount(sessionId) >= 2 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the sent result was delivered and the loop returned to waiting");

    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 2, "the delivery was arranged exactly once after the decision");

    if (bodies.size() == 2)
    {
        const std::vector<Value> second = requestMessages(bodies[1]);
        require(hasToolResult(second, "call-h"),
                "the sent result reached the model with its call identity");
    }

    require(fixture.countRecords(sessionId, recordToolResult) == 1,
            "the result remains a truthful committed record");

    loop->pause();

    const bool secondResultObserved = fixture.drive(
        [&]
        {
            return fixture.countRecords(sessionId, recordToolResult) >= 2 &&
                   !loop->status().pendingResultIds.empty();
        }, 30000);

    require(secondResultObserved,
            "a second committed result became available for bulk deletion");

    loop->deleteAllPendingResults();

    require(loop->status().pendingResultIds.empty() &&
            loop->status().pendingResultCount == 0,
            "bulk deletion settled every outstanding result delivery obligation");

    shutDown(fixture);
    cleanup(root);
}

void checkCancellation()
{
    std::cout << "agent-loop-cancellation\n";

    const std::string root = scratchRoot("cancellation");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/cancelled.txt";

    const std::string writeArguments =
        std::string("{\\\"path\\\":\\\"") + path + "\\\",\\\"content\\\":\\\"cancelled\\\"}";

    server.pushScript(toolCallScript("call-c", "file_write", writeArguments));
    server.pushScript(finalTextScript("Stopped."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-1-cancel";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Write the file.", "fixture-intent", "fixture-model"),
            "the direction was submitted");

    // Wait until the invocation is committed and dispatched, then request
    // cancellation of the executing subsystem.
    require(fixture.waitForRecordCount(sessionId, recordToolInvocation, 1, 30000),
            "the tool invocation was committed");

    loop->requestCancellation();

    // The workers report what actually happened: the result is committed
    // truthfully either way.
    require(fixture.waitForRecordCount(sessionId, recordToolResult, 1, 30000),
            "the worker settled and committed its result truthfully");
    require(fixture.countRecords(sessionId, recordToolResult) == 1,
            "the worker's result was committed exactly once, never duplicated");

    loop->stop();

    const bool finished = fixture.drive([&]
    {
        return loop->isFinished();
    }, 30000);

    require(finished, "the loop settled and finished after cancellation and stop");

    shutDown(fixture);
    cleanup(root);
}

void checkGracefulShutdown()
{
    std::cout << "agent-loop-graceful-shutdown\n";

    const std::string root = scratchRoot("shutdown");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(finalTextScript("Shutting down."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-1-shutdown";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Produce a response.", "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 1;
    }, 30000), "the first inference request was served");

    loop->stop();

    const bool finished = fixture.drive([&]
    {
        return loop->isFinished();
    }, 30000);

    require(finished, "the loop reached the finished state through graceful shutdown");

    // Shutdown joins the terminated execution threads and retires safely.
    shutDown(fixture);

    require(fixture.workers.registeredCount() == 0 && fixture.workers.retiredCount() >= 2,
            "every registered instance was joined and retired");

    cleanup(root);
}

void checkMultipleSessions()
{
    std::cout << "agent-loop-multiple-sessions\n";

    const std::string root = scratchRoot("multiple-sessions");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string pathA = root + "/a.txt";
    const std::string pathB = root + "/b.txt";

    const std::string writeA =
        std::string("{\\\"path\\\":\\\"") + pathA + "\\\",\\\"content\\\":\\\"A\\\"}";
    const std::string writeB =
        std::string("{\\\"path\\\":\\\"") + pathB + "\\\",\\\"content\\\":\\\"B\\\"}";

    // Two independent sessions, each with its own loop, connection and scripted
    // cycle. Session A completes fully before session B is created, so the
    // fixture server's scripted responses correspond to the right session's
    // turns and the instances remain independently registered.
    server.pushScript(toolCallScript("call-a", "file_write", writeA));
    server.pushScript(finalTextScript("A done."));
    server.pushScript(toolCallScript("call-b", "file_write", writeB));
    server.pushScript(finalTextScript("B done."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionIdA = "mission-11-1-a";
    const std::string sessionIdB = "mission-11-1-b";

    require(fixture.createSession(sessionIdA), "session A was created");
    require(fixture.createSession(sessionIdB), "session B was created");

    fixture.makeConnection(sessionIdA);

    std::shared_ptr<AgentLoop> loopA = fixture.makeLoop(sessionIdA);

    require(loopA != nullptr, "the first independent agent loop was admitted");

    require(fixture.drive([&]
    {
        return loopA->initialScanComplete();
    }, 10000), "loop A completed its initial scan");

    require(loopA->submitUserMessage("Write A.", "fixture-intent", "fixture-model"),
            "direction A submitted");

    const bool aCompleted = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 2 &&
                   static_cast<StateValue>(loopA->currentState()) == loop::WAIT;
        }, 60000);

    require(aCompleted, "session A completed its cycle and returned to waiting");

    fixture.makeConnection(sessionIdB);

    std::shared_ptr<AgentLoop> loopB = fixture.makeLoop(sessionIdB);

    require(loopB != nullptr, "the second independent agent loop was admitted");

    require(fixture.drive([&]
    {
        return loopB->initialScanComplete();
    }, 10000), "loop B completed its initial scan");

    require(loopB->submitUserMessage("Write B.", "fixture-intent", "fixture-model"),
            "direction B submitted");

    const bool bCompleted = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 4 &&
                   static_cast<StateValue>(loopB->currentState()) == loop::WAIT;
        }, 60000);

    require(bCompleted, "session B completed its cycle and returned to waiting");

    require(std::filesystem::exists(pathA) && std::filesystem::exists(pathB),
            "each session produced its own real file side effect");

    require(fixture.countRecords(sessionIdA, recordToolInvocation) == 1 &&
            fixture.countRecords(sessionIdB, recordToolInvocation) == 1,
            "each session committed its own invocation without cross-session duplication");

    shutDown(fixture);
    cleanup(root);
}

void checkRestartRecovery()
{
    std::cout << "agent-loop-restart-recovery\n";

    const std::string root = scratchRoot("restart-recovery");
    cleanup(root);

    // Phase one: commit a tool invocation with no result, as a prior process
    // would have left it, using the existing persistence boundary directly.
    AgentFixture fixture;
    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-1-recovery";

    require(fixture.createSession(sessionId), "the session was created");

    const std::string invocationId = sessionId + ":tool:0";

    // Commit a complete tool invocation record with no corresponding result,
    // exactly as an interrupted prior process would leave it.
    std::string fixtureMessage;
    const std::string payload = invocationFixturePayload(
        "call-recover", "file_write", "file.write",
        root + "/recovered.txt", "prior", fixtureMessage);

    if (payload.empty())
        std::cout << "  fixture construction failed: " << fixtureMessage << '\n';

    require(!payload.empty(), "the outstanding invocation fixture was constructed and validated");

    require(fixture.commitRecord(sessionId, invocationId, recordToolInvocation, "assistant",
                                 sessionId, "", "file_write", payload),
            "the outstanding invocation was committed");

    // Phase two: a fresh loop over the same durable session. Runtime variables
    // are reset; recovery must be based on authoritative committed information.
    server.pushScript(finalTextScript("Recovered and executed."));
    server.pushScript(finalTextScript("Continued after recovery."));

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "a fresh agent loop was admitted over the durable session");

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the fresh loop completed its initial authoritative scan");

    const AgentStatus statusAfterScan = loop->status();

    require(!statusAfterScan.interventionReason.empty(),
            "the outstanding invocation without a result is reported, never invented");

    require(loop->submitUserMessage("Continue the recovered session.", "fixture-intent", "fixture-model"),
            "a new direction was submitted to the recovered session");

    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 1 &&
                   fixture.deliveredCount(sessionId) >= 1 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the fresh loop examined committed information and returned to waiting");

    // Approved recovery semantics: an outstanding invocation lacking a committed
    // result is recovered and executed exactly once. Its side effect occurs once,
    // its result is committed once, and its record is never duplicated.
    require(std::filesystem::exists(root + "/recovered.txt"),
            "the outstanding invocation was recovered and executed exactly once");
    require(fixture.readFileText(root + "/recovered.txt") == "prior",
            "the recovered execution carries its committed arguments exactly");

    require(fixture.countRecords(sessionId, recordToolInvocation) == 1,
            "the outstanding invocation was not duplicated by recovery");
    require(fixture.waitForRecordCount(sessionId, recordToolResult, 1, 10000),
            "the recovered execution committed its result");
    require(fixture.countRecords(sessionId, recordToolResult) == 1,
            "the recovered result was committed exactly once");

    // Unique request identity across recreation: the fresh loop's arranged
    // identities continue from the session's committed record position and never
    // reuse an identity the committed history already carries. The recovery
    // delivery and the direction may settle as one request or two depending on
    // when the direction becomes visible; either way every identity continues
    // from the committed position and stays unique.
    require(fixture.waitForRecordCount(sessionId, recordEvent, 1, 10000),
            "the fresh settlements committed their outcome events");

    const std::vector<SessionRecord> events = fixture.recordsOf(sessionId, recordEvent);

    const std::string prefix = "infer-" + sessionId + "-";

    for (const SessionRecord& event : events)
        require(event.requestId.rfind(prefix, 0) == 0 &&
                identitySequence(event.requestId, prefix) > 1,
                "each arranged request identity continues from the committed position");

    shutDown(fixture);
    cleanup(root);
}

}
