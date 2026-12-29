//
// Native agent-loop verification: file-edit cycle responsibility group
// (Mission 11 source decomposition). Extracted unchanged from the consolidated
// agent-loop verification file: the autonomous native agent cycle over the
// model-facing tool catalog. The real AgentLoop dispatches model-generated file
// operations through the consolidated native file capability: create a real
// source file, edit it against a fingerprint, read it back, with correct result
// delivery and WAS commitment.
//

#include "support/agent_loop_fixture.h"
#include "support/agent_loop_check_support.h"

namespace agent_loop_file_edit_checks
{

using namespace alice::engine::testsupport;
// Mission 8: the autonomous native agent cycle over the model-facing tool
// catalog. The real AgentLoop dispatches model-generated file operations
// through the consolidated native file capability: create a real source
// file, edit it against a fingerprint, read it back, with correct result
// delivery and WAS commitment. No VS Code instance is connected or required,
// and the engine's process working directory is never consulted.
// ---------------------------------------------------------------------------

void checkFileEditCycle()
{
    std::cout << "agent-loop-file-edit-cycle\n";

    const std::string root = scratchRoot("file-edit-cycle");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    const std::string path = root + "/edit-demo.txt";
    const std::string initial = "alpha\nbeta\n";
    const std::string expected = "alpha\nbeta revised\n";
    const std::string fingerprint = contentFingerprint(initial);

    // Scripted model responses built through the engine's own value serializer:
    // one create, one fingerprint-verified edit, one read, then a final text.
    Value createArguments = Value::object();
    createArguments.setMember("path", Value::text(path));
    createArguments.setMember("content", Value::text(initial));
    createArguments.setMember("purpose", Value::text("create the demo source file"));

    Value editArguments = Value::object();
    editArguments.setMember("path", Value::text(path));
    editArguments.setMember("expected_hash", Value::text(fingerprint));

    Value edit = Value::object();
    edit.setMember("operation", Value::text("replace"));
    edit.setMember("start_line", Value::integer(2));
    edit.setMember("end_line", Value::integer(2));
    edit.setMember("content", Value::array(std::vector<Value>{ Value::text("beta revised") }));

    Value edits = Value::array(std::vector<Value>{ std::move(edit) });
    editArguments.setMember("edits", std::move(edits));
    editArguments.setMember("purpose", Value::text("revise the second line"));

    Value readArguments = Value::object();
    readArguments.setMember("path", Value::text(path));

    server.pushScript(toolCallFixtureScript("call-create-1", "file_write",
                                           createArguments.serialize()));
    server.pushScript(toolCallFixtureScript("call-edit-1", "file_edit",
                                           editArguments.serialize()));
    server.pushScript(toolCallFixtureScript("call-read-1", "file_read",
                                           readArguments.serialize()));
    server.pushScript(finalTextScript("The source file was created, edited and read back."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");

    const std::string sessionId = "mission-8-file-edit";

    require(fixture.createSession(sessionId), "the session was created");

    require(fixture.makeConnection(sessionId) != nullptr,
            "the provider connection was admitted for independent execution");

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId);

    require(loop != nullptr, "the agent loop was admitted for independent execution");

    require(loop->submitUserMessage("Create the demo file, revise its second line, then read it back.",
                                    "fixture-intent", "fixture-model"),
            "the operator direction was submitted");

    // Drive the real agentic cycle on independent threads: inference -> create
    // -> result -> inference -> edit -> result -> inference -> read -> result
    // -> inference -> final response -> waiting.
    const bool reachedWaiting = fixture.drive(
        [&]
        {
            return server.connectionsHandled() >= 4 &&
                   fixture.deliveredCount(sessionId) >= 4 &&
                   static_cast<StateValue>(loop->currentState()) == loop::WAIT;
        }, 60000);

    require(reachedWaiting, "the autonomous file-editing cycle completed and the loop returned to waiting");

    if (!reachedWaiting)
    {
        const AgentStatus diagnosticStatus = loop->status();
        std::cout << "  DIAG: state=" << loop->describeState(diagnosticStatus.state)
                  << " connections=" << server.connectionsHandled()
                  << " intervention=" << diagnosticStatus.interventionReason << '\n';
    }

    // The real file on disk holds exactly the edited content.
    require(std::filesystem::exists(path), "the create produced a real file");

    std::FILE* diskFile = std::fopen(path.c_str(), "rb");
    std::string diskText;

    if (diskFile != nullptr)
    {
        char buffer[4096];
        std::size_t diskRead = 0;

        while ((diskRead = std::fread(buffer, 1, sizeof(buffer), diskFile)) > 0)
            diskText.append(buffer, diskRead);

        std::fclose(diskFile);
    }

    require(diskText == expected, "the edited file holds exactly the model-requested content");

    // WAS commitment: three invocations, three results, four assistant responses.
    require(fixture.countRecords(sessionId, recordToolInvocation) == 3,
            "three tool invocations were committed, none duplicated");
    require(fixture.countRecords(sessionId, recordToolResult) == 3,
            "three tool results were committed");
    require(fixture.waitForRecordCount(sessionId, recordAssistantResponse, 4, 10000),
            "the four resolved inference outcomes became committed");
    require(fixture.countRecords(sessionId, recordAssistantResponse) == 4,
            "the four resolved inference outcomes were committed as assistant responses");

    // The committed invocations carry the stated purposes: the universal
    // parameter is invocation metadata, never an operation argument.
    const std::vector<SessionRecord> invocations = fixture.recordsOf(sessionId, recordToolInvocation);

    require(invocations.size() == 3, "the three invocations are committed exactly once");

    if (invocations.size() == 3)
    {
        require(invocations[0].payload.find("create the demo source file") != std::string::npos,
                "the create invocation carries its stated purpose");
        require(invocations[1].payload.find("revise the second line") != std::string::npos,
                "the edit invocation carries its stated purpose");
    }

    // The committed results carry the execution provenance and the fingerprints.
    const std::vector<SessionRecord> results = fixture.recordsOf(sessionId, recordToolResult);

    require(results.size() == 3, "the three results are committed exactly once");

    if (results.size() == 3)
    {
        for (const SessionRecord& result : results)
            require(result.payload.find("\"executionOrigin\":\"native-engine\"") != std::string::npos,
                    "each result records its native execution origin");

        require(results[1].content.find(fingerprint) != std::string::npos &&
                results[1].content.find(contentFingerprint(expected)) != std::string::npos,
                "the edit result records the original and resulting fingerprints");
    }

    // Correct result delivery through the outgoing inference requests.
    const std::vector<std::string> bodies = server.requestBodies();

    require(bodies.size() == 4, "exactly four inference requests were submitted");

    if (bodies.size() == 4)
    {
        const std::vector<Value> second = requestMessages(bodies[1]);
        require(hasAssistantToolCall(second, "call-create-1", "file_write") &&
                hasToolResult(second, "call-create-1"),
                "the second request carries the create call and its committed result");

        const std::vector<Value> third = requestMessages(bodies[2]);
        require(hasAssistantToolCall(third, "call-edit-1", "file_edit") &&
                hasToolResult(third, "call-edit-1"),
                "the third request carries the edit call and its committed result");

        const std::vector<Value> fourth = requestMessages(bodies[3]);
        require(hasAssistantToolCall(fourth, "call-read-1", "file_read") &&
                hasToolResult(fourth, "call-read-1"),
                "the fourth request carries the read call and its committed result");
    }

    require(fixture.submittedCount(sessionId) == 4 && fixture.deliveredCount(sessionId) == 4,
            "no inference request was queued or delivered twice");

    // No connected VS Code instance is involved: only the native capabilities.
    require(fixture.protocolDirectory->liveCount() == 0,
            "no participant is connected during the cycle");

    shutDown(fixture);
    cleanup(root);
}

}

void checkFileEditCycle() { agent_loop_file_edit_checks::checkFileEditCycle(); }
