//
// Recovery pagination settlement, durable withholding across recreation, the
// failed-reconstruction delivery block, the excluded-result delivery block and
// the protected-context recovery of a pending delivery obligation.
//
// Every check runs the actual production state machines through the production
// interfaces over the shared fixture harness declared in agent_loop_checks.h.
//

#include "agent_loop_checks.h"

namespace agentLoopChecks
{

void checkRecoveryPaginationDoesNotRedispatch()
{
    std::cout << "agent-loop-recovery-pagination-settlement\n";

    const std::string root = scratchRoot("recovery-pagination");
    cleanup(root);
    FixtureHttpServer server;
    std::string message;
    require(server.start(message), "the fixture server started");
    if (!server.start(message))
        return;

    AgentFixture fixture;
    require(fixture.assemble(server, root), "the fixture engine assembled");
    const std::string sessionId = "mission-11-recovery-pages";
    require(fixture.createSession(sessionId), "the session was created");

    for (int index = 1; index <= 255; ++index)
        require(fixture.commitRecord(
                    sessionId, "filler-" + std::to_string(index), recordEvidence,
                    "engine", "", "", "historical internal evidence", "{}"),
                "the historical filler record was committed");

    const std::string invocationId = "prior-request:tool:0";
    require(fixture.commitRecord(
                sessionId, invocationId, recordToolInvocation, "assistant",
                "prior-request", "", "file_read",
                "{\"index\":0,\"callId\":\"call-paged\",\"functionName\":\"file_read\","
                "\"operation\":\"file.read\",\"operationResolved\":true,\"receiver\":\"\","
                "\"arguments\":{\"path\":\"never-redispatch.txt\"},"
                "\"argumentsParsed\":true,\"complete\":true,\"problem\":\"\"}"),
            "the invocation at the fetch-page boundary was committed");
    require(fixture.commitRecord(
                sessionId, invocationId + ":result", recordToolResult, "tool",
                "prior-request", invocationId, "already settled", "{\"status\":\"succeeded\"}"),
            "the result on the next fetch page was committed");

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);
    loop->pause();
    require(fixture.drive([&] { return loop->initialScanComplete(); }, 30000),
            "the complete paged recovery scan finished");

    require(fixture.fileReadCapability->invocationCount() == 0,
            "a settled invocation was not redispatched from an adjacent page");
    require(loop->status().pendingInvocationIds.empty(),
            "recovery reports no unsettled invocation");
    require(loop->status().interventionReason.empty(),
            "recovery does not retain a page-local false outstanding diagnostic");

    shutDown(fixture);
    cleanup(root);
}

void checkDurableWithholdingAcrossRecreation()
{
    std::cout << "agent-loop-durable-withholding\n";

    const std::string root = scratchRoot("durable-withholding");
    cleanup(root);
    FixtureHttpServer server;
    std::string message;
    require(server.start(message), "the fixture server started");
    if (!server.start(message))
        return;

    AgentFixture fixture;
    require(fixture.assemble(server, root), "the fixture engine assembled");
    const std::string sessionId = "mission-11-durable-withholding";
    require(fixture.createSession(sessionId), "the session was created");

    const std::string invocationId = "existing-request:tool:0";
    require(fixture.commitRecord(
                sessionId, invocationId, recordToolInvocation, "assistant",
                "existing-request", "", "file_read",
                "{\"index\":0,\"callId\":\"call-held\",\"functionName\":\"file_read\","
                "\"operation\":\"file.read\",\"operationResolved\":true,\"receiver\":\"\","
                "\"arguments\":{\"path\":\"held.txt\"},\"argumentsParsed\":true,"
                "\"complete\":true,\"problem\":\"\"}"),
            "the historical invocation was committed");
    require(fixture.commitRecord(
                sessionId, invocationId + ":result", recordToolResult, "tool",
                "existing-request", invocationId, "held result", "{\"status\":\"succeeded\"}"),
            "the historical result was committed");

    std::shared_ptr<AgentLoop> first = fixture.makeLoop(sessionId);
    first->pause();
    require(fixture.drive([&] {
                return first->initialScanComplete() &&
                       first->status().deliveryDispositionsLoaded;
            }, 10000),
            "the first loop completed authoritative recovery");
    require(first->withholdPendingResult(invocationId),
            "the operator withheld the committed result");
    require(fixture.drive([&] {
                const AgentStatus status = first->status();
                return status.deliveryDispositionsPersisted &&
                       status.deliveryDispositionPersistenceError.empty();
            }, 10000),
            "the withholding decision was durably committed");

    first->stop();
    require(fixture.drive([&] {
                return first->currentState() == system::FINISHED;
            }, 10000), "the first loop retired");

    std::shared_ptr<AgentLoop> recreated = fixture.makeLoop(sessionId);
    recreated->pause();
    require(fixture.drive([&] {
                const AgentStatus status = recreated->status();
                return recreated->initialScanComplete() &&
                       status.deliveryDispositionsLoaded &&
                       status.pendingResultCount == 1;
            }, 10000),
            "the recreated loop restored the explicit withholding decision");
    require(fixture.deliveredCount(sessionId) == 0,
            "auto-continue recovery did not override withholding");

    shutDown(fixture);
    cleanup(root);
}

