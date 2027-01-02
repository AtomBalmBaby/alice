//
// The native engine's normal operational startup implementation.
//
// Every subsystem is initialized through its own existing state machine over the
// common registered-instance collection. No subsystem observes another
// synchronously, no central dependency manager exists, and no synthetic fixture
// participates. The engine remains operational with no inference provider, no
// connected extension and no diagnostic consumer.
//

#include "production_startup.h"
#include "engine_settings.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "alice/engine/activity_notifier.h"
#include "alice/engine/change_notification.h"
#include "alice/engine/configuration_loader.h"
#include "alice/engine/execution_deadlines.h"
#include "alice/engine/database.h"
#include "alice/engine/diagnostic.h"
#include "alice/engine/inference_capabilities.h"
#include "alice/engine/mission_commander.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/capability_composition.h"
#include "alice/engine/project_registry.h"
#include "alice/engine/openai_compatible_provider.h"
#include "alice/engine/protocol_session.h"
#include "alice/engine/session.h"
#include "alice/engine/session_capabilities.h"
#include "alice/engine/session_commit_notifier.h"
#include "alice/engine/session_context.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/threaded_registry.h"
#include "alice/engine/tcp_transport.h"
#include "alice/engine/web_session.h"
namespace alice::engine
{

namespace
{

std::atomic<bool> productionShutdownRequested{ false };

void requestProductionShutdown(int)
{
    productionShutdownRequested.store(true);
}

// Ordinary operational cadence. This is not an architectural scheduling policy:
// each instance owns its own progression and state-owned timing.
constexpr std::chrono::milliseconds operationalPassCadence{ 20 };

// Bounded settlement window for a graceful stop.
constexpr std::size_t productionStopPassLimit = 600;

// The connection factory that admits a browser interface session over the existing
// byte transport. The listener still owns binding, acceptance, identity and resource
// policy, so this is not a second scheduler and not a redesign of the functioning
// infrastructure. Mission 11.2: the same endpoint serves both the existing native
// protocol and the browser interface; one admitted connection identifies the
// incoming protocol from its first bytes and serves it accordingly.
transport::ConnectionFactory productionSessionFactory(const std::shared_ptr<protocol::ProtocolContext>& context,
                                                      const std::string& webRoot)
{
    return [context, webRoot](transport::ConnectionId id, transport::Socket socket, transport::Endpoint local,
                              transport::Endpoint remote,
                              const std::shared_ptr<transport::ConnectionDirectory>& connections,
                              const transport::TcpTransportSettings& settings) -> std::shared_ptr<transport::TcpConnection>
    {
        web::WebSessionSettings webSettings;
        webSettings.webRoot = webRoot;

        return std::make_shared<web::WebSession>(id, std::move(socket), local, remote,
                                                connections, settings, context, webSettings);
    };
}

}

int runProductionEngine(const ProductionEnginePaths& paths)
{
    std::cout << "Alice native engine development build\n";
    std::cout << "Production engine startup\n";
    std::cout << '\n';

    // --- The engine-wide configuration (Mission 10) -------------------------
    //
    // The authoritative engine-wide configuration is ~/.alice/alice.json. It is
    // established at startup: created from the documented default when absent,
    // loaded and preserved when present, validated through the existing
    // configuration infrastructure. Invalid configuration is reported with an
    // actionable diagnostic and the engine exits with failure; explicitly supplied
    // values are never silently substituted.
    StartupConfiguration startup;

    if (establishEngineConfiguration(paths, startup) != 0)
    {
        std::cerr << "the engine configuration is not usable:\n";

        for (const std::string& diagnostic : startup.diagnostics)
            std::cerr << "  " << diagnostic << '\n';

        return 1;
    }

    std::cout << "effective engine configuration: "
              << (startup.engineConfigurationFound ? startup.engineConfigurationPath
                                                  : std::string("none; compiled defaults"))
              << '\n';
    std::cout << "effective engine storage root: " << startup.storageRoot << '\n';
    std::cout << "effective provider configuration: "
              << (startup.providerConfigurationFound ? startup.providerConfigurationPath
                                                    : std::string("none"))
              << '\n';

    transport::TcpTransportSettings transportSettings;
    transportSettings.address = startup.listenAddress;
    transportSettings.port = startup.port;

    protocol::ProtocolSessionSettings sessionSettings;

    auto context = std::make_shared<protocol::ProtocolContext>(sessionSettings);
    context->diagnostics().setCapacity(sessionSettings.diagnosticCapacity);
    context->capabilities().setRemoteRouter([context](const protocol::InvocationRequest& request,
                                                       protocol::InvocationOutcome& output,
                                                       protocol::ProtocolError& error) {
        // Mission 11.8: the registry established the routing target from the
        // originating session's project identity. An empty target leaves this
        // router's own deterministic selection for sessionless peer invocations.
        std::string owner = request.targetParticipant;
        if (owner.empty())
            owner = context->capabilities().participantForOperation(request.operation);
        if (owner.empty())
        {
            error.failure = protocol::ProtocolFailure::UnknownOperation;
            error.message = "no capability provides " + request.operation;
            error.executed = false;
            return false;
        }
        const std::shared_ptr<protocol::ProtocolSession> ownerSession = context->sessionForParticipant(owner);
        if (ownerSession == nullptr)
        {
            error.failure = protocol::ProtocolFailure::ParticipantGone;
            error.message = "the participant providing " + request.operation + " is no longer connected";
            error.executed = false;
            error.retryable = true;
            return false;
        }
        if (!ownerSession->routeRemote(request, error))
            return false;
        output.deferred = true;
        return true;
    });
    auto directory = std::make_shared<transport::ConnectionDirectory>();
    transport::ListenerReadinessStore readiness;

    StateMachineList machines;

    // Registry and lifecycle management for independently executing state
    // machine instances (Mission 11.1). Registered instances run in their own
    // OS execution threads; the operating system schedules them.
    ThreadedRegistry workers;

    // --- Configuration initialization --------------------------------------
    configuration::ConfigurationStore configurationStore;

    std::vector<configuration::ConfigurationRequest> configurationRequests;

    if (startup.engineConfigurationFound)
        configurationRequests.push_back(configuration::ConfigurationRequest{
            "engine configuration", startup.engineConfigurationPath,
            configuration::ConfigurationTarget::Engine});

    if (startup.providerConfigurationFound)
        configurationRequests.push_back(configuration::ConfigurationRequest{
            "provider configuration", startup.providerConfigurationPath,
            configuration::ConfigurationTarget::Providers});

    auto configurationLoader = machines.create<configuration::ConfigurationLoader>(
        configurationStore, configurationRequests);

    // --- Database initialization -------------------------------------------
    database::DatabaseReadinessStore databaseReadiness;
    notifications::ChangeDispatcher changeDispatcher;

    auto databaseSubsystem = machines.create<database::DatabaseSubsystem>(
        configurationStore, databaseReadiness, std::vector<std::string>{ database::engineScopeName },
        database::DatabaseScope::defaultSubmissionCapacity, startup.storageRoot, &changeDispatcher);

    // --- Session persistence and context management ------------------------
    //
    // The session subsystem observes database scope readiness locally in its
    // own states and establishes the additive session schema. The context
    // manager and the native session capability resolve the store from the
    // published readiness; there is no central startup dependency resolver.

    session::SessionReadinessStore sessionStoreReadiness;
    session::NowTracker nowTracker;

    auto sessionSubsystem = machines.create<session::SessionSubsystem>(
        databaseReadiness, sessionStoreReadiness, database::engineScopeName, &changeDispatcher);

    // --- Project identity and workspace resolution --------------------------
    //
    // The project registry establishes the persistent project identities and the
    // session-association preload; the workspace resolver is the one authoritative
    // mechanism for a session's workspace root (Mission 11.7, §3 and §5). The
    // configuration-declared project seeds are registered through the registry's
    // own establishment state machine.
    projects::ProjectRegistry projectRegistry;
    projects::WorkspaceResolver workspaceResolver(&projectRegistry);

    // Mission 11.8: the capability registry resolves participant scopes and
    // session projects through the single established authorities; no second
    // registry or routing mechanism exists.
    context->capabilities().setProjectAuthority(&projectRegistry);
    context->capabilities().setWorkspaceResolver(&workspaceResolver);

    std::vector<projects::ProjectInfo> projectSeeds;

    for (const ProjectSeed& seed : startup.projectSeeds)
    {
        projects::ProjectInfo project;
        std::string message;

        if (!projects::canonicalWorkspacePath(seed.workspace, project.workspaceRoot, message))
        {
            std::cout << "a configured project seed could not be resolved: " << message << '\n';
            continue;
        }

        project.id = projects::projectIdForWorkspace(project.workspaceRoot);
        project.name = seed.name.empty()
            ? std::filesystem::path(project.workspaceRoot).filename().string()
            : seed.name;

        projects::projectLocalPaths(project.workspaceRoot, project.configPath,
                                    project.databasePath);
        project.createdAt = projects::currentTimestamp();

        projectSeeds.push_back(project);
    }

    auto projectRegistrySubsystem = machines.create<projects::ProjectRegistrySubsystem>(
        databaseReadiness, projectRegistry, workspaceResolver, std::move(projectSeeds));
    // --- Change notification ------------------------------------------------
    auto changeNotifier = machines.create<notifications::ChangeNotifier>(changeDispatcher);
    // --- Committed-change notifications to connected participants ----------
    //
    // Mission 12: the dashboard subscribes to authoritative engine state changes
    // through the existing notification infrastructure. Committed changes of the
    // session's durable information are published to connected participants as
    // protocol notifications, so consumers retrieve incrementally instead of
    // repeatedly retrieving the whole history. No second event mechanism exists.
    auto sessionCommitNotifier = machines.create<SessionCommitNotifier>(
        changeDispatcher,
        [context](const std::string& topic, const protocol::Value& content)
        {
            context->broadcastNotify(topic, content);
        },
        database::engineScopeName,
        std::vector<std::pair<std::string, std::string>>
        {
            { "session_records", "session.records" },
            { "session_todos", "session.todos" },
            { "context_projections", "session.context" },
            { "sessions", "sessions.changed" },
            { "projects", "projects.changed" }
        });

    // --- NOW activity notifications ------------------------------------------
    //
    // Mission 12: activity started, updated or settled is published to connected
    // participants through the existing notification infrastructure, so the NOW
    // view subscribes to activity changes instead of repeatedly polling.
    auto activityNotifier = machines.create<ActivityNotifier>(
        [context](const std::string& sessionId, std::size_t occurrences)
        {
            protocol::Value content = protocol::Value::object();
            content.setMember("sessionId", protocol::Value::text(sessionId));
            content.setMember("occurrences",
                               protocol::Value::integer(static_cast<std::int64_t>(occurrences)));
            context->broadcastNotify("session.activity", content);
        });

    nowTracker.setActivityObserver([activityNotifier](const std::string& sessionId,
                                                      const std::string& requestId,
                                                      const std::string& kind)
    {
        activityNotifier->publish(sessionId, requestId, kind);
    });

    // --- Consolidated native file-manipulation capability (Mission 8) --------
    //
    // Whole-file creation and fingerprint-guarded replacement, coordinated line
    // edits, appends, deletion, movement, copying, directory listing and path
    // inspection, served through the same universal capability contract as the
    // file-reading, file-search and bash capabilities. Reading is provided by the
    // file capability's read operation, so no second file reader exists here.
    // Workspace-relative paths resolve through the originating session's project
    // association. A registration failure is reported, never accommodated.
    capabilities::FileManipulationSettings capabilitySettings;

    if (!paths.storageRoot.empty())
        capabilitySettings.baseDirectory = paths.storageRoot;

    // Workspace-relative paths resolve through the originating session's project
    // association (Mission 11.7, §5); baseDirectory remains the fallback for an
    // invocation without a resolved association.
    capabilitySettings.workspaceResolver = &workspaceResolver;

    // The stale-fingerprint recovery query resolves the session's published store
    // through the existing readiness publication. Absence of a published store
    // leaves a stale fingerprint refused; no second history mechanism exists.
    capabilitySettings.sessionStoreResolver = [&sessionStoreReadiness](const std::string& sessionId)
    {
        (void)sessionId;
        return sessionStoreReadiness.tryAcquire(database::engineScopeName);
    };

    // The engine-wide file policy (Mission 10) is resolved once at startup from
    // the authoritative engine-wide configuration and made available to the
    // capability that owns fingerprint verification. The compiled default
    // (recovery enabled) stands when no engine-wide configuration was established,
    // preserving existing behaviour.
    capabilitySettings.allowStaleFingerprintRecovery = startup.filePolicy.allowStaleFingerprintRecovery;

    std::string settingsMessage;

    if (!capabilitySettings.validate(settingsMessage))
    {
        std::cout << "the capability settings are not usable: " << settingsMessage << '\n';
        return 1;
    }

    auto fileCapability = std::make_unique<capabilities::NativeFileManipulationCapability>(
        machines, capabilitySettings);

    protocol::ProtocolError registrationError;

    if (!context->capabilities().registerLocal("native-engine", fileCapability->declaration(),
                                              fileCapability.get(), registrationError))
    {
        std::cout << "the file-manipulation capability could not be registered: "
                  << registrationError.describe() << '\n';
        return 1;
    }
    // --- Native file-reading capability (Mission 3) -------------------------
    //
    // The one authoritative native file-reading implementation: line-numbered
    // plain text with the canonical path, whole-document content fingerprint,
    // total line count and the actual returned line range. It replaces the
    // superseded filesystem.read and source.read readers. Workspace-relative
    // paths resolve through the originating session's project association. A
    // registration failure is reported, never accommodated; the engine continues
    // without it.
    capabilities::FileReadSettings fileReadSettings;

    if (!paths.storageRoot.empty())
        fileReadSettings.baseDirectory = paths.storageRoot;

    fileReadSettings.workspaceResolver = &workspaceResolver;

    auto fileReadCapability = std::make_unique<capabilities::NativeFileReadCapability>(
        machines, fileReadSettings);

    if (!context->capabilities().registerLocal("native-engine", fileReadCapability->declaration(),
                                              fileReadCapability.get(), registrationError))
    {
        std::cout << "the file-reading capability could not be registered: "
                  << registrationError.describe()
                  << "\n; the engine continues without the file-reading capability.\n";
    }
    // --- Native file-search capability (Mission 4) -------------------------
    //
    // Routine source discovery through grep, find, sed and shell pipelines is
    // replaced by this native capability: a single file or a recursive directory
    // search with literal text or regular expressions, case sensitivity,
    // filename glob filters and surrounding context lines. Directory traversal
    // respects .gitignore rules by default. No search database or indexing
    // subsystem exists and no external shell command is invoked. Workspace-
    // relative paths resolve through the originating session's project
    // association. A registration failure is reported, never accommodated; the
    // engine continues without it.
    capabilities::FileSearchSettings fileSearchSettings;

    if (!paths.storageRoot.empty())
        fileSearchSettings.baseDirectory = paths.storageRoot;

    fileSearchSettings.workspaceResolver = &workspaceResolver;
    // Mission 12: the operator-configurable native search presentation defaults.
    // Compact is the preferred model-facing default for source searches; the
    // serialized result bound and the presented line bound stay configured.
    fileSearchSettings.defaultPresentation = startup.fileSearch.searchPresentation;
    fileSearchSettings.maximumResultBytes =
        static_cast<std::size_t>(startup.fileSearch.searchResultBytes);
    fileSearchSettings.maximumLineBytes =
        static_cast<std::size_t>(startup.fileSearch.searchLineBytes);

    auto fileSearchCapability = std::make_unique<capabilities::NativeFileSearchCapability>(
        machines, fileSearchSettings);

    if (!context->capabilities().registerLocal("native-engine", fileSearchCapability->declaration(),
                                               fileSearchCapability.get(), registrationError))
    {
        std::cout << "the file-search capability could not be registered: "
                  << registrationError.describe()
                  << "\n; the engine continues without the file-search capability.\n";
    }
    // --- Native bash capability ---------------------------------------------
    //
    // The engine's own shell execution, declared and served through the same universal
    // capability contract as the file capability. A registration failure is
    // reported, never accommodated; the engine continues without it and reports its
    // absence rather than inventing a capability it does not hold.
    capabilities::NativeBashSettings bashSettings;

    // Commands execute in the originating session's project workspace when the
    // association resolves (Mission 11.7, §5).
    bashSettings.workspaceResolver = &workspaceResolver;

    // The one authoritative execution deadline policy. It is loaded once through
    // the existing configuration infrastructure and shared: the execution
    // subsystem takes each execution's deadline from it and the independent
    // deadline monitor measures outstanding invocations against the same policy.
    // No consumer derives a bound of its own. An unpublished configuration keeps
    // the documented defaults; a malformed section is reported, never accommodated.
    execution::DeadlinePolicy deadlinePolicy;
    std::string deadlinePolicyMessage;

    const auto engineConfiguration = configurationStore.tryAcquireEngine();

    if (engineConfiguration != nullptr &&
        !deadlinePolicy.loadFromConfiguration(*engineConfiguration, deadlinePolicy,
                                              deadlinePolicyMessage))
        std::cout << "the execution deadline policy could not be loaded: "
                  << deadlinePolicyMessage
                  << "\n; the documented defaults are used.\n";

    bashSettings.deadlinePolicy = deadlinePolicy;

    // Live command output increments publish through the existing NOW authority:
    // bounded, non-blocking increments keyed by invocation identity.
    bashSettings.nowTracker = &nowTracker;

    // The operator-configurable native-capability preference policy resolved from the
    // engine-wide configuration (Mission 11). It is applied before any command is
    // admitted, so Bash stays the universal fallback rather than the default
    // mechanism for ordinary file inspection.
    bashSettings.nativePreference = startup.nativePreference;
    // Mission 12: the three independently configurable managed-Bash output
    // boundaries. Durable retention, the settled-command preview and the
    // retained-output retrieval page are each separate: increasing durable
    // retention never increases what reaches the inference context, and preview
    // omission is not durable deletion.
    bashSettings.maximumOutputBytes =
        static_cast<std::size_t>(startup.bashOutput.retainedOutputBytes);

    bashSettings.presentation.stdoutBytes =
        static_cast<std::size_t>(startup.bashOutput.stdoutPresentationBytes);

    bashSettings.presentation.stderrBytes =
        static_cast<std::size_t>(startup.bashOutput.stderrPresentationBytes);

    bashSettings.outputReadPageBytes =
        static_cast<std::size_t>(startup.bashOutput.outputPresentationBytes);

    bashSettings.outputSearchMatches =
        static_cast<std::size_t>(startup.bashOutput.outputSearchMatches);

    // Committed execution evidence retrieval resolves through the existing
    // readiness publication, exactly as the file capability's
    // stale-fingerprint recovery does. No second evidence database exists.
    bashSettings.storeResolver = [&sessionStoreReadiness](const std::string& sessionId)
    {
        (void)sessionId;
        return sessionStoreReadiness.tryAcquire(database::engineScopeName);
    };
    auto bashCapability = std::make_unique<capabilities::NativeBashCapability>(
        machines, bashSettings);

    if (!context->capabilities().registerLocal("native-engine", bashCapability->declaration(),
                                              bashCapability.get(), registrationError))
    {
        std::cout << "the bash capability could not be registered: " << registrationError.describe()
                  << "\n; the engine continues without the bash capability.\n";
    }
    // --- Universal capability composition (Mission 9) -----------------------
    //
    // The output of one capability is used directly as the input of another
    // without the model receiving, reproducing or retransmitting the intermediate
    // content. One registration describes the single composed operation; every
    // constituent resolves through the universal registry and executes through
    // its ordinary capability contract. A registration failure is reported, never
    // accommodated; the engine continues without it.
    capabilities::CompositionSettings compositionSettings;

    compositionSettings.registry = &context->capabilities();

    // Evidence commitment and reconciliation resolve the session's published
    // store through the existing readiness publication. No second evidence
    // database exists.
    compositionSettings.sessionStoreResolver = [&sessionStoreReadiness](const std::string& sessionId)
    {
        (void)sessionId;
        return sessionStoreReadiness.tryAcquire(database::engineScopeName);
    };

    auto compositionCapability = std::make_unique<capabilities::NativeCompositionCapability>(
        machines, compositionSettings);

    if (!context->capabilities().registerLocal("native-engine", compositionCapability->declaration(),
                                              compositionCapability.get(), registrationError))
    {
        std::cout << "the composition capability could not be registered: "
                  << registrationError.describe()
                  << "\n; the engine continues without universal capability composition.\n";
    }

    auto gitChangeWatcher = machines.create<capabilities::GitChangeWatcher>(
        projectRegistry,
        [context](const projects::ProjectInfo& project)
        {
            protocol::Value content = protocol::Value::object();
            content.setMember("projectId", protocol::Value::text(project.id));
            content.setMember("projectName", protocol::Value::text(project.name));
            content.setMember("worktreeRoot", protocol::Value::text(project.workspaceRoot));
            context->broadcastNotify("git.changed", content);
        });
    // --- Native read-only Git status (minimal Source Control) ----------------
    capabilities::GitStatusSettings gitSettings;
    gitSettings.workspaceResolver = &workspaceResolver;
    auto gitCapability = std::make_unique<capabilities::NativeGitStatusCapability>(gitSettings);
    if (!context->capabilities().registerLocal("native-engine", gitCapability->declaration(),
                                               gitCapability.get(), registrationError))
    {
        std::cout << "the Git status capability could not be registered: "
                  << registrationError.describe()
                  << "\n; the engine continues without the Source Control widget capability.\n";
    }
    // --- Native projects capability -----------------------------------------
    //
    // Registered projects are viewed and registered through the existing universal
    // capability contract. The registration failure is reported, never
    // accommodated; the engine continues without the projects capability.
    auto projectsCapability = std::make_unique<projects::NativeProjectCapability>(
        machines, projectRegistry, projects::ProjectCapabilitySettings());

    if (!context->capabilities().registerLocal("native-engine", projectsCapability->declaration(),
                                              projectsCapability.get(), registrationError))
    {
        std::cout << "the projects capability could not be registered: " << registrationError.describe()
                  << "\n; the engine continues without the projects capability.\n";
    }
    // --- Inference provider registry and inference capability --------------
    //
    // Providers are drivers registered independently of the engine's architecture.
    // The OpenAI-compatible driver is registered here like any future provider;
    // its absence or failure is reported, never accommodated, and the engine
    // remains operational with no provider, no provider configuration and no
    // connected participant.
    inference::InferenceProviderRegistry inferenceProviders;

    std::string providerRegistrationMessage;

    if (!inferenceProviders.addProvider(std::make_shared<inference::OpenAiCompatibleProvider>(),
                                    providerRegistrationMessage))
        std::cout << "the inference provider could not be registered: " << providerRegistrationMessage << '\n';

    capabilities::InferenceCapabilitySettings inferenceSettings;

    std::unique_ptr<capabilities::NativeInferenceCapability> inferenceCapability;

    if (!inferenceSettings.validate(settingsMessage))
    {
        // Invalid inference settings are reported explicitly; the engine still
        // starts and operates without the inference capability.
        std::cout << "the inference settings are not usable: " << settingsMessage
                  << "; the engine continues without the inference capability.\n";
    }
    else
    {
        inferenceCapability = std::make_unique<capabilities::NativeInferenceCapability>(
            machines, inferenceSettings, inferenceProviders, &context->capabilities(), &configurationStore,
            sessionStoreReadiness, database::engineScopeName, &nowTracker);

        if (!context->capabilities().registerLocal("native-engine", inferenceCapability->declaration(),
                                                  inferenceCapability.get(), registrationError))
            std::cout << "the inference capability could not be registered: " << registrationError.describe() << '\n';
    }

    // --- Context management -------------------------------------------------
    //
    // The context manager observes committed changes through the existing
    // notification infrastructure and constructs candidate contexts without
    // pausing productive activity. The inference capability is its boundary
    // probe: promotion occurs only at a safe inference request boundary.
    auto contextManager = machines.create<context::ContextManager>(
        machines, &changeDispatcher, database::engineScopeName, sessionStoreReadiness,
        &nowTracker, inferenceCapability.get(), context::ContextSelectionPolicy(),
        &context->capabilities(), &configurationStore);

    // Discovery publishes the reported model context capacity through the
    // existing context accounting when a context manager is established.
    if (inferenceCapability)
        inferenceCapability->setContextManager(contextManager.get());

    // The engine-owned fresh acquisition boundary for the replace-fresh mode is
    // bound to the existing file.read capability's own bounded read path; no
    // secondary filesystem reader exists beside it.
    contextManager->setFreshSourceAcquirer(fileReadCapability.get());

    // Automatic candidate evaluation (alice.json context.candidateEvaluation).
    {
        context::CandidateEvaluationPolicy evaluationPolicy;
        evaluationPolicy.enabled = startup.candidateEvaluation.enabled;
        evaluationPolicy.evaluationThresholdPercent =
            startup.candidateEvaluation.evaluationThresholdPercent;
        contextManager->setCandidateEvaluationPolicy(evaluationPolicy);
    }
    // The engine-owned context selection policy (alice.json context.selection).
    // Absent settings take the documented defaults and the absence stands. It is
    // engine-owned configuration; the browser is a control and presentation surface
    // only. No forced summarization is performed: the design is explicit that
    // forced summarization and arbitrary limits are not substitutes for proper
    // context selection.
    {
        context::ContextSelectionPolicy selectionPolicy;
        selectionPolicy.sourceRetentionMode = startup.contextSelection.sourceRetentionMode;
        selectionPolicy.recentInteractionRecords = startup.contextSelection.recentInteractionRecords;
        selectionPolicy.excludeSupersededFileReads = startup.contextSelection.excludeSupersededFileReads;
        selectionPolicy.excludeRedundantToolResults = startup.contextSelection.excludeRedundantToolResults;
        selectionPolicy.excludeRepeatedDirectoryListings = startup.contextSelection.excludeRepeatedDirectoryListings;
        selectionPolicy.excludeObsoleteDiagnostics = startup.contextSelection.excludeObsoleteDiagnostics;
        selectionPolicy.excludeSettledHistoricalReasoning = startup.contextSelection.excludeSettledHistoricalReasoning;
        selectionPolicy.excludeHistoricalSourceSnapshots = startup.contextSelection.excludeHistoricalSourceSnapshots;
        selectionPolicy.excludeConsolidatedSourceRanges = startup.contextSelection.excludeConsolidatedSourceRanges;
        selectionPolicy.promotionPressurePercent = startup.contextSelection.promotionPressurePercent;
        selectionPolicy.promotionChurnBound = startup.contextSelection.promotionChurnBound;
        contextManager->setSelectionPolicy(selectionPolicy);
    }


    // --- Mission Commander foundation (Mission 13.2) -------------------------
    //
    // The published commanders of the established sessions and the model-facing
    // mission capability. The capability never invokes inference and never
    // establishes a separate execution path: the Mission Commander interprets
    // and fulfills disposition requests through the existing session and
    // execution infrastructure. Supervisor state occurrences are published to
    // connected participants through the existing notification infrastructure,
    // so no polling exists.
    commander::MissionCommanderRegistry commanderRegistry;

    auto missionCapability = std::make_unique<capabilities::NativeMissionCapability>(&commanderRegistry);

    if (!context->capabilities().registerLocal("native-engine", missionCapability->declaration(),
                                              missionCapability.get(), registrationError))
        std::cout << "the mission capability could not be registered: " << registrationError.describe()
                  << "\n; the engine continues without model-requested continuation.\n";
    // --- Native session capability ------------------------------------------
    //
    // Session and context operations are exposed through the existing
    // universal capability contract. No separate context protocol exists.
    std::unique_ptr<capabilities::NativeSessionCapability> sessionCapability =
        std::make_unique<capabilities::NativeSessionCapability>(
            machines, sessionStoreReadiness, database::engineScopeName, &nowTracker,
            contextManager.get(), &context->capabilities(), &workers,
            &inferenceProviders, &configurationStore, connection::ProviderConnectionSettings(),
            &workspaceResolver, &projectRegistry, &commanderRegistry,
            [context](const protocol::Value& content)
            {
                context->broadcastNotify("mission.commander", content);
            });

    if (!context->capabilities().registerLocal("native-engine", sessionCapability->declaration(),
                                              sessionCapability.get(), registrationError))
        std::cout << "the session capability could not be registered: " << registrationError.describe() << '\n';

    // HOTFIX — Fragmented File Read Detection: the engine-wide read-fragmentation
    // detection policy is resolved once at startup from the authoritative
    // engine-wide configuration and made available to the repetition guard the
    // session capability owns. The compiled defaults stand when no engine-wide
    // configuration was established, preserving existing behaviour.
    {
        workers::ReadFragmentationPolicy fragmentationPolicy;
        fragmentationPolicy.enabled = startup.readFragmentation.enabled;
        fragmentationPolicy.minimumCalls = startup.readFragmentation.minimumCalls;
        fragmentationPolicy.maximumLineSpan = startup.readFragmentation.maximumLineSpan;
        sessionCapability->setReadFragmentationPolicy(fragmentationPolicy);
    }

    // Engine-owned session restoration: the restart policy, the selected
    // providers' model discovery and the establishment of every active,
    // not-stopped session's loop once the store is ready. Neither the browser
    // nor the operator initiates it.
    sessionCapability->setSessionRestorationPolicy(startup.sessionRestoration.resumeOnEngineRestart);
    sessionCapability->setConfiguredProviderDefault(
        startup.providerSelection.defaultProvider,
        startup.providerSelection.defaultModel);

    if (inferenceCapability)
        sessionCapability->setProviderDiscovery(
            [inference = inferenceCapability.get()](
                const std::string& provider,
                capabilities::NativeSessionCapability::DiscoveryCompletion completion)
            {
                return inference->requestEngineDiscovery(provider, std::move(completion));
            });

    const std::shared_ptr<StateMachine> startupRestoration =
        sessionCapability->beginStartupRestoration();


    // --- Listening endpoint and protocol sessions ---------------------------
    auto listener = machines.create<transport::TcpListener>(transportSettings, machines, directory,
                                                            readiness, productionSessionFactory(context, paths.webRoot));

    alice::engine::EngineIdentity identity;
    identity.id = "alice-native-engine";
    identity.build = "Alice native engine development build";
    identity.processId = static_cast<int>(::getpid());
    identity.startedAt = std::chrono::steady_clock::now();
    // Production startup is real operational activity, not a synthetic workload.
    identity.syntheticWorkload = false;
    identity.storageRoot = startup.storageRoot;
    identity.configurationPath = startup.engineConfigurationPath;

    auto diagnostics = machines.create<alice::engine::diagnostics::EngineDiagnostics>(
        machines, identity, &context->diagnostics(), paths.diagnosticInterval,
        // Mission 11.8 operator observability: connected participant identity, type,
        // associated project and workspace, connection state and registered
        // capability namespaces and operations, published through the existing
        // diagnostic record contract.
        [context]() {
            std::vector<alice::engine::ParticipantDiagnosticRecord> records;

            for (const protocol::ParticipantObservation& observation :
                 context->participantObservations())
            {
                alice::engine::ParticipantDiagnosticRecord record;
                record.participant = observation.participant;
                record.type = observation.type;
                record.workspaceRoot = observation.workspaceRoot;
                record.projectId = observation.projectId;
                record.scopeState = observation.scopeState;
                record.connectionState = observation.connectionState;
                record.namespaces = observation.namespaces;
                record.operations = observation.operations;
                records.push_back(record);
            }

            return records;
        },
        // Mission 12 §6 diagnostic observability: the invocation activity —
        // originating participant, capability namespace and operation, frequency,
        // lifecycle and outstanding protocol requests — published into each
        // record through the existing diagnostic contract.
        [context]() { return context->invocationActivity(); },
        [sessionCapability = sessionCapability.get()]() {
            return sessionCapability->agentDeliveryDiagnostics();
        },
        // Database scope occupancy and refused-submission accounting: readable
        // without any queue submission, so the diagnostics remain available
        // while a scope is saturated. Absence stays absence: an unpublished
        // scope reports none.
        [&databaseReadiness]() {
            std::vector<alice::engine::DatabaseScopeDiagnosticRecord> records;

            std::shared_ptr<database::DatabaseScope> scope =
                databaseReadiness.tryAcquireScope(database::engineScopeName);

            if (scope != nullptr)
            {
                alice::engine::DatabaseScopeDiagnosticRecord record;
                record.scopeName = scope->scopeName();
                record.pendingCount = scope->pendingCount();
                record.completedCount = scope->completedCount();
                record.droppedCompletedCount = scope->droppedCompletedCount();
                record.submissionRejections = scope->submissionRejectionCount();
                record.capacity = scope->submissionCapacity();
                records.push_back(record);
            }

            return records;
        });

    ::signal(SIGINT, requestProductionShutdown);
    ::signal(SIGTERM, requestProductionShutdown);

    std::cout << "the project registry, the change notifier, the committed-change",
    std::cout << "notifier, the listening endpoint, the consolidated native file capability,",
    std::cout << "the native bash capability, the native projects capability and the native",
    std::cout << "inference capability, the context manager, the native session capability, and the",
    std::cout << "engine diagnostics publisher. Stop with SIGINT or SIGTERM.\n";
    std::cout << "diagnostics publisher. Stop with SIGINT or SIGTERM.\n";
    std::cout << '\n';

    const auto startedAt = std::chrono::steady_clock::now();
    std::size_t stoppingPasses = 0;
    bool stopping = false;
    bool listeningReported = false;
    bool bindFailed = false;
    bool listeningEstablished = false;
    bool listenerFailureReported = false;

    // Request graceful settlement of every initialized subsystem and every
    // admitted session, so the registered collection empties through their own
    // states instead of burning the settlement window.
    const auto requestGracefulSettlement = [&]() {
        stopping = true;
        listener->requestState(alice::engine::system::SHUTDOWN);
        diagnostics->requestState(alice::engine::system::SHUTDOWN);
        databaseSubsystem->requestState(alice::engine::system::SHUTDOWN);
        sessionSubsystem->requestState(alice::engine::system::SHUTDOWN);
        projectRegistrySubsystem->requestState(alice::engine::system::SHUTDOWN);
        contextManager->requestState(alice::engine::system::SHUTDOWN);
        configurationLoader->requestState(alice::engine::system::SHUTDOWN);
        changeNotifier->requestState(alice::engine::system::SHUTDOWN);
        sessionCommitNotifier->requestState(alice::engine::system::SHUTDOWN);
        activityNotifier->requestState(alice::engine::system::SHUTDOWN);
        startupRestoration->requestState(alice::engine::system::SHUTDOWN);

        // Outstanding inference obligations settle through their own states:
        // cancellation is requested so running transfers abort promptly.
        if (inferenceCapability)
            inferenceCapability->cancelAllExecutions();
        // Every persistent bash session settles through its own states: its
        // shell is ended and its queued commands are settled truthfully through
        // their own deferred identities, so no session outlives the engine
        // silently.
        if (bashCapability)
            bashCapability->requestShutdown();

        for (const transport::ConnectionStatus& status : directory->statuses())
        {
            const std::shared_ptr<transport::TcpConnection> connection = directory->tryAcquire(status.id);

            if (connection)
                connection->requestState(alice::engine::system::SHUTDOWN);
        }
    };

    while (machines.registeredCount() > 0)
    {
        const auto now = std::chrono::steady_clock::now();
        const long long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - startedAt).count();

        // A port that cannot be bound is reported explicitly and the engine
        // exits with failure after settling. It is never silently reselected.
        if (!stopping && !listener->failureReason().empty() && !listeningEstablished)
        {
            bindFailed = true;
            std::cerr << "the listening endpoint could not be bound: " << listener->failureReason() << '\n';
            std::cerr << "if the port is occupied, another engine instance is already listening on it.\n";
            requestGracefulSettlement();
        }

        if (!stopping && listener->isListening() && !listeningReported)
        {
            listeningReported = true;
            listeningEstablished = true;
            std::cout << "listening on " << listener->boundEndpoint().describe() << '\n';

            if (configurationStore.readiness() == configuration::Readiness::Ready)
                std::cout << "configuration initialized; published configurations: "
                          << configurationStore.publishedCount() << '\n';
            else if (configurationStore.readiness() == configuration::Readiness::Failed)
                std::cout << "configuration initialization failed: " << configurationStore.failureReason() << '\n';

            if (databaseReadiness.scopeReadiness(database::engineScopeName)
                    == database::ScopeReadiness::Failed)
                std::cout << "database scope initialization failed: "
                          << databaseReadiness.failureReason(database::engineScopeName) << '\n';
        }
        // A listening endpoint that reports a failure after it was already serving
        // does not terminate the engine: established sessions and diagnostics keep
        // operating. The failure is reported once, explicitly.
        if (!stopping && listeningEstablished && !listener->failureReason().empty() && !listenerFailureReported)
        {
            listenerFailureReported = true;
            std::cerr << "the listening endpoint reported a failure after it was serving: " << listener->failureReason() << '\n';
            std::cerr << "the engine continues to operate; new connections cannot be admitted until it is restarted.\n";
        }

        if (!stopping && (productionShutdownRequested.load() || (paths.durationMs > 0 && elapsedMs >= paths.durationMs)))
        {
            std::cout << "graceful shutdown requested; instances settle through their own states.\n";
            requestGracefulSettlement();
        }

        machines.processOnce();

        if (stopping && ++stoppingPasses >= productionStopPassLimit)
        {
            std::cout << "settlement window exhausted; exiting.\n";
            break;
        }

        std::this_thread::yield();
        std::this_thread::sleep_for(operationalPassCadence);
    }

