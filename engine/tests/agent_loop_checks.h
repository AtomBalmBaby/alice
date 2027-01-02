//
// Shared fixture infrastructure and check declarations for the focused native
// agentic loop verification (Mission 11.1 and its follow-on missions).
//
// This header holds the reusable fixtures that the purpose-specific agent-loop
// check translation units need, so a harness is written once and shared rather
// than duplicated into each oversized test file. It contains the isolated local
// HTTP fixture server, the scripted-response representation, the requirement
// helper, the scratch-root helpers, the fixture provider configuration builders,
// the assembled fixture, the shutdown protocol and the request-inspection
// helpers, plus the declarations of every agent-loop check.
//
// The fixture server and its scripts are verification fixtures, labelled as
// such. No production network service, provider configuration, credential or
// live inference is involved. Every database lives in an isolated scratch
// directory created by the test itself.
//
#ifndef ALICE_ENGINE_AGENT_LOOP_CHECKS_H
#define ALICE_ENGINE_AGENT_LOOP_CHECKS_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "alice/engine/agent_loop.h"
#include "alice/engine/configuration_loader.h"
#include "alice/engine/database.h"
#include "alice/engine/inference_provider.h"
#include "alice/engine/json.h"
#include "alice/engine/mission_commander.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/openai_compatible_provider.h"
#include "alice/engine/outgoing_inference.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/protocol_session.h"
#include "alice/engine/tcp_transport.h"
#include "alice/engine/project_registry.h"
#include "alice/engine/provider_configuration.h"
#include "alice/engine/provider_connection.h"
#include "alice/engine/session.h"
#include "alice/engine/session_context.h"
#include "alice/engine/sqlite.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/threaded_registry.h"
#include "alice/engine/tool_repetition.h"

using namespace alice::engine;
using namespace alice::engine::agent;
using namespace alice::engine::connection;
using namespace alice::engine::queue;
using namespace alice::engine::protocol;
using namespace alice::engine::inference;
using namespace alice::engine::commander;
using namespace alice::engine::capabilities;
using namespace alice::engine::configuration;
using namespace alice::engine::provider;
using namespace alice::engine::database;
using namespace alice::engine::session;
using namespace alice::engine::context;
using namespace alice::engine::transport;

namespace agentLoopChecks
{

// One requirement counter shared across every agent-loop check translation
// unit, so the pass/fail accounting reported by main is identical to the
// single-file form. An inline variable is one object across translation units.
inline int agentTestFailures = 0;

inline void require(bool condition, const std::string& description)
{
    if (condition)
    {
        std::cout << "  OK: " << description << '\n';
        return;
    }

    ++agentTestFailures;
    std::cout << "  FAIL: " << description << '\n';
}

inline std::string scratchRoot(const std::string& checkName)
{
    return "/tmp/alice-native-engine-agent-loop-test-" + checkName + "-" + std::to_string(getpid());
}

inline void cleanup(const std::string& root)
{
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

// ---------------------------------------------------------------------------
// The isolated local HTTP fixture server (verification fixture). It serves a
// queue of scripted SSE responses, one per connection, and records every
// request body so the check can assert the actual model input.
// ---------------------------------------------------------------------------

struct ResponseScript
{
    std::vector<std::string> chunks;

    // When nonzero, the response chunks are served only after this delay, so
    // the request stands outstanding across a slow provider and the loop must
    // not accumulate further inference requests for the same session.
    std::int64_t delayMs = 0;
};
class FixtureHttpServer
{
public:
    FixtureHttpServer() = default;

    ~FixtureHttpServer()
    {
        stopping_.store(true);

        if (listener_ >= 0)
        {
            ::shutdown(listener_, SHUT_RDWR);
            ::close(listener_);
            listener_ = -1;
        }

        for (int socket : connectionSockets_)
        {
            ::shutdown(socket, SHUT_RDWR);
            ::close(socket);
        }

        if (acceptThread_.joinable())
            acceptThread_.join();

        for (std::thread& thread : connectionThreads_)
            if (thread.joinable())
                thread.join();
    }

    bool start(std::string& message)
    {
        message.clear();

        if (listener_ >= 0)
            return true;

        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);

        if (listener_ < 0)
        {
            message = "the fixture server could not create a listening socket";
            return false;
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;

        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
        {
            message = "the fixture server could not bind a loopback port";
            ::close(listener_);
            listener_ = -1;
            return false;
        }

        socklen_t length = sizeof(address);

        if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0)
        {
            message = "the fixture server could not read its bound port";
            return false;
        }

        port_ = ntohs(address.sin_port);

        if (::listen(listener_, 16) != 0)
        {
            message = "the fixture server could not listen";
            return false;
        }

        acceptThread_ = std::thread([this] { acceptLoop(); });
        return true;
    }

    std::uint16_t port() const { return port_.load(); }

    void pushScript(ResponseScript script)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        scripts_.push_back(std::move(script));
    }

    std::size_t connectionsHandled() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return connectionsHandled_;
    }

    // The number of connections whose response serving has completed: a served
    // response is finished information the loop observes in the records.
    std::size_t servedCount() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return served_;
    }

    std::vector<std::string> requestBodies() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return requestBodies_;
    }

private:
    void acceptLoop()
    {
        while (!stopping_.load())
        {
            const int socket = ::accept(listener_, nullptr, nullptr);

            if (socket < 0)
                return;

            {
                std::lock_guard<std::mutex> lock(mutex_);
                connectionSockets_.push_back(socket);
                ++connectionsHandled_;
            }

            connectionThreads_.push_back(std::thread([this, socket] { handleConnection(socket); }));
        }
    }

    void handleConnection(int socket)
    {
        std::string head;
        std::size_t contentLength = 0;

        while (head.find("\r\n\r\n") == std::string::npos)
        {
            char buffer[1024];
            const ssize_t received = ::recv(socket, buffer, sizeof(buffer), 0);

            if (received <= 0)
            {
                ::close(socket);
                return;
            }

            head.append(buffer, static_cast<std::size_t>(received));
        }

        const std::size_t headEnd = head.find("\r\n\r\n");

        std::string lower = head;
        for (char& character : lower)
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));

        const std::size_t lengthPosition = lower.find("content-length:");

        if (lengthPosition != std::string::npos)
        {
            const std::size_t digits = lengthPosition + 15;
            std::size_t end = head.find("\r\n", digits);
            if (end == std::string::npos)
                end = head.size();
            contentLength = std::strtoul(head.substr(digits, end - digits).c_str(), nullptr, 10);
        }

        std::string body;

        if (headEnd != std::string::npos && headEnd + 4 < head.size())
            body = head.substr(headEnd + 4);

        while (body.size() < contentLength)
        {
            char buffer[4096];
            const ssize_t received = ::recv(socket, buffer, sizeof(buffer), 0);

            if (received <= 0)
                break;

            body.append(buffer, static_cast<std::size_t>(received));
        }

        ResponseScript script;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            requestBodies_.push_back(body);

            if (!scripts_.empty())
            {
                script = scripts_.front();
                scripts_.erase(scripts_.begin());
            }
        }

        const std::string header =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Cache-Control: no-cache\r\n"
            "Connection: close\r\n\r\n";

        ::send(socket, header.data(), header.size(), 0);

        for (const std::string& chunk : script.chunks)
        {
            if (script.delayMs > 0)
                ::usleep(static_cast<unsigned int>(script.delayMs) * 1000u);
            ::send(socket, chunk.data(), chunk.size(), 0);
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++served_;
        }

        ::close(socket);
    }

    int listener_ = -1;
    std::atomic<bool> stopping_{ false };
    std::atomic<std::uint16_t> port_{ 0 };
    std::thread acceptThread_;
    std::vector<std::thread> connectionThreads_;
    std::vector<int> connectionSockets_;

    mutable std::mutex mutex_;
    std::vector<ResponseScript> scripts_;
    std::vector<std::string> requestBodies_;
    std::size_t connectionsHandled_ = 0;
    std::size_t served_ = 0;
};

