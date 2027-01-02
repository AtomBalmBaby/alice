#ifndef ALICE_ENGINE_MISSION_COMMANDER_H
#define ALICE_ENGINE_MISSION_COMMANDER_H

//
// The Mission Commander — the supervisory continuation foundation
// (Mission 13.2).
//
// An independent registered state machine responsible for evaluating and
// establishing continuation obligations. It is the initial foundation for
// future Overseer functionality. Supervisory decision-making is not embedded
// in AgentLoop: the loop remains unaware of why an ordinary inference
// delivery obligation was established, and the commander reuses the existing
// session, notification and execution infrastructure instead of creating a
// separate inference execution path or invoking inference directly.
//
// One supervisory mechanism handles three distinct inputs:
//
//   - Model-requested continuation: the model states its disposition through
//     the compact mission.disposition capability (continue, complete,
//     await_operator). The commander interprets the committed disposition and
//     fulfills the request; for "continue" the obligation is fulfilled through
//     the ordinary tool-result delivery path, so no second inference path
//     exists and no duplicate obligation is created.
//   - Automatic continuation: when the session's Auto-continue setting is
//     enabled, the commander observes authoritative inference settlement,
//     execution state and outstanding obligations, and may establish a
//     continuation obligation following an otherwise terminal response when
//     further work is warranted. Decisions are conservative and deterministic:
//     explicit model disposition and established session/task state decide;
//     particular phrases in assistant responses never do.
//   - Explicit operator continuation requests: a distinct input to the same
//     mechanism, established with the same authoritative boundary.
//
// The resulting delivery obligation is a committed supervisor record: an
// existing mission instruction whose role is "supervisor" and whose payload
// carries its provenance. It is distinguishable from genuine operator messages
// and never fabricates user authorship. AgentLoop observes it as ordinary
// eligible information and arranges its delivery through the one outgoing
// inference queue.
//
// Continuation respects operator pause, cancel and stop, explicit mission
// completion, pending operator decisions or approvals, outstanding inference
// requests, outstanding tool invocations and result-delivery obligations,
// repeated unsuccessful continuation attempts and lack of demonstrated
// progress. Duplicate continuation obligations and simultaneous inference
// requests for the same autonomous agent loop are prevented. The
// non-progress counter is reset only when meaningful progress is established
// — a complete tool invocation, an explicit disposition or an operator
// direction — never merely because another inference request completed. When
// the configured safety bounds are reached, automatic continuation suspends
// with a clear diagnostic reason. Disabling Auto-continue prevents unattended
// supervisory continuation without interfering with ordinary tool execution
// and result delivery.
//
// Diagnostics: every decision is recorded (observed termination condition,
// model disposition when supplied, decision and provenance, reason for
// continuation or refusal, consecutive unsuccessful attempts, the established
// obligation identity and the supervisory suspension reason). These records
// are commander diagnostics; they are never model-facing conversation content.
//

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// The loop type is forward-declared below; this header does not include the
// loop definition, avoiding the loop/tool-worker include cycle.
#include "alice/engine/change_notification.h"
#include "alice/engine/outgoing_inference.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/state_machine.h"

namespace alice::engine::agent { class AgentLoop; }

