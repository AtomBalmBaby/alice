#ifndef ALICE_ENGINE_AGENT_LOOP_H
#define ALICE_ENGINE_AGENT_LOOP_H

//
// The native agentic loop (Mission 11.1, §5).
//
// The agentic loop is a simple information dispatcher. It spends most of its
// lifetime in WAIT. In WAIT it examines the session database and NOW for newly
// available actionable information. Its responsibilities are:
//
//   - Observe newly available user messages.
//   - Observe complete model-generated tool invocations.
//   - Observe resolved tool results.
//   - Request creation of appropriate tool workers.
//   - Submit work to existing persistent workers.
//   - Arrange delivery of eligible information to the outgoing inference queue.
//   - Return to WAIT.
//
// It does not execute tools. It does not communicate with inference providers.
// It does not assemble inference streams. It does not duplicate the context
// manager. It does not monitor another state machine's internal execution
// state. It requires no flags such as inferenceInFlight_, toolInFlight_ or
// continueAfterToolResult_: the provider and tool workers already own their
// respective lifecycles. The loop requests work and returns to WAIT.
//
// The loop runs in its own independent OS execution thread, registered through
// the threaded registry; its execution routine and waiting are owned by the
// instance itself. Lifecycle is represented by the published state alone; no
// Boolean flag duplicates lifecycle progression. Genuinely orthogonal
// conditions — pause, stop, the operator's pending delivery dispositions and
// the selected provider/model — remain independent of lifecycle state.
//
// NOW and WAS: the loop operates on coherent, eligible, committed information.
// Only complete, coherent tool invocations are executable. Only eligible,
// sufficiently resolved information is submitted for subsequent inference,
// through the one outgoing inference queue — there is no separate, special
// continuation implementation for tool results. Stable identities and
// authoritative execution records prevent duplicate side effects and duplicate
// delivery.
//

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <vector>

#include "alice/engine/agent_restoration.h"
#include "alice/engine/inference_provider.h"
#include "alice/engine/outgoing_inference.h"
#include "alice/engine/execution_deadlines.h"
#include "alice/engine/json.h"
#include "alice/engine/project_registry.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/session_context.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/threaded_registry.h"
#include "alice/engine/tool_workers.h"

namespace alice::engine::agent
{

struct AgentLoopSettings
{
    std::chrono::milliseconds pollingInterval{ 100 };

    // The loop's own bound for observing that committed information became
    // visible in the authoritative records. Checked by the loop itself.
    std::chrono::milliseconds observationTimeout{ 60000 };

    bool validate(std::string& message) const;

    // The one authoritative execution deadline policy. Every dispatched
    // execution takes its deadline from it, and the independent deadline monitor
    // measures outstanding invocations against the same policy. Neither derives
    // a bound of its own.
    execution::DeadlinePolicy deadlinePolicy;

    // Engine restart policy (alice.json session.resumeOnEngineRestart).
    bool resumeOnEngineRestart = false;

    // Explicit configured default for newly created sessions
    // (alice.json providers.defaultProvider/defaultModel).
    // Empty means that a session has no provider until the operator selects one.
    std::string defaultProviderSelection;
    std::string defaultModelSelection;

    // The loop was established by engine startup restoration rather than by
    // an explicit operator action.
    bool establishedByRestoration = false;

    // Whether the provider/model capacity resolution has settled (discovery
    // succeeded or failed), so automatic context establishment does not build
    // against a capacity that is still being discovered. Null: settled.
    std::function<bool(const std::string& provider, const std::string& model)>
        capacityResolutionSettled;

    // Notified (sessionId) when the restored lifecycle, the provider selection
    // or the automatic context lifecycle changes, for publication.
    std::function<void(const std::string& sessionId)> lifecycleObserver;