inline std::string sseRecord(const std::string& payload)
{
    return "data: " + payload + "\n\n";
}

// A fixture provider configuration that does NOT take a reasoning count: the
// llamacpp identity is reachable but is not recognised as budget-capable
// (no strata marker, no usual port). The session's budget setting must never
// reach this provider, and no different budget substitutes for it.
inline std::shared_ptr<const ProviderConfiguration> fixtureProvidersWithoutBudget(std::uint16_t port)
{
    const std::string text =
        "{"
        "\"fixture-intent\": {"
        "  \"id\": \"fixture-intent\","
        "  \"label\": \"Fixture Intent Server\","
        "  \"modelName\": \"fixture-model\","
        "  \"provider\": \"llamacpp\","
        "  \"type\": \"intent\","
        "  \"apiHostname\": \"127.0.0.1\","
        "  \"apiPort\": " + std::to_string(port) + ","
        "  \"apiProtocol\": \"http\","
        "  \"apiPath\": \"/v1\","
        "  \"apiKey\": \"\"}}";

    json::Document document;
    std::string message;

    if (!json::Document::parse(text, document, message))
        return nullptr;

    auto configuration = std::make_shared<ProviderConfiguration>();

    if (!ProviderConfiguration::fromDocument(document, *configuration, message))
        return nullptr;

    return configuration;
}

inline std::shared_ptr<const ProviderConfiguration> fixtureProviders(std::uint16_t port)
{
    const std::string text =
        "{"
        "\"fixture-intent\": {"
        "  \"id\": \"fixture-intent\","
        "  \"label\": \"Fixture Strata Intent Server\","
        "  \"modelName\": \"fixture-model\","
        "  \"provider\": \"llamacpp\","
        "  \"type\": \"intent\","
        "  \"apiHostname\": \"127.0.0.1\","
        "  \"apiPort\": " + std::to_string(port) + ","
        "  \"apiProtocol\": \"http\","
        "  \"apiPath\": \"/v1\","
        "  \"apiKey\": \"\""
        "}}";

    json::Document document;
    std::string message;

    if (!json::Document::parse(text, document, message))
        return nullptr;

    auto configuration = std::make_shared<ProviderConfiguration>();

    if (!ProviderConfiguration::fromDocument(document, *configuration, message))
        return nullptr;

    return configuration;
}

// A scripted response that requests one native file tool call.
inline ResponseScript toolCallScript(const std::string& callId, const std::string& functionName,
                                    const std::string& argumentsJson)
{
    ResponseScript script;

    script.chunks.push_back(sseRecord(
        "{\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"" + callId +
        "\",\"function\":{\"name\":\"" + functionName + "\",\"arguments\":\"" + argumentsJson + "\"}}]}}]}"));

    script.chunks.push_back(sseRecord("{\"choices\":[{\"finish_reason\":\"tool_calls\"}]}"));
    script.chunks.push_back(sseRecord("[DONE]"));

    return script;
}

// A scripted response that produces a final assistant text.
inline ResponseScript finalTextScript(const std::string& text)
{
    ResponseScript script;

    script.chunks.push_back(sseRecord(
        "{\"choices\":[{\"delta\":{\"content\":\"" + text + "\"},\"finish_reason\":\"stop\"}]}"));
    script.chunks.push_back(sseRecord("[DONE]"));

    return script;
}

// One model-generated tool call carried by a scripted response: its own stable
// call identity, its own declared function name and its own committed argument
// set. The identity is the correlation the provider-facing tool result carries,
// so it is a real identity and never a stand-in for another field.
struct ScriptedToolCall
{
    std::string id;
    std::string functionName;
    std::string argumentsJson;
};

// A scripted response that requests several tool calls in one model response,
// each at its own index with its own identity, so one inference turn produces
// multiple tool invocations whose results must all settle before the next
// request is constructed and delivered together.
inline ResponseScript multiToolCallScript(const std::vector<ScriptedToolCall>& calls)
{
    ResponseScript script;

    protocol::Value callList = protocol::Value::array(std::vector<protocol::Value>());

    std::int64_t index = 0;

    for (const ScriptedToolCall& call : calls)
    {
        protocol::Value function = protocol::Value::object();
        function.setMember("name", protocol::Value::text(call.functionName));
        function.setMember("arguments", protocol::Value::text(call.argumentsJson));

        protocol::Value entry = protocol::Value::object();
        entry.setMember("index", protocol::Value::integer(index));
        entry.setMember("id", protocol::Value::text(call.id));
        entry.setMember("function", std::move(function));

        callList.push(std::move(entry));
        ++index;
    }

    protocol::Value delta = protocol::Value::object();
    delta.setMember("tool_calls", std::move(callList));

    protocol::Value choice = protocol::Value::object();
    choice.setMember("delta", std::move(delta));

    protocol::Value root = protocol::Value::object();
    root.setMember("choices", protocol::Value::array(std::vector<protocol::Value>{ std::move(choice) }));

    script.chunks.push_back(sseRecord(root.serialize()));
    script.chunks.push_back(sseRecord("{\"choices\":[{\"finish_reason\":\"tool_calls\"}]}"));
    script.chunks.push_back(sseRecord("[DONE]"));

    return script;
}

// A scripted response whose chunks are served only after a deliberate delay:
// the request stands outstanding across a slow provider. The delay reproduces
// the accumulation failure in which further inference requests are generated
// for the same session while one request is still executing.
inline ResponseScript delayedScript(const std::vector<std::string>& chunks,
                                   std::chrono::milliseconds delay)
{
    ResponseScript script;

    script.chunks = chunks;
    script.delayMs = delay.count();
    return script;
}

