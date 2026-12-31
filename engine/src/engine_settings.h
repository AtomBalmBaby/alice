#ifndef ALICE_ENGINE_ENGINE_SETTINGS_H
#define ALICE_ENGINE_ENGINE_SETTINGS_H

//
// The effective engine configuration established at production startup
// (Mission 11.7, §1 and §2).
//
// This is not a second configuration authority. It is the precedence
// resolution over the existing configuration infrastructure:
//
//  1. Explicit command-line arguments.
//  2. The engine configuration file — explicitly named with --engine-config,
//     or the default permanent location ~/.alice/engine/config.json when
//     it exists.
//  3. The compiled defaults.
//
// The engine configuration file is read through the existing configuration
// loader vocabulary (configuration::loadFile), and its sections are the
// existing ones: "transport" for the listening address and port, "database"
// for the engine storage root, "tools" for the tool invocation purpose, plus
// "providers" for the provider configuration location and "projects" for the
// registered project seeds. Nothing here parses JSON itself and nothing here
// introduces a competing settings mechanism.
//
// Invalid configuration is reported with an actionable diagnostic and never
// silently substituted with a default: a named file that cannot be opened, a
// malformed document, or a value of the wrong kind all fail the resolution.
// An absent default configuration file is not a failure: the compiled defaults
// stand and the absence is stated.
//
// The permanent defaults:
//
//  - Engine-wide configuration: ~/.alice/alice.json
//  - Engine storage root:  ~/.alice/engine/   (engine.db beneath it)
//  - Provider configuration: ~/.alice/alice-providers.json
//
// The engine-wide configuration (Mission 10) is the authoritative persistent
// configuration file for the whole engine. When it is absent it is created
// from the documented default policy at startup; an existing operator file is
// loaded and preserved, never overwritten. It is read through the existing
// configuration infrastructure (configuration::loadFile), so no competing
// loader or registry exists. The storage root is not the workspace root.
// Workspace roots belong to registered projects (Mission 11.7, §3) and are
// never inferred from the engine storage directory.
//

#include <cstdint>
#include <string>
#include <vector>

#include "production_startup.h"
#include "alice/engine/configuration.h"
#include "alice/engine/command_policy.h"

namespace alice::engine
{

// One project declared in the engine configuration's "projects" section. It
// seeds the project registry at startup; the registry itself is the persistent
// authority (Mission 11.7, §3).
struct ProjectSeed
{
    // The human-readable name. Empty derives a name from the workspace path.
    std::string name;

    // The workspace root this project names.
    std::string workspace;
};

// The first engine-wide setting implemented in Mission 10: the policy for
// stale-fingerprint recovery in the native file-manipulation capability.
// Resolved from the engine-wide configuration's "file" section and made
// available to the capability that owns fingerprint verification. Default true
// preserves the existing WAS-validated recovery behaviour.
struct FilePolicy
{
    // When true, a stale fingerprint that the committed WAS records establish was
    // previously issued for the same session and path is recovered with an
    // explicit warning. When false, the supplied fingerprint must match the
    // current file; a stale fingerprint is refused with actionable recovery
    // guidance and never silently recovered. In both modes an unknown or
    // unusable fingerprint remains subject to the existing rejection rules.
    bool allowStaleFingerprintRecovery = true;

    // Retrieve this setting from a loaded engine-wide configuration, applying the
    // compiled default when the path is absent. A present value of the wrong kind
    // is reported and fails: a typo is an error, not a silent fallback.
    bool loadFromConfiguration(const configuration::Configuration& configuration,
                               FilePolicy& output, std::string& message);
};

// The read-fragmentation detection policy (HOTFIX — Fragmented File Read
// Detection). It extends the existing repetition-detection infrastructure to
// identify inefficient fragmented file.read invocations: three consecutive
// file.read invocations against the same canonical file within one agent
// session whose combined inclusive line span — from the lowest requested start
// line to the highest requested end line — is at most the configured maximum.
// Resolved from the engine-wide configuration's "repetition" section and made
// available to the tool repetition guard, which owns the detection. The
// intervention is advisory: it establishes a Mission Commander supervisory
// instruction and publishes it into NOW; it never refuses, discards or
// expands a read, and it imposes no minimum read size.
struct ReadFragmentationPolicy
{
    // When true, fragmented-read detection runs at the tool-dispatch admission
    // boundary. When false, detection is suppressed entirely.
    bool enabled = true;