    // Notified (sessionId, provider, model) when the effective provider
    // selection is established or changed, so readiness can be resolved.
    std::function<void(const std::string& sessionId, const std::string& provider,
                       const std::string& model)> providerSelectionObserver;
};

// The operator's delivery disposition of a committed tool result. Orthogonal
// operator input, not lifecycle progression.
enum class PendingDisposition
{
    Undecided,
    Send,
    Withhold,
    Delete
};

// One dispatched tool invocation awaiting its committed result, with the
// durable information about how long it has been awaiting it.
struct PendingInvocation
{
    // The committed tool invocation record identity.
    std::string id;

    // The operation address the invocation carries.
    std::string operation;

    // The invocation's own originating time in epoch milliseconds, taken from its
    // committed record and therefore durable across a restart. Zero when that
    // origin was never captured.
    std::int64_t outstandingAtMillis = 0;

    // How long the invocation has been outstanding, in milliseconds. Negative
    // when its origin was never captured: nothing is estimated in its place.
    std::int64_t ageMillis = -1;

    // The deadline this policy gives the invocation's operation, in milliseconds.
    std::int64_t deadlineMillis = 0;
};

// Engine-owned restoration of the session lifecycle on loop establishment.
struct RestorationStatus
{
    // loading, settled, failed
    std::string phase = "loading";
    bool restoration = false;
    std::string previousState;
    // running or paused, once settled.
    std::string appliedState;
    std::string reason;
    bool authorizationConsumed = false;
    bool lifecyclePersisted = true;
    // Recovered outstanding invocations held until the restored session runs.
    std::size_t heldRecoveredInvocations = 0;
    std::string error;
};

// The session's provider/model selection: persisted, restored and reported.
struct ProviderSelectionStatus
{
    std::string provider;
    std::string model;
    // none, persisted, operator
    std::string source = "none";
    bool loaded = false;
    bool persisted = true;
    std::string error;
};

// The automatic context lifecycle: establishment of the active context and
// automatic candidate evaluation.
struct ContextLifecycleStatus
{
    // awaiting-restoration, awaiting-input, awaiting-capacity, constructing, established, failed
    std::string phase = "awaiting-restoration";
    std::string reason;
    std::int64_t automaticConstructionCount = 0;
    std::int64_t automaticEvaluationCount = 0;
};

struct AgentStatus
{
    std::string sessionId;
    StateValue state = system::INITIALIZING;

    bool paused = false;
    bool stopped = false;
    // The number of explicit operator Resume actions this loop instance has
    // observed. An explicit operator Resume is a lifecycle action only: it
    // commits no chat message. A supervisory consumer reads this count to learn
    // that the operator explicitly resumed progression without any fabricated
    // operator direction. Pause, stop and cancel do not advance it.
    std::int64_t operatorResumeCount = 0;

    std::string interventionReason;

    // A delivery cannot presently be arranged without violating eligibility.
    // This is an observable admission condition, not another lifecycle state.
    std::string blockingReason;
    std::string blockingContextFailure;
    std::int64_t observedSeq = 0;
    std::int64_t coveredSeq = 0;
    std::int64_t activeContextRevision = 0;
    std::vector<std::string> blockedDeliveryIds;

    // Operator delivery dispositions are restored from durable session metadata.
    // Absence of a persisted key is a resolved default, not an unknown policy.
    bool deliveryDispositionsLoaded = false;
    bool deliveryDispositionsPersisted = true;
    std::string deliveryDispositionPersistenceError;

    // Committed tool results currently withheld, awaiting the operator's
    // delivery decision.
    std::size_t pendingResultCount = 0;

    // Dispatched tool invocations whose results have not yet been committed,
    // carried with their durable outstanding information so an operator can see
    // how long one has been sitting outstanding and cancel it individually.
    std::vector<PendingInvocation> pendingInvocations;

    // The same identities as bare strings, kept for consumers that read only the
    // identities.
    std::vector<std::string> pendingInvocationIds;

    // Committed tool results whose delivery has not yet been arranged:
    // withheld results remain here awaiting the operator's decision.
    std::vector<std::string> pendingResultIds;

