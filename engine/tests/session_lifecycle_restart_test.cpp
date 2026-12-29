//
// session_lifecycle_restart_test.cpp — focused verification of the automatic
// session context lifecycle and provider prefix continuity over the production
// agent loop, provider connection and context manager.
//
// No browser, operator provider reselection or manual context reconstruction
// takes part:
//
//   lifecycle-restart-restores-provider-and-context
//       A first engine process runs a session, then exits. A second process
//       (a genuinely different engine instance) restores the session: the
//       persisted provider/model selection is restored, the context waits for
//       the provider's capacity resolution and is then established
//       automatically, exactly once, without inference.
//
//   lifecycle-candidate-evaluation-threshold
//       Below the configured threshold no candidate is evaluated; at or above
//       it one candidate is evaluated per change of relevant inputs, never for
//       unchanged inputs, and never promoted.
//
//   lifecycle-upgrade-restores-unrecorded-sessions
//       The first start after an upgrade: engine-owned startup restoration
//       also restores active sessions established before durable lifecycles
//       existed. Their previous state was never recorded, so they are restored
//       paused even when session.resumeOnEngineRestart is true, their context
//       is established, and an invocation they left outstanding is held until
//       the operator resumes them. Stopped, empty and event-only sessions are
//       not restored.
//
//   lifecycle-startup-restoration-paced
//       More established sessions than the scope's bounded submission queue
//       can accept loop establishments for at once are restored one at a time,
//       each after the previous restoration settled, so no restoration read
//       is refused at the bound.
//
//   prefix-continuity-tool-cycle
//       Consecutive production requests with tool execution, result delivery
//       and intervening automatic candidate evaluation extend the previous
//       provider-facing request exactly. Provider-reported usage, cache reuse
//       and prefill timings are recorded with the correlated request, and the
//       accounting distinguishes measured from estimated usage.
//
// Every database and scratch directory lives inside an isolated root created by
// the test; the provider is the isolated local fixture server.
//

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "alice/engine/agent_loop.h"
#include "alice/engine/agent_restoration.h"
#include "alice/engine/database.h"
#include "alice/engine/inference_provider.h"
#include "alice/engine/json.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/openai_compatible_provider.h"
#include "alice/engine/outgoing_inference.h"
#include "alice/engine/project_registry.h"
#include "alice/engine/protocol.h"
#include "alice/engine/provider_connection.h"
#include "alice/engine/session.h"
#include "alice/engine/session_capabilities.h"
#include "alice/engine/session_context.h"
#include "alice/engine/sqlite.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/threaded_registry.h"
#include "support/engine_test_support.h"

using namespace alice::engine;
using namespace alice::engine::agent;
using namespace alice::engine::connection;
using namespace alice::engine::queue;
using namespace alice::engine::protocol;
using namespace alice::engine::inference;
using namespace alice::engine::capabilities;
using namespace alice::engine::configuration;
using namespace alice::engine::database;
using namespace alice::engine::session;
using namespace alice::engine::context;
using namespace alice::engine::testsupport;

namespace
{

int failures = 0;

void require(bool condition, const std::string& description)
{
    alice::engine::testsupport::require(condition, description, failures);
}

const std::string providerId = "fixture-intent";
const std::string modelId = "fixture-model";
const std::int64_t fixtureCapacity = 1000000;

// A final SSE record carrying provider-reported usage and prefill timings, as
// a llama.cpp-compatible server reports them.
std::string usageRecord(std::int64_t promptTokens, std::int64_t cachedTokens, std::int64_t prefillTokens,
                        double prefillMs)
{
    return sseRecord(
        "{\"choices\":[],\"usage\":{\"prompt_tokens\":" + std::to_string(promptTokens) +
        ",\"completion_tokens\":7,\"total_tokens\":" + std::to_string(promptTokens + 7) +
        ",\"prompt_tokens_details\":{\"cached_tokens\":" + std::to_string(cachedTokens) + "}}" +
        ",\"timings\":{\"cache_n\":" + std::to_string(cachedTokens) +
        ",\"prompt_n\":" + std::to_string(prefillTokens) +
        ",\"prompt_ms\":" + std::to_string(prefillMs) + "}}");
}

ResponseScript toolCallScript(const std::string& callId, const std::string& functionName,
                              const std::string& argumentsJson, const std::string& usage)
{
    ResponseScript script;
    script.chunks.push_back(sseRecord(
        "{\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"" + callId +
        "\",\"function\":{\"name\":\"" + functionName + "\",\"arguments\":\"" + argumentsJson +
        "\"}}]}}]}"));
    script.chunks.push_back(sseRecord("{\"choices\":[{\"finish_reason\":\"tool_calls\"}]}"));
    if (!usage.empty())
        script.chunks.push_back(usage);
    script.chunks.push_back(sseRecord("[DONE]"));
    return script;
}

ResponseScript finalTextScript(const std::string& text, const std::string& usage = std::string())
{
    ResponseScript script;
    script.chunks.push_back(sseRecord(
        "{\"choices\":[{\"delta\":{\"content\":\"" + text + "\"},\"finish_reason\":\"stop\"}]}"));
    if (!usage.empty())
        script.chunks.push_back(usage);
    script.chunks.push_back(sseRecord("[DONE]"));
    return script;
}

// The isolated engine assembly: the production session store, context
// manager, native file-reading capability, agent loop and provider connection.
struct LifecycleFixture
{
    StateMachineList machines;
    ThreadedRegistry workers;
    std::unordered_map<std::string, std::shared_ptr<OutgoingInferenceQueue>> queues;
    InferenceProviderRegistry providers;
    CapabilityRegistry capabilities;
    ConfigurationStore configuration;
    SessionReadinessStore sessionReadiness;
    NowTracker nowTracker;
    std::shared_ptr<DatabaseScope> scope;
    std::shared_ptr<SessionStore> store;
    std::shared_ptr<ContextManager> contextManager;
    std::unique_ptr<NativeFileReadCapability> fileReadCapability;
    projects::ProjectRegistry projectRegistry;
    projects::WorkspaceResolver workspaceResolver{ &projectRegistry };
    std::string scopeName = "session-lifecycle-test";
    std::uint64_t observationCounter = 0;
    // Declared last so it is destroyed before the assembly it uses.
    std::unique_ptr<NativeSessionCapability> sessionCapability;