// ---------------------------------------------------------------------------
// Mission 11.8 verification fixtures: the participant declaration builders and
// a connected capability-providing participant over raw TCP.
// ---------------------------------------------------------------------------

// A participant declaration advertising one operation under one namespace.
inline CapabilityDeclaration participantOperationDeclaration(const std::string& namespaceName,
                                                        const std::string& origin,
                                                        const std::string& operationName,
                                                        bool participantRequired)
{
    CapabilityDeclaration declaration;
    declaration.namespaceName = namespaceName;
    declaration.description = "SYNTHETIC verification capability registered by a connected participant.";
    declaration.origin = origin;
    declaration.participantRequired = participantRequired;

    OperationDeclaration operation;
    operation.name = operationName;
    operation.description = "Read the named path through the participant's own environment.";
    operation.resultType = "participant_text";

    ParameterDeclaration parameter;
    parameter.name = "path";
    parameter.type = "string";
    parameter.description = "The path to read.";
    parameter.required = true;

    operation.parameters.push_back(parameter);

    declaration.operations.push_back(operation);

    return declaration;
}

// Whether one catalog carries a declaration of a namespace from one origin.
inline bool catalogCarriesOrigin(const std::vector<CapabilityDeclaration>& catalog,
                          const std::string& namespaceName, const std::string& origin)
{
    for (const CapabilityDeclaration& declaration : catalog)
        if (declaration.namespaceName == namespaceName && declaration.origin == origin)
        if (declaration.namespaceName == namespaceName && declaration.origin == origin)
            return true;

    return false;
}

// A connected capability-providing participant over raw TCP (verification
// fixture). It announces itself with its declared workspace root, declares its
// capabilities and answers inbound invocations with a marker identifying the
// participant that actually executed. Framing state is retained across reads,
// exactly as the protocol requires: one receive need not contain exactly one
// message. Disconnecting closes the connection; reconnecting is a fresh instance
// announcing the same participant identity and workspace, so the established
// project association is unchanged.
class ProtocolParticipantClient
{
public:
    ~ProtocolParticipantClient()
    {
        disconnect();
    }

    bool connect(std::uint16_t port, std::string& message)
    {
        message.clear();

        descriptor_ = ::socket(AF_INET, SOCK_STREAM, 0);

        if (descriptor_ < 0)
        {
            message = "the participant could not create a socket";
            return false;
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);

        if (::connect(descriptor_, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) != 0)
        {
            message = "the participant could not connect";
            ::close(descriptor_);
            descriptor_ = -1;
            return false;
        }

        return true;
    }

    void announce(const std::string& participant, const std::string& workspace)
    {
        participant_ = participant;

        Message hello;
        hello.kind = MessageKind::Hello;
        hello.hasParticipant = true;
        hello.participant = participant;

        if (!workspace.empty())
        {
            hello.hasWorkspace = true;
            hello.workspace = workspace;
        }

        send(hello);
    }

    void declare(const std::string& participant, const std::string& workspace,
                 const std::vector<CapabilityDeclaration>& declarations)
    {
        participant_ = participant;

        Message registration;
        registration.kind = MessageKind::Register;
        registration.hasParticipant = true;
        registration.participant = participant;
        registration.declarations = declarations;

        if (!workspace.empty())
        {
            registration.hasWorkspace = true;
            registration.workspace = workspace;
        }

        send(registration);
    }

    void startServing()
    {
        serving_.store(true);
        serveThread_ = std::thread([this] { serveLoop(); });
    }

    void disconnect()
    {
        serving_.store(false);

        if (descriptor_ >= 0)
        {
            ::shutdown(descriptor_, SHUT_RDWR);
            ::close(descriptor_);
            descriptor_ = -1;
        }

        if (serveThread_.joinable())
            serveThread_.join();
    }

    std::vector<std::string> servedOperations() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return served_;
    }

    // The participant's intended concise model-facing presentation for the
    // results it answers, supplied through the universal contract. Empty
    // leaves the compatible fallback.
    void setPresentation(const std::string& presentation)
    {
        presentation_ = presentation;
    }

private:
    bool send(const Message& message)
    {
        if (descriptor_ < 0)
            return false;

        ProtocolError error;
        const std::string payload = encodeMessage(message, error);

        if (!error.isNone())
            return false;

        FrameEncoder encoder;
        std::string frame;

        if (!encoder.encode(payload, frame, error))
            return false;

        std::size_t written = 0;

        while (written < frame.size())
        {
            const ssize_t sent = ::send(descriptor_, frame.data() + written, frame.size() - written, 0);

            if (sent <= 0)
                return false;

            written += static_cast<std::size_t>(sent);
        }

        return true;
    }

    void serveLoop()
    {
        while (serving_.load())
        {
            if (descriptor_ < 0)
                return;

            struct pollfd watch
            {
            };
            watch.fd = descriptor_;
            watch.events = POLLIN;

            if (::poll(&watch, 1, 50) <= 0)
                continue;

            std::vector<char> received;
            received.resize(8192);

            const ssize_t count = ::recv(descriptor_, received.data(), received.size(), 0);

            if (count <= 0)
                return;

            decoder_.feed(received.data(), static_cast<std::size_t>(count));

            Frame frame;
            ProtocolError error;

            while (true)
            {
                const FrameDecodeStatus status = decoder_.takeFrame(frame, error);

                if (status == FrameDecodeStatus::Complete)
                {
                    Message message;

                    if (decodeMessage(frame.payload, message, error) &&
                        message.kind == MessageKind::Invoke)
                        answer(message);
                }
                else if (status == FrameDecodeStatus::Rejected)
                    return;
                else
                    break;
            }
        }
    }

    void answer(const Message& invoke)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            served_.push_back(invoke.operation);
        }

        Message result;
        result.kind = MessageKind::Result;
        result.id = invoke.id;
        result.hasId = true;
        result.hasSettlement = true;
        result.succeeded = true;
        result.resultType = "participant_echo";

        Value content = Value::object();
        content.setMember("executedBy", Value::text(participant_));
        content.setMember("operation", Value::text(invoke.operation));

        result.content = content;

        // The participant's intended concise model-facing presentation, when one
        // is set, carried through the universal contract on the wire.
        if (!presentation_.empty())
            result.presentation = presentation_;

        send(result);
    }

    int descriptor_ = -1;
    std::string participant_;
    FrameDecoder decoder_{ 1u * 1024u * 1024u };
    std::atomic<bool> serving_{ false };
    std::thread serveThread_;
    mutable std::mutex mutex_;
    std::vector<std::string> served_;
    std::string presentation_;
};
// ---------------------------------------------------------------------------
// The assembled fixture: real subsystems over one isolated storage root. The
// AgentLoop and the ProviderConnection are admitted through the threaded
// registry and execute on their own independent OS threads. The capability
// executions run on the registered-instance list processor as their own
// existing infrastructure.
// ---------------------------------------------------------------------------