void checkFailedReconstructionIsActionableAndNotRepeated()
{
    std::cout << "agent-loop-failed-reconstruction-block\n";

    const std::string root = scratchRoot("failed-reconstruction");
    cleanup(root);
    FixtureHttpServer server;
    std::string message;
    require(server.start(message), "the fixture server started");
    if (!server.start(message))
        return;

    AgentFixture fixture;
    require(fixture.assemble(server, root), "the fixture engine assembled");
    const std::string sessionId = "mission-11-reconstruction-failure";
    require(fixture.createSession(sessionId), "the session was created");

    fixture.contextManager->establishCapacity(sessionId, 10000);
    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);
    require(fixture.drive([&] { return loop->initialScanComplete(); }, 10000),
            "the loop completed the empty initial scan");

    require(loop->submitUserMessage(std::string(30000, 'x'),
                                    "fixture-intent", "fixture-model"),
            "the oversized essential direction was committed");

    require(fixture.drive([&] {
                return !loop->status().blockingReason.empty();
            }, 30000),
            "the failed reconstruction was exposed as a delivery block");

    const std::size_t constructions = fixture.contextManager->constructionCount();
    for (int pass = 0; pass < 100; ++pass)
    {
        fixture.machines.processOnce();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    const AgentStatus status = loop->status();
    require(constructions == 1 &&
            fixture.contextManager->constructionCount() == constructions,
            "the identical failed reconstruction was not repeatedly attempted");
    require(status.blockingReason.find("cannot be reconstructed") != std::string::npos,
            "the Agent status states the exact blocking condition");
    require(!status.blockingContextFailure.empty(),
            "the Agent status carries the context construction failure");
    require(fixture.submittedCount(sessionId) == 0,
            "no ineligible inference request was submitted");

    const std::optional<SessionNow> now = fixture.nowTracker.snapshot(sessionId);
    bool deliveryBlockPublished = false;
    if (now.has_value())
        for (const NowIntervention& intervention : now->interventions)
            if (intervention.kind == "delivery-blocked")
                deliveryBlockPublished = true;
    require(deliveryBlockPublished,
            "the exact delivery block is published through NOW");

    shutDown(fixture);
    cleanup(root);
}

void checkExcludedPendingResultNeverSubmitsInference()
{
    std::cout << "agent-loop-excluded-result-blocks-delivery\n";

    const std::string root = scratchRoot("excluded-result");
    cleanup(root);
    FixtureHttpServer server;
    std::string message;
    require(server.start(message), "the fixture server started");
    if (!server.start(message))
        return;

    AgentFixture fixture;
    require(fixture.assemble(server, root), "the fixture engine assembled");
    const std::string sessionId = "mission-11-excluded-result";
    require(fixture.createSession(sessionId), "the session was created");

    require(fixture.commitRecord(
                sessionId, "old-invocation", recordToolInvocation, "assistant",
                "old-request", "", "file_read",
                "{\"index\":0,\"callId\":\"call-old\",\"functionName\":\"file_read\","
                "\"operation\":\"file.read\",\"operationResolved\":true,\"receiver\":\"\","
                "\"arguments\":{\"path\":\"old.txt\"},\"argumentsParsed\":true,"
                "\"complete\":true,\"problem\":\"\"}"),
            "the old invocation was committed");
    require(fixture.commitRecord(
                sessionId, "old-result", recordToolResult, "tool", "old-request",
                "old-invocation", std::string(20000, 'r'),
                "{\"status\":\"succeeded\"}"),
            "the large old result was committed");

    for (int index = 0; index < 20; ++index)
        require(fixture.commitRecord(
                    sessionId, "recent-" + std::to_string(index),
                    recordAssistantResponse, "assistant", "", "", "recent response", "{}"),
                "recent ordinary context was committed");

    fixture.contextManager->establishCapacity(sessionId, 10000);
    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);
    require(fixture.drive([&] {
                return !loop->status().blockingReason.empty();
            }, 30000),
            "the omitted eligible result produced an actionable block");

    const AgentStatus status = loop->status();
    require(fixture.submittedCount(sessionId) == 0,
            "no request was submitted without the eligible tool result");
    require(status.blockingReason.find("cannot be reconstructed") != std::string::npos,
            "the block names the invalid delivery context condition");
    require(std::find(status.blockedDeliveryIds.begin(),
                      status.blockedDeliveryIds.end(),
                      "old-invocation") != status.blockedDeliveryIds.end(),
            "the exact omitted delivery identity is reported");

    shutDown(fixture);
    cleanup(root);
}