    // The number of consecutive file.read invocations against the same
    // canonical file that establish the detection. Default 3.
    std::int64_t minimumCalls = 3;

    // The combined inclusive line span, from the lowest requested start line to
    // the highest requested end line, at or below which the detection triggers.
    // Default 20.
    std::int64_t maximumLineSpan = 20;

    // Retrieve this policy from a loaded engine-wide configuration, applying the
    // compiled defaults when the paths are absent. A present value of the wrong
    // kind is reported and fails: a typo is an error, not a silent fallback. A
    // present value outside its documented bound is reported and fails.
    bool loadFromConfiguration(const configuration::Configuration& configuration,
                               ReadFragmentationPolicy& output, std::string& message);
};

// The effective configuration established for one startup. Every field states
// what is actually in effect; absence stays absence and is never invented.
// The session lifecycle restoration policy: ~/.alice/alice.json
// "session.resumeOnEngineRestart". Default false: restored sessions resume
// paused, awaiting the operator.
struct SessionRestorationPolicy
{
    bool resumeOnEngineRestart = false;

    bool loadFromConfiguration(const configuration::Configuration& configuration,
                               SessionRestorationPolicy& output, std::string& message);
};

// Automatic candidate evaluation: ~/.alice/alice.json
// "context.candidateEvaluation.enabled" and
// "context.candidateEvaluation.evaluationThresholdPercent".
struct CandidateEvaluationSettings
{
    bool enabled = true;

    std::int64_t evaluationThresholdPercent = 60;

    bool loadFromConfiguration(const configuration::Configuration& configuration,
                               CandidateEvaluationSettings& output, std::string& message);
};

// The engine-owned context selection policy (Mission 11 context optimization):
// ~/.alice/alice.json "context.selection".
//
// This is extensible selection-policy configuration, not a second context
// authority. It states which independently composable exclusion strategies apply,
// which mutually exclusive source retention mode applies, and the promotion
// pressure and churn bounds. Absent settings take the documented defaults and the
// absence stands; a present value outside its documented bound is reported and
// fails rather than being silently accommodated.
//
// The mutually exclusive source retention modes:
//
//  - retain-historical: retain every historical source acquisition exactly as
//    committed and apply no supersession exclusion. Historical source is labelled
//    historical and is never presented as current.
//  - retain-oldest: retain the oldest acquisition of each canonical source identity
//    and exclude a later acquisition whose retained range overlaps it. The
//    retained oldest snapshot may describe an older source version, so it is
//    labelled historical and never presented as current.
//  - consolidate-overlapping (default): retain the smallest set of retained ranges
//    whose union covers the same source lines. This is the design-sanctioned
//    consolidation mechanism; the original records remain unchanged.
//  - replace-superseded: retain only acquisitions observing the latest observed
//    source version and exclude earlier-version acquisitions as historical
//    snapshots. It never resolves the current source itself: source resolution
//    remains an explicit, authorized model request, so no automatic refresh is
//    performed and none is claimed.
struct ContextSelectionSettings
{
    // The mutually exclusive source retention mode actually in effect.
    std::string sourceRetentionMode = "consolidate-overlapping";

    // Independently composable exclusion strategies.
    std::int64_t recentInteractionRecords = 12;
    bool excludeSupersededFileReads = true;
    bool excludeRedundantToolResults = true;
    bool excludeRepeatedDirectoryListings = true;
    bool excludeObsoleteDiagnostics = true;
    bool excludeSettledHistoricalReasoning = true;
    bool excludeHistoricalSourceSnapshots = true;
    bool excludeConsolidatedSourceRanges = true;

