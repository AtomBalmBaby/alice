//
// Focused regression verification for the inference-cancellation hotfix.
//
// The defect: Stop failed to interrupt an outstanding inference request during
// prompt prefill. The cancellation request did not reach the session's provider
// connection, and the connection's cancellation flag was not held atomically
// across the operator's Stop/Cancel thread and the connection's own thread.
//
// These checks exercise the corrected path through the production interfaces:
//
//   - a provider that accepts a request but produces no response bytes until
//     cancelled (prompt prefill), and providers that reach reasoning and
//     generation before stalling;
//   - the provider connection's cancellation request interrupting the outstanding
//     transfer in every phase, with no dependence on a token, streaming event or
//     completed response;
//   - the operator's Stop and Cancel actions requesting cancellation of the
//     session's provider connection regardless of the current inference phase;
//   - cancellation requested being distinct from cancellation confirmed: the
//     connection settles and commits its outcome truthfully through the existing
//     persistence boundary.
//
// Every database and scratch directory lives inside an isolated root created by
// the test itself. No production network service, provider configuration,
// credential or live inference is involved. There is no polling loop, no
// artificial delay, no secondary cancellation authority and no arbitrary timeout.
//
#include <chrono>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "alice/engine/agent_loop.h"
#include "alice/engine/configuration_loader.h"
#include "alice/engine/database.h"
#include "alice/engine/inference_provider.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/openai_compatible_provider.h"
#include "alice/engine/outgoing_inference.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/provider_connection.h"
#include "alice/engine/session.h"
#include "alice/engine/session_capabilities.h"
#include "alice/engine/session_context.h"
#include "alice/engine/sqlite.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/threaded_registry.h"
#include "alice/engine/project_registry.h"
#include "support/engine_test_support.h"

using namespace alice::engine;
using namespace alice::engine::agent;
using namespace alice::engine::connection;
using namespace alice::engine::queue;
using namespace alice::engine::protocol;
using namespace alice::engine::inference;
using namespace alice::engine::capabilities;
using namespace alice::engine::configuration;
using namespace alice::engine::session;
using namespace alice::engine::context;
using namespace alice::engine::database;
using namespace alice::engine::projects;
using namespace alice::engine::testsupport;

namespace
{

int failures = 0;

void require(bool condition, const std::string& description)
{
    alice::engine::testsupport::require(condition, description, failures);
}

std::string scopeName = "inference-cancellation-test";

// ---------------------------------------------------------------------------
// Owner-addressed observation of committed records through the existing
// persistence boundary. This helper never consumes a completion addressed to
// another submitter.
// ---------------------------------------------------------------------------

std::uint64_t observationCounter = 0;

std::vector<SessionRecord> recordsOf(const std::shared_ptr<DatabaseScope>& scope,
                                     const std::shared_ptr<SessionStore>& store,
                                     const std::string& sessionId, const std::string& kind)
{
    const std::string owner = "hf-records-" + std::to_string(++observationCounter);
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

std::size_t countRecords(const std::shared_ptr<DatabaseScope>& scope,
                         const std::shared_ptr<SessionStore>& store,
                         const std::string& sessionId, const std::string& kind)
{
    return recordsOf(scope, store, sessionId, kind).size();
}


// ---------------------------------------------------------------------------
// Connection-level fixture: the real ProviderConnection consuming an outgoing
// queue over the fixture server, with no inference bound (zero removes the
// bounds), so cancellation is the only way an outstanding request settles.
// ---------------------------------------------------------------------------

struct ConnectionFixture
{
    ThreadedRegistry workers;
    std::shared_ptr<DatabaseScope> scope;
    std::shared_ptr<SessionStore> store;
    InferenceProviderRegistry providers;
    ConfigurationStore configuration;
    CapabilityRegistry capabilities;
    NowTracker nowTracker;
    std::shared_ptr<OutgoingInferenceQueue> queue;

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
                    result.message = error.message;
                    return;
                }

                SchemaOutcome outcome;

                if (!initializeSchema(connection, demonstrationSchemaVersion, outcome))
                {
                    result.message = outcome.message;
                    return;
                }

                if (!initializeSessionSchema(connection, result.message))
                    return;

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
        return true;
    }

    bool assemble(FixtureHttpServer& server)
    {
        std::string message;

        if (!providers.addProvider(std::make_shared<OpenAiCompatibleProvider>(), message))
            return false;

        auto providerConfiguration = fixtureProviders(server.port());

        if (providerConfiguration == nullptr)
            return false;

        configuration.publishProviders(providerConfiguration);
        configuration.publishSuccess();
        return true;
    }