struct AgentFixture
{
    ThreadedRegistry workers;
    // One outgoing inference queue per session, associated with that session's
    // agent loop and provider connection.
    std::unordered_map<std::string, std::shared_ptr<OutgoingInferenceQueue>> queues_;
    InferenceProviderRegistry providers;
    CapabilityRegistry capabilities;
    ConfigurationStore configuration;
    SessionReadinessStore sessionReadiness;
    NowTracker nowTracker;
    std::shared_ptr<DatabaseScope> scope;
    std::shared_ptr<SessionStore> store;
    // The context manager: the sole authority for session context. Every
    // session-backed inference request obtains its context from it.
    std::shared_ptr<ContextManager> contextManager;
    std::unique_ptr<NativeFileManipulationCapability> fileCapability;
    std::unique_ptr<NativeBashCapability> bashCapability;
    // Mission 3: the one authoritative native file-reading capability, registered so
    // its read operation reaches the model-facing catalog for the autonomous cycle.
    std::unique_ptr<NativeFileReadCapability> fileReadCapability;
    // The project registry and the workspace resolution (Mission 11.7 defect
    // correction): the loop's persistent Bash session establishes a command's
    // working directory through the session's project association.
    projects::ProjectRegistry projectRegistry;
        projects::WorkspaceResolver workspaceResolver{&projectRegistry};
    // Mission 11.8: the protocol listener admitting remote participants over the
    // existing TCP transport and protocol session infrastructure. One protocol
    // context shares the fixture's single capability registry, so the local native
    // capabilities and the remotely registered participants live in the same
    // registry: no second registry or routing mechanism exists.
    std::shared_ptr<ProtocolContext> protocolContext;
    std::shared_ptr<ConnectionDirectory> protocolDirectory;
    ListenerReadinessStore protocolReadiness;
    std::shared_ptr<TcpListener> protocolListener;
    std::string scopeName = "agent-loop-test";
    std::string scratch;
    // Distinct observation identities so helper observations never consume
    // completions addressed to the engine's own state machines.
    std::uint64_t observationCounter_ = 0;
    // Destruction order matters: members are destroyed in reverse declaration
    // order. The state machine list holds the protocol sessions, whose
    // destructors retire their remote registrations through the capability
    // registry and detach through the protocol context. Those must therefore
    // outlive the list, so the list is declared last and destroyed last —
    // after every registry, context and capability it references.
    StateMachineList machines;

    // The session's outgoing inference queue, established with that session's
    // agent loop and provider connection (Mission 11.1, §6).
    OutgoingInferenceQueue* queueFor(const std::string& sessionId)
    {
        const auto found = queues_.find(sessionId);

        if (found != queues_.end())
            return found->second.get();

        auto queue = std::make_shared<OutgoingInferenceQueue>();
        queues_[sessionId] = queue;

        return queue.get();
    }

    std::size_t submittedCount(const std::string& sessionId) const
    {
        const auto found = queues_.find(sessionId);
        return found == queues_.end() ? 0 : found->second->submittedCount();
    }

    std::size_t deliveredCount(const std::string& sessionId) const
    {
        const auto found = queues_.find(sessionId);
        return found == queues_.end() ? 0 : found->second->deliveredCount();
    }

    bool makeStore(const std::string& root)
    {
        std::filesystem::create_directories(root);

        const std::string path = (std::filesystem::path(root) / (scopeName + ".db")).string();

        scope = std::make_shared<DatabaseScope>(scopeName, path, sqlite::ConnectionSettings(), 64, nullptr);

        std::uint64_t handleId = 0;
        SubmissionFailure failure;

        const bool submitted = scope->submit(
            [path](sqlite::Connection& connection, OperationResult& result)
            {
                sqlite::ErrorInfo error;

                if (!connection.open(path, error))
                {
                    result.succeeded = false;
                    result.sqliteCode = error.code;
                    result.message = error.describe();
                    return;
                }

                if (!connection.applySettings(sqlite::ConnectionSettings(), error))
                {
                    result.succeeded = false;
                    result.message = error.describe();
                    return;
                }

                SchemaOutcome outcome;

                if (!initializeSchema(connection, demonstrationSchemaVersion, outcome))
                {
                    result.message = outcome.message;
                    return;
                }

                std::string message;

                if (!initializeSessionSchema(connection, message))
                {
                    result.message = message;
                    return;
                }

                result.succeeded = true;
            },
                        handleId, failure, "fixture-schema");

        if (!submitted)
            return false;

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
                        if (scope->takeCompletedFor("fixture-schema", record) && record.id == handleId)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        if (record.status != OperationStatus::Succeeded)
            return false;

        store = std::make_shared<SessionStore>(scope, nullptr);
        sessionReadiness.publishReady(scopeName, store);

        return true;
    }

