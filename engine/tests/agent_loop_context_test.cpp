//
// Mission 11.6 focused verification: ordinary conversations obtain their
// actual inference context from the context manager, physical model capacity is
// communicated as its own quantity, and every accepted instruction is committed
// exactly once across recreation. Mission 7 / 11.7 bash and project-workspace
// checks.
//
// Every check runs the actual production state machines through the production
// interfaces over the shared fixture harness declared in agent_loop_checks.h.
//

#include "agent_loop_checks.h"

namespace agentLoopChecks
{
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



// A model-originated bash_run call resolves against the engine's own bash capability,
// is dispatched to the persistent bash worker, its result is committed exactly once,
// and delivery continues to the model. This reproduces the stall in which a standalone
// engine offered no shell tool and every bash_run call was recorded incomplete and
// never executed, leaving the task unachievable.
void checkBashRunEndToEnd()
{
    std::cout << "agent-loop-bash-run\n";

    const std::string root = scratchRoot("bash-run");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string command = "echo agent-bash-result";
    const std::string bashArguments =
        std::string("{\\\"command\\\":\\\"") + command + "\\\"}";

    server.pushScript(toolCallScript("call-bash", "bash_run", bashArguments));
    server.pushScript(finalTextScript("Bash result acknowledged."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-11-6-bash";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Run a command and report its result.", "fixture-intent", "fixture-model"),
            "the direction was submitted");

    // The bash invocation resolves against the engine's own capability, is dispatched
    // to the persistent bash worker, and its result is committed.
    const bool resultCommitted = fixture.drive(
    [&]
    {
        return fixture.countRecords(sessionId, recordToolResult) >= 1;
    }, 30000);

    require(resultCommitted, "the bash command's result was committed");

    const bool reachedWaiting = fixture.drive(
    [&]
    {
        return server.connectionsHandled() >= 2 &&
               fixture.deliveredCount(sessionId) >= 2 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 60000);

    require(reachedWaiting, "the bash result was delivered and the loop returned to waiting");

    const std::vector<SessionRecord> results = fixture.recordsOf(sessionId, recordToolResult);

    require(results.size() == 1, "the bash result was committed exactly once");

    if (results.size() == 1)
        require(results.front().content.find("agent-bash-result") != std::string::npos,
                "the committed result carries the command's output");

    shutDown(fixture);
    cleanup(root);
}

// Mission 11.7 defect correction: the agent loop's persistent Bash session
// executes each command in its session's resolved project workspace, not in the
// engine's working directory. The engine is launched from an unrelated working
// directory; two distinct project-associated sessions each run pwd through the
// real AgentLoop, and each reports its own project's canonical workspace. There
// is no cross-project contamination and the engine's process-wide working
// directory never changes.
void checkBashProjectWorkspace()
{
    std::cout << "agent-loop-bash-project-workspace\n";

    // The engine is launched from an unrelated working directory: the test
    // process's working directory is set to an isolated directory unrelated to
    // both projects, exactly as an engine launched elsewhere exercises.
    const std::string unrelatedRoot = scratchRoot("bash-unrelated-launch");
    cleanup(unrelatedRoot);
    std::filesystem::create_directories(unrelatedRoot);

    char savedDirectory[4096];

    require(::getcwd(savedDirectory, sizeof(savedDirectory)) != nullptr,
            "the working directory was readable before the launch simulation");

    require(::chdir(unrelatedRoot.c_str()) == 0,
            "the engine's working directory was set to an unrelated directory");

    const std::string root = scratchRoot("bash-project-workspace");
    cleanup(root);

    // Two distinct project workspaces.
    const std::string projectAlpha = root + "/project-alpha";
    const std::string projectBeta = root + "/project-beta";

    std::filesystem::create_directories(projectAlpha);
    std::filesystem::create_directories(projectBeta);

    std::error_code canonicalError;

    const std::string canonicalAlpha =
        std::filesystem::weakly_canonical(std::filesystem::path(projectAlpha), canonicalError).string();

    const std::string canonicalBeta =
        std::filesystem::weakly_canonical(std::filesystem::path(projectBeta), canonicalError).string();

    const std::string canonicalUnrelated =
        std::filesystem::weakly_canonical(std::filesystem::path(unrelatedRoot), canonicalError).string();

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    // Scripted per session in arrival order: alpha's pwd, alpha's final text,
    // beta's pwd, beta's final text. Alpha is driven to waiting before beta's
    // loop is created, so the arrival order stays deterministic.
    // The tool-call arguments are embedded raw inside the scripted JSON string,
    // so they carry their own escaping -- exactly as the existing end-to-end
    // bash check constructs them.
    const std::string pwdArguments = std::string("{\\\"command\\\":\\\"pwd\\\"}");

    server.pushScript(toolCallScript("call-alpha", "bash_run", pwdArguments));
    server.pushScript(finalTextScript("Alpha workspace acknowledged."));
    server.pushScript(toolCallScript("call-beta", "bash_run", pwdArguments));
    server.pushScript(finalTextScript("Beta workspace acknowledged."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    // Two registered projects and their session associations.
    projects::ProjectInfo alpha;
    projects::ProjectInfo beta;
    std::string admitMessage;

    alpha.id = projects::projectIdForWorkspace(canonicalAlpha);
    alpha.name = "project-alpha";
    alpha.workspaceRoot = canonicalAlpha;
    projects::projectLocalPaths(canonicalAlpha, alpha.configPath, alpha.databasePath);
    alpha.createdAt = projects::currentTimestamp();

    beta.id = projects::projectIdForWorkspace(canonicalBeta);
    beta.name = "project-beta";
    beta.workspaceRoot = canonicalBeta;
    projects::projectLocalPaths(canonicalBeta, beta.configPath, beta.databasePath);
    beta.createdAt = alpha.createdAt;

    require(fixture.projectRegistry.admit(alpha, admitMessage),
            "the alpha project registered: " + admitMessage);
    require(fixture.projectRegistry.admit(beta, admitMessage),
            "the beta project registered: " + admitMessage);
    require(alpha.id != beta.id, "the two projects are distinct entities");

    const std::string sessionAlpha = "mission-11-7-bash-alpha";
    const std::string sessionBeta = "mission-11-7-bash-beta";

    require(fixture.createProjectSession(sessionAlpha, alpha.id),
            "the alpha session was created and associated");
    require(fixture.createProjectSession(sessionBeta, beta.id),
            "the beta session was created and associated");

    fixture.makeConnection(sessionAlpha);

    std::shared_ptr<AgentLoop> alphaLoop = fixture.makeLoop(sessionAlpha);

    require(fixture.drive([&]
    {
        return alphaLoop->initialScanComplete();
    }, 10000), "the alpha loop completed its initial authoritative scan");

    require(alphaLoop->submitUserMessage("Run pwd and report the directory.",
                                         "fixture-intent", "fixture-model"),
            "the alpha direction was submitted");

    require(fixture.drive([&]
    {
        return fixture.countRecords(sessionAlpha, recordToolResult) >= 1;
    }, 30000), "the alpha bash command's result was committed");

    const std::vector<SessionRecord> alphaResults =
        fixture.recordsOf(sessionAlpha, recordToolResult);

    require(alphaResults.size() == 1, "the alpha bash result was committed exactly once");

    if (alphaResults.size() == 1)
        require(alphaResults.front().content.find(canonicalAlpha) != std::string::npos,
                "the alpha command executed in the alpha project's workspace");

    // Drive alpha to waiting so the scripted arrival order stays deterministic.
    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 2 &&
               fixture.deliveredCount(sessionAlpha) >= 2 &&
               static_cast<StateValue>(alphaLoop->currentState()) == loop::WAIT;
    }, 60000), "the alpha result was delivered and the loop returned to waiting");

    fixture.makeConnection(sessionBeta);

    std::shared_ptr<AgentLoop> betaLoop = fixture.makeLoop(sessionBeta);

    require(fixture.drive([&]
    {
        return betaLoop->initialScanComplete();
    }, 10000), "the beta loop completed its initial authoritative scan");

    require(betaLoop->submitUserMessage("Run pwd and report the directory.",
                                        "fixture-intent", "fixture-model"),
            "the beta direction was submitted");

    require(fixture.drive([&]
    {
        return fixture.countRecords(sessionBeta, recordToolResult) >= 1;
    }, 30000), "the beta bash command's result was committed");

    const std::vector<SessionRecord> betaResults =
        fixture.recordsOf(sessionBeta, recordToolResult);

    require(betaResults.size() == 1, "the beta bash result was committed exactly once");

    if (betaResults.size() == 1)
    {
        require(betaResults.front().content.find(canonicalBeta) != std::string::npos,
                "the beta command executed in the beta project's workspace");
        require(betaResults.front().content.find(canonicalAlpha) == std::string::npos,
                "no cross-project working-directory contamination");
    }

    // The engine's process-wide working directory was never changed: it remains
    // the unrelated launch directory throughout both sessions.
    char currentDirectory[4096];

    require(::getcwd(currentDirectory, sizeof(currentDirectory)) != nullptr,
            "the working directory remained readable");
    require(std::string(currentDirectory) == canonicalUnrelated,
            "the engine's process-wide working directory was never changed");

    ::chdir(savedDirectory);

    shutDown(fixture);
    cleanup(root);
    cleanup(unrelatedRoot);
}

// Mission 7, Stage 4 (T11): captured output is retrieved and searched by
// execution identity with bounded ranges, without ever re-executing the
// command. Zero matches is a success, never a failure. The committed result
// is the durable evidence; retrieval reads it through the existing records.
void checkBashOutputRetrieval()
{
    std::cout << "agent-loop-bash-output-retrieval\n";

    const std::string root = scratchRoot("bash-retrieval");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string command = "echo retrieval-probe";
    const std::string bashArguments =
        std::string("{\\\"command\\\":\\\"") + command + "\\\"}";

    server.pushScript(toolCallScript("call-bash", "bash_run", bashArguments));
    server.pushScript(finalTextScript("Retrieval acknowledged."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-7-retrieval";

    require(fixture.createSession(sessionId), "the session was created");

    fixture.makeConnection(sessionId);

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(fixture.drive([&]
    {
        return loop->initialScanComplete();
    }, 10000), "the loop completed its initial authoritative scan");

    require(loop->submitUserMessage("Run a command and report its result.",
                                    "fixture-intent", "fixture-model"),
            "the direction was submitted");

    // The command runs through the unified path and its result is committed.
    require(fixture.drive([&]
    {
        return fixture.countRecords(sessionId, recordToolResult) >= 1;
    }, 30000), "the command's result was committed");

    const std::vector<SessionRecord> results = fixture.recordsOf(sessionId, recordToolResult);

    require(results.size() == 1, "the result was committed exactly once");

    if (results.size() != 1)
    {
        shutDown(fixture);
        cleanup(root);
        return;
    }

    const std::string invocationId = results.front().parentId;

    // Drive the loop to waiting so the session's command count is final.
    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 2 &&
               fixture.deliveredCount(sessionId) >= 2 &&
               static_cast<StateValue>(loop->currentState()) == loop::WAIT;
    }, 60000), "the result was delivered and the loop returned to waiting");