    changeDispatcher.close();

    // Independently executing state-machine instances settle through their
    // own shutdown states; their terminated execution threads are joined and
    // the instances retired safely. Nothing is destroyed while executing.
    workers.requestShutdown();
    workers.joinAndRetire();

    std::cout << '\n';
    std::cout << "engine finished.\n";
    std::cout << "listening endpoint bound: " << listener->boundEndpoint().describe() << '\n';
    std::cout << "connections accepted: " << listener->acceptedCount() << '\n';
    std::cout << "capability invocations: " << fileCapability->invocationCount() << '\n';
    std::cout << "file-manipulation executions settled: " << fileCapability->settledExecutionCount() << '\n';
    if (inferenceCapability)
        std::cout << "inference invocations: " << inferenceCapability->invocationCount()
                  << "; settled: " << inferenceCapability->settledExecutionCount() << '\n';
    if (sessionCapability)
        std::cout << "session invocations: " << sessionCapability->invocationCount() << '\n';
    std::cout << "context constructions: " << contextManager->constructionCount()
              << "; promotions: " << contextManager->promotionCount() << '\n';
    std::cout << "diagnostic records emitted: " << diagnostics->emittedCount() << '\n';
    std::cout << "diagnostic publications reached: " << context->diagnostics().publishedCount() << '\n';
    // Mission 12 observability: the committed-change and activity notification
    // bridges' own accounting. Counts and causes only; never record contents.
    std::cout << "committed-change notifications published: " << sessionCommitNotifier->publishedCount()
              << "; batches: " << sessionCommitNotifier->batchCount()
              << (sessionCommitNotifier->failureReason().empty()
                  ? ""
                  : "; registration failed: " + sessionCommitNotifier->failureReason())
              << '\n';
    std::cout << "activity notifications published: " << activityNotifier->publishedCount()
              << "; occurrences dropped: " << activityNotifier->droppedCount() << '\n';
    std::cout << "instances retired: " << machines.retiredCount() << '\n';

    return bindFailed ? 1 : 0;
}

}