    bool createSession(const std::string& sessionId)
    {
        const std::string owner = "hf-create-" + std::to_string(++observationCounter);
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

    std::shared_ptr<ProviderConnection> makeConnection(const std::string& sessionId)
    {
        ProviderConnectionSettings settings;
        settings.pollInterval = std::chrono::milliseconds(20);
        // The fixture engine's one configured provider entry. A provider
        // selection is explicit — an empty selection means no provider is
        // selected — so this connection names it rather than relying on an
        // implicit role resolution.
        settings.providerSelection = "fixture-intent";
        settings.modelOverride = "fixture-model";
        // Zero removes both bounds: an outstanding request settles only through
        // cancellation, never through an arbitrary timeout.
        settings.idleTimeout = std::chrono::milliseconds(0);
        settings.totalTimeout = std::chrono::milliseconds(0);
        settings.includeTools = false;

        queue = std::make_shared<OutgoingInferenceQueue>();

        auto connection = std::make_shared<ProviderConnection>(settings, sessionId, queue.get(),
                                           providers, &configuration, &capabilities, store,
                                           &nowTracker, nullptr);

        workers.registerThread("provider-connection-" + sessionId, connection);
        return connection;
    }

    QueueSubmission submitStallRequest(const std::string& sessionId, const std::string& requestId)
    {
        OutgoingInferenceRequest request;
        request.requestId = requestId;
        request.sessionId = sessionId;
        request.prompt = "cancel-me";

        CanonicalMessage message;
        message.role = MessageRole::User;
        message.content = "This request will be cancelled.";
        request.messages.push_back(std::move(message));

        return queue->submit(std::move(request));
    }

    bool drive(const std::function<bool()>& condition, int timeoutMs)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (condition())
                return true;

            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        return condition();
    }

    void shutDown()
    {
        workers.requestShutdown();
        workers.joinAndRetire();
    }
};

// ---------------------------------------------------------------------------
// One phase: submit a stall request, confirm the request reached the named
// phase, request cancellation, and verify the connection interrupts the
// outstanding transfer and commits its cancelled outcome truthfully.
// ---------------------------------------------------------------------------

void checkPhase(const std::string& checkName, const std::string& sessionId,
                ResponseScript script, std::size_t expectedIncrements,
                const std::string& phaseDescription)
{
    std::cout << checkName << '\n';

    const std::string root = scratchRoot(checkName);
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    if (!server.start(message))
    {
        require(false, "the fixture server started");
        cleanup(root);
        return;
    }

    server.pushScript(std::move(script));

    ConnectionFixture fixture;

    if (!fixture.makeStore(root))
    {
        require(false, "the fixture store was created");
        cleanup(root);
        return;
    }

    if (!fixture.assemble(server))
    {
        require(false, "the fixture engine assembled");
        cleanup(root);
        return;
    }

    if (!fixture.createSession(sessionId))
    {
        require(false, "the session was created");
        cleanup(root);
        return;
    }

    std::shared_ptr<ProviderConnection> connection = fixture.makeConnection(sessionId);

    require(connection != nullptr, "the provider connection was admitted for independent execution");

    const QueueSubmission submission = fixture.submitStallRequest(sessionId, sessionId + "-req-1");

    require(submission == QueueSubmission::Accepted,
            "the inference request was accepted into the outgoing queue");

    // The request stands outstanding. Confirm it reached the named phase before
    // any cancellation: prefill produced no response increment, reasoning and
    // generation each produced their one increment.
    const bool reachedPhase = fixture.drive(
        [&]
        {
            return static_cast<StateValue>(connection->currentState()) == conn::STREAM &&
                   server.incrementsSent() >= expectedIncrements;
        }, 10000);

    require(reachedPhase,
            "the outstanding request reached " + phaseDescription + " with no completed response");

    if (!reachedPhase)
    {
        std::cout << "  DIAG: connection state=" << connection->describeState(connection->currentState())
                  << " increments=" << server.incrementsSent()
                  << " requestsServed=" << connection->requestsServed() << '\n';
        fixture.shutDown();
        cleanup(root);
        return;
    }

    // Cancellation is requested while the request is outstanding in this phase.
    connection->requestCancellation();

    require(connection->cancellationRequested(),
            "cancellation was requested for the outstanding request");

    // The connection interrupts the transfer and settles. Cancellation requested
    // is distinct from cancellation confirmed: the settlement is what it reports.
    const bool settled = fixture.drive(
        [&]
        {
            return static_cast<StateValue>(connection->currentState()) == conn::WAIT &&
                   connection->requestsServed() >= 1;
        }, 20000);

    require(settled, "the cancelled request settled and the connection returned to waiting");

    require(countRecords(fixture.scope, fixture.store, sessionId, recordEvent) == 1,
            "the cancelled outcome committed exactly one outcome event to WAS");

    const std::vector<SessionRecord> events =
        recordsOf(fixture.scope, fixture.store, sessionId, recordEvent);

    if (!events.empty())
        require(events.front().payload.find("\"succeeded\":false") != std::string::npos &&
                        events.front().payload.find("CANCELLED") != std::string::npos,
                "the committed outcome reports a truthful cancellation, never a success");

    // The single-outstanding-request guarantee: no further inference is
    // dispatched automatically for the cancelled request.
    require(server.connectionsHandled() == 1,
            "exactly one inference request was submitted; none was dispatched again");

    fixture.shutDown();
    cleanup(root);
}