    bool assemble(FixtureHttpServer& server, const std::string& root)
    {
        scratch = root;
        std::filesystem::create_directories(root);

        if (!makeStore(root))
            return false;

        std::string message;

        if (!providers.addProvider(std::make_shared<OpenAiCompatibleProvider>(), message))
        {
            std::cout << "  provider registration failed: " << message << '\n';
            return false;
        }

        auto providerConfiguration = fixtureProviders(server.port());

        if (providerConfiguration == nullptr)
        {
            std::cout << "  the fixture provider configuration could not be built\n";
            return false;
        }

        configuration.publishProviders(providerConfiguration);
        configuration.publishSuccess();

        // The context manager over the existing session store readiness: the
        // sole authority for session context construction.
        contextManager = std::make_shared<ContextManager>(machines, nullptr, scopeName,
                                                           sessionReadiness, &nowTracker,
                                                           nullptr, ContextSelectionPolicy(),
                                                           &capabilities);
        machines.admit(contextManager);

        FileManipulationSettings fileSettings;
        fileSettings.baseDirectory = root;
        // Mission 11.7/11.8: workspace-relative paths resolve through the
        // originating session's project association, exactly as production does.
        fileSettings.workspaceResolver = &workspaceResolver;

        // Mission 8: the fixture's stale-fingerprint recovery resolves this
        // fixture's own published store, exactly as production resolves the
        // engine scope's published store.
        fileSettings.sessionStoreResolver = [this](const std::string& sessionId)
        {
            (void)sessionId;
            return store;
        };

        fileCapability = std::make_unique<NativeFileManipulationCapability>(machines, fileSettings);

        ProtocolError registrationError;

        if (!capabilities.registerLocal("native-engine", fileCapability->declaration(), fileCapability.get(),
                                        registrationError))
        {
            std::cout << "  file capability registration failed: " << registrationError.describe() << '\n';
            return false;
        }

        // The engine's own bash capability: its registration puts bash.run into the
        // model-facing catalog, so a model-originated bash_run call resolves against
        // the engine itself rather than depending on a bridged participant.
        // Mission 7: the bash capability establishes each session's working
        // directory through the originating session's project association.
        NativeBashSettings bashFixtureSettings;
        bashFixtureSettings.workspaceResolver = &workspaceResolver;
        // Mission 7: committed execution evidence retrieval resolves through
        // this fixture's session store. No second evidence database exists.
        std::shared_ptr<SessionStore> fixtureStore = store;
        bashFixtureSettings.storeResolver = [fixtureStore](const std::string& sessionId)
        {
            (void)sessionId;
            return fixtureStore;
        };

        bashCapability = std::make_unique<NativeBashCapability>(machines, bashFixtureSettings);

        ProtocolError bashRegistrationError;

        if (!capabilities.registerLocal("native-engine", bashCapability->declaration(),
                                         bashCapability.get(), bashRegistrationError))
        {
            std::cout << "  bash registration failed: " << bashRegistrationError.describe() << '\n';
            return false;
        }
// Mission 8: the consolidated native file-manipulation capability serves the
        // editing operations of the autonomous cycle.

        // Mission 3: the one authoritative native file-reading capability.
        FileReadSettings fileReadSettings;
        fileReadSettings.baseDirectory = root;
        fileReadSettings.workspaceResolver = &workspaceResolver;

        fileReadCapability = std::make_unique<NativeFileReadCapability>(machines, fileReadSettings);

        ProtocolError fileReadRegistrationError;

        if (!capabilities.registerLocal("native-engine", fileReadCapability->declaration(),
                                        fileReadCapability.get(), fileReadRegistrationError))
        {
            std::cout << "  file-reading registration failed: " << fileReadRegistrationError.describe() << '\n';
            return false;
        }

        // Mission 11.8: one protocol context sharing the fixture's single
        // capability registry, with the established project authorities bound.
        protocolContext = std::make_shared<ProtocolContext>(ProtocolSessionSettings(), &capabilities);
        protocolContext->capabilities().setProjectAuthority(&projectRegistry);
        protocolContext->capabilities().setWorkspaceResolver(&workspaceResolver);

        protocolDirectory = std::make_shared<ConnectionDirectory>();

        TcpTransportSettings protocolTransport;
        protocolTransport.port = 0;
        protocolTransport.transferChunkBytes = 4096;

        protocolListener = machines.create<TcpListener>(protocolTransport, machines, protocolDirectory,
                                                        protocolReadiness,
            [this](ConnectionId id, Socket socket, Endpoint local, Endpoint remote,
                   const std::shared_ptr<ConnectionDirectory>& connections,
                   const TcpTransportSettings& settings) -> std::shared_ptr<TcpConnection>
            {
                return std::make_shared<ProtocolSession>(id, std::move(socket), local, remote,
                                                         connections, settings, protocolContext);
            });

        // The remote router: the registry established the routing target from the
        // originating session's project identity; the owning session routes the
        // invocation over the participant's connection.
        capabilities.setRemoteRouter([this](const InvocationRequest& request,
                                            InvocationOutcome& output,
                                            ProtocolError& error) {
            std::string owner = request.targetParticipant;

            if (owner.empty())
                owner = capabilities.participantForOperation(request.operation);

            if (owner.empty())
            {
                error.failure = ProtocolFailure::UnknownOperation;
                error.message = "no capability provides " + request.operation;
                error.executed = false;
                return false;
            }

            const std::shared_ptr<ProtocolSession> ownerSession =
                protocolContext->sessionForParticipant(owner);

            if (ownerSession == nullptr)
            {
                error.failure = ProtocolFailure::ParticipantGone;
                error.message = "the participant providing " + request.operation +
                                " is no longer connected";
                error.executed = false;
                error.retryable = true;
                return false;
            }

            if (!ownerSession->routeRemote(request, error))
                return false;

            output.deferred = true;
            return true;
        });
        return true;
    }

    // Mission 13.3: assemble the fixture engine with an explicitly chosen
    // provider configuration, so a check can exercise a provider that does
    // not take a reasoning count.
    bool assembleWith(const std::shared_ptr<const ProviderConfiguration>& providerConfiguration,
                      const std::string& root)
    {
        scratch = root;
        std::filesystem::create_directories(root);

        if (!makeStore(root))
            return false;

        std::string message;

        if (!providers.addProvider(std::make_shared<OpenAiCompatibleProvider>(), message))
        {
            std::cout << "  provider registration failed: " << message << '\n';
            return false;
        }

        configuration.publishProviders(providerConfiguration);
        configuration.publishSuccess();

        contextManager = std::make_shared<ContextManager>(machines, nullptr, scopeName,
                                                           sessionReadiness, &nowTracker,
                                                           nullptr, ContextSelectionPolicy(),
                                                           &capabilities);
        machines.admit(contextManager);

        FileManipulationSettings fileFixtureSettings;
        fileFixtureSettings.baseDirectory = root;
        fileFixtureSettings.workspaceResolver = &workspaceResolver;

        fileCapability = std::make_unique<NativeFileManipulationCapability>(machines, fileFixtureSettings);

        ProtocolError registrationError;

        if (!capabilities.registerLocal("native-engine", fileCapability->declaration(), fileCapability.get(),
                                        registrationError))
        {
            std::cout << "  file capability registration failed: " << registrationError.describe() << '\n';
            return false;
        }

        FileReadSettings fileReadSettings;
        fileReadSettings.baseDirectory = root;
        fileReadSettings.workspaceResolver = &workspaceResolver;

        fileReadCapability = std::make_unique<NativeFileReadCapability>(machines, fileReadSettings);

        ProtocolError fileReadRegistrationError;

        if (!capabilities.registerLocal("native-engine", fileReadCapability->declaration(),
                                        fileReadCapability.get(), fileReadRegistrationError))
        {
            std::cout << "  file-read registration failed: " << fileReadRegistrationError.describe() << '\n';
            return false;
        }

        protocolContext = std::make_shared<ProtocolContext>(ProtocolSessionSettings(), &capabilities);
        protocolContext->capabilities().setProjectAuthority(&projectRegistry);
        protocolContext->capabilities().setWorkspaceResolver(&workspaceResolver);

        protocolDirectory = std::make_shared<ConnectionDirectory>();

        TcpTransportSettings protocolTransport;
        protocolTransport.port = 0;
        protocolTransport.transferChunkBytes = 4096;

        protocolListener = machines.create<TcpListener>(protocolTransport, machines, protocolDirectory,
                                                        protocolReadiness,
            [this](ConnectionId id, Socket socket, Endpoint local, Endpoint remote,
                   const std::shared_ptr<ConnectionDirectory>& connections,
                   const TcpTransportSettings& settings) -> std::shared_ptr<TcpConnection>
            {
                return std::make_shared<ProtocolSession>(id, std::move(socket), local, remote,
                                                         connections, settings, protocolContext);
            });

        capabilities.setRemoteRouter([this](const InvocationRequest& request,
                                            InvocationOutcome& output,
                                            ProtocolError& error) {
            std::string owner = request.targetParticipant;

            if (owner.empty())
                owner = capabilities.participantForOperation(request.operation);

            if (owner.empty())
            {
                error.failure = ProtocolFailure::UnknownOperation;
                error.message = "no capability provides " + request.operation;
                error.executed = false;
                return false;
            }

            const std::shared_ptr<ProtocolSession> ownerSession =
                protocolContext->sessionForParticipant(owner);

            if (ownerSession == nullptr)
            {
                error.failure = ProtocolFailure::ParticipantGone;
                error.message = "the participant providing " + request.operation +
                    " is no longer connected";
                error.executed = false;
                error.retryable = true;
                return false;
            }

            if (!ownerSession->routeRemote(request, error))
                return false;

            output.deferred = true;
            return true;
        });

        return true;
    }