namespace alice::engine::commander
{

// The model's explicit mission disposition vocabulary, shared by the
// model-facing capability and the commander's interpretation. It is stated
// exactly once, here, and nowhere else.
constexpr const char* dispositionContinue = "continue";
constexpr const char* dispositionComplete = "complete";
constexpr const char* dispositionAwaitOperator = "await_operator";

// The canonical operation through which the model requests a disposition.
constexpr const char* dispositionOperation = "mission.disposition";

// The permanent model-facing mission disposition instruction (Mission 7
// acceptance). It is stated exactly once, here, and advertised through the
// common model-facing instruction mechanism only when the encoded catalog
// actually offers the mission.disposition capability. It never changes the
// Mission Commander's continuation logic: the commander interprets committed
// dispositions exactly as before.
constexpr const char* dispositionInstruction =
    "## Mission disposition\n"
    "\n"
    "Before ending a response, explicitly establish the current mission "
    "disposition using the declared `mission.disposition` capability.\n"
    "\n"
    "- `continue` — Assigned work remains and can be advanced autonomously.\n"
    "- `complete` — The operator's assigned work has been completed.\n"
    "- `await_operator` — Further progress requires operator input, direction "
    "or acceptance.";

// The role of a supervisor-committed continuation record. It is never the
// user role: supervisor authorship is distinguishable from operator authorship.
constexpr const char* supervisorRole = "supervisor";

// The record identity prefix of commander-established obligations.
constexpr const char* obligationPrefix = "commander-";
// The durable session metadata key carrying the sequence watermark at which an
// explicit operator Resume superseded any standing mission disposition. The
// watermark is durable, so a disposition committed at or below it is never
// re-established as standing awaiting-operator state by a later history replay.
// Absence of the key means no operator Resume has superseded anything: that is a

// The durable session metadata key carrying the sequence watermark at which an
// explicit operator Resume superseded any standing mission disposition.
constexpr const char* dispositionSupersessionKey = "disposition_superseded_seq";

// The corrective instruction the Mission Commander states to the model when
// a tool-dispatch repetition intervention is observed: the model is stuck in
// a repetitive execution loop whose results have not changed, and it must
// proceed with a different approach. It is committed as a supervisor-authored
// mission instruction through the existing instruction delivery mechanism.
// This hotfix: the committed instruction names the repeated operation, its
// repetition count within the lookback window and the required corrective
// action explicitly, so the intervention is an identifiable supervisory
// instruction rather than a warning embedded in a tool result. The repeated
// operation and count are stated in the committed instruction text; absence
// stays absence and is never invented.
constexpr const char* repetitionCorrectiveInstruction =
    "You are stuck in a repetitive tool execution loop. The results have not "
    "changed. Stop repeating these operations. Use the information already "
    "obtained and proceed with a different approach to completing your "
    "assignment.";
// The direct supervisory corrective instruction for repeated file reading (Level 2).
// Situation-specific: describes the detected behaviour and provides an actionable alternative.
constexpr const char* repeatedFileReadDirectInstruction =
    "The file has not changed. Use the information you already acquired "
    "and proceed with the assigned work.";

// The direct supervisory corrective instruction for fragmented reading (Level 2).
// Situation-specific: describes the detected behaviour and provides an actionable alternative.
constexpr const char* fragmentedReadDirectInstruction =
    "Stop inspecting individual lines. Read the coherent source region "
    "in one operation.";

// The direct supervisory corrective instruction for repeated searching (Level 2).
// Situation-specific: describes the detected behaviour and provides an actionable alternative.
constexpr const char* repeatedSearchDirectInstruction =
    "These searches are producing the same information. Change your "
    "search approach or proceed with implementation.";

// The explicit corrective presentation for repeated operations (Level 3).
// Replaces the redundant model-facing tool result presentation.
constexpr const char* repetitionCorrectivePresentation =
    "You are in a loop. Stop repeating this operation. Change your "
    "approach and proceed with the assigned work.";

// Intervention level tracking for progressive repetition intervention.
enum class InterventionLevel
{
    // Level 1: Warning - initial detected repetition produces existing warning.
    Warning = 1,
    // Level 2: Direct supervisory instruction - committed and delivered after warning.
    Direct = 2,
    // Level 3: Explicit corrective presentation - replaces redundant presentation.
    Corrective = 3,
    // No intervention level established.
    None = 0
};

// Recovery semantics: meaningful new evidence or demonstrated behavioural correction
// clears the corresponding escalation state.
struct InterventionRecovery
{
    // The intervention level that was escalated.
    InterventionLevel level;
    // Whether recovery was demonstrated (meaningful new evidence or behavioral correction).
    bool recovered;
    // The sequence at which recovery was observed.
    std::int64_t recoverySeq;
};
// The corrective instruction the Mission Commander states to the model when a
// fragmented file-read detection is observed (HOTFIX — Fragmented File Read
// Detection): the model made several consecutive read requests against one
// file spanning only a few lines, and it must read more lines per call,
// retrieving a coherent source region in one invocation rather than repeatedly
// reading small ranges. This is advisory: it never refuses, discards or expands
// a read and imposes no minimum read size. The actual detection evidence — the
// read-request count, the canonical path and the combined line span — is stated
// in the committed instruction text and carried in its payload. It is committed
// as a supervisor-authored mission instruction through the existing instruction
// delivery mechanism.
constexpr const char* readFragmentationCorrectiveInstruction =
    "READ FRAGMENTATION DETECTED: You have made ";

// The corrective instruction the Mission Commander states to the model when a
// provider-rejected tool invocation is observed (Mission 21): the provider
// refused the model's tool call, the model must identify it from the occurrence
// and retry using a valid declared capability. The occurrence names the rejected
// tool and its reported reason in the committed instruction payload; this text
// states the direction. When the rejected name is a superseded model-facing
// name (the filesystem and source readers and editing operations), the
// committed instruction text extends this direction with its explicit valid
// replacement from the consolidated file namespace and advertises native file
// reading and searching as the preferred mechanisms for source inspection; the
// payload additionally carries the replacement as its "validReplacement" member.
// It is committed as a supervisor-authored mission instruction through the
// existing instruction delivery mechanism.
constexpr const char* rejectedToolCorrectiveInstruction =
    "The provider rejected one of your tool invocations as malformed or "
    "undeclared. The rejected tool is named in the rejection evidence committed "
    "with this instruction, together with the provider's reported reason. It was "
    "not executed and will not be retried automatically. Retry the intended "
    "operation using a valid declared capability from the current tool list, "
    "with well-formed arguments, or complete the assignment by a different "
    "valid approach.";

struct MissionCommanderSettings
{
    // The commander's own observation cadence. It owns its waiting.
    std::chrono::milliseconds observationInterval{ 200 };

