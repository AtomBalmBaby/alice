#ifndef ALICE_ENGINE_CAPABILITY_COMPOSITION_H
#define ALICE_ENGINE_CAPABILITY_COMPOSITION_H

//
// Universal capability composition (Mission 9).
//
// The output of one capability is used directly as the input of another
// without the model receiving, reproducing or retransmitting the intermediate
// content. The model determines the operation; the engine performs the
// mechanical data transfer.
//
// Composition is one universal mechanism over the existing capability
// contract: a single `compose` namespace with one `compose.execute` operation.
// No composed variant of any individual tool is registered, and no individual
// capability implementation knows about composition: every constituent
// resolves through the universal registry, retains its own unique correlation
// identity, executes through its ordinary capability contract with its existing
// resource validation, and settles through the existing settlement mechanism.
//
// Typed references select the complete result of a preceding step, a structured
// result member, or an inclusive one-based line range from textual content, and
// bind the selected value to an explicitly named argument of the receiving
// capability. The receiving capability receives an ordinary, validated argument
// of its declared type. There is no implicit string substitution, no executable
// expression and no embedded scripting.
//
// One authoritative composition lifecycle exists: an ordinary independent
// execution state machine admitted through the registered-collection processor.
// There is no independent scheduler, no blocking wait, no competing execution
// authority and no parallel lifecycle flags. The Agent Loop remains the sole
// authority for arranging inference delivery.
//
// Each constituent commits truthful WAS invocation and result evidence through
// the existing SessionStore appendRecord boundary with stable producer-assigned
// identities. Those evidence records are durable evidence, not dispatchable
// invocations: they never enter provider-facing requests and never independently
// trigger model continuation while the composition remains outstanding.
//
// Deliberately absent: a clipboard stack, project-wide source indexing,
// semantic search, general historical evidence search, arbitrary scripting,
// branching/loops/conditionals, transactional cross-file moves, and any
// capability-specific composition engine.
//

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"

namespace alice::engine::capabilities
{

// The capability identity of universal composition. Hierarchical, not a flat
// function name, and independent of the implementation language, the hosting
// process, the network transport and the serialization format.
constexpr const char* composeNamespace = "compose";

// Reporting information only. Not part of the functional contract.
constexpr const char* composeHostingOrigin = "native-engine-c++";

// The canonical composed operation address.
constexpr const char* composeExecuteOperation = "compose.execute";

// Explicit resource boundaries of universal composition.
struct CompositionSettings
{
    // The universal registry every constituent resolves through. Null leaves
    // composition unable to execute and the absence is reported per invocation.
    protocol::CapabilityRegistry* registry = nullptr;

    // The session store resolver used for evidence commitment and recovery
    // reconciliation. It returns the session's published store for one session
    // identity, or null when none is published. Null leaves composition unable
    // to commit or reconcile evidence, reported per invocation.
    std::function<std::shared_ptr<session::SessionStore>(const std::string& sessionId)>
        sessionStoreResolver;

    // The bounded number of steps one composition may declare.
    std::size_t maximumSteps = 16;

    // Bounded number of simultaneously running composition executions.
    std::size_t maximumConcurrentExecutions = 32;

    // The bounded evidence scan: how many committed evidence records the
    // recovery reconciliation may scan before it reports the bound instead of
    // establishing reconciliation. An exhausted bound is reported, never
    // accommodated.
    std::size_t maximumEvidenceScanRecords = 1024;

    // The execution's own timeout, checked by the execution itself. A
    // composition may contain several slow constituents, so the bound is
    // generous relative to a single operation's.
    std::chrono::milliseconds operationTimeout{ 300000 };

    bool validate(std::string& message) const;
};

// Implementation-specific states of one composition execution. Lifecycle is
// represented by the published state alone; no Boolean flag duplicates it.
namespace composition
{

enum State : StateValue
{
    // Parse the declared steps and validate every reference statically:
    // resolution to a preceding step, reference shape, ambiguity, operation
    // availability for the originating session and statically decidable type
    // compatibility. Outgoing: RECONCILE, or SETTLE with a truthful refusal.
    VALIDATE = 0x0100,

    // Scan this composition's committed evidence through bounded windows over
    // the existing records and reconcile: reused settled steps are never
    // re-executed; an interrupted step with an unrecorded outcome is refused.
    // Outgoing: STEP_BIND, or SETTLE with a truthful refusal.
    RECONCILE = 0x0101,

    // Resolve every reference in the current step's arguments against the
    // settled results of its predecessors and validate the bound arguments
    // against the receiving operation's declaration. Outgoing:
    // STEP_INVOCATION_EVIDENCE, or SETTLE with a truthful refusal in which the
    // receiving capability is never executed.
    STEP_BIND = 0x0102,

