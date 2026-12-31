// Focused native verification for the Assignment 8 native capabilities —
// the session-integration check.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{

// ---------------------------------------------------------------------------
// End-to-end native capability execution over real TCP through a protocol session
// ---------------------------------------------------------------------------

void checkSessionIntegration()
{
    std::cout << "native-file-session-integration\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;
    ListenerReadinessStore readiness;
    auto directory = std::make_shared<ConnectionDirectory>();

    auto context = std::make_shared<ProtocolContext>();

    TcpTransportSettings transportSettings;
    transportSettings.port = 0;
    transportSettings.transferChunkBytes = 4096;

    auto listener = machines.create<TcpListener>(transportSettings, machines, directory, readiness,
        [context](ConnectionId id, Socket socket, Endpoint local, Endpoint remote,
                  const std::shared_ptr<ConnectionDirectory>& connections,
                  const TcpTransportSettings& settings) -> std::shared_ptr<TcpConnection>
        {
            return std::make_shared<ProtocolSession>(id, std::move(socket), local, remote, connections,
                                                    settings, context);
        });

    require(progressUntil(machines, [&readiness] { return readiness.isReady(); }, 400),
            "the listening endpoint reaches readiness");

    FileManipulationSettings settings;
    settings.baseDirectory = root;
    settings.transferChunkBytes = 64;

    NativeFileManipulationCapability capability(machines, settings);

    ProtocolError registrationError;

    require(context->capabilities().registerLocal("native-engine", capability.declaration(),
                                                 &capability, registrationError),
            "the native file capability registers on the engine side");

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;
    readSettings.transferChunkBytes = 64;

    NativeFileReadCapability readCapability(machines, readSettings);

    require(context->capabilities().registerLocal("native-engine", readCapability.declaration(),
                                                 &readCapability, registrationError),
            "the native file-reading capability registers on the engine side");

    const int descriptor = openLoopbackPeer(listener->boundEndpoint());
    require(descriptor >= 0, "a client peer connected over real TCP");

    if (descriptor < 0)
    {
                std::filesystem::remove_all(root);
        return;
    }

    require(progressUntil(machines, [&directory] { return directory->liveCount() > 0; }, 400),
            "the transport admitted the connection");

    std::shared_ptr<ProtocolSession> session;

    require(progressUntil(machines, [&directory, &session] {
        session = firstReadySession(directory);
        return session != nullptr;
    }, 400), "a protocol session was admitted and became ready");

    if (session == nullptr)
    {
        ::close(descriptor);
                std::filesystem::remove_all(root);
        return;
    }

    FramePeer peer(descriptor);

    // The peer announces itself, then invokes a native capability.
    require(writeFrame(descriptor, R"({"kind":"hello","participant":"verifier-peer"})"),
            "the peer announces its participant");

    // The exact payload transmitted, so a malformed report names its own cause.
    const std::string writePayload =
        R"({"kind":"invoke","id":"verifier-peer:1","operation":"file.write",)"
        R"("content":{"path":"through-the-session.txt","content":"written over TCP"}})";

    std::cout << "    transmitted payload: " << writePayload << '\n';

    require(writeFrame(descriptor, writePayload),
            "the write invocation is transmitted");

    // The session also announces itself, so the correlated answer is read by identity
    // rather than by arrival order. A notification creates no reply obligation and an
    // announcement is not the answer to this request.
    Message answer;
    require(nextResultFor(machines, peer, "verifier-peer:1", answer),
            "the correlated answer for the write arrives over the connection");
    // The session's own observation, so a failure names what the engine actually did.
    const ProtocolSessionStatus observed = session->status();

    std::cout << "    session state=" << observed.stateName
              << " framesDecoded=" << observed.framesDecoded
              << " malformed=" << observed.malformedMessageCount
              << " rejected=" << observed.rejectedMessageCount
              << " lastError=[" << observed.lastError << "]\n";
    // Whether the engine session actually handled the invocation and spawned an execution,
    // reported explicitly so a failure names where the work stopped.
    require(capability.invocationCount() >= 1, "the engine session handled the write invocation");
    require(capability.spawnedExecutionCount() >= 1, "one independent execution was spawned for it");
    require(capability.settledExecutionCount() >= 1, "that execution settled");

    require(answer.kind == MessageKind::Result, "the answer is a correlated result");
    require(answer.succeeded, "the native write succeeded through the session");

    std::error_code filesystemError;
    require(std::filesystem::exists(std::filesystem::path(root) / "through-the-session.txt", filesystemError),
            "the file really exists on the engine host's filesystem");

    // Reading it back returns the actual content as line-numbered plain text.
    require(writeFrame(descriptor,
                        R"({"kind":"invoke","id":"verifier-peer:2","operation":"file.read",)"
                        R"("content":{"path":"through-the-session.txt"}})"),
            "the read invocation is transmitted");

    Message readAnswer;
    require(nextResultFor(machines, peer, "verifier-peer:2", readAnswer), "the read answer arrives");

    require(readAnswer.id == "verifier-peer:2", "the read answer correlates to its own request");
    require(readAnswer.succeeded, "the native read succeeded");

    std::string text;
    const Value* textValue = readAnswer.content.member("text");

    require(textValue != nullptr && textValue->asString(text), "the read answer carries its text");
    require(text.find("1: written over TCP") != std::string::npos,
            "the content is preserved exactly through the protocol, line-numbered");

    // Several invocations outstanding at once.
    require(writeFrame(descriptor,
                        R"({"kind":"invoke","id":"verifier-peer:3","operation":"file.stat",)"
                        R"("content":{"path":"through-the-session.txt"}})"),
            "the stat invocation is transmitted");
    require(writeFrame(descriptor,
                        R"({"kind":"invoke","id":"verifier-peer:4","operation":"file.not.there",)"
                        R"("content":{}})"),
            "an unknown operation invocation is transmitted");

    Message third;
    require(nextResultFor(machines, peer, "verifier-peer:3", third), "the stat answer arrives");
    require(third.id == "verifier-peer:3" && third.succeeded, "the stat answer correlates and succeeds");

    // The session's own observation again, so a missing answer names what happened.
    const ProtocolSessionStatus afterUnknown = session->status();

    std::cout << "    session framesDecoded=" << afterUnknown.framesDecoded
              << " outstandingRequests=" << afterUnknown.outstandingRequestCount
              << " outboundQueued=" << afterUnknown.outboundQueued
              << " malformed=" << afterUnknown.malformedMessageCount
              << " rejected=" << afterUnknown.rejectedMessageCount
              << " lastError=[" << afterUnknown.lastError << "]\n";

    Message fourth;
    require(nextResultFor(machines, peer, "verifier-peer:4", fourth), "the unknown-operation answer arrives");
    require(fourth.id == "verifier-peer:4", "the failure answer correlates to its own request");
    require(!fourth.succeeded && fourth.hasError, "the failure is reported structurally");
    require(fourth.error.failure == ProtocolFailure::UnknownOperation, "the structured failure names its cause");
    require(fourth.error.executed == false, "the failure states that nothing was executed");

    // Disconnecting does not invent an outcome, and the engine keeps operating.
    ::close(descriptor);

    require(progressUntil(machines, [&session] { return session->isFinished(); }, 600),
            "the session settles after the peer closes");

    require(context->capabilities().localCapabilityCount() == 2,
            "the locally implemented capabilities are unaffected by the peer's disconnection");

        std::filesystem::remove_all(root);

}

} // namespace nativeCapabilityChecks
