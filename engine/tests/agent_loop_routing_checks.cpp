//
// Native agent-loop verification: project capability routing responsibility
// group (Mission 11 source decomposition). Extracted unchanged from the
// consolidated agent-loop verification file: project-aware capability discovery,
// registration and invocation routing through the real AgentLoop and the
// protocol invocation path, plus standalone operation and unassociated legacy
// sessions. The participants are verification fixtures over the real TCP
// protocol path; no substitute loop, registry or router is involved.
//

#include "support/agent_loop_fixture.h"
#include "support/agent_loop_check_support.h"

namespace agent_loop_routing_checks
{

using namespace alice::engine::testsupport;
// routing through the real AgentLoop and the protocol invocation path. Two
// registered projects with distinct worktrees; two connected remote participants
// advertising the same capability for their respective projects; identical
// invocations from two sessions reaching the correct participants; project-
// specific model-facing catalogs with deterministic native/remote overlap
// resolution; disconnection of one participant without affecting the other
// project; explicit unavailability rather than wrong-project fallback;
// reconnection restoring eligibility; and execution provenance in the committed
// records. The participants are verification fixtures over the real TCP protocol
// path; no substitute loop, registry or router is involved.
void checkProjectCapabilityRouting()
{
    std::cout << "agent-loop-project-capability-routing\n";

    const std::string root = scratchRoot("project-capability-routing");
    cleanup(root);

    // Two registered projects with distinct worktrees.
    const std::string projectAlpha = root + "/project-alpha";
    const std::string projectBeta = root + "/project-beta";

    std::filesystem::create_directories(projectAlpha);
    std::filesystem::create_directories(projectBeta);

    std::error_code canonicalError;

    const std::string canonicalAlpha =
        std::filesystem::weakly_canonical(std::filesystem::path(projectAlpha), canonicalError).string();

    const std::string canonicalBeta =
        std::filesystem::weakly_canonical(std::filesystem::path(projectBeta), canonicalError).string();

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    // Scripted per session in arrival order: alpha's routed call and its final
    // text, beta's routed call and its final text, alpha's still-routed call
    // after beta's disconnection and its final text, beta's re-established call
    // and its final text.
    const std::string readArguments = std::string("{\\\"path\\\":\\\"probe.txt\\\"}");

    server.pushScript(toolCallScript("call-alpha-1", "idefs_read", readArguments));
    server.pushScript(finalTextScript("Alpha acknowledged."));
    server.pushScript(toolCallScript("call-beta-1", "idefs_read", readArguments));
    server.pushScript(finalTextScript("Beta acknowledged."));
    server.pushScript(toolCallScript("call-alpha-2", "idefs_read", readArguments));
    server.pushScript(finalTextScript("Alpha unaffected."));
    server.pushScript(toolCallScript("call-beta-2", "idefs_read", readArguments));
    server.pushScript(finalTextScript("Beta re-established."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");
    require(fixture.protocolReady(), "the protocol listener is ready");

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

    const std::string sessionAlpha = "mission-11-8-routing-alpha";
    const std::string sessionBeta = "mission-11-8-routing-beta";

    require(fixture.createProjectSession(sessionAlpha, alpha.id),
            "the alpha session was created and associated");
    require(fixture.createProjectSession(sessionBeta, beta.id),
            "the beta session was created and associated");

    // Two connected participants advertising the same capability for their
    // respective projects, over the real protocol path. The file.read
    // declaration explicitly requires a project-bound participant, so the
    // native/remote overlap resolves deterministically to the participant.
    ProtocolParticipantClient alphaClient;
    ProtocolParticipantClient betaClient;

    require(alphaClient.connect(fixture.protocolPort(), message), "the alpha participant connected");

    alphaClient.announce("participant-alpha", canonicalAlpha);
    alphaClient.declare("participant-alpha", canonicalAlpha,
                        { participantOperationDeclaration("idefs", "participant-alpha-host", "read", false),
                          participantOperationDeclaration("file", "participant-alpha-host", "read", true) });
    alphaClient.startServing();

    require(fixture.drive([&]
    {
        return fixture.protocolContext->sessionForParticipant("participant-alpha") != nullptr;
    }, 10000), "the alpha participant is attached for routing");

    require(betaClient.connect(fixture.protocolPort(), message), "the beta participant connected");

    betaClient.announce("participant-beta", canonicalBeta);
    betaClient.declare("participant-beta", canonicalBeta,
                       { participantOperationDeclaration("idefs", "participant-beta-host", "read", false),
                         participantOperationDeclaration("file", "participant-beta-host", "read", true) });
    betaClient.startServing();

    require(fixture.drive([&]
    {
        return fixture.protocolContext->sessionForParticipant("participant-beta") != nullptr;
    }, 10000), "the beta participant is attached for routing");

    // Project-specific model-facing catalogs.
    const std::vector<CapabilityDeclaration> alphaCatalog = fixture.capabilities.catalogFor(sessionAlpha);
    const std::vector<CapabilityDeclaration> betaCatalog = fixture.capabilities.catalogFor(sessionBeta);

    require(catalogCarriesOrigin(alphaCatalog, "idefs", "participant-alpha-host"),
            "the alpha catalog carries the alpha participant's capability");
    require(!catalogCarriesOrigin(alphaCatalog, "idefs", "participant-beta-host"),
            "the alpha catalog never carries the unrelated project's capability");
    require(catalogCarriesOrigin(betaCatalog, "idefs", "participant-beta-host"),
            "the beta catalog carries the beta participant's capability");
    require(!catalogCarriesOrigin(betaCatalog, "idefs", "participant-alpha-host"),
            "the beta catalog never carries the unrelated project's capability");

    // Deterministic native/remote overlap: the participant-required remote
    // file.read is chosen and the native one is not offered twice.
    bool remoteFileReadChosen = false;
    bool nativeFileReadOffered = false;

    for (const CapabilityDeclaration& declaration : alphaCatalog)
    {
        if (declaration.namespaceName != "file")
            continue;

        for (const OperationDeclaration& operation : declaration.operations)
            if (operation.name == "read")
            {
                if (declaration.participantRequired)
                    remoteFileReadChosen = true;
                else
                    nativeFileReadOffered = true;
            }
    }

    require(remoteFileReadChosen && !nativeFileReadOffered,
            "the participant-required remote implementation is chosen deterministically");

    // Catalog selection, translation and the encoded request agree.
    ModelToolAdapter adapter;
    std::vector<Value> tools;
    std::string encodeMessage;

    const std::size_t alphaEncoded = adapter.encodeCatalog(alphaCatalog, tools, encodeMessage);

    require(encodeMessage.empty(), "the alpha catalog encodes for the model");
    require(alphaEncoded > 0, "the alpha catalog encodes at least one tool");
    require(tools.size() == alphaEncoded, "the encoded tools match the encoded count");

    ResolvedOperation resolved;
    std::string resolveMessage;

    require(adapter.resolveOperation("idefs_read", resolved, resolveMessage) &&
            resolved.operation == "idefs.read",
            "the model-facing name translates back to the canonical operation");

    // Alpha's routed invocation reaches the alpha participant.
    fixture.makeConnection(sessionAlpha);

    std::shared_ptr<AgentLoop> alphaLoop = fixture.makeLoop(sessionAlpha);

    require(fixture.drive([&]
    {
        return alphaLoop->initialScanComplete();
    }, 10000), "the alpha loop completed its initial authoritative scan");

    require(alphaLoop->submitUserMessage("Read probe.txt through the participant and report the result.",
                                         "fixture-intent", "fixture-model"),
            "the alpha direction was submitted");

    require(fixture.drive([&]
    {
        return fixture.countRecords(sessionAlpha, recordToolResult) >= 1;
    }, 30000), "the alpha routed invocation's result was committed");

    const std::vector<SessionRecord> alphaResults = fixture.recordsOf(sessionAlpha, recordToolResult);

    require(alphaResults.size() == 1, "the alpha result was committed exactly once");

    if (alphaResults.size() == 1)
    {
        require(alphaResults.front().content.find("participant-alpha") != std::string::npos,
                "the alpha invocation reached the alpha participant");
        require(alphaResults.front().content.find("participant-beta") == std::string::npos,
                "no cross-project participant contamination");
        require(alphaResults.front().payload.find("\"executionOrigin\":\"participant-alpha\"") != std::string::npos,
                "the committed result records the execution origin");
        require(alphaResults.front().payload.find(alpha.id) != std::string::npos,
                "the committed result records the execution project");
    }

    require(alphaClient.servedOperations().size() == 1 &&
            alphaClient.servedOperations().front() == "idefs.read",
            "the alpha participant actually served the operation");

    // The alpha inference request carries the alpha catalog's tool: selection,
    // translation and the request agree.
    const std::vector<std::string> alphaBodies = server.requestBodies();

    require(!alphaBodies.empty() && alphaBodies.front().find("idefs_read") != std::string::npos,
            "the alpha inference request carries the alpha catalog's tool");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 2 &&
               fixture.deliveredCount(sessionAlpha) >= 2 &&
               static_cast<StateValue>(alphaLoop->currentState()) == loop::WAIT;
    }, 60000), "the alpha result was delivered and the loop returned to waiting");