    // Bounded reading of the committed output by execution identity: it never
    // re-executes the command.
    InvocationRequest readRequest;
    readRequest.operation = "bash.execution.output.read";
    readRequest.receiver = invocationId;

    Value readArguments = Value::object();
    readArguments.setMember("executionId", Value::text(invocationId));
    readArguments.setMember("stream", Value::text("stdout"));
    readRequest.arguments = std::move(readArguments);
    readRequest.correlationId = "retrieval:read";
    readRequest.sessionId = sessionId;

    ProtocolError readError;
    InvocationOutcome readOutcome;

    require(fixture.capabilities.invoke(readRequest, readOutcome, readError),
            "the output read was dispatched");
    require(readOutcome.succeeded, "the output read succeeded");
    require(readOutcome.resultType == "bash_output_read", "the read names its result type");

    std::string text;
    const Value* textMember = readOutcome.result.member("text");

    require(textMember != nullptr && textMember->isString() && textMember->asString(text),
            "the page carries its text");
    require(text == "retrieval-probe\n",
            "the committed output is retrieved exactly, without re-execution");

    std::int64_t availableBytes = 0;
    const Value* availableMember = readOutcome.result.member("availableBytes");

    require(availableMember != nullptr && availableMember->asInteger(availableBytes),
            "the page reports its available bytes");
    require(availableBytes == 16, "the committed output's byte count is exact");