    // Commit the current step's invocation evidence and observe its commitment.
    // Outgoing: STEP_INVOKE, or SETTLE with a truthful refusal.
    STEP_INVOCATION_EVIDENCE = 0x0103,

    // Invoke the current step through the universal registry with its own
    // unique correlation identity. Outgoing: STEP_AWAIT_SETTLEMENT when the
    // constituent claims deferred settlement, STEP_RESULT_EVIDENCE when it
    // settles now, or SETTLE with a truthful refusal.
    STEP_INVOKE = 0x0104,

    // Observe the constituent's deferred settlement from its own execution
    // context. No own work; the execution returns promptly while waiting.
    // Outgoing: STEP_RESULT_EVIDENCE.
    STEP_AWAIT_SETTLEMENT = 0x0105,

    // Commit the current step's result evidence and observe its commitment.
    // Outgoing: STEP_BIND for the next step, or SETTLE.
    STEP_RESULT_EVIDENCE = 0x0106,

    // Account for the known outcome, report it and release owned resources.
    // Outgoing: FINISHED.
    SETTLE = 0x0107
};

}

class NativeCompositionCapability;

//
// One composition execution. It owns its identity, state, timing, result and
// cleanup. Several instances coexist, so several compositions remain in flight
// independently, including in different sessions. A cancellation request reaches
// this execution directly; it requests cancellation of its currently executing
// constituent and reports what actually happened.
//
class CompositionExecution final : public StateMachine, public protocol::InvocationEmitter
{
public:
    CompositionExecution(CompositionSettings settings,
                         NativeCompositionCapability* owner,
                         std::string sessionId,
                         protocol::Value arguments,
                         std::string correlationId,
                         protocol::InvocationEmitter* emitter);

    ~CompositionExecution() override;