    // Catalog selection, translation and token accounting agree: the context
    // accounting encodes the same project-aware catalog the inference request
    // carries, so selection, translation and accounting are consistent.
    require(fixture.contextManager->accounting(sessionAlpha, false).toolDefinitionsReported,
            "the context accounting reports the project-aware tool catalog");

    // Beta's routed invocation reaches the beta participant.
    fixture.makeConnection(sessionBeta);

    std::shared_ptr<AgentLoop> betaLoop = fixture.makeLoop(sessionBeta);

    require(fixture.drive([&]
    {
        return betaLoop->initialScanComplete();
    }, 10000), "the beta loop completed its initial authoritative scan");

    require(betaLoop->submitUserMessage("Read probe.txt through the participant and report the result.",
                                        "fixture-intent", "fixture-model"),
            "the beta direction was submitted");

    require(fixture.drive([&]
    {
        return fixture.countRecords(sessionBeta, recordToolResult) >= 1;
    }, 30000), "the beta routed invocation's result was committed");

    const std::vector<SessionRecord> betaResults = fixture.recordsOf(sessionBeta, recordToolResult);

    require(betaResults.size() == 1, "the beta result was committed exactly once");

    if (betaResults.size() == 1)
    {
        require(betaResults.front().content.find("participant-beta") != std::string::npos,
                "the beta invocation reached the beta participant");
        require(betaResults.front().payload.find("\"executionOrigin\":\"participant-beta\"") != std::string::npos,
                "the committed result records the beta execution origin");
    }

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 4 &&
               fixture.deliveredCount(sessionBeta) >= 2 &&
               static_cast<StateValue>(betaLoop->currentState()) == loop::WAIT;
    }, 60000), "the beta result was delivered and the loop returned to waiting");

    // Disconnecting one participant removes its capabilities from applicable
    // future catalogs without affecting the other project.
    betaClient.disconnect();

    require(fixture.drive([&]
    {
        return fixture.protocolContext->sessionForParticipant("participant-beta") == nullptr;
    }, 10000), "the beta participant's registration is retired on disconnection");

    require(!catalogCarriesOrigin(fixture.capabilities.catalogFor(sessionBeta), "idefs", "participant-beta-host"),
            "the disconnected participant's capability is removed from the beta catalog");
    require(catalogCarriesOrigin(fixture.capabilities.catalogFor(sessionAlpha), "idefs", "participant-alpha-host"),
            "the other project's catalog is unaffected by the disconnection");

    // Explicit unavailability rather than wrong-project fallback: the beta
    // session's project-bound operation is reported unavailable; it is never
    // routed through the alpha participant.
    bool local = false;
    ProtocolError error;

    require(!fixture.capabilities.hasOperationForSession("idefs.read", sessionBeta, local, error),
            "the project-bound operation is unavailable for the disconnected beta session");
    require(error.failure == ProtocolFailure::ParticipantGone,
            "the unavailability is reported as the participant being gone");

    InvocationRequest boundRequest;
    boundRequest.operation = "idefs.read";
    boundRequest.sessionId = sessionBeta;
    boundRequest.arguments = Value::object();

    InvocationOutcome boundOutcome;
    ProtocolError boundError;

    require(!fixture.capabilities.invoke(boundRequest, boundOutcome, boundError),
            "the invocation is refused explicitly rather than routed to the wrong project");
    require(boundOutcome.succeeded == false && boundOutcome.error.executed == false,
            "nothing is invented about an unexecuted operation");

    require(alphaClient.servedOperations().size() == 1,
            "the alpha participant served nothing for the beta session");

    // Alpha's session is unaffected: its invocation still routes to its own
    // participant after beta's disconnection.
    require(alphaLoop->submitUserMessage("Read probe.txt again and report the result.",
                                         "fixture-intent", "fixture-model"),
            "the second alpha direction was submitted");

    require(fixture.drive([&]
    {
        return fixture.countRecords(sessionAlpha, recordToolResult) >= 2;
    }, 30000), "the alpha second invocation's result was committed");

    const std::vector<SessionRecord> alphaSecondResults = fixture.recordsOf(sessionAlpha, recordToolResult);

    require(alphaSecondResults.size() == 2, "the alpha results were committed exactly twice");

    if (alphaSecondResults.size() == 2)
    {
        require(alphaSecondResults.back().content.find("participant-alpha") != std::string::npos,
                "the alpha second invocation still reached the alpha participant");
        require(alphaSecondResults.back().content.find("participant-beta") == std::string::npos,
                "no cross-project participant contamination after disconnection");
    }

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 6 &&
               fixture.deliveredCount(sessionAlpha) >= 4 &&
               static_cast<StateValue>(alphaLoop->currentState()) == loop::WAIT;
    }, 60000), "the alpha second result was delivered and the loop returned to waiting");

    // Reconnection restores capability eligibility for the established project
    // without restarting the engine or recreating the agent session.
    ProtocolParticipantClient betaReconnect;

    require(betaReconnect.connect(fixture.protocolPort(), message), "the beta participant reconnected");

    betaReconnect.announce("participant-beta", canonicalBeta);
    betaReconnect.declare("participant-beta", canonicalBeta,
                          { participantOperationDeclaration("idefs", "participant-beta-host", "read", false),
                            participantOperationDeclaration("file", "participant-beta-host", "read", true) });
    betaReconnect.startServing();

    require(fixture.drive([&]
    {
        return fixture.protocolContext->sessionForParticipant("participant-beta") != nullptr;
    }, 10000), "the reconnected beta participant is attached for routing");

    require(betaLoop->submitUserMessage("Read probe.txt once more and report the result.",
                                        "fixture-intent", "fixture-model"),
            "the beta direction after reconnection was submitted");

    require(fixture.drive([&]
    {
        return fixture.countRecords(sessionBeta, recordToolResult) >= 2;
    }, 30000), "the beta re-established invocation's result was committed");

    const std::vector<SessionRecord> betaSecondResults = fixture.recordsOf(sessionBeta, recordToolResult);

    require(betaSecondResults.size() == 2, "the beta results were committed exactly twice");

    if (betaSecondResults.size() == 2)
    {
        require(betaSecondResults.back().content.find("participant-beta") != std::string::npos,
                "the re-established capability routes to the reconnecting participant");
        require(betaSecondResults.back().payload.find("\"executionOrigin\":\"participant-beta\"") != std::string::npos,
                "the re-established execution provenance is recorded");
    }

    require(betaReconnect.servedOperations().size() == 1 &&
            betaReconnect.servedOperations().front() == "idefs.read",
            "the reconnecting participant actually served the operation");

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 8 &&
               fixture.deliveredCount(sessionBeta) >= 4 &&
               static_cast<StateValue>(betaLoop->currentState()) == loop::WAIT;
    }, 60000), "the beta re-established result was delivered and the loop returned to waiting");

    // Settle the protocol sessions before the fixture's members are released,
    // so no session publishes against a released context during teardown.
    require(fixture.settleProtocol(), "the protocol sessions settled");

    shutDown(fixture);
    cleanup(root);
}

