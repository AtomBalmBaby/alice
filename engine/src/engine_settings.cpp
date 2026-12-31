//
// The effective engine configuration resolution (Mission 11.7, §1 and §2).
//
// Precedence: explicit command-line arguments, then the engine configuration
// file, then the compiled defaults. Every read goes through the existing
// configuration infrastructure; nothing here parses JSON itself.
//

#include "engine_settings.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "alice/engine/tcp_transport.h"
#include "alice/engine/session_context.h"
#include "alice/engine/native_capabilities.h"

namespace alice::engine
{

namespace
{

// Record one actionable diagnostic and mark the resolution invalid.
void reject(StartupConfiguration& output, const std::string& diagnostic)
{
    output.diagnostics.push_back(diagnostic);
    output.valid = false;
}

}

std::string aliceHomeDirectory()
{
    const char* home = ::getenv("HOME");

    if (home == nullptr || *home == '\0')
        return std::string();

    return std::string(home) + "/.alice";
}

std::string defaultEngineDirectory(const std::string& homeDirectory)
{
    return homeDirectory.empty() ? std::string() : homeDirectory + "/engine";
}

std::string defaultEngineConfigurationPath(const std::string& homeDirectory)
{
    // Mission 10: the engine-wide configuration is the authoritative persistent
    // file for the whole engine, at ~/.alice/alice.json. It is distinct from the
    // engine storage directory and from the provider configuration.
    return homeDirectory.empty() ? std::string() : homeDirectory + "/alice.json";
}

// The documented default engine-wide configuration document. Written when the
// file is absent on first start. It carries the default policy and is the
// starting point the operator edits; no credential or production value is
// embedded.
std::string defaultEngineConfigurationDocument()
{
    return
        "{\n"
        "  \"file\": {\n"
        "    \"allowStaleFingerprintRecovery\": true,\n"
        "    \"searchPresentation\": \"compact\",\n"
        "    \"searchResultBytes\": 65536,\n"
        "    \"searchLineBytes\": 4096\n"
        "  },\n"
        "  \"repetition\": {\n"
        "    \"readFragmentation\": {\n"
        "      \"enabled\": true,\n"
        "      \"minimumCalls\": 3,\n"
        "      \"maximumLineSpan\": 20\n"
        "    }\n"
        "  },\n"
        "  \"bash\": {\n"
        "    \"nativePreference\": \"redirect\",\n"
        "    \"nativeFileReadEnabled\": true,\n"
        "    \"nativeFileSearchEnabled\": true,\n"
        "    \"retainedOutputBytes\": 1048576,\n"
        "    \"presentation\": {\n"
        "      \"stdoutBytes\": 4096,\n"
        "      \"stderrBytes\": 4096\n"
        "    },\n"
        "    \"outputPresentationBytes\": 65536,\n"
        "    \"outputSearchMatches\": 1000\n"
        "  },\n"
        "  \"session\": {\n"
        "    \"resumeOnEngineRestart\": false\n"
        "  },\n"
        "  \"providers\": {\n"
        "    \"defaultProvider\": \"\",\n"
        "    \"defaultModel\": \"\"\n"
        "  },\n"
    "  \"context\": {\n"
    "    \"candidateEvaluation\": {\n"
    "      \"enabled\": true,\n"
    "      \"evaluationThresholdPercent\": 60\n"
    "    },\n"
    "    \"selection\": {\n"
    "      \"sourceRetentionMode\": \"consolidate-overlapping\",\n"
    "      \"recentInteractionRecords\": 12,\n"
    "      \"excludeSupersededFileReads\": true,\n"
    "      \"excludeRedundantToolResults\": true,\n"
    "      \"excludeRepeatedDirectoryListings\": true,\n"
    "      \"excludeObsoleteDiagnostics\": true,\n"
    "      \"excludeSettledHistoricalReasoning\": true,\n"
    "      \"excludeHistoricalSourceSnapshots\": true,\n"
    "      \"excludeConsolidatedSourceRanges\": true,\n"
    "      \"promotionPressurePercent\": 90,\n"
    "      \"promotionChurnBound\": 3\n"
    "    }\n"
    "  }\n"
        "}\n";
}

bool FilePolicy::loadFromConfiguration(const configuration::Configuration& configuration,
                                       FilePolicy& output, std::string& message)
{
    message.clear();

    output.allowStaleFingerprintRecovery = true;

    return configuration.optionalBoolean("file.allowStaleFingerprintRecovery",
                                         output.allowStaleFingerprintRecovery,
                                         output.allowStaleFingerprintRecovery, message);
}

bool ReadFragmentationPolicy::loadFromConfiguration(const configuration::Configuration& configuration,
                                                    ReadFragmentationPolicy& output, std::string& message)
{
    message.clear();

    output.enabled = true;
    output.minimumCalls = 3;
    output.maximumLineSpan = 20;

    if (!configuration.optionalBoolean("repetition.readFragmentation.enabled",
                                       output.enabled, output.enabled, message))
        return false;

    if (!configuration.optionalInteger("repetition.readFragmentation.minimumCalls",
                                       output.minimumCalls, output.minimumCalls, message))
        return false;

    if (!configuration.optionalInteger("repetition.readFragmentation.maximumLineSpan",
                                       output.maximumLineSpan, output.maximumLineSpan, message))
        return false;

    // A present value outside its documented bound is reported, never silently
    // accommodated: a detection that cannot trigger is a configuration error.
    if (output.minimumCalls < 2)
    {
        message = "repetition.readFragmentation.minimumCalls must be at least 2";
        return false;
    }

    if (output.maximumLineSpan < 1)
    {
        message = "repetition.readFragmentation.maximumLineSpan must be at least 1";
        return false;
    }

    return true;
}
bool BashOutputPolicy::loadFromConfiguration(const configuration::Configuration& configuration,
                                            BashOutputPolicy& output, std::string& message)
{
    message.clear();

    output.retainedOutputBytes = 1048576;
    output.stdoutPresentationBytes = 4096;
    output.stderrPresentationBytes = 4096;
    output.outputPresentationBytes = 65536;
    output.outputSearchMatches = 1000;

    // An absent setting takes the documented default: the default argument is the
    // documented value itself, so absence never replaces it with a zero bound.
    if (!configuration.optionalInteger("bash.retainedOutputBytes",
                                       output.retainedOutputBytes, output.retainedOutputBytes,
                                       message))
        return false;

    if (!configuration.optionalInteger("bash.presentation.stdoutBytes",
                                       output.stdoutPresentationBytes,
                                       output.stdoutPresentationBytes, message))
        return false;

    if (!configuration.optionalInteger("bash.presentation.stderrBytes",
                                       output.stderrPresentationBytes,
                                       output.stderrPresentationBytes, message))
        return false;

    if (!configuration.optionalInteger("bash.outputPresentationBytes",
                                       output.outputPresentationBytes,
                                       output.outputPresentationBytes, message))
        return false;

    if (!configuration.optionalInteger("bash.outputSearchMatches",
                                       output.outputSearchMatches,
                                       output.outputSearchMatches, message))
        return false;

    // A present value outside its documented bound is reported, never silently
    // accommodated: a bound that cannot be applied is a configuration error.
    if (output.retainedOutputBytes < 0)
    {
        message = "bash.retainedOutputBytes must not be negative; zero states "
                    "unbounded retention";
        return false;
    }

    if (output.stdoutPresentationBytes < 0)
    {
        message = "bash.presentation.stdoutBytes must not be negative";
        return false;
    }

    if (output.stderrPresentationBytes < 0)
    {
        message = "bash.presentation.stderrBytes must not be negative";
        return false;
    }

    if (output.outputPresentationBytes < 1)
    {
        message = "bash.outputPresentationBytes must be at least 1";
        return false;
    }

    if (output.outputSearchMatches < 1)
    {
        message = "bash.outputSearchMatches must be at least 1";
        return false;
    }

    return true;
}
bool FileSearchPolicy::loadFromConfiguration(const configuration::Configuration& configuration,
                                            FileSearchPolicy& output, std::string& message)
{
    message.clear();

    output.searchPresentation = "compact";
    output.searchResultBytes = 65536;
    output.searchLineBytes = 4096;

    if (!configuration.optionalString("file.searchPresentation",
                                     output.searchPresentation,
                                     output.searchPresentation, message))
        return false;

    if (!configuration.optionalInteger("file.searchResultBytes",
                                     output.searchResultBytes,
                                     output.searchResultBytes, message))
        return false;

    if (!configuration.optionalInteger("file.searchLineBytes",
                                     output.searchLineBytes,
                                     output.searchLineBytes, message))
        return false;

    // An unknown presentation mode is reported, never accommodated with a guess:
    // a search that cannot present its result is a configuration error.
    capabilities::SearchPresentation mode;

    if (!capabilities::searchPresentationFromName(output.searchPresentation, mode))
    {
        message = "file.searchPresentation must be one of detailed, compact or count";
        return false;
    }

    if (output.searchResultBytes < 1)
    {
        message = "file.searchResultBytes must be at least 1";
        return false;
    }

    if (output.searchLineBytes < 1)
    {
        message = "file.searchLineBytes must be at least 1";
        return false;
    }

    return true;
}



bool SessionRestorationPolicy::loadFromConfiguration(const configuration::Configuration& configuration,
                                                     SessionRestorationPolicy& output, std::string& message)
{
    message.clear();

    output.resumeOnEngineRestart = false;

    return configuration.optionalBoolean("session.resumeOnEngineRestart",
                                         output.resumeOnEngineRestart,
                                         output.resumeOnEngineRestart, message);
}

bool ProviderSelectionPolicy::loadFromConfiguration(const configuration::Configuration& configuration,
                                                    ProviderSelectionPolicy& output,
                                                    std::string& message)
{
    message.clear();
    output.defaultProvider.clear();
    output.defaultModel.clear();

    const char* providerPaths[] = {
        "providers.defaultProvider",
        "providers.default",
        "provider.defaultProvider",
        "provider.default"
    };
    for (const char* path : providerPaths)
    {
        if (configuration.has(path))
            return configuration.optionalString(path, std::string(),
                                               output.defaultProvider, message)
                && configuration.optionalString(
                    configuration.has("providers.defaultModel")
                        ? "providers.defaultModel"
                        : "provider.defaultModel",
                    std::string(), output.defaultModel, message);
    }

    if (!configuration.optionalString("providers.defaultModel", std::string(),
                                      output.defaultModel, message))
        return false;

    return true;
}

bool CandidateEvaluationSettings::loadFromConfiguration(const configuration::Configuration& configuration,
                                                        CandidateEvaluationSettings& output,
                                                        std::string& message)
{
    message.clear();

    output.enabled = true;
    output.evaluationThresholdPercent = 60;

    if (!configuration.optionalBoolean("context.candidateEvaluation.enabled",
                                       output.enabled, output.enabled, message))
        return false;

    if (!configuration.optionalInteger("context.candidateEvaluation.evaluationThresholdPercent",
                                       output.evaluationThresholdPercent,
                                       output.evaluationThresholdPercent, message))
        return false;

    if (output.evaluationThresholdPercent < 0 || output.evaluationThresholdPercent > 100)
    {
        message = "context.candidateEvaluation.evaluationThresholdPercent must be within 0..100";
        return false;
    }

    return true;
}
bool ContextSelectionSettings::loadFromConfiguration(const configuration::Configuration& configuration,
                                                    ContextSelectionSettings& output,
                                                    std::string& message)
{
    message.clear();

    output.sourceRetentionMode = "consolidate-overlapping";
    output.recentInteractionRecords = 12;
    output.excludeSupersededFileReads = true;
    output.excludeRedundantToolResults = true;
    output.excludeRepeatedDirectoryListings = true;
    output.excludeObsoleteDiagnostics = true;
    output.excludeSettledHistoricalReasoning = true;
    output.excludeHistoricalSourceSnapshots = true;
    output.excludeConsolidatedSourceRanges = true;
    output.promotionPressurePercent = 90;
    output.promotionChurnBound = 3;

    // An absent setting takes the documented default: the default argument is the
    // documented value itself, so absence never replaces it with an empty mode.
    if (!configuration.optionalString("context.selection.sourceRetentionMode",
                                      output.sourceRetentionMode, output.sourceRetentionMode,
                                      message))
        return false;

    if (!configuration.optionalInteger("context.selection.recentInteractionRecords",
                                       output.recentInteractionRecords,
                                       output.recentInteractionRecords, message))
        return false;

    if (!configuration.optionalBoolean("context.selection.excludeSupersededFileReads",
                                       output.excludeSupersededFileReads,
                                       output.excludeSupersededFileReads, message))
        return false;

    if (!configuration.optionalBoolean("context.selection.excludeRedundantToolResults",
                                       output.excludeRedundantToolResults,
                                       output.excludeRedundantToolResults, message))
        return false;

    if (!configuration.optionalBoolean("context.selection.excludeRepeatedDirectoryListings",
                                       output.excludeRepeatedDirectoryListings,
                                       output.excludeRepeatedDirectoryListings, message))
        return false;

    if (!configuration.optionalBoolean("context.selection.excludeObsoleteDiagnostics",
                                       output.excludeObsoleteDiagnostics,
                                       output.excludeObsoleteDiagnostics, message))
        return false;

    if (!configuration.optionalBoolean("context.selection.excludeSettledHistoricalReasoning",
                                       output.excludeSettledHistoricalReasoning,
                                       output.excludeSettledHistoricalReasoning, message))
        return false;

    if (!configuration.optionalBoolean("context.selection.excludeHistoricalSourceSnapshots",
                                       output.excludeHistoricalSourceSnapshots,
                                       output.excludeHistoricalSourceSnapshots, message))
        return false;

    if (!configuration.optionalBoolean("context.selection.excludeConsolidatedSourceRanges",
                                       output.excludeConsolidatedSourceRanges,
                                       output.excludeConsolidatedSourceRanges, message))
        return false;

    if (!configuration.optionalInteger("context.selection.promotionPressurePercent",
                                       output.promotionPressurePercent,
                                       output.promotionPressurePercent, message))
        return false;

    if (!configuration.optionalInteger("context.selection.promotionChurnBound",
                                       output.promotionChurnBound,
                                       output.promotionChurnBound, message))
        return false;

    // A present value outside its documented bound is reported, never silently
    // accommodated: a policy that cannot apply is a configuration error.
    if (!alice::engine::context::ContextSelectionPolicy::knownRetentionMode(output.sourceRetentionMode))
    {
        message = "context.selection.sourceRetentionMode must be one of"
            " retain-historical, retain-oldest, consolidate-overlapping or"
            " replace-superseded";
        return false;
    }

    if (output.recentInteractionRecords < 1)
    {
        message = "context.selection.recentInteractionRecords must retain at least"
            " one record";
        return false;
    }

    if (output.promotionPressurePercent < 0 || output.promotionPressurePercent > 100)
    {
        message = "context.selection.promotionPressurePercent must be within 0..100";
        return false;
    }

    if (output.promotionChurnBound < 0)
    {
        message = "context.selection.promotionChurnBound must not be negative";
        return false;
    }

    return true;
}

std::string defaultProviderConfigurationPath(const std::string& homeDirectory)
{
    return homeDirectory.empty() ? std::string() : homeDirectory + "/alice-providers.json";
}

std::string defaultEngineStorageRoot(const std::string& homeDirectory)
{
    return defaultEngineDirectory(homeDirectory);
}

int resolveStartupConfiguration(const ProductionEnginePaths& paths,
                                StartupConfiguration& output)
{
    namespace fs = std::filesystem;

    output = StartupConfiguration();

    const std::string home = aliceHomeDirectory();

    if (home.empty() && paths.storageRoot.empty())
    {
        reject(output,
               "the HOME environment variable is not set, so the permanent engine "
               "locations (~/.alice/engine) cannot be established; name "
               "--engine-storage-root explicitly");
        return 1;
    }

    // --- The engine-wide configuration (Mission 10) --------------------------
    //
    // ~/.alice/alice.json is the authoritative engine-wide configuration file.
    // When it is absent it is created from the documented default document; an
    // existing operator file is loaded and preserved, never overwritten. An
    // explicitly named file that cannot be used is reported, never silently
    // substituted with a default.
    const bool explicitConfiguration = !paths.engineConfiguration.empty();

    output.engineConfigurationPath = explicitConfiguration
        ? paths.engineConfiguration
        : defaultEngineConfigurationPath(home);

    if (!output.engineConfigurationPath.empty())
    {
        configuration::LoadDiagnostic diagnostic;

        if (!configuration::loadFile(output.engineConfigurationPath,
                                     output.engineConfiguration, diagnostic))
        {
            if (explicitConfiguration)
            {
                // An explicitly named file that cannot be used is invalid: the
                // named value is never silently substituted with a default.
                reject(output, "the engine configuration file named with --engine-config "
                               "could not be used: " + diagnostic.describe()
                           + "; correct the file or remove the argument");
                return 1;
            }

            if (diagnostic.kind != configuration::LoadFailure::FileNotFound)
            {
                // The default file exists but could not be read or parsed:
                // reported, never silently defaulted over.
                reject(output, "the engine-wide configuration file could not be used: "
                               + diagnostic.describe()
                           + "; correct the file or remove it");
                return 1;
            }

            // The default file is absent: create it from the documented default
            // document. The parent directory is created when it does not exist;
            // a creation failure is reported, never accommodated.
            std::error_code directoryError;
            std::filesystem::create_directories(
                std::filesystem::path(output.engineConfigurationPath).parent_path(), directoryError);

            if (directoryError)
            {
                reject(output, "the engine-wide configuration directory could not be created: "
                               + directoryError.message());
                return 1;
            }

            std::ofstream creation(output.engineConfigurationPath, std::ios::binary);

            if (!creation.is_open())
            {
                reject(output, "the engine-wide configuration file "
                               + output.engineConfigurationPath
                               + " could not be created on first start; correct the "
                                 "location or its permissions");
                return 1;
            }

            creation << defaultEngineConfigurationDocument();
            creation.close();
        }

        output.engineConfigurationFound = true;

        // Resolve the engine-wide file policy. A present value of the wrong kind
        // is reported, never silently defaulted over.
        std::string policyMessage;

        if (!output.filePolicy.loadFromConfiguration(output.engineConfiguration,
                                                    output.filePolicy, policyMessage))
        {
            reject(output, "file.allowStaleFingerprintRecovery is invalid: " + policyMessage
                           + "; correct the file");
            return 1;
        }

        // Resolve the engine-wide read-fragmentation detection policy. A present
        // value of the wrong kind is reported, never silently defaulted over.
        std::string fragmentationMessage;

        if (!output.readFragmentation.loadFromConfiguration(output.engineConfiguration,
                                                             output.readFragmentation, fragmentationMessage))
        {
            reject(output, "repetition.readFragmentation is invalid: " + fragmentationMessage
                           + "; correct the file");
            return 1;
        }

        // Resolve the engine-wide native-capability preference policy. A present value
        // of the wrong kind, or a disposition outside the documented set, is reported,
        // never silently defaulted over.
        std::string preferenceMessage;

        if (!output.nativePreference.loadFromConfiguration(output.engineConfiguration,
                                                           output.nativePreference,
                                                           preferenceMessage))
        {
            reject(output, "bash.nativePreference is invalid: " + preferenceMessage
                           + "; correct the file");
            return 1;
        }
        // Resolve the engine-wide managed-Bash output retention and presentation
        // policy. A present value of the wrong kind, or one outside its documented
        // bound, is reported, never silently defaulted over.
        std::string bashOutputMessage;

        if (!output.bashOutput.loadFromConfiguration(output.engineConfiguration,
                                                   output.bashOutput, bashOutputMessage))
        {
            reject(output, "the managed-Bash output retention and presentation policy is"
                           " invalid: " + bashOutputMessage + "; correct the file");
            return 1;
        }
        // Resolve the engine-wide native source-search presentation defaults. A
        // present value of the wrong kind, an unknown presentation mode or a value
        // outside its documented bound is reported, never silently defaulted over.
        std::string fileSearchMessage;

        if (!output.fileSearch.loadFromConfiguration(output.engineConfiguration,
                                                   output.fileSearch, fileSearchMessage))
        {
            reject(output, "the native source-search presentation defaults are invalid:"
                           " " + fileSearchMessage + "; correct the file");
            return 1;
        }

        std::string restorationMessage;

        if (!output.sessionRestoration.loadFromConfiguration(output.engineConfiguration,
                                                             output.sessionRestoration, restorationMessage))
        {
            reject(output, "session.resumeOnEngineRestart is invalid: " + restorationMessage
                           + "; correct the file");
            return 1;
        }

        std::string evaluationMessage;

        if (!output.candidateEvaluation.loadFromConfiguration(output.engineConfiguration,
                                                              output.candidateEvaluation, evaluationMessage))
        {
            reject(output, "context.candidateEvaluation is invalid: " + evaluationMessage
                           + "; correct the file");
            return 1;
        }
        std::string selectionMessage;

        if (!output.contextSelection.loadFromConfiguration(output.engineConfiguration,
                                                           output.contextSelection,
                                                           selectionMessage))
        {
            reject(output, "context.selection is invalid: " + selectionMessage
                           + "; correct the file");
            return 1;
        }

        std::string providerSelectionMessage;
        if (!output.providerSelection.loadFromConfiguration(output.engineConfiguration,
                                                             output.providerSelection,
                                                             providerSelectionMessage))
        {
            reject(output, "provider selection is invalid: " + providerSelectionMessage
                           + "; correct the file");
            return 1;
        }
    }

    // --- The listening address and port --------------------------------------
    transport::TcpTransportSettings transportSettings;

    if (output.engineConfigurationFound)
    {
        std::string message;

        if (!transport::TcpTransportSettings::loadFromConfiguration(
                output.engineConfiguration, transportSettings, message))
        {
            reject(output, "the engine configuration transport section is invalid: "
                           + message + "; correct the file");
            return 1;
        }
    }

    output.listenAddress = transportSettings.address;

    if (paths.portExplicit)
        output.port = paths.port;
    else
        output.port = transportSettings.port;

    if (output.port < 0 || output.port > 65535)
    {
        reject(output, "the listening port " + std::to_string(output.port)
                       + " is outside 0..65535; 0 requests an operating-system-"
                         "assigned ephemeral port");
        return 1;
    }

    // --- The engine storage root ---------------------------------------------
    const std::string compiledStorageRoot = defaultEngineStorageRoot(home);

    if (paths.storageRoot.empty() && output.engineConfigurationFound)
    {
        std::string configured;
        std::string message;

        if (!output.engineConfiguration.optionalString(
                "database.storageRoot", compiledStorageRoot, configured, message))
        {
            reject(output, "database.storageRoot is invalid: " + message
                           + "; correct the file");
            return 1;
        }

        output.storageRoot = configured.empty() ? compiledStorageRoot : configured;
    }
    else
    {
        output.storageRoot = paths.storageRoot.empty() ? compiledStorageRoot
                                                       : paths.storageRoot;
    }

    if (output.storageRoot.empty())
    {
        reject(output, "the engine storage root is empty; name --engine-storage-root "
                       "or configure database.storageRoot");
        return 1;
    }

    // --- The provider configuration location ---------------------------------
    const bool explicitProviderConfiguration = !paths.providerConfiguration.empty();

    bool providerConfigured = explicitProviderConfiguration;

    output.providerConfigurationPath = explicitProviderConfiguration
        ? paths.providerConfiguration
        : defaultProviderConfigurationPath(home);

    if (output.engineConfigurationFound && !explicitProviderConfiguration
        && output.engineConfiguration.has("providers.config"))
    {
        std::string configuredProvider;
        std::string message;

        if (!output.engineConfiguration.getString(
                "providers.config", configuredProvider, message))
        {
            reject(output, "providers.config is invalid: " + message + "; correct the file");
            return 1;
        }

        if (!configuredProvider.empty())
        {
            output.providerConfigurationPath = configuredProvider;
            providerConfigured = true;
        }
    }

    if (!output.providerConfigurationPath.empty())
    {
        std::error_code code;

        if (fs::is_regular_file(output.providerConfigurationPath, code) && !code)
            output.providerConfigurationFound = true;
        else if (providerConfigured)
        {
            // A configured or explicitly named provider file that does not
            // exist is reported, never silently defaulted over.
            reject(output, "the provider configuration file "
                           + output.providerConfigurationPath
                           + " does not exist; correct providers.config, the "
                             "--providers-config argument, or create the file");
            return 1;
        }
    }

    // --- The registered project seeds ----------------------------------------
    if (output.engineConfigurationFound && output.engineConfiguration.has("projects"))
    {
        const json::Node* projects = output.engineConfiguration.root().member("projects");

        if (projects == nullptr || !projects->isArray())
        {
            reject(output, "\"projects\" must be an array of project objects; correct the file");
            return 1;
        }

        std::size_t index = 0;

        for (const json::Node& entry : projects->children())
        {
            if (!entry.isObject())
            {
                reject(output, "projects[" + std::to_string(index)
                               + "] is not an object; correct the file");
                return 1;
            }

            const json::Node* workspace = entry.member("workspace");

            if (workspace == nullptr || !workspace->isString())
            {
                reject(output, "projects[" + std::to_string(index)
                               + "] must name a \"workspace\" string; correct the file");
                return 1;
            }

            ProjectSeed seed;
            std::string message;

            if (!workspace->asString(seed.workspace, message))
            {
                reject(output, "projects[" + std::to_string(index)
                               + "] names a workspace that could not be read; correct the file");
                return 1;
            }

            if (seed.workspace.empty())
            {
                reject(output, "projects[" + std::to_string(index)
                               + "] names an empty workspace; correct the file");
                return 1;
            }

            const json::Node* name = entry.member("name");

            if (name != nullptr && !name->isNull())
            {
                if (!name->asString(seed.name, message))
                {
                    reject(output, "projects[" + std::to_string(index)
                                   + "] names a \"name\" that is not a string; correct the file");
                    return 1;
                }
            }

            output.projectSeeds.push_back(seed);
            ++index;
        }
    }

    // --- The existing engine configuration options ---------------------------
    // The tool invocation purpose is validated here so a wrong-typed value is
    // reported at startup with an actionable diagnostic; the inference
    // settings continue to load it through the published configuration store.
    if (output.engineConfigurationFound)
    {
        bool invocationPurpose = true;
        std::string message;

        if (!output.engineConfiguration.optionalBoolean(
                "tools.invocationPurpose", invocationPurpose, invocationPurpose, message))
        {
            reject(output, "tools.invocationPurpose is invalid: " + message
                           + "; correct the file");
            return 1;
        }
    }

    return output.valid ? 0 : 1;
}

// Mission 10: the engine-wide configuration is established at startup. It is the
// authoritative persistent configuration file for the whole engine. This is the
// same resolution as resolveStartupConfiguration; the name states its
// responsibility (establishment: default creation, operator preservation and
// validation) rather than only precedence.
int establishEngineConfiguration(const ProductionEnginePaths& paths,
                                 StartupConfiguration& output)
{
    return resolveStartupConfiguration(paths, output);
}

}