void checkProtectedCandidateRecoversPendingDelivery()
{
    std::cout << "agent-loop-protected-context-recovers-delivery\n";

    const std::string root = scratchRoot("protected-context");
    cleanup(root);
    FixtureHttpServer server;
    std::string message;
    require(server.start(message), "the fixture server started");
    if (!server.start(message))
        return;

    server.pushScript(finalTextScript("Recovered the pending result."));

    AgentFixture fixture;
    require(fixture.assemble(server, root), "the fixture engine assembled");
    const std::string sessionId = "mission-11-protected-context";
    require(fixture.createSession(sessionId), "the session was created");

    require(fixture.commitRecord(
                sessionId, "pending-invocation", recordToolInvocation, "assistant",
                "pending-request", "", "file_read",
                "{\"index\":0,\"callId\":\"call-pending\",\"functionName\":\"file_read\","
                "\"operation\":\"file.read\",\"operationResolved\":true,\"receiver\":\"\","
                "\"arguments\":{\"path\":\"pending.txt\"},\"argumentsParsed\":true,"
                "\"complete\":true,\"problem\":\"\"}"),
            "the pending delivery invocation was committed");
    require(fixture.commitRecord(
                sessionId, "pending-result", recordToolResult, "tool", "pending-request",
                "pending-invocation", std::string(5000, 'r'),
                "{\"status\":\"succeeded\"}"),
            "the pending delivery result was committed");

    for (int index = 0; index < 100; ++index)
        require(fixture.commitRecord(
                    sessionId, "ordinary-" + std::to_string(index),
                    recordAssistantResponse, "assistant", "", "",
                    std::string(200, static_cast<char>('a' + (index % 20))), "{}"),
                "ordinary historical context was committed");

    fixture.contextManager->establishCapacity(sessionId, 10000);
    require(fixture.contextManager->requestConstruction(
                sessionId, fixture.contextManager->budgetFor(sessionId, ""),
                true, nullptr, ""),
            "the unprotected active projection was requested");
    require(fixture.drive([&] {
                return fixture.contextManager->activeContext(sessionId) != nullptr &&
                       !fixture.contextManager->constructionPending(sessionId);
            }, 30000),
            "the unprotected active projection was constructed");

    fixture.makeConnection(sessionId);
    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);
    const bool delivered = fixture.drive([&] {
                return server.connectionsHandled() >= 1 &&
                       fixture.deliveredCount(sessionId) >= 1 &&
                       !server.requestBodies().empty();
            }, 60000);

    // A failed prerequisite is reported as a meaningful diagnostic rather than as
    // undefined behaviour: the actual delivery state is stated before the
    // requirement is evaluated, and the request-body inspection is guarded so an
    // unarranged request never reaches an unguarded container access.
    if (!delivered)
    {
        const AgentStatus status = loop->status();

        std::cout << "  no provider-bound request was arranged:"
                  << " blockingReason=" << (status.blockingReason.empty() ? "<none>" : status.blockingReason)
                  << "; contextFailure=" << (status.blockingContextFailure.empty() ? "<none>" : status.blockingContextFailure)
                  << "; observedSeq=" << status.observedSeq
                  << "; coveredSeq=" << status.coveredSeq
                  << "; activeRevision=" << status.activeContextRevision
                  << "; outstandingRequest=" << (status.outstandingRequestId.empty() ? "<none>" : status.outstandingRequestId)
                  << "; constructions=" << fixture.contextManager->constructionCount();
        std::cout << std::endl;
    }

    require(delivered, "the protected candidate delivered the previously excluded result");
    require(!server.requestBodies().empty(), "the recovered request body exists");

    if (!server.requestBodies().empty())
    {
        const std::vector<Value> messages = requestMessages(server.requestBodies().front());
        require(hasToolResult(messages, "call-pending"),
                "the protected projection retained the canonical tool result relationship");
    }
    require(fixture.drive([&] {
                return loop->status().pendingResultIds.empty();
            }, 30000),
            "the committed successful outcome settled the protected obligation");

    const std::vector<SessionRecord> outcomes =
        fixture.recordsOf(sessionId, recordEvent);
    require(outcomes.size() == 1 &&
            outcomes.front().payload.find(
                "\"deliveredToolResultIds\":[\"pending-invocation\"]")
                != std::string::npos,
            "outcome evidence names only newly discharged delivery obligations");
}

}