    // The safety bound: consecutive unsuccessful continuation attempts after
    // which automatic continuation suspends with a diagnostic reason.
    std::size_t maximumUnsuccessfulAttempts{ 3 };

    bool validate(std::string& message) const;
};

// Where a continuation decision originated. One supervisory mechanism, three
// distinct inputs.
enum class Provenance
{
    // The model explicitly requested continuation through its disposition.
    Model,

    // The commander established continuation automatically from the
    // session's Auto-continue setting and observed settlement state.
    Automatic,

    // The operator explicitly requested continuation.
    Operator,

    // A tool-dispatch repetition intervention was observed: the commander
    // established a corrective supervisor instruction through the existing
    // mission_instruction delivery mechanism (Mission 15).
    RepetitionIntervention
};

// One commander diagnostic record. It records a supervisory decision; it is
// never model-facing conversation content and is never a session record.
struct CommanderRecord
{
    std::uint64_t atMs = 0;
    std::string terminationCondition;
    std::string disposition;
    std::string decision;
    std::string provenance;
    std::string reason;
    std::size_t unsuccessfulAttempts = 0;
    std::string obligationId;
    std::string suspensionReason;
};

// The concise supervisory state presented to the operator interface.
struct CommanderStatus
{
    std::string sessionId;

    // The session's Auto-continue setting, owned by the engine session.
    bool autoContinue = false;
    bool autoContinuePersisted = false;

    // Explicit mission disposition state established by the model.
    bool missionComplete = false;
    bool awaitingOperator = false;

    // The sequence watermark at which an explicit operator Resume durably
    // superseded a standing mission disposition. Zero when none was recorded.
    std::int64_t dispositionSupersedeSeq = 0;

    // Whether the durable supersession watermark was actually observed. False
    // reports that it could not be observed; the absence is then reported as
    // absence and never treated as supersession.
    bool dispositionSupersessionLoaded = false;
    bool dispositionSupersessionPersisted = true;
    std::string dispositionSupersessionError;

    std::string lastTerminationCondition;
    std::string lastDisposition;

    // The last continuation decision and its provenance, and the reason for
    // the last refusal.
    std::string lastDecision;
    std::string lastProvenance;
    std::string refusalReason;

    // Consecutive unsuccessful continuation attempts and the established
    // obligation identity currently outstanding.
    std::size_t unsuccessfulAttempts = 0;
    // Consecutive complete tool acquisitions that committed the same result
    // as the most recent acquisition of their meaningful identity: repeated
    // activity that acquired no meaningful new evidence. Successful execution
    // alone is never counted here. Zero when no such run stands.
    std::size_t consecutiveNoNewEvidenceCount = 0;
    // The current progressive repetition intervention level. None when no
    // intervention stands.
    InterventionLevel interventionLevel = InterventionLevel::None;
    // The bounded recovery history for the repetition intervention state,
    // newest last. Empty when no recovery was recorded.
    std::vector<InterventionRecovery> interventionRecoveries;
    std::string outstandingObligationId;

    // The supervisory suspension reason when automatic continuation is
    // suspended. Empty while it operates.
    std::string suspensionReason;
    // Outstanding session tasks observed through the existing authoritative
    // task records. They inform whether further work stands outstanding;
    // arbitrary task mutations alone are never demonstrated mission progress,
    // and task state never decides mission completion.
    std::size_t outstandingTaskCount = 0;
    std::string lastTaskTransition;

    // The bounded diagnostic record collection, newest last.
    std::vector<CommanderRecord> records;
};

// The published commanders of the established sessions. Consumers acquire a
// commander and handle its absence themselves; there is no central startup
// dependency resolver.
class MissionCommander;

class MissionCommanderRegistry
{
public:
    MissionCommanderRegistry() = default;