    // Promotion pressure and churn bounds, exposed rather than fixed.
    std::int64_t promotionPressurePercent = 90;
    std::int64_t promotionChurnBound = 3;

    bool loadFromConfiguration(const configuration::Configuration& configuration,
                               ContextSelectionSettings& output, std::string& message);
};

// Explicit provider/model defaults for newly created sessions.
// Empty provider means no default and no provider inference fallback.
struct ProviderSelectionPolicy
{
    std::string defaultProvider;
    std::string defaultModel;

    bool loadFromConfiguration(const configuration::Configuration& configuration,
                               ProviderSelectionPolicy& output, std::string& message);
};

// Managed Bash output retention and model-facing presentation (Mission 12).
// Resolved from the engine-wide configuration's "bash" section through the
// existing configuration vocabulary, with the compiled defaults preserved when
// the settings are absent and an operator file never overwritten.
//
// These are three independent boundaries, each separately configurable:
// durable retention, the settled-command preview and the retained-output
// retrieval page. Increasing durable retention never increases what reaches the
// inference context, and preview omission is not durable deletion.
//
// The documented keys:
//   bash.retainedOutputBytes        — durable retention per stream, in bytes.
//                                     Zero states unbounded retention.
//   bash.presentation.stdoutBytes    — stdout preview bound, in bytes.
//   bash.presentation.stderrBytes    — stderr preview bound, in bytes.
//   bash.outputPresentationBytes     — retained-output retrieval/search page bound.
//   bash.outputSearchMatches         — matching lines a retained-output search
//                                     presents; the search still reports the
//                                     truthful total over the whole stream.
//
// A present value of the wrong kind, or one outside its documented bound, is
// reported and fails startup resolution: it is never silently defaulted over.
struct BashOutputPolicy
{
    // Durable retention per stream, in bytes. Zero states unbounded retention.
    std::int64_t retainedOutputBytes = 1048576;

    // Model-facing preview bound for stdout, in bytes. Zero presents no stdout;
    // the whole retained stdout stays retrievable by execution identity.
    std::int64_t stdoutPresentationBytes = 4096;

    // Model-facing preview bound for stderr, in bytes. Zero presents no stderr.
    std::int64_t stderrPresentationBytes = 4096;

    // Model-facing page bound of the retained-output retrieval operations, in
    // bytes. It must be positive.
    std::int64_t outputPresentationBytes = 65536;

    // The bounded number of matching lines a retained-output search presents.
    // It must be positive.
    std::int64_t outputSearchMatches = 1000;

    bool loadFromConfiguration(const configuration::Configuration& configuration,
                               BashOutputPolicy& output, std::string& message);
};

// The native source-search presentation defaults (Mission 12). Resolved from the
// engine-wide configuration's "file" section through the existing configuration
// vocabulary, with the compiled defaults preserved when the settings are absent.
//
// The documented keys:
//   file.searchPresentation  — one of detailed, compact or count. Default compact:
//                        the preferred model-facing default for source searches.
//   file.searchResultBytes   — aggregate byte bound of the serialized result.
//   file.searchLineBytes     — byte bound of one presented matching line.
//
// A present value of the wrong kind, an unknown presentation mode, or a value
// outside its documented bound is reported and fails startup resolution: it is
// never silently defaulted over.
struct FileSearchPolicy
{
    // The default model-facing presentation mode.
    std::string searchPresentation = "compact";

    // Aggregate byte bound of the serialized search result.
    std::int64_t searchResultBytes = 65536;

    // Byte bound of one presented matching line.
    std::int64_t searchLineBytes = 4096;

    bool loadFromConfiguration(const configuration::Configuration& configuration,
                               FileSearchPolicy& output, std::string& message);
};

struct StartupConfiguration
{
    // The engine-wide configuration file in effect: ~/.alice/alice.json by default.
    // Empty only when the HOME environment variable is not set, which is reported.
    std::string engineConfigurationPath;
    bool engineConfigurationFound = false;