    // The production session capability over this assembly: the owner of
    // engine startup restoration.
    NativeSessionCapability& makeSessionCapability(bool resumeOnEngineRestart)
    {
        sessionCapability = std::make_unique<NativeSessionCapability>(
            machines, sessionReadiness, scopeName, &nowTracker, contextManager.get(), &capabilities,
            &workers, &providers, &configuration, ProviderConnectionSettings(), &workspaceResolver,
            &projectRegistry);
        sessionCapability->setSessionRestorationPolicy(resumeOnEngineRestart);
        return *sessionCapability;
    }

    OutgoingInferenceQueue* queueFor(const std::string& sessionId)
    {
        auto& queue = queues[sessionId];
        if (queue == nullptr)
            queue = std::make_shared<OutgoingInferenceQueue>();
        return queue.get();
    }

    template <typename Outcome>
    bool await(const Submitted<Outcome>& submitted, const std::string& owner)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == submitted.handle)
                return record.status == OperationStatus::Succeeded;

            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        return false;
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

                if (!connection.open(path, error) ||
                    !connection.applySettings(sqlite::ConnectionSettings(), error))
                {
                    result.message = error.describe();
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

            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        if (record.status != OperationStatus::Succeeded)
            return false;

        store = std::make_shared<SessionStore>(scope, nullptr);
        sessionReadiness.publishReady(scopeName, store);
        return true;
    }

    bool assemble(std::uint16_t port, const std::string& root)
    {
        if (!makeStore(root))
            return false;

        std::string message;

        if (!providers.addProvider(std::make_shared<OpenAiCompatibleProvider>(), message))
            return false;

        auto providerConfiguration = fixtureProviders(port);

        if (providerConfiguration == nullptr)
            return false;

        configuration.publishProviders(providerConfiguration);
        configuration.publishSuccess();

        contextManager = std::make_shared<ContextManager>(machines, nullptr, scopeName, sessionReadiness,
                                                          &nowTracker, nullptr, ContextSelectionPolicy(),
                                                          &capabilities);
        machines.admit(contextManager);

        FileReadSettings fileReadSettings;
        fileReadSettings.baseDirectory = root;
        fileReadSettings.workspaceResolver = &workspaceResolver;
        fileReadCapability = std::make_unique<NativeFileReadCapability>(machines, fileReadSettings);

        ProtocolError registrationError;

        return capabilities.registerLocal("native-engine", fileReadCapability->declaration(),
                                          fileReadCapability.get(), registrationError);
    }

    std::shared_ptr<AgentLoop> makeLoop(const std::string& sessionId, AgentLoopSettings settings)
    {
        settings.pollingInterval = std::chrono::milliseconds(20);
        settings.observationTimeout = std::chrono::milliseconds(15000);

        auto loop = std::make_shared<AgentLoop>(workers, settings, sessionId, store, &capabilities,
                                                queueFor(sessionId), &nowTracker, contextManager.get(),
                                                &workspaceResolver);
        workers.registerThread("agent-loop-" + sessionId, loop);
        return loop;
    }

    std::shared_ptr<ProviderConnection> makeConnection(const std::string& sessionId)
    {
        ProviderConnectionSettings settings;
        settings.pollInterval = std::chrono::milliseconds(20);
        settings.idleTimeout = std::chrono::milliseconds(5000);
        settings.totalTimeout = std::chrono::milliseconds(30000);

        auto connection = std::make_shared<ProviderConnection>(settings, sessionId, queueFor(sessionId),
                                                               providers, &configuration, &capabilities,
                                                               store, &nowTracker, nullptr);
        workers.registerThread("provider-connection-" + sessionId, connection);
        return connection;
    }

    bool createSession(const std::string& sessionId)
    {
        const std::string owner = "lifecycle-create-" + std::to_string(++observationCounter);
        return await(store->createSession(sessionId, scopeName, sessionId, std::string(), "{}", owner), owner);
    }

    bool commitRecord(const std::string& sessionId, const std::string& recordId, const std::string& kind,
                      const std::string& role, const std::string& content,
                      const std::string& payload = "{}")
    {
        const std::string owner = "lifecycle-commit-" + std::to_string(++observationCounter);
        return await(store->appendRecord(sessionId, recordId, kind, role, "", "", content, payload, owner),
                     owner);
    }

    bool setMetadata(const std::string& sessionId, const std::string& key, const std::string& value)
    {
        const std::string owner = "lifecycle-set-" + std::to_string(++observationCounter);
        return await(store->setSessionMetadata(sessionId, key, value, owner), owner);
    }

    // The stored metadata value, or empty when absent.
    std::string metadata(const std::string& sessionId, const std::string& key)
    {
        const std::string owner = "lifecycle-get-" + std::to_string(++observationCounter);
        auto submitted = store->getSessionMetadata(sessionId, key, owner);

        if (!await(submitted, owner) || submitted.outcome == nullptr || !submitted.outcome->found)
            return std::string();

        return submitted.outcome->value;
    }