    // Count of arranged outgoing inference requests. Orthogonal accounting.
    std::size_t deliveredRequestCount = 0;

    // The one outstanding inference request identity this session has: queued,
    // executing or settling. Empty when none stands outstanding. At most one
    // outstanding inference request per session at a time.
    std::string outstandingRequestId;

    // Invocation identities included in the request that stands outstanding:
    // accepted into the outgoing queue while it is queued, executing or
    // settling, but not yet settled by its committed outcome. Inclusion and
    // acceptance are not delivery: these obligations stay outstanding until the
    // outcome event's own evidence names them.
    std::vector<std::string> includedDeliveryIds;

    // The immutable context revision the last arranged request carried.
    std::int64_t lastDeliveredContextRevision = 0;

    // The reasoning token budget this session's setting carries, when one of
    // the ladder's rungs is selected. Absence means Auto: no budget is asked
    // for. The setting is orthogonal to lifecycle progression and is applied
    // on the next arranged request without an engine restart.
    std::optional<std::int64_t> reasoningBudgetTokens;

    RestorationStatus restoration;
    ProviderSelectionStatus providerSelection;
    ContextLifecycleStatus contextLifecycle;
};

namespace loop
{

enum State : StateValue
{
    // Wait for eligible coherent information. Examine the session database and
    // NOW for newly available actionable information: a new user message, a
    // complete model-generated tool invocation, or a resolved tool result.
    // Completes when actionable information is found. Outgoing: DISPATCH,
    // ARRANGE_DELIVERY, SHUTDOWN, or stay.
    WAIT = 0x0100,

    // Request creation of a tool worker for the next complete eligible
    // invocation, or submit work to an existing persistent worker. The worker
    // owns its own execution; the loop returns to WAIT.
    // Outgoing: WAIT, SHUTDOWN.
    DISPATCH = 0x0101,

    // Arrange delivery of eligible information to the outgoing inference
    // queue. A new user message and an eligible completed tool result cause an
    // ordinary request through the one queue. Completes when the request is
    // arranged. Outgoing: WAIT, SHUTDOWN, or stay while paused.
    ARRANGE_DELIVERY = 0x0102,

    // Settle outstanding obligations and finish. Outgoing: FINISHED.
    SHUTDOWN = 0x0103
};

}

class AgentLoop final : public StateMachine
{
public:
    AgentLoop(ThreadedRegistry& workers,
              AgentLoopSettings settings,
              std::string sessionId,
              std::shared_ptr<session::SessionStore> store,
              protocol::CapabilityRegistry* registry,
              queue::OutgoingInferenceQueue* outgoing,
              session::NowTracker* nowTracker = nullptr,
              context::ContextManager* contextManager = nullptr,
              projects::WorkspaceResolver* workspaceResolver = nullptr);

    ~AgentLoop() override;