    // The agentic loop admitted for independent execution through the registry.
    // The repetition admission guard the loop hands to its dispatched tool
    // workers (the ported Twinny repeat guard). Null leaves admission
    // unguarded as before.
    std::shared_ptr<AgentLoop> makeLoop(const std::string& sessionId,
                                         alice::engine::workers::ToolRepetitionGuard* guard = nullptr,
                                         const AgentLoopSettings* settingsOverride = nullptr)
    {
        AgentLoopSettings settings;
        settings.pollingInterval = std::chrono::milliseconds(20);
        settings.observationTimeout = std::chrono::milliseconds(15000);
        settings.defaultProviderSelection = "fixture-intent";
        settings.defaultModelSelection = "fixture-model";

        if (settingsOverride != nullptr)
            settings = *settingsOverride;

        auto loop = std::make_shared<AgentLoop>(workers, settings, sessionId, store, &capabilities,
                                               queueFor(sessionId), &nowTracker, contextManager.get(),
                                               &workspaceResolver);
        loop->applyConfiguredDefault();

        // The repetition admission guard is established with the loop before
        // it is admitted for independent execution.
        if (guard != nullptr)
            loop->setToolRepetitionGuard(guard);

        workers.registerThread("agent-loop-" + sessionId, loop);

        return loop;
    }

    // The provider connection admitted for independent execution; it consumes
    // the outgoing inference queue through the production provider interface.
    // The session's Mission Commander registry is supplied when the check
    // exercises a recovery the connection notifies after its WAS commitment;
    // without one nothing is published and the connection stands alone.
    std::shared_ptr<ProviderConnection> makeConnection(const std::string& sessionId,
                                                        MissionCommanderRegistry* commanders = nullptr)
    {
        ProviderConnectionSettings settings;
        settings.providerSelection = "fixture-intent";
        settings.modelOverride = "fixture-model";
        settings.pollInterval = std::chrono::milliseconds(20);
        settings.idleTimeout = std::chrono::milliseconds(5000);
        settings.totalTimeout = std::chrono::milliseconds(30000);

        auto connection = std::make_shared<ProviderConnection>(settings, sessionId, queueFor(sessionId),
                                           providers, &configuration, &capabilities, store,
                                           &nowTracker, commanders);

        workers.registerThread("provider-connection-" + sessionId, connection);

        return connection;
    }

    // Mission 13.3: the loop status reports the session's held setting.
    bool statusReports(std::shared_ptr<AgentLoop> loop, std::optional<std::int64_t> expected)
    {
        const AgentStatus status = loop->status();

        return status.reasoningBudgetTokens == expected;
    }

    bool createSession(const std::string& sessionId)
    {
        const std::string owner = "test-create-" + std::to_string(++observationCounter_);
        auto submitted = store->createSession(sessionId, scopeName, sessionId, std::string(), "{}", owner);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == submitted.handle)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        return record.status == OperationStatus::Succeeded;
    }

    // A session explicitly associated with a registered project identity, and
    // its association recorded with the workspace resolution (Mission 11.7,
    // §4 and §5).
    bool createProjectSession(const std::string& sessionId, const std::string& projectScope)
    {
        const std::string owner = "test-create-" + std::to_string(++observationCounter_);
        auto submitted = store->createSession(sessionId, projectScope, sessionId, std::string(), "{}", owner);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == submitted.handle)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        workspaceResolver.rememberSessionProject(sessionId, projectScope);

        return record.status == OperationStatus::Succeeded;
    }

    std::size_t countRecords(const std::string& sessionId, const std::string& kind)
    {
        // Owner-addressed observation: this helper must never consume a
        // completion addressed to another submitter.
        const std::string owner = "test-count-" + std::to_string(++observationCounter_);
        auto submitted = store->fetchHistory(sessionId, 0, kind, 1024, owner);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == submitted.handle)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        if (record.status != OperationStatus::Succeeded || submitted.outcome == nullptr)
            return 0;

        return submitted.outcome->records.size();
    }

    bool waitForRecordCount(const std::string& sessionId, const std::string& kind,
                            std::size_t expected, int timeoutMs)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (countRecords(sessionId, kind) >= expected)
                return true;

            // The capability executions progress on the registered-instance
            // processor; pumping it here keeps record waits honest.
            machines.processOnce();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        return countRecords(sessionId, kind) >= expected;
    }

    // Commit one durable record directly through the existing persistence
    // boundary, exactly as an interrupted prior process would leave it.
    bool commitRecord(const std::string& sessionId, const std::string& recordId,
                      const std::string& kind, const std::string& role,
                      const std::string& requestId, const std::string& parentId,
                      const std::string& content, const std::string& payload)
    {
        const std::string owner = "test-commit-" + std::to_string(++observationCounter_);
        auto appended = store->appendRecord(sessionId, recordId, kind, role, requestId,
                                            parentId, content, payload, owner);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == appended.handle)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        return record.status == OperationStatus::Succeeded;
    }

    // The committed records of one kind, read through the existing persistence
    // boundary with an owner-addressed observation.
    std::vector<SessionRecord> recordsOf(const std::string& sessionId,
                                                  const std::string& kind)
    {
        const std::string owner = "test-records-" + std::to_string(++observationCounter_);
        auto submitted = store->fetchHistory(sessionId, 0, kind, 1024, owner);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == submitted.handle)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        if (record.status != OperationStatus::Succeeded || submitted.outcome == nullptr)
            return {};

        return submitted.outcome->records;
    }

    std::vector<std::string> toolResultPayloads(const std::string& sessionId)
    {
        // Owner-addressed observation: this helper must never consume a
        // completion addressed to another submitter.
        const std::string owner = "test-results-" + std::to_string(++observationCounter_);
        auto submitted = store->fetchHistory(sessionId, 0, recordToolResult, 16, owner);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == submitted.handle)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        std::vector<std::string> payloads;

        if (record.status == OperationStatus::Succeeded && submitted.outcome != nullptr)
            for (const SessionRecord& entry : submitted.outcome->records)
                payloads.push_back(entry.payload);

        return payloads;
    }

    // Pump the registered-instance list processor while the independently
    // executing threads run on their own.
    bool drive(const std::function<bool()>& condition, int timeoutMs)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (condition())
                return true;

            machines.processOnce();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        return condition();
    }

    // Mission 11.8: the protocol listener's bound endpoint port.
    std::uint16_t protocolPort() const
    {
        return protocolListener != nullptr
            ? static_cast<std::uint16_t>(protocolListener->boundEndpoint().port)
            : static_cast<std::uint16_t>(0);
    }

    // Mission 11.8: the protocol listener becoming ready.
    bool protocolReady(int timeoutMs = 20000)
    {
        return drive([&] { return protocolReadiness.isReady(); }, timeoutMs);
    }

    // Mission 11.8: request settlement of the protocol listener and its admitted
    // sessions, then drive the registered instances until they settle, so no
    // session publishes against a released context during fixture teardown.
    bool settleProtocol(int timeoutMs = 20000)
    {
        if (protocolListener != nullptr)
            protocolListener->requestState(alice::engine::system::SHUTDOWN);

        for (const ConnectionStatus& status : protocolDirectory->statuses())
        {
            const std::shared_ptr<TcpConnection> connection = protocolDirectory->tryAcquire(status.id);

            if (connection)
                connection->requestState(alice::engine::system::SHUTDOWN);
        }

        return drive([&] { return protocolDirectory->liveCount() == 0; }, timeoutMs);
    }

    // An unassociated legacy session: its persisted scope is the established
    // absence value, and its association is recorded as that absence (Mission 11.8).
    bool createLegacySession(const std::string& sessionId)
    {
        const std::string owner = "test-create-" + std::to_string(++observationCounter_);
        auto submitted = store->createSession(sessionId, projects::unassociatedScope, sessionId,
                                             std::string(), "{}", owner);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == submitted.handle)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        workspaceResolver.rememberSessionProject(sessionId, projects::unassociatedScope);

        return record.status == OperationStatus::Succeeded;
    }

    std::string readFileText(const std::string& path)
    {
        std::ifstream stream(path);
        std::string text;
        std::getline(stream, text);
        return text;
    }
};