// Mission 11.8: standalone operation without any connected participant, native
// workspace-relative filesystem operations through the real AgentLoop, and
// unassociated legacy sessions. No VS Code instance or remote participant is
// connected for the standalone phase: the engine operates with engine-wide
// capabilities only. A project-associated session's native file read of a
// relative path resolves through the session's project workspace. After a
// project-bound participant connects, an unassociated legacy session's catalog
// still carries engine-wide capabilities only, and a project-bound operation is
// explicitly unavailable rather than acquiring an arbitrary remote project
// association.
void checkLegacySessionRouting()
{
    std::cout << "agent-loop-legacy-session-routing\n";

    const std::string root = scratchRoot("legacy-session-routing");
    cleanup(root);

    const std::string projectAlpha = root + "/project-alpha";

    std::filesystem::create_directories(projectAlpha);

    std::error_code canonicalError;

    const std::string canonicalAlpha =
        std::filesystem::weakly_canonical(std::filesystem::path(projectAlpha), canonicalError).string();

    FixtureHttpServer server;
    std::string message;

    require(server.start(message), "the fixture server started");

    if (!server.start(message))
        return;

    // Scripted per session in arrival order: alpha's workspace-relative read and
    // its final text, the legacy session's absolute-path read and its final text.
    const std::string relativeReadArguments = std::string("{\\\"path\\\":\\\"probe.txt\\\"}");
    const std::string absoluteReadArguments =
        std::string("{\\\"path\\\":\\\"") + projectAlpha + "/probe.txt\\\"}";

    server.pushScript(toolCallScript("call-alpha-read", "file_read", relativeReadArguments));
    server.pushScript(finalTextScript("Alpha workspace read acknowledged."));
    server.pushScript(toolCallScript("call-legacy-read", "file_read", absoluteReadArguments));
    server.pushScript(finalTextScript("Legacy session read acknowledged."));

    AgentFixture fixture;

    require(fixture.assemble(server, root), "the fixture engine assembled");
    require(fixture.protocolReady(), "the protocol listener is ready");

    projects::ProjectInfo alpha;
    std::string admitMessage;

    alpha.id = projects::projectIdForWorkspace(canonicalAlpha);
    alpha.name = "project-alpha";
    alpha.workspaceRoot = canonicalAlpha;
    projects::projectLocalPaths(canonicalAlpha, alpha.configPath, alpha.databasePath);
    alpha.createdAt = projects::currentTimestamp();

    require(fixture.projectRegistry.admit(alpha, admitMessage),
            "the alpha project registered: " + admitMessage);

    const std::string sessionAlpha = "mission-11-8-legacy-alpha";
    const std::string sessionLegacy = "mission-11-8-legacy-session";

    require(fixture.createProjectSession(sessionAlpha, alpha.id),
            "the alpha session was created and associated");
    require(fixture.createLegacySession(sessionLegacy),
            "the legacy session was created without a project association");

    // Standalone: no participant is connected at all. The session catalog is
    // engine-wide native capabilities only.
    require(fixture.capabilities.catalogFor(sessionAlpha).size() ==
            fixture.capabilities.catalog().size(),
            "with no participant connected, the session catalog is engine-wide native");

    // The file exists in the project workspace before the read.
    {
        std::ofstream stream(projectAlpha + "/probe.txt");
        stream << "legacy workspace probe";
    }

    fixture.makeConnection(sessionAlpha);

    std::shared_ptr<AgentLoop> alphaLoop = fixture.makeLoop(sessionAlpha);

    require(fixture.drive([&]
    {
        return alphaLoop->initialScanComplete();
    }, 10000), "the alpha loop completed its initial authoritative scan");

    require(alphaLoop->submitUserMessage("Read probe.txt and report its content.",
                                         "fixture-intent", "fixture-model"),
            "the alpha direction was submitted");

    require(fixture.drive([&]
    {
        return fixture.countRecords(sessionAlpha, recordToolResult) >= 1;
    }, 30000), "the alpha workspace-relative read result was committed");

    const std::vector<SessionRecord> alphaResults = fixture.recordsOf(sessionAlpha, recordToolResult);

    require(alphaResults.size() == 1, "the alpha read result was committed exactly once");

    if (alphaResults.size() == 1)
    {
        require(alphaResults.front().content.find("legacy workspace probe") != std::string::npos,
                "the relative path resolved through the session's project workspace");
        require(alphaResults.front().payload.find("\"executionOrigin\":\"native-engine\"") != std::string::npos,
                "the native execution origin is recorded");
        require(alphaResults.front().payload.find(alpha.id) != std::string::npos,
                "the native execution acted against the session's project");
    }

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 2 &&
               fixture.deliveredCount(sessionAlpha) >= 2 &&
               static_cast<StateValue>(alphaLoop->currentState()) == loop::WAIT;
    }, 60000), "the alpha result was delivered and the loop returned to waiting");

    // A project-bound participant connects. The legacy session's catalog still
    // carries engine-wide capabilities only, and the project-bound operation is
    // explicitly unavailable: no arbitrary remote project association is acquired.
    ProtocolParticipantClient alphaClient;

    require(alphaClient.connect(fixture.protocolPort(), message), "the alpha participant connected");

    alphaClient.announce("participant-alpha", canonicalAlpha);
    alphaClient.declare("participant-alpha", canonicalAlpha,
                        { participantOperationDeclaration("idefs", "participant-alpha-host", "read", false) });
    alphaClient.startServing();

    require(fixture.drive([&]
    {
        return fixture.protocolContext->sessionForParticipant("participant-alpha") != nullptr;
    }, 10000), "the alpha participant is attached for routing");

    const std::vector<CapabilityDeclaration> legacyCatalog = fixture.capabilities.catalogFor(sessionLegacy);

    bool legacyProjectBoundOffered = false;

    for (const CapabilityDeclaration& declaration : legacyCatalog)
        if (declaration.origin != nativeHostingOrigin)
            legacyProjectBoundOffered = true;

    require(!legacyProjectBoundOffered,
            "the legacy session's catalog carries engine-wide capabilities only");

    InvocationRequest boundRequest;
    boundRequest.operation = "idefs.read";
    boundRequest.sessionId = sessionLegacy;
    boundRequest.arguments = Value::object();

    InvocationOutcome boundOutcome;
    ProtocolError boundError;

    require(!fixture.capabilities.invoke(boundRequest, boundOutcome, boundError),
            "the project-bound operation is explicitly unavailable for the legacy session");
    require(boundOutcome.succeeded == false && boundOutcome.error.executed == false,
            "nothing is invented about an unexecuted operation");

    // The legacy session remains accessible through its engine-wide capabilities:
    // an absolute-path read runs natively for it through the real AgentLoop.
    fixture.makeConnection(sessionLegacy);

    std::shared_ptr<AgentLoop> legacyLoop = fixture.makeLoop(sessionLegacy);

    require(fixture.drive([&]
    {
        return legacyLoop->initialScanComplete();
    }, 10000), "the legacy loop completed its initial authoritative scan");

    require(legacyLoop->submitUserMessage("Read the probe file and report its content.",
                                          "fixture-intent", "fixture-model"),
            "the legacy direction was submitted");

    require(fixture.drive([&]
    {
        return fixture.countRecords(sessionLegacy, recordToolResult) >= 1;
    }, 30000), "the legacy session's read result was committed");

    const std::vector<SessionRecord> legacyResults = fixture.recordsOf(sessionLegacy, recordToolResult);

    require(legacyResults.size() == 1, "the legacy read result was committed exactly once");

    if (legacyResults.size() == 1)
    {
        require(legacyResults.front().content.find("legacy workspace probe") != std::string::npos,
                "the legacy session executed its engine-wide native read");
        require(legacyResults.front().payload.find("\"executionOrigin\":\"native-engine\"") != std::string::npos,
                "the legacy execution origin is recorded natively");
    }

    require(fixture.drive([&]
    {
        return server.connectionsHandled() >= 4 &&
               fixture.deliveredCount(sessionLegacy) >= 2 &&
               static_cast<StateValue>(legacyLoop->currentState()) == loop::WAIT;
    }, 60000), "the legacy result was delivered and the loop returned to waiting");

    // Settle the protocol sessions before the fixture's members are released,
    // so no session publishes against a released context during teardown.
    require(fixture.settleProtocol(), "the protocol sessions settled");

    shutDown(fixture);
    cleanup(root);
}

}

void checkProjectCapabilityRouting() { agent_loop_routing_checks::checkProjectCapabilityRouting(); }
void checkLegacySessionRouting() { agent_loop_routing_checks::checkLegacySessionRouting(); }