    // Searching the committed output: a matching line with its byte offset.
    InvocationRequest grepRequest;
    grepRequest.operation = "bash.execution.output.grep";
    grepRequest.receiver = invocationId;

    Value grepArguments = Value::object();
    grepArguments.setMember("executionId", Value::text(invocationId));
    grepArguments.setMember("stream", Value::text("stdout"));
    grepArguments.setMember("literal", Value::text("retrieval"));
    grepRequest.arguments = std::move(grepArguments);
    grepRequest.correlationId = "retrieval:grep";
    grepRequest.sessionId = sessionId;

    ProtocolError grepError;
    InvocationOutcome grepOutcome;

    require(fixture.capabilities.invoke(grepRequest, grepOutcome, grepError),
            "the output search was dispatched");
    require(grepOutcome.succeeded, "the output search succeeded");

    std::int64_t matchCount = 0;
    const Value* matchMember = grepOutcome.result.member("matchCount");

    require(matchMember != nullptr && matchMember->asInteger(matchCount),
            "the search reports its match count");
    require(matchCount == 1, "exactly one matching line is found");

    // Zero matches is a success, never a failure.
    InvocationRequest absentRequest;
    absentRequest.operation = "bash.execution.output.grep";
    absentRequest.receiver = invocationId;

    Value absentArguments = Value::object();
    absentArguments.setMember("executionId", Value::text(invocationId));
    absentArguments.setMember("stream", Value::text("stdout"));
    absentArguments.setMember("literal", Value::text("nothing-matches-this"));
    absentRequest.arguments = std::move(absentArguments);
    absentRequest.correlationId = "retrieval:absent";
    absentRequest.sessionId = sessionId;