    // The loaded engine-wide configuration, meaningful when engineConfigurationFound.
    configuration::Configuration engineConfiguration;

    // The engine-wide file policy resolved from the engine-wide configuration's
    // "file" section (Mission 10). The compiled default stands when the setting
    // is absent, preserving existing behaviour.
    FilePolicy filePolicy;

    // The engine-wide read-fragmentation detection policy resolved from the
    // engine-wide configuration's "repetition" section (HOTFIX). The compiled
    // defaults (enabled, 3 calls, 20-line span) stand when the settings are
    // absent, preserving existing behaviour.
    ReadFragmentationPolicy readFragmentation;

    // The engine-wide native-capability preference policy resolved from the
    // engine-wide configuration's "bash" section (Mission 11). Bash is the universal
    // fallback for operations the enabled native capabilities do not adequately
    // serve. The compiled default (Redirect) stands when the settings are absent, so
    // an existing operator configuration is preserved and never overwritten.
    policy::NativePreferencePolicy nativePreference;
    // The engine-wide managed-Bash output retention and model-facing presentation
    // policy resolved from the engine-wide configuration's "bash" section
    // (Mission 12). The compiled defaults stand when the settings are absent, so
    // an existing operator configuration is preserved.
    BashOutputPolicy bashOutput;
    // The engine-wide native source-search presentation defaults resolved from
    // the engine-wide configuration's "file" section (Mission 12).
    FileSearchPolicy fileSearch;

    SessionRestorationPolicy sessionRestoration;

    CandidateEvaluationSettings candidateEvaluation;
    ContextSelectionSettings contextSelection;

    ProviderSelectionPolicy providerSelection;

    // The effective listening address and port.
    std::string listenAddress = "127.0.0.1";
    std::int32_t port = 1701;

    // The effective engine storage root. The engine database (engine.db)
    // resides beneath it. It is never the workspace root.
    std::string storageRoot;

    // The effective provider configuration location and whether it exists.
    std::string providerConfigurationPath;
    bool providerConfigurationFound = false;

    // The projects declared in the configuration file's "projects" section.
    std::vector<ProjectSeed> projectSeeds;

    // Actionable diagnostics for invalid configuration. Each names what is
    // wrong and what the operator can do. Never carries configuration content
    // beyond the failing path itself.
    std::vector<std::string> diagnostics;

    bool valid = true;
};

// The operator's Alice home directory ($HOME/.alice). Empty when the
// HOME environment variable is not set; that absence is reported, never
// accommodated with a fabricated location.
std::string aliceHomeDirectory();

// The compiled defaults beneath the Alice home directory.
std::string defaultEngineDirectory(const std::string& homeDirectory);
std::string defaultProviderConfigurationPath(const std::string& homeDirectory);
std::string defaultEngineStorageRoot(const std::string& homeDirectory);

// The engine-wide configuration location: ~/.alice/alice.json (Mission 10).
std::string defaultEngineConfigurationPath(const std::string& homeDirectory);

// The documented default engine-wide configuration document, written when the
// file is absent on first start. It carries the default policy and is the
// starting point the operator edits.
std::string defaultEngineConfigurationDocument();

// Establish the engine-wide configuration at startup. When the file is absent it
// is created from the default document; an existing operator file is preserved.
// Returns 0 when usable, 1 when invalid (diagnostics then carry actionable
// reports). An explicitly named file that cannot be used is never silently
// substituted with a default.
int establishEngineConfiguration(const ProductionEnginePaths& paths,
                                 StartupConfiguration& output);

// Resolve the effective engine configuration for one startup. Returns 0 when
// the configuration is usable and 1 when it is invalid; out.diagnostics then
// carries the actionable reports. An explicit command-line argument always
// prevails over the configuration file and the compiled default.
int resolveStartupConfiguration(const ProductionEnginePaths& paths,
                                StartupConfiguration& output);

}

#endif // ALICE_ENGINE_ENGINE_SETTINGS_H