    CompositionExecution(const CompositionExecution&) = delete;
    CompositionExecution& operator=(const CompositionExecution&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    // Cancellation reaches this execution and its currently executing
    // constituent. It requests cancellation; it does not assert it, and the
    // settlement reports what actually happened.
    void requestCancellation();
    bool cancellationRequested() const;

    bool settled() const;

    // InvocationEmitter: each constituent's deferred settlement arrives here
    // from the constituent's own execution context, correlated to the unique
    // identity this execution claimed for it.
    void emit(std::string_view streamId, std::string_view topic,
              protocol::StreamPhase phase, const protocol::Value& content) override;
    bool defer(std::string_view correlationId,
               const protocol::InvocationCancellation& cancellation) override;
    void settle(std::string_view correlationId, const protocol::InvocationOutcome& outcome) override;

protected:
    void execute() override;

private:
    // One declared or reconciled step of the composition.
    struct Step
    {
        std::string id;              // explicit identity or positional name
        std::string operation;       // canonical dotted operation address
        std::string receiver;        // receiver discriminator; empty when none
        protocol::Value arguments;   // the declared arguments, references intact
        bool reused = false;         // settled from committed evidence; never re-executed
        bool executed = false;       // actually executed, by this or a prior run
        bool settled = false;        // a truthful settlement is known
        std::string status;          // succeeded / failed / refused / not-executed
        std::string correlationId;   // the step's own unique correlation identity
        protocol::Value result;      // the settled result, authoritative
        std::string resultType;
        protocol::ProtocolError error;
    };

    void validateSteps();
    void reconcile();
    void bindStep();
    void commitInvocationEvidence();
    void invokeStep();
    void commitResultEvidence();
    void accountSettledStep(const protocol::InvocationOutcome& outcome);
    void settleComposition();
    void refuseComposition(protocol::ProtocolFailure kind, const std::string& message,
                           bool executed);
    bool timedOut() const;

    // Whether a value at any argument position is a typed reference object.
    static bool isReference(const protocol::Value& value);
    // Validate every reference in one argument tree statically: shape,
    // ambiguity, resolution to a preceding step and range syntax.
    bool validateReferences(const protocol::Value& value, std::size_t stepIndex,
                            std::string& message);

    // Resolve one reference against the settled results of the preceding steps.
    bool resolveReference(const protocol::Value& reference, std::size_t boundToStep,
                          protocol::Value& bound, std::string& message);

    // Bind every reference in one step's arguments, recursively.
    bool bindArguments(const protocol::Value& arguments, std::size_t stepIndex,
                       protocol::Value& bound, std::string& message);

    // Select an inclusive one-based line range from textual content exactly.
    static bool selectLineRange(const std::string& text, long long startLine, long long endLine,
                                std::string& selected, std::string& message);

    // The concise bounded metadata summary of one settled result. Never a payload.
    static std::string summarizeResult(const protocol::Value& result);

    CompositionSettings settings_;
    NativeCompositionCapability* owner_;
    std::string sessionId_;
    protocol::Value arguments_;
    std::string correlationId_;          // the top-level correlation identity
    protocol::InvocationEmitter* emitter_;

    std::vector<Step> steps_;
    std::size_t stepIndex_ = 0;
    std::size_t stepsExecuted_ = 0;

    std::shared_ptr<session::SessionStore> store_;

    // This composition's own committed evidence, indexed by record identity.
    std::unordered_map<std::string, session::SessionRecord> evidenceById_;

    // Reconciliation observation state: bounded windows over the committed
    // evidence records, observed non-blockingly.
    std::int64_t scanOffset_ = 0;
    std::size_t scannedRecords_ = 0;
    session::Submitted<session::HistoryWindowOutcome> evidenceScan_;
    std::string evidenceScanOwner_;
    std::uint64_t evidenceScanSubmitCount_ = 0;
    bool evidenceScanComplete_ = false;

    // Evidence commitment observation state, used sequentially for the current
    // step's invocation and result records. The done flags record each state's
    // completion condition: work progress, not lifecycle duplication.
    session::Submitted<session::AppendRecordOutcome> evidenceSubmission_;
    std::string evidenceOwner_;
    std::uint64_t evidenceSubmitCount_ = 0;
    bool invocationEvidenceDone_ = false;
    bool resultEvidenceDone_ = false;

    // The current step's own correlation identity, its bound arguments and its
    // captured settlement. The settlement is captured from the constituent's
    // own execution context, so it is guarded by its own mutex and accounted
    // on this execution's own thread.
    std::string currentCorrelationId_;
    protocol::Value boundArguments_;
    protocol::InvocationOutcome capturedOutcome_;
    bool settlementCaptured_ = false;
    std::mutex settlementMutex_;

    // Cancellation requests supplied by constituents, bounded by the step count.
    mutable std::mutex cancellationsMutex_;
    std::unordered_map<std::string, protocol::InvocationCancellation> constituentCancellations_;

    std::atomic<bool> cancellationRequested_{ false };
    bool settled_ = false;

    std::chrono::steady_clock::time_point startedAt_{};
    std::chrono::milliseconds ownTimeout_{ 300000 };

    // A failure or refusal cause, stated once and reported at settlement.
    protocol::ProtocolError compositionError_;
};

//
// The universal composition capability. One registration describes the single
// composed operation. An invocation claims its correlation identity for deferred
// settlement, admits one independent execution and returns: the coherent result
// arrives later from that execution, correlated to the identity that produced
// it. The capability performs no blocking work inside the invocation itself and
// holds no knowledge of any particular constituent capability.
//
class NativeCompositionCapability final : public protocol::CapabilityImplementation
{
public:
    NativeCompositionCapability(StateMachineList& machines, CompositionSettings settings);

    ~NativeCompositionCapability() override;

    NativeCompositionCapability(const NativeCompositionCapability&) = delete;
    NativeCompositionCapability& operator=(const NativeCompositionCapability&) = delete;

    const protocol::CapabilityDeclaration& declaration() const override;

    protocol::InvocationOutcome invoke(const protocol::InvocationRequest& request,
                                       protocol::ProtocolError& error) override;

    // Accounting for verification only. Counts, never contents.
    std::size_t invocationCount() const;
    std::size_t spawnedExecutionCount() const;
    std::size_t settledExecutionCount() const;
    std::size_t refusedExecutionCount() const;
    std::size_t deferredRefusalCount() const;

    std::size_t maximumConcurrentExecutions() const;

    // The most recently admitted composition execution, for operator
    // cancellation of one outstanding composition and diagnostic observation.
    // Absence stays absence.
    std::shared_ptr<CompositionExecution> lastExecution() const;

    // Called by one of its own executions when it settles, so the in-flight
    // count reflects executions that have actually settled.
    void recordExecutionSettled();

private:
    protocol::InvocationOutcome refusal(protocol::ProtocolError& error,
                                        protocol::ProtocolFailure kind,
                                        const std::string& message,
                                        bool executed, bool retryable);

    StateMachineList& machines_;
    CompositionSettings settings_;

    std::size_t invocationCount_ = 0;
    std::size_t spawnedExecutionCount_ = 0;
    std::size_t settledExecutionCount_ = 0;
    std::size_t refusedExecutionCount_ = 0;
    std::size_t deferredRefusalCount_ = 0;
    std::size_t inFlight_ = 0;

    std::weak_ptr<CompositionExecution> lastExecution_;
};

}

#endif // ALICE_ENGINE_CAPABILITY_COMPOSITION_H