    ProtocolError absentError;
    InvocationOutcome absentOutcome;

    require(fixture.capabilities.invoke(absentRequest, absentOutcome, absentError),
            "the zero-match search was dispatched");
    require(absentOutcome.succeeded, "zero matches is a success, never a failure");

    // No re-execution: the session executed exactly one command throughout.
    InvocationRequest statusRequest;
    statusRequest.operation = "bash.session.status";
    statusRequest.receiver = sessionId;

    Value statusArguments = Value::object();
    statusArguments.setMember("sessionId", Value::text(sessionId));
    statusRequest.arguments = std::move(statusArguments);
    statusRequest.correlationId = "retrieval:status";
    statusRequest.sessionId = sessionId;

    ProtocolError statusError;
    InvocationOutcome statusOutcome;

    require(fixture.capabilities.invoke(statusRequest, statusOutcome, statusError),
            "the session status was dispatched");
    require(statusOutcome.succeeded, "the session status is reportable");

    std::int64_t executed = 0;
    const Value* executedMember = statusOutcome.result.member("commandsExecuted");

    require(executedMember != nullptr && executedMember->asInteger(executed),
            "the session reports its executed command count");
    require(executed == 1, "the command was never re-executed to retrieve its output");

    shutDown(fixture);
    cleanup(root);
}

}