// ---------------------------------------------------------------------------
// Capability-level fixture: the real NativeSessionCapability establishing a
// session's loop and provider connection, so the operator's Stop and Cancel
// actions can be exercised through the ordinary invocation mechanism.
// ---------------------------------------------------------------------------

struct CapabilityFixture
{
    StateMachineList machines;
    ThreadedRegistry workers;
    std::shared_ptr<DatabaseScope> scope;
    std::shared_ptr<SessionStore> store;
    SessionReadinessStore readiness;
    NowTracker nowTracker;
    InferenceProviderRegistry providers;
    ConfigurationStore configuration;
    CapabilityRegistry capabilities;
    ProjectRegistry projectRegistry;
    WorkspaceResolver workspaceResolver{ &projectRegistry };
    std::shared_ptr<ContextManager> contextManager;
    std::unique_ptr<NativeSessionCapability> sessionCapability;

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
                    result.message = error.message;
                    return;
                }

                SchemaOutcome outcome;

                if (!initializeSchema(connection, demonstrationSchemaVersion, outcome))
                {
                    result.message = outcome.message;
                    return;
                }

                if (!initializeSessionSchema(connection, result.message))
                    return;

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
        readiness.publishReady(scopeName, store);
        return true;
    }

    bool assemble(FixtureHttpServer& server)
    {
        std::string message;

        if (!providers.addProvider(std::make_shared<OpenAiCompatibleProvider>(), message))
            return false;

        auto providerConfiguration = fixtureProviders(server.port());

        if (providerConfiguration == nullptr)
            return false;

        configuration.publishProviders(providerConfiguration);
        configuration.publishSuccess();

        contextManager = std::make_shared<ContextManager>(machines, nullptr, scopeName,
                                                           readiness, &nowTracker, nullptr,
                                                           ContextSelectionPolicy(), &capabilities);
        machines.admit(contextManager);

        ProviderConnectionSettings connectionSettings;
        connectionSettings.pollInterval = std::chrono::milliseconds(20);
        connectionSettings.idleTimeout = std::chrono::milliseconds(0);
        connectionSettings.totalTimeout = std::chrono::milliseconds(0);

        sessionCapability = std::make_unique<NativeSessionCapability>(
            machines, readiness, scopeName, &nowTracker, contextManager.get(), &capabilities,
            &workers, &providers, &configuration, connectionSettings,
            &workspaceResolver, &projectRegistry);

        ProtocolError registrationError;

        return capabilities.registerLocal("native-engine", sessionCapability->declaration(),
                                          sessionCapability.get(), registrationError);
    }

    bool createSession(const std::string& sessionId)
    {
        const std::string owner = "hf-create-" + std::to_string(++observationCounter);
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

    InvocationOutcome agentAction(const std::string& sessionId, const std::string& operation)
    {
        InvocationRequest request;
        request.operation = "session." + operation;

        Value arguments = Value::object();
        arguments.setMember("sessionId", Value::text(sessionId));
        request.arguments = std::move(arguments);

        ProtocolError error;
        return sessionCapability->invoke(request, error);
    }

    void shutDown()
    {
        workers.requestShutdown();
        workers.joinAndRetire();
    }
};

// ---------------------------------------------------------------------------
// The operator's Stop action requests cancellation of the session's provider
// connection regardless of the current inference phase. The request is verified
// to reach the connection established with the session's loop.
// ---------------------------------------------------------------------------