// Shutdown protocol: request shutdown of the registered instances, let their
// own shutdown states execute, join their terminated execution threads and
// retire them safely.
inline void shutDown(AgentFixture& fixture)
{
    fixture.workers.requestShutdown();
    fixture.workers.requestShutdown();
    fixture.workers.joinAndRetire();
}

// Extract the messages array from a recorded OpenAI-compatible request body.
inline std::vector<Value> requestMessages(const std::string& body)
{
    json::Document document;
    std::string message;

    std::vector<Value> messages;

    if (!json::Document::parse(body, document, message))
        return messages;

    const json::Node& root = document.root();
    const json::Node* messageList = root.member("messages");

    if (messageList == nullptr || !messageList->isArray())
        return messages;

    // Convert through the protocol value tree for convenient inspection.
    for (const json::Node& entry : messageList->children())
    {
        Value value = Value::object();

        const json::Node* role = entry.member("role");
        const json::Node* content = entry.member("content");

        if (role != nullptr && role->isString())
        {
            std::string text;
            role->asString(text, message);
            value.setMember("role", Value::text(text));
        }

        if (content != nullptr && content->isString())
        {
            std::string text;
            content->asString(text, message);
            value.setMember("content", Value::text(text));
        }

        const json::Node* toolCallId = entry.member("tool_call_id");
        if (toolCallId != nullptr && toolCallId->isString())
        {
            std::string text;
            toolCallId->asString(text, message);
            value.setMember("tool_call_id", Value::text(text));
        }

        const json::Node* toolCalls = entry.member("tool_calls");
        if (toolCalls != nullptr && toolCalls->isArray() && !toolCalls->children().empty())
        {
            const json::Node& call = toolCalls->children().front();
            const json::Node* callId = call.member("id");
            const json::Node* function = call.member("function");

            if (callId != nullptr && callId->isString())
            {
                std::string text;
                callId->asString(text, message);
                value.setMember("tool_call_id", Value::text(text));
            }

            if (function != nullptr && function->isObject())
            {
                const json::Node* name = function->member("name");
                const json::Node* arguments = function->member("arguments");

                if (name != nullptr && name->isString())
                {
                    std::string text;
                    name->asString(text, message);
                    value.setMember("tool_name", Value::text(text));
                }

                if (arguments != nullptr && arguments->isString())
                {
                    std::string text;
                    arguments->asString(text, message);
                    value.setMember("tool_arguments", Value::text(text));
                }
            }
        }


        messages.push_back(std::move(value));
    }

    return messages;
}

// Whether one provider-facing message carries a given role and exact content.
// A supervisory instruction is projected as a system message, so its delivery is
// observed in the actual request body rather than inferred from queue
// accounting.
inline bool hasAssistantToolCall(const std::vector<Value>& messages, const std::string& callId,
                          const std::string& functionName)
{
    for (const Value& message : messages)
    {
        std::string role;
        std::string id;
        std::string name;

        if (message.member("role") != nullptr)
            message.member("role")->asString(role);
        if (message.member("tool_call_id") != nullptr)
            message.member("tool_call_id")->asString(id);
        if (message.member("tool_name") != nullptr)
            message.member("tool_name")->asString(name);

        if (role == "assistant" && id == callId && name == functionName)
            return true;
    }

    return false;
}

inline bool hasToolResult(const std::vector<Value>& messages, const std::string& callId)
{
    for (const Value& message : messages)
    {
        std::string role;
        std::string id;

        if (message.member("role") != nullptr)
            message.member("role")->asString(role);
        if (message.member("tool_call_id") != nullptr)
            message.member("tool_call_id")->asString(id);

        if (role == "tool" && id == callId)
            return true;
    }

    return false;
}

inline bool hasUserMessage(const std::vector<Value>& messages, const std::string& content)
{
    for (const Value& message : messages)
    {
        std::string role;
        std::string text;

        if (message.member("role") != nullptr)
            message.member("role")->asString(role);
        if (message.member("content") != nullptr)
            message.member("content")->asString(text);

        if (role == "user" && text == content)
            return true;
    }

    return false;
}

inline bool hasMessageWithContent(const std::vector<Value>& messages, const std::string& role,
                          const std::string& content)
{
    for (const Value& message : messages)
    {
        std::string messageRole;
        std::string text;

        if (message.member("role") != nullptr)
            message.member("role")->asString(messageRole);
        if (message.member("content") != nullptr)
            message.member("content")->asString(text);

        if (messageRole == role && text == content)
            return true;
    }

    return false;
}

