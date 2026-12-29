//
// Native agent-loop verification: cycle and lifecycle responsibility group
// (Mission 11 source decomposition). Extracted unchanged from the consolidated
// agent-loop verification file: every check that drives one autonomous agentic
// cycle through its lifecycle — end-to-end, multiple cycles, failed tool,
// pause/resume, pending dispositions, cancellation, graceful shutdown,
// multiple sessions, restart recovery, settled-results history, incomplete
// tool calls, failed requests, the slow-provider gate, multiple invocations,
// pause/failed preservation, supervisory delivery, independent concurrent
// sessions, request-identity uniqueness, existing-session instruction and the
// recovery cycle. Every check runs the actual production state machines through
// the production interfaces over the shared fixture infrastructure. No check is
// weakened, simplified or replaced by a mock.
//

#include "support/agent_loop_fixture.h"
#include "support/agent_loop_check_support.h"

namespace agent_loop_cycle_checks
{

using namespace alice::engine::testsupport;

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


// ---------------------------------------------------------------------------
// Mission 11.6 focused verification: ordinary conversations obtain their
// actual inference context from the context manager.
// ---------------------------------------------------------------------------

void checkContextAuthority()
{
    std::cout << "agent-loop-context-authority\n";

    const std::string root = scratchRoot("context-authority");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(finalTextScript("Plan acknowledged."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-6-authority";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Plan the work.", "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    require(fixture.drive([&]
    {
        return loop->initialScanComplete() && server.connectionsHandled() >= 1;
    }, 15000), "the first inference was arranged and served");

    // The active context is established automatically by the context manager
    // for the newly created session, and the delivered request carries its
    // immutable revision.
    const std::shared_ptr<ContextManager> manager = fixture.contextManager;

    require(manager != nullptr, "the context manager is established with the fixture");

    const std::shared_ptr<InferenceContext> active = manager->activeContext(sessionId);

    require(active != nullptr && active->revision() > 0,
            "the active context was established automatically with a revision");

    const AgentStatus status = loop->status();

    require(status.lastDeliveredContextRevision == (active != nullptr ? active->revision() : -1),
            "the delivered request carries the active context's immutable revision");

    // The delivered request's messages are the context manager's projection.
    const std::vector<std::string> bodies = server.requestBodies();

    require(!bodies.empty(), "a first inference request was generated");

    if (!bodies.empty() && active != nullptr)
    {
        const std::vector<Value> first = requestMessages(bodies.front());

        require(hasUserMessage(first, "Plan the work."),
                "the first inference request carries the committed direction from the context");

        const std::vector<inference::CanonicalMessage> canonical = active->canonicalMessages();

        require(!canonical.empty(),
                "the active context projects canonical messages for the request");
    }

    // Context activity never rewrites authoritative history: the committed
    // direction remains exactly as it was committed.
    const std::vector<SessionRecord> userRecords =
        fixture.recordsOf(sessionId, recordUserMessage);

    bool directionRemains = false;

    for (const SessionRecord& record : userRecords)
        if (record.id.rfind("operator-", 0) == 0 && record.content == "Plan the work.")
            directionRemains = true;

    require(directionRemains,
            "the committed direction remains exactly as committed; context activity never rewrites WAS");


    // Incremental growth: the second direction is committed, the active
    // context is reconciled incrementally beyond its covered sequence, and the
    // subsequent request carries a newer immutable revision with both
    // directions. The entire context is not reconstructed and WAS is untouched.
    server.pushScript(finalTextScript("Second plan acknowledged."));

    require(loop->submitUserMessage("Second direction.", "fixture-intent", "fixture-model"),
            "the second operator direction was submitted");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 2;
    }, 20000), "the second inference was arranged and served");

    const std::vector<std::string> allBodies = server.requestBodies();

    require(allBodies.size() == 2,
            "exactly two inference requests were generated (observed " +
            std::to_string(allBodies.size()) + ")");

    if (allBodies.size() == 2)
    {
        const std::vector<Value> second = requestMessages(allBodies[1]);

        require(hasUserMessage(second, "Plan the work."),
                "the second request retains the earlier committed direction: stable ordering preserves the prefix");
        require(hasUserMessage(second, "Second direction."),
                "the second request carries the newly committed direction");
    }

    const std::shared_ptr<InferenceContext> grown = manager->activeContext(sessionId);

    require(grown != nullptr && grown->revision() > (active != nullptr ? active->revision() : 0),
            "incremental reconciliation carries a newer immutable revision");
    require(grown != nullptr && grown->coveredSeq() > 0,
            "the active context's covered sequence advanced incrementally");

    const AgentStatus laterStatus = loop->status();

    require(laterStatus.lastDeliveredContextRevision == (grown != nullptr ? grown->revision() : -1),
            "the subsequent request used the reconciled context revision");

    const std::vector<SessionRecord> laterUserRecords =
        fixture.recordsOf(sessionId, recordUserMessage);

    std::size_t directionCount = 0;

    for (const SessionRecord& record : laterUserRecords)
        if (record.content == "Plan the work." || record.content == "Second direction.")
            ++directionCount;

    require(directionCount >= 2,
            "incremental context growth did not rewrite authoritative history");
    // Truthful accounting: capacity absence is reported as absence, estimates
    // are labelled estimates, and categories carry token and record counts.
    const ContextAccounting accounting = manager->accounting(sessionId, false);

    require(accounting.countingIsEstimate,
            "token accounting is identified as estimated");
    require(!accounting.capacityEstablished,
            "an unestablished provider/model capacity is reported as absence, never fabricated");
    require(accounting.contextTokens > 0,
            "the occupied projection tokens are accounted");
    require(!accounting.categories.empty(),
            "per-category token and record counts are published");

    shutDown(fixture);
    cleanup(root);
}
// Physical model capacity is established and communicated as its own quantity,
// distinct from the occupied tokens and from the effective admission budget.
void checkCapacityCommunication()
{
    std::cout << "agent-loop-capacity-communication\n";

    const std::string root = scratchRoot("capacity-communication");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    server.pushScript(finalTextScript("Capacity acknowledged."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-6-capacity";

    require(fixture.createSession(sessionId), "the session was created");

    const std::shared_ptr<ContextManager> manager = fixture.contextManager;

    require(manager != nullptr, "the context manager is established with the fixture");

    // A discovered model's reported context limit is established through the
    // existing discovery mechanism, keyed by the model identity.
    manager->establishModelCapacity("fixture-model", 32768);

    const ContextBudget budget = manager->budgetFor(sessionId, "fixture-model");

    require(budget.capacityTokens.has_value() && *budget.capacityTokens == 32768,
            "the discovered model capacity is resolved for the session's model");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Check the capacity.", "fixture-intent", "fixture-model"),
            "the operator direction was submitted with its model");

    require(fixture.drive([&]
    {
        return loop->initialScanComplete() && server.connectionsHandled() >= 1;
    }, 15000), "the first inference was arranged and served");

    const ContextAccounting accounting = manager->accounting(sessionId, false);

    require(accounting.capacityEstablished,
            "the established physical capacity is reported as established");
    require(accounting.capacityTokens == 32768,
            "the physical context capacity is communicated as reported");
    require(accounting.occupiedTokens > 0,
            "the occupied tokens are accounted as their own quantity");
    require(accounting.effectiveAdmissionTokens > 0 &&
            accounting.effectiveAdmissionTokens <= accounting.capacityTokens,
            "the effective admission budget is reported and never exceeds the capacity");
    require(accounting.effectiveAdmissionTokens != accounting.occupiedTokens,
            "the admission budget is not conflated with the occupied tokens");
    require(accounting.capacityTokens != accounting.occupiedTokens,
            "the physical capacity is not conflated with the occupied tokens");

    // The established capacity survives into the projection's own budget, so the
    // context is built against the provider's actual limit rather than against
    // consumed tokens plus headroom.
    const std::shared_ptr<InferenceContext> active = manager->activeContext(sessionId);

    require(active != nullptr && active->budget().capacityTokens.has_value() &&
            *active->budget().capacityTokens == 32768,
            "the constructed context carries the established physical capacity");

    shutDown(fixture);
    cleanup(root);
}


// Every accepted user instruction must be committed exactly once and appear in
// WAS. A recreated loop instance — an engine restart or a session recovery —
// resets its runtime identity counters, so it must never re-emit an operator
// record identity the authoritative history already carries: commit-once would
// then suppress the instruction as a duplicate and it would never reach WAS,
// leaving no sequence-number gap to reveal it.
void checkInstructionCommitOnceAcrossRecreation()
{
    std::cout << "agent-loop-instruction-commit-once\n";

    const std::string root = scratchRoot("instruction-commit-once");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-6-instruction";

    require(fixture.createSession(sessionId), "the session was created");

    std::shared_ptr<AgentLoop> first = fixture.makeLoop(sessionId);

    require(first != nullptr, "the first agent loop was admitted");

    require(fixture.drive([&]
    {
        return first->initialScanComplete();
    }, 10000),
            "the first loop completed its initial authoritative scan");

    std::string failureMessage;

    require(first->submitUserMessage("First instruction.", "fixture-intent", "fixture-model",
                                     failureMessage),
            "the first direction was accepted: " + failureMessage);

    require(fixture.waitForRecordCount(sessionId, recordUserMessage, 1, 10000),
            "the first direction was committed exactly once");

    // Phase two: the loop instance is recreated over the same durable session.
    // Its runtime identity counters are reset, exactly as an engine restart or a
    // session recovery leaves them. The instruction submitted afterwards must
    // still be committed, never suppressed as a duplicate of an identity the
    // history already carries.
    std::shared_ptr<AgentLoop> recreated = fixture.makeLoop(sessionId);

    require(recreated != nullptr, "a recreated agent loop was admitted over the durable session");

    require(fixture.drive([&]
    {
        return recreated->initialScanComplete();
    }, 10000),
            "the recreated loop completed its initial authoritative scan");

    failureMessage.clear();

    require(recreated->submitUserMessage("Second instruction after recreation.",
                                         "fixture-intent", "fixture-model", failureMessage),
            "the direction submitted after recreation was accepted: " + failureMessage);

    require(fixture.waitForRecordCount(sessionId, recordUserMessage, 2, 10000),
            "the direction submitted after recreation was committed, never dropped silently");

    const std::vector<SessionRecord> instructions =
        fixture.recordsOf(sessionId, recordUserMessage);

    require(instructions.size() == 2,
            "every accepted user instruction is committed exactly once and appears in WAS");

    if (instructions.size() == 2)
    {
        require(instructions.front().id != instructions.back().id,
                "the recreated loop never re-emits an operator record identity the history carries");

        require(instructions.front().content == "First instruction." &&
                instructions.back().content == "Second instruction after recreation.",
                "both instructions are present in WAS with their own committed content");

        // Context optimization, projection promotion and session recovery never
        // remove historical user instructions.
        require(instructions.front().originAtMs > 0 && instructions.back().originAtMs > 0,
                "each instruction carries its own originating acceptance timestamp");
    }

    shutDown(fixture);
    cleanup(root);
}

}