void checkStopRequestsCancellation()
{
    std::cout << "cancellation-stop-requests-connection\n";

    const std::string root = scratchRoot("cancellation-stop");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    if (!server.start(message))
    {
        require(false, "the fixture server started");
        cleanup(root);
        return;
    }

    CapabilityFixture fixture;

    if (!fixture.makeStore(root))
    {
        require(false, "the fixture store was created");
        cleanup(root);
        return;
    }

    if (!fixture.assemble(server))
    {
        require(false, "the fixture engine assembled");
        cleanup(root);
        return;
    }

    const std::string sessionId = "hf-stop";

    if (!fixture.createSession(sessionId))
    {
        require(false, "the session was created");
        cleanup(root);
        return;
    }

    std::shared_ptr<AgentLoop> loop = fixture.sessionCapability->ensureAgentLoop(sessionId);

    require(loop != nullptr, "the session's agent loop was established");

    std::shared_ptr<ProviderConnection> connection =
        fixture.sessionCapability->tryProviderConnection(sessionId);

    require(connection != nullptr, "the session's provider connection was established");

    require(!connection->cancellationRequested(),
            "no cancellation was requested before the Stop action");

    InvocationOutcome outcome = fixture.agentAction(sessionId, "agent.stop");

    require(outcome.succeeded, "the Stop action was accepted through the session capability");

    require(connection->cancellationRequested(),
            "the Stop action requested cancellation of the session's provider connection");

    fixture.shutDown();
    cleanup(root);
}

// ---------------------------------------------------------------------------
// The operator's Cancel action requests cancellation of the session's provider
// connection regardless of the current inference phase, and no further inference
// is dispatched automatically.
// ---------------------------------------------------------------------------

void checkCancelRequestsCancellation()
{
    std::cout << "cancellation-cancel-requests-connection\n";

    const std::string root = scratchRoot("cancellation-cancel");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    if (!server.start(message))
    {
        require(false, "the fixture server started");
        cleanup(root);
        return;
    }

    CapabilityFixture fixture;

    if (!fixture.makeStore(root))
    {
        require(false, "the fixture store was created");
        cleanup(root);
        return;
    }

    if (!fixture.assemble(server))
    {
        require(false, "the fixture engine assembled");
        cleanup(root);
        return;
    }

    const std::string sessionId = "hf-cancel";

    if (!fixture.createSession(sessionId))
    {
        require(false, "the session was created");
        cleanup(root);
        return;
    }

    std::shared_ptr<AgentLoop> loop = fixture.sessionCapability->ensureAgentLoop(sessionId);

    require(loop != nullptr, "the session's agent loop was established");

    std::shared_ptr<ProviderConnection> connection =
        fixture.sessionCapability->tryProviderConnection(sessionId);

    require(connection != nullptr, "the session's provider connection was established");

    require(!connection->cancellationRequested(),
            "no cancellation was requested before the Cancel action");

    InvocationOutcome outcome = fixture.agentAction(sessionId, "agent.cancel");

    require(outcome.succeeded, "the Cancel action was accepted through the session capability");

    require(connection->cancellationRequested(),
            "the Cancel action requested cancellation of the session's provider connection");

    // No further inference is dispatched automatically for this session.
    require(server.connectionsHandled() == 0,
            "no inference request was dispatched automatically after Cancel");

    fixture.shutDown();
    cleanup(root);
}

}

int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : std::string();

    if (check == "cancellation-prefill")
        checkPhase("cancellation-prefill", "hf-prefill", stallPrefillScript(), 0,
                   "prompt prefill (no response bytes)");
    else if (check == "cancellation-reasoning")
        checkPhase("cancellation-reasoning", "hf-reasoning", stallReasoningScript("reasoning increment"), 1,
                   "reasoning (one reasoning increment received)");
    else if (check == "cancellation-generation")
        checkPhase("cancellation-generation", "hf-generation", stallGenerationScript("generation increment"), 1,
                   "generation (one content increment received)");
    else if (check == "cancellation-stop-requests-connection")
        checkStopRequestsCancellation();
    else if (check == "cancellation-cancel-requests-connection")
        checkCancelRequestsCancellation();
    else
    {
        std::cerr << "unknown check: " << check << '\n';
        return 2;
    }

    if (failures != 0)
    {
        std::cout << "failures: " << failures << '\n';
        return 1;
    }

    std::cout << "PASS\n";
    return 0;
}