// The trailing sequence of an arranged request identity, for asserting that a
// recreated loop's identities continue from the committed position.
inline std::int64_t identitySequence(const std::string& requestId, const std::string& prefix)
{
    if (requestId.rfind(prefix, 0) != 0)
    if (requestId.rfind(prefix, 0) != 0)
        return -1;

    const std::string digits = requestId.substr(prefix.size());

    std::int64_t value = 0;
    for (char character : digits)
    {
        if (character < '0' || character > '9')
            return -1;
        value = value * 10 + (character - '0');
    }

    return value;
}

// Build one scripted model response requesting a single tool call through the
// engine's value serializer, so the argument text is carried as the JSON string
// the provider decodes and no hand-escaped quotation can corrupt the fixture.
inline ResponseScript toolCallFixtureScript(const std::string& callId, const std::string& functionName,
                                      const std::string& argumentsText)
{
    Value function = Value::object();
    function.setMember("name", Value::text(functionName));
    function.setMember("arguments", Value::text(argumentsText));

    Value call = Value::object();
    call.setMember("index", Value::integer(0));
    call.setMember("id", Value::text(callId));
    call.setMember("function", std::move(function));

    Value delta = Value::object();
    delta.setMember("tool_calls", Value::array(std::vector<Value>{ std::move(call) }));

    Value choice = Value::object();
    choice.setMember("delta", std::move(delta));

    Value root = Value::object();
    root.setMember("choices", Value::array(std::vector<Value>{ std::move(choice) }));

    ResponseScript script;
    script.chunks.push_back(sseRecord(root.serialize()));
    script.chunks.push_back(sseRecord("{\"choices\":[{\"finish_reason\":\"tool_calls\"}]}"));
    script.chunks.push_back(sseRecord("[DONE]"));

    return script;
}

// Build one committed tool-invocation payload through the engine's own value
// representation and serializer — never hand-escaped text — and validate the
// serialized fixture by parsing it back before it is submitted to the session
// database. A malformed fixture fails explicitly here, at fixture
// construction, and never masquerades as an agent-loop recovery failure.
inline std::string invocationFixturePayload(const std::string& callId, const std::string& functionName,
                                     const std::string& operation, const std::string& path,
                                      const std::string& content, std::string& message)
{
    message.clear();
    message.clear();

    Value arguments = Value::object();
    arguments.setMember("path", Value::text(path));
    arguments.setMember("content", Value::text(content));

    Value payload = Value::object();
    payload.setMember("index", Value::integer(0));
    payload.setMember("callId", Value::text(callId));
    payload.setMember("functionName", Value::text(functionName));
    payload.setMember("operation", Value::text(operation));
    payload.setMember("operationResolved", Value::boolean(true));
    payload.setMember("receiver", Value::text(""));
    payload.setMember("arguments", std::move(arguments));
    payload.setMember("argumentsParsed", Value::boolean(true));
    payload.setMember("complete", Value::boolean(true));
    payload.setMember("problem", Value::text(""));

    const std::string text = payload.serialize();

    // The serialized fixture must parse back into the same coherent object the
    // agentic loop will read: a complete invocation carrying its identity,
    // operation and arguments.
    json::Document document;

    if (!json::Document::parse(text, document, message))
    {
        message = "the tool invocation fixture did not serialize into valid JSON: " + message;
        return std::string();
    }

    if (document.root().type() != json::Type::Object)
    {
        message = "the tool invocation fixture is not a JSON object";
        return std::string();
    }

    std::string operationValue;
    const json::Node* operationNode = document.root().member("operation");

    if (operationNode == nullptr || !operationNode->asString(operationValue, message) ||
        operationValue.empty())
    {
        message = "the tool invocation fixture carries no operation";
        return std::string();
    }

    bool complete = false;
    const json::Node* completeNode = document.root().member("complete");

    if (completeNode == nullptr || !completeNode->asBoolean(complete, message) || !complete)
    {
        message = "the tool invocation fixture does not carry a complete invocation";
        return std::string();
    }

    const json::Node* argumentsNode = document.root().member("arguments");

    if (argumentsNode == nullptr || !argumentsNode->isObject())
    {
        message = "the tool invocation fixture carries no argument object";
        return std::string();
    }

    return text;
}


// ---------------------------------------------------------------------------
// Check declarations. Every agent-loop check is declared here and defined in
// its purpose-specific translation unit, so all checks share one fixture
// harness and one requirement counter.
// ---------------------------------------------------------------------------

// Mission 11.1 core agentic-cycle checks.
void checkEndToEnd();
void checkMultipleCycles();
void checkFailedTool();
void checkPauseResume();
void checkPendingDispositions();
void checkCancellation();
void checkGracefulShutdown();
void checkMultipleSessions();
void checkRestartRecovery();
void checkSettledResultsAreHistory();
void checkIncompleteToolCall();
void checkFailedRequest();
void checkSlowProviderSingleRequestGate();
void checkMultipleInvocationsSettleBeforeNextRequest();
void checkPausePreservesOutstandingInformation();
void checkFailedRequestPreservesOutstandingInformation();
void checkSupervisoryInstructionReachesNextRequest();
void checkIndependentSessionsConcurrentProgress();
void checkRequestIdentityUniqueness();
void checkExistingSessionInstruction();
void checkRecoveryCycle();

// Mission 11.6 context-authority checks.
void checkContextAuthority();
void checkCapacityCommunication();
void checkInstructionCommitOnceAcrossRecreation();

// Mission 7 / 11.7 bash and project-workspace checks.
void checkBashRunEndToEnd();
void checkBashProjectWorkspace();
void checkBashOutputRetrieval();

// Mission 11.8 project-aware capability routing checks.
void checkProjectCapabilityRouting();
void checkLegacySessionRouting();

// Mission 8 autonomous native file-edit cycle check.
void checkFileEditCycle();

// Tool repetition intervention checks.
void checkToolRepetitionInterception();
void checkToolRepetitionInterleaved();
void checkRepetitionCorrectiveInstruction(bool autoContinue);
void checkProgressiveRepetitionIntervention();
void checkReadFragmentationCorrective();

// Mission 21 provider-rejected tool recovery check.
void checkRejectedToolCallRecovery();

// Mission 13.3 session-level reasoning budget checks.
void checkReasoningBudgetRequestParameters();
void checkReasoningBudgetOffLadderRefused();
void checkReasoningBudgetUnsupportedProvider();

// Universal and external capability presentation checks.
void checkUniversalResultPresentation();
void checkExternalCapabilityPresentation();
// Mission 12 managed-Bash presentation and retained-output checks.
void checkBashPresentationBounded();
void checkBashRetainedSearch();
void checkBashRetainedPagination();

// Recovery pagination and durable delivery-obligation checks.
void checkRecoveryPaginationDoesNotRedispatch();
void checkDurableWithholdingAcrossRecreation();
void checkFailedReconstructionIsActionableAndNotRepeated();
void checkExcludedPendingResultNeverSubmitsInference();
void checkProtectedCandidateRecoversPendingDelivery();

}

#endif // ALICE_ENGINE_AGENT_LOOP_CHECKS_H