void checkEndToEnd() { agent_loop_cycle_checks::checkEndToEnd(); }
void checkMultipleCycles() { agent_loop_cycle_checks::checkMultipleCycles(); }
void checkFailedTool() { agent_loop_cycle_checks::checkFailedTool(); }
void checkPauseResume() { agent_loop_cycle_checks::checkPauseResume(); }
void checkPendingDispositions() { agent_loop_cycle_checks::checkPendingDispositions(); }
void checkCancellation() { agent_loop_cycle_checks::checkCancellation(); }
void checkGracefulShutdown() { agent_loop_cycle_checks::checkGracefulShutdown(); }
void checkMultipleSessions() { agent_loop_cycle_checks::checkMultipleSessions(); }
void checkRestartRecovery() { agent_loop_cycle_checks::checkRestartRecovery(); }
void checkSettledResultsAreHistory() { agent_loop_cycle_checks::checkSettledResultsAreHistory(); }
void checkIncompleteToolCall() { agent_loop_cycle_checks::checkIncompleteToolCall(); }
void checkFailedRequest() { agent_loop_cycle_checks::checkFailedRequest(); }
void checkSlowProviderSingleRequestGate() { agent_loop_cycle_checks::checkSlowProviderSingleRequestGate(); }
void checkMultipleInvocationsSettleBeforeNextRequest() { agent_loop_cycle_checks::checkMultipleInvocationsSettleBeforeNextRequest(); }
void checkPausePreservesOutstandingInformation() { agent_loop_cycle_checks::checkPausePreservesOutstandingInformation(); }
void checkFailedRequestPreservesOutstandingInformation() { agent_loop_cycle_checks::checkFailedRequestPreservesOutstandingInformation(); }
void checkSupervisoryInstructionReachesNextRequest() { agent_loop_cycle_checks::checkSupervisoryInstructionReachesNextRequest(); }
void checkIndependentSessionsConcurrentProgress() { agent_loop_cycle_checks::checkIndependentSessionsConcurrentProgress(); }
void checkRequestIdentityUniqueness() { agent_loop_cycle_checks::checkRequestIdentityUniqueness(); }
void checkExistingSessionInstruction() { agent_loop_cycle_checks::checkExistingSessionInstruction(); }
void checkRecoveryCycle() { agent_loop_cycle_checks::checkRecoveryCycle(); }
void checkContextAuthority() { agent_loop_cycle_checks::checkContextAuthority(); }
void checkCapacityCommunication() { agent_loop_cycle_checks::checkCapacityCommunication(); }
void checkInstructionCommitOnceAcrossRecreation() { agent_loop_cycle_checks::checkInstructionCommitOnceAcrossRecreation(); }


