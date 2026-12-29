//
// Native agent-loop verification: managed bash responsibility group (Mission 11
// source decomposition). Extracted unchanged from the consolidated agent-loop
// verification file: a model-originated bash_run resolves against the engine's
// own capability and is dispatched to the persistent bash worker; the agent
// loop's persistent Bash session executes each command in its session's
// resolved project workspace; and captured output is retrieved and searched by
// execution identity without ever re-executing the command. Every check runs
// the actual production state machines through the production interfaces. No
// check is weakened, simplified or replaced by a mock.
//

#include "support/agent_loop_fixture.h"
#include "support/agent_loop_check_support.h"

namespace agent_loop_bash_checks
{

using namespace alice::engine::testsupport;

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

void checkBashRunEndToEnd() { agent_loop_bash_checks::checkBashRunEndToEnd(); }
void checkBashProjectWorkspace() { agent_loop_bash_checks::checkBashProjectWorkspace(); }
void checkBashOutputRetrieval() { agent_loop_bash_checks::checkBashOutputRetrieval(); }