    MissionCommanderRegistry(const MissionCommanderRegistry&) = delete;
    MissionCommanderRegistry& operator=(const MissionCommanderRegistry&) = delete;

    void publish(const std::string& sessionId, std::shared_ptr<MissionCommander> commander);
    void removeSession(const std::string& sessionId);

    std::shared_ptr<MissionCommander> tryAcquire(const std::string& sessionId) const;

    std::size_t count() const;

private:
    struct Entry
    {
        std::weak_ptr<MissionCommander> commander;
    };

    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;
};

namespace commander
{

enum State : StateValue
{
    // Observe the persisted setting and the authoritative history for newly
    // available supervisory information: an inference settlement, a committed
    // disposition, a tool invocation or an operator direction.
    // Outgoing: EVALUATE when information is observed, or stay.
    OBSERVE = 0x0100,

    // Evaluate the continuation obligation from the observed state. Outgoing:
    // ESTABLISH when an obligation is to be committed, or OBSERVE.
    EVALUATE = 0x0101,

    // Commit the supervisor continuation record through the existing session
    // boundary and observe its commitment. Outgoing: OBSERVE.
    ESTABLISH = 0x0102,

    // Settle outstanding obligations and finish. Outgoing: FINISHED.
    SHUTDOWN = 0x0103
};

}

class MissionCommander final : public StateMachine
{
public:
    MissionCommander(std::string sessionId,
                     std::shared_ptr<session::SessionStore> store,
                     MissionCommanderSettings settings,
                     std::shared_ptr<agent::AgentLoop> loop,
                     queue::OutgoingInferenceQueue* outgoing,
                     session::NowTracker* nowTracker = nullptr,
                     notifications::ChangeDispatcher* changeNotifications = nullptr,
                     std::function<void(const protocol::Value&)> notifier = {});

    ~MissionCommander() override;

