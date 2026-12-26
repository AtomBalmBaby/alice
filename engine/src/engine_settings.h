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
//  - Engine configuration: ~/.alice/engine/config.json
//  - Engine storage root:  ~/.alice/engine/   (engine.db beneath it)
//  - Provider configuration: ~/.alice/alice-providers.json
//
// The storage root is not the workspace root. Workspace roots belong to
// registered projects (Mission 11.7, §3) and are never inferred from the
// engine storage directory.
//

#include <cstdint>
#include <string>
#include <vector>

#include "production_startup.h"
#include "alice/engine/configuration.h"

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

// The effective configuration established for one startup. Every field states
// what is actually in effect; absence stays absence and is never invented.
struct StartupConfiguration
{
    // The engine configuration file in effect. Empty when none was named and
    // the default location holds no file.
    std::string engineConfigurationPath;
    bool engineConfigurationFound = false;

    // The loaded engine configuration, meaningful when engineConfigurationFound.
    configuration::Configuration engineConfiguration;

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
std::string defaultEngineConfigurationPath(const std::string& homeDirectory);
std::string defaultProviderConfigurationPath(const std::string& homeDirectory);
std::string defaultEngineStorageRoot(const std::string& homeDirectory);

// Resolve the effective engine configuration for one startup. Returns 0 when
// the configuration is usable and 1 when it is invalid; out.diagnostics then
// carries the actionable reports. An explicit command-line argument always
// prevails over the configuration file and the compiled default.
int resolveStartupConfiguration(const ProductionEnginePaths& paths,
                                StartupConfiguration& output);

}

#endif // ALICE_ENGINE_ENGINE_SETTINGS_H