    AgentLoop(const AgentLoop&) = delete;
    AgentLoop& operator=(const AgentLoop&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    // Orthogonal operator requests, independent of lifecycle progression.
    void pause();
    void resume();
    void stop();

    // Cancellation is directed to the appropriate executing subsystem: the
    // workers this loop requested. It requests cancellation; it does not
    // assert it, and those subsystems report what actually happened.
    void requestCancellation();

    // Commit one operator direction as a durable user message. The loop
    // observes it in the authoritative records and arranges its delivery.
    bool submitUserMessage(const std::string& content,
                           const std::string& provider = std::string(),
                           const std::string& model = std::string());

    // The same submission, reporting what actually happened. A direction that
    // could not be committed is refused with its real reason; acceptance is
    // never reported for a commitment that did not occur.
    bool submitUserMessage(const std::string& content, const std::string& provider,
                           const std::string& model, std::string& failureMessage);

    // Applies the engine's explicitly configured default only to a newly
    // created session. Restored and legacy sessions do not receive a default.
    void applyConfiguredDefault();

    bool sendPendingResult(const std::string& invocationId);
    bool withholdPendingResult(const std::string& invocationId);
    bool deletePendingResult(const std::string& invocationId);
    void deleteAllPendingResults();

    // Terminate the execution behind one outstanding tool invocation, through
    // the responsible execution subsystem. It reports what actually happened:
    // an identity this engine does not hold, or an invocation whose command is
    // not executing, is refused rather than reported as terminated.
    bool cancelInvocation(const std::string& invocationId, std::string& report);

    // Bring one unsettled tool invocation to a truthful terminal settlement
    // through the ordinary persistence boundary. This is execution lifecycle
    // recovery, not an exception to inference scheduling: the invocation stops
    // gating delivery because its result is committed, and what it says is only
    // what is actually known. The disposition distinguishes a confirmed
    // cancellation whose result never committed from an execution whose outcome
    // is unknown; the two are never collapsed into one. Once the invocation is
    // settled, the existing delivery mechanism carries corrective instructions
    // normally and no supervisory gate is bypassed.
    bool settleOrphanedInvocation(const std::string& invocationId,
                                  const std::string& disposition,
                                  const std::string& content,
                                  std::string& report);

    // The repetition admission guard the loop hands to the tool workers it
    // dispatches (the ported Twinny repeat guard). Null leaves admission
    // unguarded as before. The loop holds this dependency; it contains no
    // repetition detection logic itself.
    void setToolRepetitionGuard(workers::ToolRepetitionGuard* guard);

    bool initialScanComplete() const;

    // True once the restored lifecycle and provider selection are settled,
    // which follows the initial authoritative scan and the metadata reads.
    bool restorationComplete() const;

    // The session's reasoning token budget setting (Mission 13.3): the rung
    // the operator selected, applied on the next arranged request without an
    // engine restart. The value is validated against the established ladder;
    // a value off the ladder is refused with its reason, never coerced.
    bool setReasoningBudgetTokens(std::int64_t tokens, std::string& refusalMessage);

    // The rung currently held, reported as-is. Absence is Auto.
    std::optional<std::int64_t> reasoningBudgetTokens() const;

    AgentStatus status() const;

protected:
    void execute() override;

private:
    // One committed tool invocation eligible for dispatch, recovered from
    // authoritative records.
    struct InvocationCandidate
    {
        std::string recordId;
        std::string operation;
        std::string functionName;
        std::string callId;
        protocol::Value arguments;
        // The receiver discriminator of a hierarchical resource invocation.
        // Empty for an ordinary operation. It travels with the dispatched
        // worker so a receiver-dependent capability receives its receiver.
        std::string receiver;
    };

    // Bounded observation of authoritative history. Returns whether records
    // were observed, and reports failure truthfully.
    enum class HistoryObservation
    {
        Pending,
        Observed,
        Failed
    };

    HistoryObservation observeHistory();
    void processObservedRecords(const std::vector<session::SessionRecord>& records);
    void admitRecoveredInvocations();
    void holdRecoveredInvocations();
    void releaseHeldRecoveredInvocations();
    void dispatchNext();
    void arrangeDelivery();
    // Whether eligible information may be arranged into an outgoing request:
    // no dispatched invocation may lack its committed result, and no withheld
    // result may await the operator's decision.
    bool deliveryReady() const;
    void observeDeliveryDispositionMetadata();
    void persistDeliveryDispositions();

    // Restoration of the durable lifecycle, provider selection and restart
    // authorization, and their persistence. Executed from WAIT and SHUTDOWN.
    struct MetadataLoad
    {
        session::Submitted<session::SessionMetadataOutcome> operation;
        std::string owner;
        bool done = false;
        bool found = false;
        std::string value;
        std::string error;
    };

    struct MetadataWrite
    {
        session::Submitted<session::SessionMetadataOutcome> operation;
        std::string owner;
        bool pending = false;
        std::string pendingValue;
        // Compare-and-set: the expected stored value, when conditional.
        bool conditional = false;
        std::string expected;
        bool lastSucceeded = true;
        bool lastApplied = false;
        bool settledOnce = false;
        std::string error;
    };

    void submitMetadataLoad(MetadataLoad& load, const char* key);
    bool pollMetadataLoad(MetadataLoad& load);
    void writeMetadata(MetadataWrite& write, const char* key, const std::string& value);
    void writeMetadataIf(MetadataWrite& write, const char* key, const std::string& expected,
                         const std::string& value);
    // Returns true when a write completed during this call.
    bool pollMetadataWrite(MetadataWrite& write, const char* key);
    void observeRestoration();
    void settleRestoration(bool run, const std::string& reason);
    void persistLifecycle(const char* lifecycleState);
    void maintainContext();
    void evaluateCandidateAutomatically(const std::shared_ptr<context::InferenceContext>& active);
    // True when a record was committed after this loop instance was established.
    // Called under the loop mutex; the record's own captured origin decides it.
    static bool committedAfterEstablishment(const session::SessionRecord& record,
                                            std::int64_t establishedAtMillis);
    void notifyLifecycle();
    void recordMeasurement(const session::SessionRecord& record, const json::Node& measurement);
    std::string deliveryReconstructionSignature(
        const std::shared_ptr<context::InferenceContext>& active,
        const std::vector<std::string>& missingResultIds) const;
    std::vector<std::string> eligibleUndeliveredResultIds() const;
    void publishDeliveryBlock(
        const std::string& reason,
        const std::vector<std::string>& missingResultIds,
        const std::shared_ptr<context::InferenceContext>& active);
    void clearDeliveryBlock();
    void requestInterruption(const std::string& reason);
    // The stable identity of one operator direction. It carries this instance's
    // own tag, so an identity is never reused across loop recreations.
    // It advances the operator sequence under the loop mutex.

    ThreadedRegistry& workers_;
    AgentLoopSettings settings_;
    std::string sessionId_;
    std::shared_ptr<session::SessionStore> store_;
    protocol::CapabilityRegistry* registry_;
    queue::OutgoingInferenceQueue* outgoing_;
    session::NowTracker* nowTracker_;

    mutable std::mutex mutex_;
    std::atomic<bool> paused_{ false };
    std::atomic<bool> stopped_{ false };
    // Explicit operator Resume actions observed by this instance.
    std::atomic<std::int64_t> operatorResumeCount_{ 0 };
    // The establishment instant of this loop instance in epoch milliseconds.
    // A record committed after it is information newly committed by this engine
    // instance, not pre-existing replayed history: it is deliverable regardless
    // of whether the initial historical scan had settled. An origin that was
    // never captured stays zero and falls back to the identity-based rules.
    std::int64_t establishedAtMillis_ = 0;
    std::string interventionReason_;
    std::string selectedProvider_;
    std::string selectedModel_;
    // The session's reasoning token budget setting (Mission 13.3): one rung of
    // the established ladder, or absence for Auto. Orthogonal operator input,
    // carried by every arranged request from the moment it is set.
    std::optional<std::int64_t> reasoningBudgetTokens_;

    // Authoritative history observation.
    session::Submitted<session::HistoryOutcome> history_;
    std::string historyOwner_;
    std::uint64_t historySubmitCount_ = 0;
    std::int64_t observedSeq_ = 0;
    std::chrono::steady_clock::time_point lastObserveAt_{};
    std::atomic<bool> initialScanDone_{ false };

    // The context manager is the sole authority for session context
    // construction. The loop obtains every session-backed request's messages
    // and its immutable revision from it; it never assembles an inference
    // context itself and keeps no alternative message-log authority.
    context::ContextManager* contextManager_;

    // The workspace resolution the persistent Bash session uses to establish a
    // command's working directory through the session's project association
    // (Mission 11.7 defect correction). Null leaves commands running in the
    // engine's working directory as before.
    projects::WorkspaceResolver* workspaceResolver_;
    std::unordered_set<std::string> processedRecordIds_;
    std::string lastUserContent_;

    // Identity bookkeeping preventing duplicate side effects and delivery.
    std::unordered_set<std::string> consumedUserRecords_;
    // Operator directions submitted while the initial scan is in progress.
    // They become actionable only when processObservedRecords sees their
    // authoritative committed record; restart has an empty set.
    std::unordered_set<std::string> outstandingUserRecordIds_;
    std::unordered_set<std::string> deliveredRequestIds_;
    // The identities of arranged requests that have not yet been committed as
    // settled outcomes: queued, executing or settling. At most one identity
    // stands outstanding per session at a time. An identity is retired only
    // when the session's authoritative records carry that request's committed
    // outcome event, so information arriving during an outstanding request
    // remains pending for the next eligible delivery, and a failed request
    // never falsely settles an outstanding delivery obligation.
    std::unordered_set<std::string> arrangedRequestIds_;
    // Invocation identities included in the one request that stands
    // outstanding: accepted into the outgoing queue with it, not yet settled by
    // its committed outcome. Inclusion accounting is retired together with the
    // request standing and is never retained for a request that has settled.
    std::unordered_set<std::string> includedDeliveryIds_;
    std::unordered_set<std::string> dispatchedInvocationIds_;
    // Invocations whose work was actually requested: a worker created or work
    // submitted to a persistent worker. Delivery gating reads this set, so a
    // request is never arranged before its necessary results are available.
    std::unordered_set<std::string> dispatchedForExecution_;
    std::unordered_set<std::string> knownResultInvocations_;
    std::unordered_set<std::string> deliveredResults_;

    // Model tool-call identities excluded from delivered inference requests:
    // withheld and deleted committed results.
    std::unordered_set<std::string> excludedCallIds_;

    // Invocation record identity -> model tool-call identity, from committed
    // records. Used to give tool results their correct tool-call identity.
    std::unordered_map<std::string, std::string> invocationCallIds_;
    // Reverse lookup: model tool-call identity -> invocation record identity.
    // Provider requests carry canonical tool-result call IDs; this identity
    // lets the loop persist exactly which result obligations were delivered.
    std::unordered_map<std::string, std::string> toolCallInvocationIds_;

    // Invocation identities committed by a settled request's explicit delivery
    // evidence. This reconciles pre/post record ordering without guessing from
    // record sequence positions.
    std::unordered_set<std::string> settledDeliveredResultIds_;

    // Invocation record identity -> the operation address it carries, and ->
    // its own originating time in epoch milliseconds from its committed record.
    // Both are durable information read from authoritative records; neither is
    // estimated, and an origin that was never captured stays zero.
    std::unordered_map<std::string, std::string> invocationOperations_;
    std::unordered_map<std::string, std::int64_t> invocationOutstandingAtMillis_;

    // Committed tool invocations awaiting dispatch, in discovery order.
    std::vector<InvocationCandidate> pendingInvocations_;

    // True when an eligible committed tool result awaits delivery arrangement.
    std::atomic<bool> deliveryNeeded_ = false;

    // Operator delivery dispositions of committed tool results.
    std::unordered_map<std::string, PendingDisposition> pendingDispositions_;
    // Durable operator policy. The value is one compact session metadata entry;
    // committed history remains unchanged and the in-memory map is only a view.
    session::Submitted<session::SessionMetadataOutcome> dispositionLoad_;
    std::string dispositionLoadOwner_;
    bool deliveryDispositionsLoaded_ = false;
    bool deliveryDispositionSetByOperator_ = false;
    session::Submitted<session::SessionMetadataOutcome> dispositionPersistence_;
    std::string dispositionPersistenceOwner_;
    std::uint64_t dispositionPersistenceSubmitCount_ = 0;
    bool dispositionPersistenceDirty_ = false;
    bool deliveryDispositionsPersisted_ = true;
    std::string deliveryDispositionPersistenceError_;

    // Recovery candidates are retained across paged initial history observations.
    // They are admitted only after the authoritative scan reaches its end, so an
    // invocation and a result on adjacent pages can never be reconstructed as an
    // executable orphan.
    std::unordered_map<std::string, InvocationCandidate> recoveryCandidates_;

    // A loop established by startup restoration holds its recovered
    // invocations until its restoration settles running or the operator
    // resumes it.
    std::unordered_map<std::string, InvocationCandidate> heldRecoveryCandidates_;
    bool recoveryHeld_ = false;

    // The exact reconstruction inputs already attempted. A failed construction
    // is not resubmitted until one of these inputs changes.
    std::string attemptedDeliveryReconstruction_;
    std::string blockedSignature_;
    std::string blockingReason_;
    std::string blockingContextFailure_;
    std::int64_t blockingObservedSeq_ = 0;
    std::int64_t blockingCoveredSeq_ = 0;
    std::int64_t blockingContextRevision_ = 0;
    std::vector<std::string> blockedDeliveryIds_;

    // Stable outgoing request identity sequence.
    std::uint64_t requestSeq_ = 0;
    std::uint64_t operatorSeq_ = 0;

    // This instance's own identity tag, established when the loop was created.
    // Every operator record identity carries it, so a recreated instance never
    // reuses an operator record identity the authoritative history already
    // carries, and commit-once never suppresses an accepted instruction as a
    // duplicate of one an earlier instance committed.
    std::string instanceTag_;

    // Process-wide discriminator, so instance tags stay distinct for instances
    // created within the same millisecond.
    static std::atomic<std::uint64_t> instanceCounter;

    // The immutable context revision the last arranged request carried.
    std::int64_t lastDeliveredContextRevision_ = 0;

    std::vector<std::weak_ptr<workers::ToolWorker>> spawnedWorkers_;

    // The repetition admission guard handed to dispatched tool workers. Set
    // through the setter; the loop itself contains no repetition detection.
    workers::ToolRepetitionGuard* repetitionGuard_ = nullptr;

    // Engine-owned lifecycle restoration.
    MetadataLoad lifecycleLoad_;
    MetadataLoad selectionLoad_;
    MetadataLoad authorizationLoad_;
    MetadataWrite lifecycleWrite_;
    MetadataWrite selectionWrite_;
    MetadataWrite authorizationWrite_;
    std::uint64_t metadataSubmitCount_ = 0;
    std::atomic<bool> restorationSettled_{ false };
    bool restorationDecided_ = false;
    RestorationDecision restorationDecision_;
    bool awaitingAuthorization_ = false;
    bool priorHistory_ = false;
    // The operator paused or resumed while restoration was loading: that
    // explicit decision stands over the restored state.
    std::atomic<bool> operatorLifecycleOverride_{ false };
    std::atomic<bool> lifecycleDirty_{ false };
    std::string persistedLifecycleState_;
    bool stopPersistenceSubmitted_ = false;
    std::chrono::steady_clock::time_point shutdownStartedAt_{};
    RestorationStatus restoration_;

    std::string selectionSource_ = "none";
    bool selectionDirty_ = false;
    std::string notifiedSelection_;

    // Automatic context lifecycle: signatures of inputs already acted upon,
    // so unchanged inputs never cause repeated identical constructions.
    std::string establishSignature_;
    std::string evaluationSignature_;
    bool evaluationAwaitingCandidate_ = false;
    std::int64_t evaluationCandidateBaseline_ = 0;
    ContextLifecycleStatus contextLifecycle_;
    std::string lastNotifiedLifecycle_;
    // The committed sequence of the newest record that is model input (not a
    // thinking or outcome event): the context-relevant input position.
    std::int64_t contextInputSeq_ = 0;
};

}

#endif // ALICE_ENGINE_AGENT_LOOP_H