    std::vector<SessionRecord> recordsOf(const std::string& sessionId, const std::string& kind)
    {
        const std::string owner = "lifecycle-records-" + std::to_string(++observationCounter);
        auto submitted = store->fetchHistory(sessionId, 0, kind, 1024, owner);

        if (!await(submitted, owner) || submitted.outcome == nullptr)
            return {};

        return submitted.outcome->records;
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

    // Drive for a fixed period, so a check can confirm nothing further happens.
    void settleFor(int milliseconds)
    {
        drive([] { return false; }, milliseconds);
    }

    void shutDown()
    {
        workers.requestShutdown();
        workers.joinAndRetire();
    }
};

std::int64_t constructionCountOf(LifecycleFixture& fixture)
{
    return static_cast<std::int64_t>(fixture.contextManager->constructionCount());
}

std::int64_t promotionsOf(LifecycleFixture& fixture, const std::string& sessionId)
{
    const SessionContextState* state = fixture.contextManager->sessionState(sessionId);
    return state == nullptr ? 0 : state->promotionCount;
}

// ---------------------------------------------------------------------------
// lifecycle-restart-restores-provider-and-context
// ---------------------------------------------------------------------------

const std::string restartSession = "lifecycle-restart-session";

// The first engine process: an operator-directed session runs one inference
// with an explicitly selected provider, then the process exits.
int prepareRestart(const std::string& root, std::uint16_t port)
{
    std::cout << "  [first engine process " << ::getpid() << "]\n";

    LifecycleFixture fixture;
    require(fixture.assemble(port, root), "the first engine process assembled");
    require(fixture.createSession(restartSession), "the session was created");

    fixture.makeConnection(restartSession);
    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(restartSession, AgentLoopSettings());

    require(loop->submitUserMessage("Remember this session.", providerId, modelId),
            "the operator's direction selected the provider and model");

    require(fixture.drive([&]
            {
                return !fixture.recordsOf(restartSession, recordAssistantResponse).empty() &&
                       static_cast<StateValue>(loop->currentState()) == loop::WAIT &&
                       loop->status().restoration.phase == "settled" &&
                       !fixture.metadata(restartSession, providerSelectionMetadataKey).empty() &&
                       fixture.metadata(restartSession, lifecycleMetadataKey).find(lifecycleRunning) !=
                           std::string::npos;
            }, 30000),
            "the first process completed its inference and persisted the lifecycle and selection");

    fixture.shutDown();
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

void checkRestartRestoresProviderAndContext()
{
    std::cout << "lifecycle-restart-restores-provider-and-context\n";

    const std::string root = scratchRoot("lifecycle-restart");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    if (!server.start(message))
    {
        require(false, "the fixture server started");
        return;
    }

    server.pushScript(finalTextScript("Remembered."));

    // The first engine instance is a separate process, so the restoring
    // process is a genuinely different engine instance.
    const pid_t child = ::fork();

    if (child == 0)
    {
        const std::string port = std::to_string(server.port());
        ::execl("/proc/self/exe", "engine_session_lifecycle_restart_test",
                "lifecycle-restart-prepare", root.c_str(), port.c_str(), static_cast<char*>(nullptr));
        std::_Exit(127);
    }

    int status = 0;
    ::waitpid(child, &status, 0);
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the first engine process ran and exited");

    const std::size_t requestsBeforeRestart = server.requestBodies().size();
    require(requestsBeforeRestart == 1, "the first process issued exactly one inference request");

    std::cout << "  [restoring engine process " << ::getpid() << "]\n";

    LifecycleFixture fixture;
    require(fixture.assemble(server.port(), root), "the restoring engine assembled over the same store");
    fixture.makeConnection(restartSession);

    // The provider's model discovery is engine-owned and initially unsettled.
    std::atomic<bool> discoverySettled{ false };
    std::atomic<int> selectionNotifications{ 0 };
    std::atomic<int> lifecycleNotifications{ 0 };
    std::string notifiedProvider;
    std::string notifiedModel;
    std::mutex notifiedMutex;

    AgentLoopSettings settings;
    settings.establishedByRestoration = true;
    settings.capacityResolutionSettled = [&discoverySettled](const std::string&, const std::string&)
    {
        return discoverySettled.load();
    };
    settings.providerSelectionObserver =
        [&](const std::string&, const std::string& provider, const std::string& model)
    {
        std::lock_guard<std::mutex> lock(notifiedMutex);
        notifiedProvider = provider;
        notifiedModel = model;
        ++selectionNotifications;
    };
    settings.lifecycleObserver = [&lifecycleNotifications](const std::string&) { ++lifecycleNotifications; };

    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(restartSession, settings);

    require(fixture.drive([&]
            {
                const AgentStatus current = loop->status();
                return current.restoration.phase == "settled" &&
                       current.contextLifecycle.phase == "awaiting-capacity";
            }, 20000),
            "restoration settled and the context waits for the provider's capacity resolution");

    const AgentStatus restored = loop->status();
    require(restored.restoration.restoration && restored.restoration.previousState == lifecycleRunning,
            "the session is restored from the earlier engine instance's running state");
    require(restored.restoration.appliedState == lifecyclePaused,
            "by default the restored session is paused, awaiting the operator");
    require(restored.providerSelection.provider == providerId &&
                restored.providerSelection.model == modelId &&
                restored.providerSelection.source == "persisted",
            "the persisted provider and model are restored without reselection");

    {
        std::lock_guard<std::mutex> lock(notifiedMutex);
        require(selectionNotifications.load() == 1 && notifiedProvider == providerId &&
                    notifiedModel == modelId,
                "the engine is asked to resolve the restored provider's readiness itself");
    }

    require(fixture.contextManager->activeContext(restartSession) == nullptr &&
                constructionCountOf(fixture) == 0,
            "no context is constructed against an unresolved capacity");

    // Discovery settles: the capacity is established and the context follows.
    fixture.contextManager->establishModelCapacity(providerId, modelId, fixtureCapacity);
    discoverySettled.store(true);

    require(fixture.drive([&]
            {
                return loop->status().contextLifecycle.phase == "established" &&
                       fixture.contextManager->activeContext(restartSession) != nullptr;
            }, 20000),
            "the active context is established automatically after restoration");

    const std::shared_ptr<InferenceContext> active = fixture.contextManager->activeContext(restartSession);
    require(active != nullptr && active->budget().capacityTokens.has_value() &&
                *active->budget().capacityTokens == fixtureCapacity,
            "the established context is reconciled against the resolved provider/model capacity");
    require(active != nullptr && active->coveredSeq() > 0,
            "the established context covers the session's committed history");

    fixture.settleFor(1500);

    require(loop->status().contextLifecycle.automaticConstructionCount == 1 &&
                constructionCountOf(fixture) == 1,
            "unchanged inputs are never constructed again");
    require(server.requestBodies().size() == requestsBeforeRestart,
            "restoration issued no inference request");
    require(lifecycleNotifications.load() >= 2,
            "the restoration and context lifecycle were published for presentation");

    fixture.shutDown();
    cleanup(root);
}

// ---------------------------------------------------------------------------
// lifecycle-upgrade-restores-unrecorded-sessions
// ---------------------------------------------------------------------------

// A complete file.read invocation as the agent loop commits one.
std::string readInvocationPayload(const std::string& callId, const std::string& path)
{
    Value arguments = Value::object();
    arguments.setMember("path", Value::text(path));

    Value payload = Value::object();
    payload.setMember("index", Value::integer(0));
    payload.setMember("callId", Value::text(callId));
    payload.setMember("functionName", Value::text("file_read"));
    payload.setMember("operation", Value::text("file.read"));
    payload.setMember("operationResolved", Value::boolean(true));
    payload.setMember("receiver", Value::text(""));
    payload.setMember("arguments", std::move(arguments));
    payload.setMember("argumentsParsed", Value::boolean(true));
    payload.setMember("complete", Value::boolean(true));
    payload.setMember("problem", Value::text(""));
    return payload.serialize();
}

void checkUpgradeRestoresUnrecordedSessions()
{
    std::cout << "lifecycle-upgrade-restores-unrecorded-sessions\n";

    const std::string root = scratchRoot("lifecycle-upgrade");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    if (!server.start(message))
    {
        require(false, "the fixture server started");
        return;
    }

    LifecycleFixture fixture;
    require(fixture.assemble(server.port(), root), "the upgraded engine assembled over the store");

    // The store as an earlier engine left it: no session carries a durable
    // lifecycle except those recorded below.
    const std::string legacySession = "upgrade-legacy-session";
    const std::string recordedSession = "upgrade-recorded-session";
    const std::string stoppedSession = "upgrade-stopped-session";
    const std::string emptySession = "upgrade-empty-session";
    const std::string eventSession = "upgrade-event-session";

    for (const std::string& id : { legacySession, recordedSession, stoppedSession, emptySession, eventSession })
        require(fixture.createSession(id), "session " + id + " was created");

    const std::string path = root + "/legacy-notes.txt";
    {
        std::ofstream file(path);
        file << "notes the earlier engine never read\n";
    }

    const std::string invocationId = legacySession + ":tool:0";

    require(fixture.commitRecord(legacySession, legacySession + ":user", recordUserMessage, "user",
                                 "Read the notes.") &&
                fixture.commitRecord(legacySession, invocationId, recordToolInvocation, "assistant",
                                     "file_read", readInvocationPayload("call-legacy", path)),
            "the legacy session holds a direction and an invocation without a result");

    LifecycleRecord earlier;
    earlier.engineInstance = "earlier-engine-instance";
    earlier.updatedAtMillis = 1;

    earlier.state = lifecyclePaused;
    require(fixture.commitRecord(recordedSession, recordedSession + ":user", recordUserMessage, "user",
                                 "Recorded direction.") &&
                fixture.setMetadata(recordedSession, lifecycleMetadataKey, serializeLifecycleRecord(earlier)),
            "a session with a durable paused lifecycle exists");

    earlier.state = lifecycleStopped;
    require(fixture.commitRecord(stoppedSession, stoppedSession + ":user", recordUserMessage, "user",
                                 "Stopped direction.") &&
                fixture.setMetadata(stoppedSession, lifecycleMetadataKey, serializeLifecycleRecord(earlier)),
            "a session with a durable stop exists");

    require(fixture.commitRecord(eventSession, eventSession + ":event", recordEvent, "system", "event only"),
            "a session holding only an event exists");

    // The store lists exactly the established sessions without a lifecycle.
    {
        const std::string owner = "upgrade-list";
        auto listed = fixture.store->listSessionsWithHistoryLackingMetadata(lifecycleMetadataKey, owner);
        require(fixture.await(listed, owner) && listed.outcome != nullptr && listed.outcome->succeeded &&
                    listed.outcome->entries.size() == 1 &&
                    listed.outcome->entries.front().sessionId == legacySession,
                "only the established session without a durable lifecycle is listed as unrecorded");
    }

    // Engine-owned startup restoration, with the policy that would resume a
    // recorded running session: an unrecorded state is still never resumed.
    NativeSessionCapability& capability = fixture.makeSessionCapability(true);
    capability.beginStartupRestoration();

    std::shared_ptr<AgentLoop> legacyLoop;
    std::shared_ptr<AgentLoop> recordedLoop;

    const bool restored = fixture.drive([&]
    {
        legacyLoop = capability.tryAgentLoop(legacySession);
        recordedLoop = capability.tryAgentLoop(recordedSession);

        if (legacyLoop == nullptr || recordedLoop == nullptr)
            return false;

        const AgentStatus legacy = legacyLoop->status();
        return legacy.restoration.phase == "settled" &&
               legacy.contextLifecycle.phase == "established" &&
               recordedLoop->status().restoration.phase == "settled" &&
               fixture.metadata(legacySession, lifecycleMetadataKey).find(lifecyclePaused) != std::string::npos;
    }, 30000);

    require(restored, "startup restoration established the legacy and recorded sessions without "
                      "browser or operator action");

    if (!restored)
    {
        fixture.shutDown();
        cleanup(root);
        return;
    }

    require(capability.tryAgentLoop(stoppedSession) == nullptr,
            "a durably stopped session is not restored");
    require(capability.tryAgentLoop(emptySession) == nullptr &&
                capability.tryAgentLoop(eventSession) == nullptr,
            "sessions without committed model input are not restored");

    const AgentStatus legacy = legacyLoop->status();
    require(legacy.restoration.restoration && legacy.restoration.previousState == "unknown",
            "the legacy session is restored with its unrecorded previous state reported");
    require(legacy.restoration.appliedState == lifecyclePaused && legacy.paused,
            "the legacy session is restored paused even though resumeOnEngineRestart is true");
    require(recordedLoop->status().restoration.appliedState == lifecyclePaused,
            "the recorded paused session stays paused");
    require(legacy.contextLifecycle.automaticConstructionCount == 1 &&
                fixture.contextManager->activeContext(legacySession) != nullptr,
            "the legacy session's context was established automatically, once");
    require(legacy.restoration.heldRecoveredInvocations == 1 &&
                legacy.interventionReason.find("held") != std::string::npos,
            "the outstanding invocation is recovered and reported as held");

    fixture.settleFor(1000);

    require(fixture.recordsOf(legacySession, recordToolResult).empty() &&
                legacyLoop->status().restoration.heldRecoveredInvocations == 1,
            "the held invocation was not executed while the restored session is paused");
    require(server.requestBodies().empty(), "no inference was sent by restoration");
    require(legacyLoop->status().contextLifecycle.automaticConstructionCount == 1,
            "the established context was not constructed again for unchanged inputs");

    // The operator's Resume releases the held invocation through the ordinary
    // recovery path: it executes exactly once.
    server.pushScript(finalTextScript("The notes were read after the upgrade."));
    legacyLoop->resume();

    require(fixture.drive([&]
            {
                return !fixture.recordsOf(legacySession, recordToolResult).empty() &&
                       legacyLoop->status().restoration.heldRecoveredInvocations == 0;
            }, 20000),
            "Resume released the held invocation and its result was committed");
    require(legacyLoop->status().interventionReason.find("held") == std::string::npos,
            "nothing is reported held once the invocation was released");

    fixture.settleFor(500);
    require(fixture.recordsOf(legacySession, recordToolResult).size() == 1,
            "the recovered invocation executed exactly once");

    fixture.shutDown();
    cleanup(root);
}

// ---------------------------------------------------------------------------
// lifecycle-startup-restoration-paced
// ---------------------------------------------------------------------------

void checkStartupRestorationPaced()
{
    std::cout << "lifecycle-startup-restoration-paced\n";

    const std::string root = scratchRoot("lifecycle-paced");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    if (!server.start(message))
    {
        require(false, "the fixture server started");
        return;
    }

    LifecycleFixture fixture;
    require(fixture.assemble(server.port(), root), "the upgraded engine assembled over the store");

    // More established sessions than the scope's bounded submission queue can
    // accept loop establishments for at once.
    const int sessionCount = 24;
    std::vector<std::string> sessions;

    for (int index = 0; index < sessionCount; ++index)
    {
        const std::string id = "paced-session-" + std::to_string(index);
        sessions.push_back(id);

        if (!fixture.createSession(id) ||
            !fixture.commitRecord(id, id + ":user", recordUserMessage, "user", "Direction " + id) ||
            !fixture.commitRecord(id, id + ":answer", recordAssistantResponse, "assistant", "Answer " + id))
            require(false, "session " + id + " was established");
    }

    NativeSessionCapability& capability = fixture.makeSessionCapability(true);
    std::shared_ptr<StateMachine> restoration = capability.beginStartupRestoration();

    std::size_t mostUnsettled = 0;

    const bool finished = fixture.drive([&]
    {
        std::size_t unsettled = 0;

        for (const std::string& id : sessions)
            if (const auto loop = capability.tryAgentLoop(id); loop != nullptr && !loop->restorationComplete())
                ++unsettled;

        mostUnsettled = std::max(mostUnsettled, unsettled);
        return static_cast<StateValue>(restoration->currentState()) == system::FINISHED;
    }, 60000);

    require(finished, "startup restoration finished");
    require(mostUnsettled <= 1, "sessions were established one at a time, each after the previous settled");

    bool allRestored = true;
    bool noErrors = true;

    for (const std::string& id : sessions)
    {
        const auto loop = capability.tryAgentLoop(id);

        if (loop == nullptr)
        {
            allRestored = false;
            continue;
        }

        const AgentStatus status = loop->status();

        if (status.restoration.phase != "settled" || status.restoration.appliedState != lifecyclePaused)
            allRestored = false;

        if (!status.restoration.error.empty())
        {
            noErrors = false;
            std::cout << "  " << id << ": " << status.restoration.error << '\n';
        }
    }

    require(allRestored, "every established session was restored paused");
    require(noErrors, "no restoration read was refused at the scope's submission bound");
    require(server.requestBodies().empty(), "no inference was sent by restoration");

    fixture.shutDown();
    cleanup(root);
}

// ---------------------------------------------------------------------------
// lifecycle-candidate-evaluation-threshold
// ---------------------------------------------------------------------------

void checkCandidateEvaluationThreshold()
{
    std::cout << "lifecycle-candidate-evaluation-threshold\n";

    const std::string root = scratchRoot("lifecycle-evaluation");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    if (!server.start(message))
    {
        require(false, "the fixture server started");
        return;
    }

    LifecycleFixture fixture;
    require(fixture.assemble(server.port(), root), "the fixture engine assembled");

    const std::string sessionId = "lifecycle-evaluation-session";
    require(fixture.createSession(sessionId), "the session was created");

    for (int index = 1; index <= 6; ++index)
        require(fixture.commitRecord(sessionId, "history-" + std::to_string(index),
                                     index % 2 == 1 ? recordUserMessage : recordAssistantResponse,
                                     index % 2 == 1 ? "user" : "assistant",
                                     "historical exchange " + std::to_string(index)),
                "historical record " + std::to_string(index) + " was committed");

    require(fixture.setMetadata(sessionId, providerSelectionMetadataKey,
                                serializeProviderSelectionRecord(ProviderSelectionRecord{ providerId, modelId })),
            "the session's provider selection was persisted");

    fixture.contextManager->establishModelCapacity(providerId, modelId, fixtureCapacity);

    CandidateEvaluationPolicy policy;
    policy.enabled = true;
    policy.evaluationThresholdPercent = 60;
    fixture.contextManager->setCandidateEvaluationPolicy(policy);

    AgentLoopSettings settings;
    settings.establishedByRestoration = true;
    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId, settings);

    require(fixture.drive([&]
            {
                return fixture.contextManager->candidateEvaluation(sessionId).state == "below-threshold";
            }, 20000),
            "below the threshold the evaluation reports below-threshold");

    const std::shared_ptr<InferenceContext> active = fixture.contextManager->activeContext(sessionId);
    require(active != nullptr, "the active context was established automatically");

    // Establishment itself places the first active context (one promotion);
    // evaluation must add none.
    const std::int64_t establishedPromotions = promotionsOf(fixture, sessionId);

    fixture.settleFor(800);

    require(fixture.contextManager->candidateContext(sessionId) == nullptr &&
                fixture.contextManager->candidateEvaluation(sessionId).evaluationCount == 0 &&
                constructionCountOf(fixture) == 1,
            "no candidate is constructed below the threshold");

    // The threshold is crossed (the configured threshold is lowered beneath the
    // session's utilization): one candidate is evaluated.
    policy.evaluationThresholdPercent = 0;
    fixture.contextManager->setCandidateEvaluationPolicy(policy);

    require(fixture.drive([&]
            {
                return fixture.contextManager->candidateEvaluation(sessionId).state == "evaluated";
            }, 20000),
            "at or above the threshold a candidate is evaluated automatically");

    fixture.settleFor(1500);

    const CandidateEvaluationState evaluated = fixture.contextManager->candidateEvaluation(sessionId);
    require(evaluated.evaluationCount == 1 && constructionCountOf(fixture) == 2,
            "unchanged inputs are evaluated exactly once");
    require(fixture.contextManager->candidateContext(sessionId) != nullptr,
            "the evaluated candidate is retained for presentation");
    require(fixture.contextManager->activeContext(sessionId) == active,
            "evaluation leaves the active projection unchanged");
    require(promotionsOf(fixture, sessionId) == establishedPromotions, "evaluation never promotes");
    require(evaluated.reason.find("candidate revision") != std::string::npos &&
                evaluated.reason.find("promotion is a distinct decision") != std::string::npos,
            "the evaluation reason reports the computed candidate distinctly from promotion");

    // A relevant input changes: new committed model input.
    require(fixture.commitRecord(sessionId, "history-7", recordUserMessage, "user", "a later direction"),
            "a new model-input record was committed");

    require(fixture.drive([&]
            {
                return fixture.contextManager->candidateEvaluation(sessionId).evaluationCount == 2;
            }, 20000),
            "a change of relevant inputs is evaluated again");

    fixture.settleFor(1000);

    require(fixture.contextManager->candidateEvaluation(sessionId).evaluationCount == 2,
            "the changed inputs are evaluated once");
    require(promotionsOf(fixture, sessionId) == establishedPromotions, "no evaluation promoted a candidate");

    policy.enabled = false;
    fixture.contextManager->setCandidateEvaluationPolicy(policy);

    require(fixture.drive([&]
            {
                return fixture.contextManager->candidateEvaluation(sessionId).state == "disabled";
            }, 20000),
            "disabled evaluation is reported truthfully");

    (void)loop;
    fixture.shutDown();
    cleanup(root);
}

// ---------------------------------------------------------------------------
// prefix-continuity-tool-cycle
// ---------------------------------------------------------------------------

bool requestParts(const std::string& body, std::vector<std::string>& messages, std::string& tools)
{
    json::Document document;
    std::string message;

    if (!json::Document::parse(body, document, message))
        return false;

    const json::Node* list = document.root().member("messages");

    if (list == nullptr || !list->isArray())
        return false;

    messages.clear();
    for (std::size_t index = 0; index < list->size(); ++index)
        messages.push_back(list->element(index)->serialize());

    const json::Node* toolList = document.root().member("tools");
    tools = toolList == nullptr ? std::string() : toolList->serialize();
    return true;
}

// The index of the first differing message between two consecutive request
// bodies, or -1 when the earlier request is an exact prefix of the later.
std::int64_t firstMessageDivergence(const std::vector<std::string>& earlier,
                                    const std::vector<std::string>& later)
{
    for (std::size_t index = 0; index < earlier.size(); ++index)
        if (index >= later.size() || earlier[index] != later[index])
            return static_cast<std::int64_t>(index);

    return -1;
}

struct OutcomeMeasurement
{
    bool found = false;
    bool usageReported = false;
    std::int64_t promptTokens = -1;
    std::int64_t cachedTokens = -1;
    std::int64_t prefillTokens = -1;
    std::int64_t prefillMs = -1;
    std::int64_t contextRevision = 0;
    bool previousAvailable = false;
    bool prefixPreserved = false;
    std::string firstDivergence;
};

OutcomeMeasurement measurementOf(const SessionRecord& event)
{
    OutcomeMeasurement output;
    json::Document document;
    std::string message;

    if (!json::Document::parse(event.payload, document, message))
        return output;

    const json::Node* measurement = document.root().member("measurement");

    if (measurement == nullptr)
        return output;

    output.found = true;

    const auto integer = [measurement, &message](const char* name, std::int64_t& value)
    {
        if (const json::Node* node = measurement->member(name))
            node->asInteger(value, message);
    };
    const auto flag = [measurement, &message](const char* name, bool& value)
    {
        if (const json::Node* node = measurement->member(name))
            node->asBoolean(value, message);
    };

    flag("usageReported", output.usageReported);
    integer("promptTokens", output.promptTokens);
    integer("cachedTokens", output.cachedTokens);
    integer("prefillTokens", output.prefillTokens);
    integer("prefillMs", output.prefillMs);
    integer("contextRevision", output.contextRevision);
    flag("previousAvailable", output.previousAvailable);
    flag("prefixPreserved", output.prefixPreserved);

    if (const json::Node* node = measurement->member("firstDivergence"))
        node->asString(output.firstDivergence, message);

    return output;
}

void checkPrefixContinuityToolCycle()
{
    std::cout << "prefix-continuity-tool-cycle\n";

    const std::string root = scratchRoot("prefix-continuity");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    if (!server.start(message))
    {
        require(false, "the fixture server started");
        return;
    }

    const std::string path = root + "/notes.txt";
    std::filesystem::create_directories(root);
    {
        std::ofstream file(path);
        file << "the notes the model reads\n";
    }

    const std::string readArguments = std::string("{\\\"path\\\":\\\"") + path + "\\\"}";

    // Three consecutive production requests: a tool call, the delivery of its
    // result, then an operator follow-up after automatic evaluation.
    server.pushScript(toolCallScript("call-read-1", "file_read", readArguments,
                                     usageRecord(400, 0, 400, 180.5)));
    server.pushScript(finalTextScript("The notes were read.", usageRecord(460, 400, 60, 27.25)));
    server.pushScript(finalTextScript("Second answer.", usageRecord(490, 470, 20, 9.0)));

    LifecycleFixture fixture;
    require(fixture.assemble(server.port(), root), "the fixture engine assembled");

    const std::string sessionId = "prefix-continuity-session";
    require(fixture.createSession(sessionId), "the session was created");

    fixture.contextManager->establishModelCapacity(providerId, modelId, fixtureCapacity);

    // Evaluation runs between requests (threshold zero), so it is exercised
    // against the same active projection the next request carries.
    CandidateEvaluationPolicy policy;
    policy.enabled = true;
    policy.evaluationThresholdPercent = 0;
    fixture.contextManager->setCandidateEvaluationPolicy(policy);

    fixture.makeConnection(sessionId);
    std::shared_ptr<AgentLoop> loop = fixture.makeLoop(sessionId, AgentLoopSettings());

    require(loop->submitUserMessage("Read the notes.", providerId, modelId), "the direction was submitted");

    require(fixture.drive([&] { return !server.requestBodies().empty(); }, 30000),
            "the first request was issued");

    // The first request's context establishment is its own placement;
    // nothing after it may promote.
    const std::int64_t establishedPromotions = promotionsOf(fixture, sessionId);

    require(fixture.drive([&]
            {
                return server.requestBodies().size() >= 2 &&
                       fixture.recordsOf(sessionId, recordAssistantResponse).size() >= 1 &&
                       static_cast<StateValue>(loop->currentState()) == loop::WAIT;
            }, 60000),
            "the tool call executed and its result was delivered in a second request");

    require(fixture.drive([&]
            {
                return fixture.contextManager->candidateEvaluation(sessionId).state == "evaluated";
            }, 20000),
            "a candidate was evaluated automatically between requests");

    const std::int64_t evaluationsBeforeFollowUp =
        fixture.contextManager->candidateEvaluation(sessionId).evaluationCount;

    require(loop->submitUserMessage("And a follow-up.", providerId, modelId), "the follow-up was submitted");

    require(fixture.drive([&]
            {
                return server.requestBodies().size() >= 3 &&
                       fixture.recordsOf(sessionId, recordAssistantResponse).size() >= 2 &&
                       fixture.recordsOf(sessionId, recordEvent).size() >= 3;
            }, 60000),
            "the follow-up was answered");

    const std::vector<std::string> bodies = server.requestBodies();
    require(bodies.size() == 3, "exactly three provider requests were issued");

    std::vector<std::vector<std::string>> messages(bodies.size());
    std::vector<std::string> tools(bodies.size());

    for (std::size_t index = 0; index < bodies.size(); ++index)
        require(requestParts(bodies[index], messages[index], tools[index]),
                "request " + std::to_string(index + 1) + " is a parseable provider request");

    for (std::size_t index = 1; index < bodies.size(); ++index)
    {
        const std::int64_t divergence = firstMessageDivergence(messages[index - 1], messages[index]);
        require(divergence == -1,
                "request " + std::to_string(index + 1) + " extends request " + std::to_string(index) +
                    " exactly (first divergence " + std::to_string(divergence) + ")");
        require(messages[index].size() > messages[index - 1].size(),
                "request " + std::to_string(index + 1) + " appends new information");
        require(tools[index] == tools[index - 1],
                "request " + std::to_string(index + 1) + " carries identical tool definitions");
    }

    require(evaluationsBeforeFollowUp >= 1 && promotionsOf(fixture, sessionId) == establishedPromotions,
            "automatic evaluation occurred without promotion or prefix change");

    const std::vector<SessionRecord> events = fixture.recordsOf(sessionId, recordEvent);
    std::vector<OutcomeMeasurement> measured;

    for (const SessionRecord& event : events)
    {
        const OutcomeMeasurement measurement = measurementOf(event);
        if (measurement.found)
            measured.push_back(measurement);
    }

    require(measured.size() == 3, "each settled request committed its correlated measurement");

    if (measured.size() == 3)
    {
        require(measured[0].usageReported && measured[0].promptTokens == 400 &&
                    measured[0].cachedTokens == 0 && measured[0].prefillTokens == 400 &&
                    measured[0].prefillMs == 180,
                "provider-reported usage, cache reuse and prefill timing are recorded");
        require(!measured[0].previousAvailable, "the first request has no predecessor to compare");
        require(measured[0].contextRevision > 0, "the measurement is correlated with its context revision");

        for (std::size_t index = 1; index < measured.size(); ++index)
            require(measured[index].previousAvailable && measured[index].prefixPreserved &&
                        measured[index].firstDivergence == "none",
                    "request " + std::to_string(index + 1) +
                        " is measured as preserving the previous prefix");

        require(measured[1].cachedTokens == 400 && measured[1].prefillTokens == 60 &&
                    measured[1].prefillMs == 27,
                "the delivery request reports reused and newly prefilled tokens");
    }

    // The accounting: the latest completed request is measured; anything
    // committed after it is an estimated delta, stated as such.
    // The loop records a measurement when it observes the committed outcome.
    fixture.drive([&]
    {
        return fixture.contextManager->accounting(sessionId, false).measuredPromptTokens == 490;
    }, 20000);

    const ContextAccounting accounting = fixture.contextManager->accounting(sessionId, false);
    require(accounting.measurementAvailable && accounting.measuredPromptTokens == 490 &&
                accounting.measuredCachedTokens == 470,
            "the accounting carries the provider's measurement of the latest request (prompt " +
                std::to_string(accounting.measuredPromptTokens) + ", cached " +
                std::to_string(accounting.measuredCachedTokens) + ", request " +
                accounting.measuredRequestId + ")");
    require(accounting.measurementApplies &&
                (accounting.basis == "measured" || accounting.basis == "measured+estimated"),
            "the measurement applies to the active projection it was taken from");
    require(accounting.projectedTokens == accounting.measuredPromptTokens +
                (accounting.calibrationEstablished ? accounting.calibratedDeltaTokens
                                                 : accounting.estimatedDeltaTokens),
            "projected usage is the measurement plus the calibrated estimated growth since it");
    require((accounting.basis == "measured") == (accounting.estimatedDeltaTokens == 0),
            "an estimated delta is distinguished from measured usage");

    fixture.shutDown();
    cleanup(root);
}

// A construction persisting its projection summary after incorporation never
// releases a later construction's pending guard: "not pending" must mean the
// later construction has settled, so its candidate is already placed.
void checkPendingGuardOwnership()
{
    std::cout << "context-pending-guard-ownership\n";

    const std::string root = scratchRoot("pending-guard");
    cleanup(root);

    FixtureHttpServer server;
    std::string message;

    if (!server.start(message))
    {
        require(false, "the fixture server started");
        return;
    }

    LifecycleFixture fixture;
    require(fixture.assemble(server.port(), root), "the fixture engine assembled");

    const std::string sessionId = "pending-guard-session";
    require(fixture.createSession(sessionId), "the session was created");

    for (int index = 1; index <= 4; ++index)
        require(fixture.commitRecord(sessionId, "history-" + std::to_string(index),
                                     index % 2 == 1 ? recordUserMessage : recordAssistantResponse,
                                     index % 2 == 1 ? "user" : "assistant",
                                     "historical exchange " + std::to_string(index)),
                "historical record " + std::to_string(index) + " was committed");

    fixture.contextManager->establishCapacity(sessionId, fixtureCapacity);
    const ContextBudget budget = fixture.contextManager->budgetFor(sessionId, providerId, modelId);

    require(fixture.contextManager->requestConstruction(sessionId, budget, true, nullptr, ""),
            "the establishing construction was requested");

    // The candidate is requested as soon as the establishment is incorporated,
    // while its projection summary may still be persisting.
    bool candidateRequested = false;
    bool prematureRelease = false;

    const bool settled = fixture.drive([&]
    {
        if (!candidateRequested)
        {
            if (fixture.contextManager->activeContext(sessionId) == nullptr)
                return false;

            candidateRequested =
                fixture.contextManager->requestConstruction(sessionId, budget, false, nullptr, "");
            return false;
        }

        if (fixture.contextManager->constructionPending(sessionId))
            return false;

        prematureRelease = fixture.contextManager->candidateContext(sessionId) == nullptr;
        return true;
    }, 20000);

    require(candidateRequested, "the candidate construction was requested after establishment");
    require(settled, "the candidate construction settled");
    require(!prematureRelease,
            "the pending guard was released only by the candidate construction that owned it");

    fixture.shutDown();
    cleanup(root);
}

}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::cerr << "usage: engine_session_lifecycle_restart_test <check>\n";
        return 2;
    }

    const std::string check = argv[1];

    if (check == "lifecycle-restart-prepare" && argc == 4)
        return prepareRestart(argv[2], static_cast<std::uint16_t>(std::stoi(argv[3])));

    if (check == "lifecycle-restart-restores-provider-and-context")
        checkRestartRestoresProviderAndContext();
    else if (check == "lifecycle-candidate-evaluation-threshold")
        checkCandidateEvaluationThreshold();
    else if (check == "lifecycle-upgrade-restores-unrecorded-sessions")
        checkUpgradeRestoresUnrecordedSessions();
    else if (check == "lifecycle-startup-restoration-paced")
        checkStartupRestorationPaced();
    else if (check == "prefix-continuity-tool-cycle")
        checkPrefixContinuityToolCycle();
    else if (check == "context-pending-guard-ownership")
        checkPendingGuardOwnership();
    else
    {
        std::cerr << "unknown check: " << check << '\n';
        return 2;
    }

    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