    MissionCommander(const MissionCommander&) = delete;
    MissionCommander& operator=(const MissionCommander&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    // The operator's Auto-continue setting: applied immediately, without an
    // engine restart, and persisted for the session. Returns whether the
    // persistence submission was accepted; a refusal is reported, never
    // accommodated.
    bool setAutoContinue(bool enabled);

    bool autoContinue() const;

    // An explicit operator continuation request: one of the three distinct
    // inputs to this one supervisory mechanism. It establishes the obligation
    // through the same authoritative boundary; it never fabricates user
    // authorship.
    void requestOperatorContinuation();
    // An explicit operator Resume. This is a lifecycle action only: it commits no
    // chat message and fabricates no operator direction. It durably supersedes a
    // standing await_operator disposition through a persisted sequence watermark,
    // so the supersession survives an engine restart and a later history replay.
    // A completed mission disposition is deliberately NOT superseded here:
    // completion signifies the completion of an assignment and stands until the
    // operator gives genuine new direction. Pause, stop and cancel are untouched.

    // Observation of a tool-dispatch repetition intervention occurrence. The
    // commander records the occurrence in its bounded diagnostic records,
    // publishes it through the existing notification infrastructure, and
    // establishes a corrective supervisor instruction through the existing
    // mission_instruction delivery mechanism (Mission 15). The corrective
    // instruction is delivered alongside the ordinary tool result in the next
    // inference request, presented to the provider as an authoritative
    // instruction rather than ordinary tool output. Duplicate intervention
    // notifications are coalesced and the same outstanding corrective
    // instruction is never injected repeatedly. Corrective intervention is
    // independent of the Auto-continue setting: it never gates on it, and it
    // establishes no continuation obligation, no suspension and no separate
    // inference request — the existing obligation delivery path carries it.
    InterventionLevel observeRepetitionIntervention(const protocol::Value& occurrence);
    // Observation of a fragmented file-read detection occurrence (HOTFIX —
    // Fragmented File Read Detection). The commander records the occurrence in
    // its bounded diagnostic records, publishes it through the existing
    // notification infrastructure, and establishes a corrective supervisor
    // instruction through the existing mission_instruction delivery mechanism:
    // the instruction states the read-request count, the canonical path and the
    // combined line span, and directs the model to read more lines per call and
    // retrieve a coherent source region in one invocation. The detection is
    // advisory: it never refuses, discards or expands a read and imposes no
    // minimum read size. Duplicate notifications are coalesced and the same
    // outstanding corrective instruction is never injected repeatedly. The
    // intervention is independent of the Auto-continue setting and establishes
    // no continuation obligation, no suspension and no separate inference
    // request — the existing obligation delivery path carries it.
    void observeReadFragmentation(const protocol::Value& occurrence);


    // Observation of a provider-rejected tool invocation (Mission 21). The
    // provider itself rejected a model-generated tool call and reported that
    // rejection through its response metadata; the provider connection
    // preserved the rejection evidence in WAS and notified this occurrence.
    // The commander records the occurrence in its bounded diagnostic records,
    // publishes it through the existing notification infrastructure, and
    // establishes a corrective supervisor instruction through the existing
    // mission_instruction delivery mechanism: the instruction identifies the
    // rejected tool and directs the model to retry using a valid declared
    // capability, naming the explicit valid replacement when the rejected name
    // is superseded. Duplicate notifications of the same rejection event are
    // coalesced and the same outstanding corrective instruction is never
    // injected repeatedly. Nothing is automatically executed or translated:
    // the rejected call is evidence and a recovery direction. The recovery is
    // independent of the Auto-continue setting and establishes no continuation
    // obligation, no suspension and no separate inference request.
    void observeRejectedToolCall(const protocol::Value& occurrence);
    // Observation of an unresolved execution: an execution deadline expired,
    // cancellation was requested through the responsible execution subsystem and
    // no tool result was committed within the bounded grace. The occurrence is
    // recorded in the commander's bounded diagnostic records and published through
    // the existing notification infrastructure, so a failure of the execution
    // worker itself — including a worker whose own deadline handling never
    // executed — is reported rather than waited for indefinitely. It establishes
    // no supervisory decision of its own: establishment remains gated by the
    // existing obligation conditions, so a corrective instruction cannot be
    // fabricated while an invocation is still outstanding.
    void reportExecutionFailure(const protocol::Value& occurrence);

    CommanderStatus status() const;

protected:
    void execute() override;

    std::chrono::milliseconds executionWait() const override;

private:
    enum class HistoryObservation
    {
        Pending,
        Observed,
        Failed
    };

    HistoryObservation observeHistory();
    void processObservedRecords(const std::vector<session::SessionRecord>& records);
    void loadPersistedSetting();
    void observePersistCompletion();
    // The truthful establishment result of one continuation evaluation.
    enum class Establishment
    {
        // The obligation was committed as pending.
        Established,
        // Establishment is deferred by pause or outstanding work; the request
        // stands pending for a later opportunity.
        Deferred,
        // Establishment is refused with its reported reason.
        Refused
    };
    void decide();
    Establishment establishContinuation(Provenance provenance, const std::string& cause);
    // Commits the pending obligation and observes its commitment. Returns
    // whether the establishment completed (successfully or truthfully failed).
    bool settleObligation();
    // Mission 15: commits a queued corrective supervisor instruction through
    // the existing session boundary and observes its commitment. Independent
    // of the continuation obligation: no Auto-continue gating, no terminal
    // observation gating and no separate inference request.
    void settleCorrectiveInstructions();
    void applyDisposition(const std::string& disposition, const std::string& reason,
                          std::int64_t seq);
    void loadDispositionSupersession();
    void observeDispositionSupersessionCompletion();
    // Applies the durable watermark immediately and persists it. It acquires
    // mutex_ itself and must be called with that mutex NOT already held.
    void commitDispositionSupersession(std::int64_t seq);
    // The same supersession applied under an acquisition the caller already holds.
    // mutex_ is not recursive: acquiring it twice on one thread blocks that thread
    // permanently and every other observer of this commander then blocks forever.
    // Requires mutex_ held.
    void applyDispositionSupersession(std::int64_t seq);
    // Observes the loop's explicit operator Resume count and applies durable
    // supersession exactly once, when that count advances. An explicit Resume is a
    // discrete operator event, not a persistent authorization to continue: a later
    // observation cycle supersedes nothing, so a previous Resume never supersedes a
    // disposition established afterwards. Pause, stop and cancel never advance it,
    // and notification delivery, history replay and engine restoration do not
    // constitute a Resume. The supersession boundary is the superseded disposition's
    // own committed sequence, never this instance's later observation position.
    // It acquires mutex_ exactly once per observation.
    void observeOperatorResume();
    void addRecord(const CommanderRecord& record);
    void notify(const std::string& kind, const protocol::Value& detail) const;
    // Event-driven task observation: the commander subscribes to the existing
    // committed-change notification for the session's task records and refreshes
    // its view from the authoritative task table. No parallel task database or
    // task manager exists; task state informs outstanding work, it never decides
    // mission completion, and arbitrary task mutations alone are never
    // demonstrated mission progress.
    void establishTaskSubscription();
    void observeTasks();
    // Called under the mutex from observeTasks.
    void processObservedTasks(const std::vector<session::TodoRecord>& todos);

    std::string sessionId_;
    std::shared_ptr<session::SessionStore> store_;
    MissionCommanderSettings settings_;

    // The observed execution boundary this commander evaluates. It reads the
    // loop's published state; it does not embed supervisory decisions in it.
    std::shared_ptr<agent::AgentLoop> loop_;
    queue::OutgoingInferenceQueue* outgoing_;
    session::NowTracker* nowTracker_;

    // The event-driven notification bridge. It publishes supervisor state
    // occurrences; consumers retrieve authoritative information themselves.
    std::function<void(const protocol::Value&)> notifier_;
    // The existing committed-change notification infrastructure, subscribed
    // for the session's task records.
    notifications::ChangeDispatcher* changeDispatcher_;
    notifications::SubscriptionId taskSubscription_ = notifications::subscriptionIdNone;
    bool taskRefreshNeeded_ = false;
    bool taskInitialScanned_ = false;
    bool taskSubmitted_ = false;
    session::Submitted<session::TodoListOutcome> taskFetch_;
    std::string taskOwner_;
    std::uint64_t taskSubmitCount_ = 0;
    std::unordered_map<std::string, std::string> taskStates_;
    std::size_t outstandingTaskCount_ = 0;
    std::string lastTaskTransition_;

    mutable std::mutex mutex_;
    std::atomic<bool> operatorRequestPending_{ false };

    // The persisted setting. Mission 21: Auto-continue is enabled by default
    // for new sessions — the documented default until an operator preference
    // is persisted. A persisted operator setting ("true" or "false") is
    // respected over the default; pause, stop and mission disposition
    // semantics are untouched.
    bool autoContinueEnabled_ = true;
    bool autoContinueSetByOperator_ = false;
    bool autoContinuePersisted_ = false;

    bool metadataLoaded_ = false;
    session::Submitted<session::SessionMetadataOutcome> metadataFetch_;
    std::string metadataOwner_;
    std::uint64_t metadataSubmitCount_ = 0;
    bool metadataSubmitted_ = false;

    session::Submitted<session::SessionMetadataOutcome> persistSubmission_;
    std::string persistOwner_;
    std::uint64_t persistSubmitCount_ = 0;
    bool persistSubmitted_ = false;

    // Authoritative history observation, through the existing persistence
    // boundary and the same submission pattern the agentic loop uses.
    session::Submitted<session::HistoryOutcome> history_;
    std::string historyOwner_;
    std::uint64_t historySubmitCount_ = 0;
    std::int64_t observedSeq_ = 0;
    std::chrono::steady_clock::time_point lastObserveAt_{};
    std::unordered_set<std::string> processedRecordIds_;

    // The obligation establishment submission.
    session::Submitted<session::AppendRecordOutcome> obligationSubmission_;
    std::string obligationOwner_;
    std::uint64_t obligationSubmitCount_ = 0;
    bool obligationSubmitted_ = false;
    std::string pendingObligationId_;
    std::string pendingObligationProvenance_;
    std::string pendingObligationCause_;
    std::string pendingObligationContent_;
    std::int64_t obligationSeq_ = 0;
    bool obligationPending_ = false;

    // The obligation currently outstanding: its inference request has not yet
    // settled. A duplicate obligation is never established while it stands.
    std::string outstandingObligationId_;

    // Mission 15 corrective intervention state. The occurrence identities of
    // intervention notifications already observed, so duplicate notifications
    // are coalesced and never injected repeatedly. The corrective obligation
    // identity currently outstanding, so the same outstanding corrective
    // instruction is never established twice.
    std::unordered_set<std::string> observedInterventionIds_;
    std::string outstandingCorrectiveObligationId_;
    // The number of distinct repetition interventions observed for each
    // evidence identity, used to escalate the intervention level.
    std::unordered_map<std::string, std::size_t> repetitionInterventionCounts_;
    // The current escalation level established by the repetition interventions.
    InterventionLevel interventionLevel_ = InterventionLevel::None;
    // The bounded recovery history for the repetition intervention state.
    std::vector<InterventionRecovery> interventionRecoveries_;

    // Mission 21 rejected-tool-call intervention state: the rejection event
    // identities already observed, so duplicate notifications are coalesced
    // and the same rejection never generates multiple corrective instructions.
    std::unordered_set<std::string> observedRejectionIds_;

    // The queued corrective instructions awaiting commitment, oldest first:
    // one occurrence identity and its reason each. A single intervention
    // never generates multiple corrective instructions. A corrective carries
    // its kind, so the commitment states the right corrective text; the
    // rejected-tool-call kind additionally carries the rejected tool's own
    // reported facts in its committed payload.
    struct PendingCorrective
    {
        enum class Kind
        {
            // Mission 15: the repetition-loop corrective instruction.
            Repetition,
            // Mission 21: the provider-rejected tool invocation corrective.
            RejectedToolCall,
            // HOTFIX: the fragmented file-read corrective instruction.
            ReadFragmentation
        };

        Kind kind = Kind::Repetition;
        std::string id;
        std::string reason;
        // Mission 21 facts, carried into the committed payload for the
        // rejected-tool-call kind. Empty for the repetition kind.
        std::string eventId;
        std::string callId;
        std::string functionName;
        std::string arguments;
        // Repetition facts (this hotfix), carried into the committed
        // instruction for the repetition kind so the supervisory instruction
        // identifies the repeated operation and its repetition count
        // explicitly. Empty for the rejected-tool-call kind.
        std::string operation;
        std::int64_t repetitionCount = 0;
        // The progressive repetition intervention level carried into the
        // committed instruction and its payload.
        InterventionLevel level = InterventionLevel::None;
        // Read-fragmentation facts (this hotfix), carried into the committed
        // instruction for the read-fragmentation kind so the supervisory
        // instruction states the read-request count, the canonical path and the
        // combined line span explicitly. Empty/zero for the other kinds.
        std::string readPath;
        std::int64_t readCallCount = 0;
        std::int64_t readLineSpan = 0;
    };
    std::vector<PendingCorrective> pendingCorrectives_;

    // The in-flight corrective commitment: its submission, owner identity
    // and the committed record's facts.
    session::Submitted<session::AppendRecordOutcome> correctiveSubmission_;
    std::string correctiveOwner_;
    std::uint64_t correctiveSubmitCount_ = 0;
    bool correctiveSubmitted_ = false;
    std::string correctiveId_;
    std::string correctiveReason_;
    std::int64_t correctiveSeq_ = 0;
    // Mission 21: the in-flight corrective's kind and, for a rejected-tool-call
    // corrective, the rejected tool's own reported facts carried in its
    // committed payload.
    PendingCorrective::Kind correctiveKind_ = PendingCorrective::Kind::Repetition;
    std::string correctiveEventId_;
    std::string correctiveCallId_;
    std::string correctiveFunctionName_;
    std::string correctiveArguments_;
    // This hotfix: the in-flight repetition corrective's repeated operation
    // and repetition count, stated in the committed instruction.
    std::string correctiveOperation_;
    std::int64_t correctiveRepetitionCount_ = 0;
    // The in-flight repetition corrective's intervention level.
    InterventionLevel correctiveLevel_ = InterventionLevel::None;
    // This hotfix: the in-flight read-fragmentation corrective's read-request
    // count, canonical path and combined line span, stated in the committed
    // instruction.
    std::string correctiveReadPath_;
    std::int64_t correctiveReadCallCount_ = 0;
    std::int64_t correctiveReadLineSpan_ = 0;
    // This hotfix: the committed instruction text and its committed payload,
    // persisted so the established intervention can be published into NOW with
    // its intended role and attribution. Empty until committed.
    std::string correctiveText_;
    std::string correctivePayload_;

    // The observed authoritative settlement of an inference request.
    bool terminalObserved_ = false;
    bool terminalConsumed_ = false;
    std::string lastTerminationCondition_;
    std::unordered_set<std::string> requestsWithToolCalls_;

    // Committed disposition invocations, by their invocation record identity.
    std::unordered_set<std::string> dispositionInvocations_;

    // Explicit mission disposition state established by the model.
    bool missionComplete_ = false;
    bool awaitingOperator_ = false;
    std::string lastDisposition_;
    // The durable supersession watermark of an explicit operator Resume, and its
    // observation/persistence state. Absence of a watermark is a resolved
    // absence, never an unknown disposition state.
    std::int64_t dispositionSupersedeSeq_ = 0;
    bool dispositionSupersessionLoaded_ = false;
    bool dispositionSupersessionPersisted_ = true;
    std::string dispositionSupersessionError_;
    session::Submitted<session::SessionMetadataOutcome> supersedeFetch_;
    std::string supersedeFetchOwner_;
    std::uint64_t supersedeFetchCount_ = 0;
    bool supersedeFetchSubmitted_ = false;
    session::Submitted<session::SessionMetadataOutcome> supersedePersist_;
    std::string supersedePersistOwner_;
    std::uint64_t supersedePersistCount_ = 0;
    bool supersedePersistSubmitted_ = false;
    // The sequence of the committed disposition this instance last interpreted,
    // so a refusal reason states which disposition actually stands.
    std::int64_t dispositionSeq_ = 0;
    // The last operator Resume count observed from the loop.
    std::int64_t observedOperatorResumeCount_ = 0;

    // Supervisory accounting. The counter is reset only when meaningful
    // progress is established, never merely because another inference request
    // completed.
    std::size_t unsuccessfulAttempts_ = 0;
    std::int64_t lastProgressSeq_ = 0;
    std::string suspensionReason_;

    // The non-progress correction's bounded recent-acquisition accounting.
    // A complete tool invocation stands here awaiting its correlated result's
    // standing decision: the invocation's record identity, committed sequence
    // and its meaningful acquisition identity. Incidental retrieval and
    // presentation parameters do not form the identity — exactly as the
    // repetition admission boundary canonicalizes them — so a superficial
    // argument change never resets detection of the same ongoing repetition.
    struct PendingAcquisitionStanding
    {
        std::string invocationId;
        std::int64_t seq = 0;
        std::string identity;
    };
    std::vector<PendingAcquisitionStanding> pendingAcquisitions_;

    // The observed committed results per meaningful acquisition identity: the
    // identity, its committed sequence and its committed content. Bounded;
    // the oldest entries are dropped when full, and absence stays absence.
    struct ObservedAcquisition
    {
        std::string identity;
        std::int64_t seq = 0;
        std::string content;
    };
    std::vector<ObservedAcquisition> observedAcquisitions_;

    // Consecutive complete acquisitions whose committed result equalled the
    // most recent acquisition of their meaningful identity: repeated activity
    // that acquired no meaningful new evidence. Reset only when an acquisition
    // genuinely acquires new information, on an explicit disposition or on an
    // operator direction — never merely because another inference request
    // completed.
    std::size_t consecutiveNoNewEvidenceCount_ = 0;

    static constexpr std::size_t acquisitionAccountingCapacity = 64;

    // The most recent observed committed acquisition of one meaningful
    // identity. Absence stays absence: nothing is invented.
    struct AcquisitionQuery
    {
        bool established = false;
        std::int64_t seq = 0;
        std::string content;
    };

    AcquisitionQuery mostRecentAcquisitionFor(const std::string& identity) const;
    void retainPendingAcquisition(const std::string& invocationId, std::int64_t seq,
                                  const std::string& identity);
    void retainObservedAcquisition(const std::string& identity, std::int64_t seq,
                                   const std::string& content);
    void decideAcquisitionStanding(const session::SessionRecord& record);

    std::string lastDecision_;
    std::string lastProvenance_;
    std::string refusalReason_;

    // The bounded diagnostic record collection.
    static constexpr std::size_t maximumRecords = 16;
    std::vector<CommanderRecord> records_;

    // This instance's own identity tag, so an obligation identity is never
    // reused across commander recreations.
    std::uint64_t obligationSeqCounter_ = 0;
    std::string instanceTag_;

    static std::atomic<std::uint64_t> instanceCounter;
};

}

// ---------------------------------------------------------------------------
// The model-facing mission capability. One compact operation states the
// model's explicit disposition. The capability never invokes inference and
// never establishes a separate execution path: the commander interprets the
// committed disposition from the authoritative records and fulfills the
// request through the existing session and execution infrastructure.
// ---------------------------------------------------------------------------

namespace alice::engine::capabilities
{

constexpr const char* missionNamespace = "mission";
constexpr const char* missionHostingOrigin = "native-engine-c++";

class NativeMissionCapability final : public protocol::CapabilityImplementation
{
public:
    explicit NativeMissionCapability(commander::MissionCommanderRegistry* commanders);

    ~NativeMissionCapability() override;

    NativeMissionCapability(const NativeMissionCapability&) = delete;
    NativeMissionCapability& operator=(const NativeMissionCapability&) = delete;

    const protocol::CapabilityDeclaration& declaration() const override;

    protocol::InvocationOutcome invoke(const protocol::InvocationRequest& request,
                                       protocol::ProtocolError& error) override;

    // Observable accounting for verification. Counts, never contents.
    std::size_t invocationCount() const;
    std::size_t refusedInvocationCount() const;

private:
    commander::MissionCommanderRegistry* commanders_;

    std::size_t invocationCount_ = 0;
    std::size_t refusedInvocationCount_ = 0;
};

}

#endif // ALICE_ENGINE_MISSION_COMMANDER_H