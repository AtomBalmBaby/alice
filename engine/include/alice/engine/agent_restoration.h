#ifndef ALICE_ENGINE_AGENT_RESTORATION_H
#define ALICE_ENGINE_AGENT_RESTORATION_H

//
// Automatic session lifecycle restoration.
//
// An agent session's durable lifecycle state, its provider/model selection and
// a one-time restart continuation authorization are persisted as session
// metadata. When a loop is established, these are read back and one decision
// is made: whether this is a restoration from an earlier engine instance and,
// if so, whether the session resumes or waits paused for the operator.
//
// The decision is a pure function of its inputs so that the policy itself is
// verifiable without a running engine:
//
//   - Stopped sessions are never resumed.
//   - A session the operator paused stays paused: operator withholding is
//     never overridden.
//   - A session that was running resumes only when the engine configuration
//     asks for it (session.resumeOnEngineRestart) or when a one-time restart
//     continuation authorization, recorded by an earlier engine instance, is
//     consumed by this restoration.
//   - Otherwise the session is restored paused, awaiting the operator.
//

#include <cstdint>
#include <string>

namespace alice::engine::agent
{

constexpr const char* lifecycleMetadataKey = "agent_lifecycle";
constexpr const char* providerSelectionMetadataKey = "agent_provider_selection";
constexpr const char* restartAuthorizationMetadataKey = "restart_continuation_authorization";

constexpr const char* lifecycleRunning = "running";
constexpr const char* lifecyclePaused = "paused";
constexpr const char* lifecycleStopped = "stopped";

struct LifecycleRecord
{
    std::string state;
    std::string engineInstance;
    std::int64_t updatedAtMillis = 0;
};

bool parseLifecycleRecord(const std::string& text, LifecycleRecord& output, std::string& message);
std::string serializeLifecycleRecord(const LifecycleRecord& record);

struct ProviderSelectionRecord
{
    std::string provider;
    std::string model;
};

bool parseProviderSelectionRecord(const std::string& text, ProviderSelectionRecord& output,
                                  std::string& message);
std::string serializeProviderSelectionRecord(const ProviderSelectionRecord& record);

constexpr const char* authorizationAuthorized = "authorized";
constexpr const char* authorizationConsumed = "consumed";

struct RestartAuthorization
{
    std::string state;
    std::string authorizedByInstance;
    std::int64_t authorizedAtMillis = 0;
    std::string consumedByInstance;
    std::int64_t consumedAtMillis = 0;
    // Whether the consuming restoration resumed the session.
    bool applied = false;
    std::string outcome;
};

bool parseRestartAuthorization(const std::string& text, RestartAuthorization& output,
                               std::string& message);
std::string serializeRestartAuthorization(const RestartAuthorization& authorization);

struct RestorationInputs
{
    bool lifecycleFound = false;
    LifecycleRecord lifecycle;

    // Committed history recorded before this loop instance existed.
    bool priorHistory = false;

    // An authorization recorded by an earlier engine instance, not yet consumed.
    bool authorizationAvailable = false;

    bool resumeOnEngineRestart = false;

    // The loop was established by an explicit operator action (a direction,
    // a disposition, Resume), not by engine startup restoration. That action
    // is the operator starting the session; an operator pause still stands.
    bool operatorEstablished = false;

    std::string currentInstance;
};

struct RestorationDecision
{
    // The loop is being restored from an earlier engine instance.
    bool restoration = false;

    // The previous lifecycle state: running, paused, stopped or unknown; empty
    // for a new session.
    std::string previousState;

    // The pending authorization is consumed by this restoration.
    bool consumeAuthorization = false;

    // The session runs once restoration settles. When consumeAuthorization is
    // set and the authorization is what permits running, running depends on
    // the consumption actually succeeding: runRequiresAuthorization.
    bool run = false;
    bool runRequiresAuthorization = false;

    std::string reason;
};

RestorationDecision decideRestoration(const RestorationInputs& inputs);

}

#endif // ALICE_ENGINE_AGENT_RESTORATION_H
