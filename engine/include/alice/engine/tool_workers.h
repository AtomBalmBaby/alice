#ifndef ALICE_ENGINE_TOOL_WORKERS_H
#define ALICE_ENGINE_TOOL_WORKERS_H

//
// Tool worker state machines (Mission 11.1, §8; Mission 7, Stage 2).
//
// Every independently instantiated tool worker runs in its own execution thread
// for its lifetime. The agentic loop requests creation of a worker when it
// observes a complete actionable tool invocation; the worker independently
// executes its assigned work and publishes its result through the existing
// persistence boundary. The loop requires no additional functionality to
// accommodate simple, complicated or persistent tools.
//
//  - A simple tool (file read) lifecycle:
//
//        INITIALISE  [ADMIT]  EXECUTE  PUBLISH_RESULT  FINISHED
//
//    Once its result is published, the worker finishes and its execution
//    thread terminates.
//
//  - A persistent tool (a Bash session) lifecycle:
//
//        INITIALISE  WAIT  EXECUTE  RUNNING  WAIT  ...  SHUTDOWN  FINISHED
//
//    The Bash state machine and its execution thread persist until the Bash
//    session is closed. Subsequent commands are delivered to that existing
//    instance; it does not reinitialize for every inference turn. Each command
//    is dispatched into the session's one genuine persistent shell process, so
//    shell state, the working directory and the environment survive between
//    invocations. Multiple independent Bash sessions may exist simultaneously;
//    execution within each session is serialized.
//
// Mission 7, Stage 2: the Bash session worker no longer publishes results
// itself. Its command settles into the deferred invocation that produced it —
// the one-shot tool worker publishes the result and its execution evidence
// through the existing persistence boundary with the established non-blocking
// submission pattern. There is exactly one execution authority for bash and
// exactly one publication path, and the blocking publish poll is gone.
//
// Workers invoke registered capabilities through the existing universal
// capability registry. A deferred capability settles into the worker from its
// own execution context; the worker observes that settlement and reports what
// actually happened. Failed results are committed truthfully; a missing result
// stays missing.
//

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/persistent_shell.h"
#include "alice/engine/mission_commander.h"

namespace alice::engine::workers
{

class ToolRepetitionGuard;

// Implementation-specific states of one simple or complicated tool worker.
namespace worker
{

enum State : StateValue
{
    // Resolve the invocation's eligibility through the capability registry.
    // Outgoing: EXECUTE, or PUBLISH_RESULT with a truthful refusal.
    INITIALISE = 0x0100,

    // Invoke the assigned operation through the universal capability registry.
    // Outgoing: AWAIT_SETTLEMENT (deferred), PUBLISH_RESULT (settled now),
    // or PUBLISH_RESULT with a truthful refusal.
    EXECUTE = 0x0101,

    // Observe the deferred settlement from the capability's own execution.
    // No own work; the settlement arrives from the execution's own context.
    // Outgoing: PUBLISH_RESULT.
    AWAIT_SETTLEMENT = 0x0102,

    // Publish the settled result and its execution evidence through the
    // existing persistence boundary and observe their commitment.
    // Outgoing: FINISHED.
    PUBLISH_RESULT = 0x0103,

    // Observe the originating session's last consecutive actual tool executions
    // through the repetition guard's single bounded retrieval and decide
    // admission. Outgoing: EXECUTE, or PUBLISH_RESULT with the truthful
    // refusal. Under load a bounded, paced deferral stands: once its attempts
    // are exhausted the invocation proceeds and its result metadata reports
    // truthfully that the admission boundary was not evaluated. A requested
    // cancellation ends the deferral immediately. Absent guard: never entered.
    ADMIT = 0x0104
};

}

//
// One tool worker for a single complete, actionable tool invocation. It owns
// its identity, state, timing, result and cleanup, and it finishes once its
// result is published.
//
class ToolWorker final : public StateMachine, public protocol::InvocationEmitter
{
public:
    ToolWorker(std::string sessionId,
               std::string invocationRecordId,
               std::string operation,
               std::string functionName,
               std::string callId,
               protocol::Value arguments,
               protocol::CapabilityRegistry* registry,
               std::shared_ptr<session::SessionStore> store,
               ToolRepetitionGuard* repetitionGuard = nullptr,
               std::string receiver = std::string());

    ~ToolWorker() override;

    ToolWorker(const ToolWorker&) = delete;
    ToolWorker& operator=(const ToolWorker&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    // Cancellation reaches the worker's own execution; it requests cancellation,
    // it does not assert it.
    void requestCancellation();

    // The invocation record identity this worker was created for, so an
    // operator can direct cancellation at one specific invocation.
    const std::string& invocationRecordId() const;

    bool settled() const;
    const std::string& resultStatus() const;
    const std::string& resultContent() const;

    // InvocationEmitter: the capability's deferred settlement arrives here from
    // the capability's own execution context.
    void emit(std::string_view streamId, std::string_view topic,
              protocol::StreamPhase phase, const protocol::Value& content) override;
    bool defer(std::string_view correlationId,
               const protocol::InvocationCancellation& cancellation) override;
    void settle(std::string_view correlationId,
                const protocol::InvocationOutcome& outcome) override;

protected:
    void execute() override;

    std::chrono::milliseconds executionWait() const override;

private:
    enum class PublishStep
    {
        Result,
        Execution,
        Done
    };

    void publishStep();

    std::string sessionId_;
    std::string invocationRecordId_;
    std::string operation_;
    std::string functionName_;
    std::string callId_;
    protocol::Value arguments_;
    protocol::CapabilityRegistry* registry_;
    std::shared_ptr<session::SessionStore> store_;

    // The receiver discriminator of a hierarchical resource invocation. Empty
    // for an ordinary operation. It travels with the invocation request so a
    // receiver-dependent capability receives its receiver.
    std::string receiver_;

    std::atomic<bool> cancellationRequested_{ false };

    // The cancellation request supplied by the deferred capability through
    // defer(). Propagation through it reaches the capability's own execution.
    mutable std::mutex settlementMutex_;
    protocol::InvocationCancellation deferredCancellation_;

    bool settled_ = false;
    protocol::InvocationOutcome settledOutcome_;
    std::string resultStatus_;
    std::string resultContent_;

    // The capability's concise model-facing presentation, supplied through the
    // universal contract and committed with the result record so the inference
    // delivery boundary honours it and a rebuilt context preserves it. Empty
    // when the capability supplies none: the compatible fallback stands.
    std::string presentation_;

    // Mission 11.8 execution provenance: the identity that actually executed the
    // operation and the project it acted against, established by the capability
    // registry at dispatch and recorded through the existing result metadata.

    PublishStep publishStep_ = PublishStep::Result;
    session::Submitted<session::AppendRecordOutcome> resultSubmission_;
    session::Submitted<session::ExecutionRecordOutcome> executionSubmission_;
    std::string resultOwner_;
    std::string executionOrigin_;
    std::string executionProject_;
    std::string executionOwner_;

    // The repetition admission boundary consulted before execution (the ported
    // Twinny repeat guard). Null leaves admission unguarded as before.
    ToolRepetitionGuard* repetitionGuard_ = nullptr;
    session::Submitted<session::RecentExecutionsOutcome> admissionSubmission_;
    std::string admissionOwner_;
    std::uint64_t admissionSubmitCount_ = 0;

    // Admission-integrity deferral accounting. The admission retrieval is
    // retried a bounded number of times, paced by the retry interval, so
    // admission evaluation is never silently discarded while the engine is
    // under load and never busy-retries. The bound defers admission only: it
    // is not a tool-call limit and not an execution-time limit.
    std::uint64_t admissionAttemptCount_ = 0;
    std::chrono::steady_clock::time_point admissionRetryAt_{};
    // True when the admission boundary could not be evaluated for this
    // invocation: the invocation proceeds unguarded and its result metadata
    // reports that truthful fact.
    bool admissionDegraded_ = false;
    // True when the invocation was intercepted before execution: its result is
    // committed as the truthful refusal and no execution record is committed.
    bool repetitionIntercepted_ = false;
    // The progressive repetition intervention level for this intercepted
    // invocation. None when no intervention was established.
    commander::InterventionLevel repetitionInterventionLevel_ = commander::InterventionLevel::None;
    // True when the capability refused the invocation before execution (for
    // example a policy refusal): the refusal states that nothing was executed,
    // so no execution record is committed for it.
    bool refusedBeforeExecution_ = false;
};

// The independently configurable model-facing presentation bound of one settled
// command execution (Mission 12). This is a delivery boundary, never a retention
// boundary: a preview cut removes nothing durable, the complete retained streams
// remain retrievable through the retained-output operations regardless of it, and
// raising durable retention never raises the model-facing output size.
struct BashPresentationSettings
{
    // Bound on the presented stdout preview, in bytes. Zero presents no stdout;
    // the whole retained stdout stays retrievable by execution identity.
    std::size_t stdoutBytes = 4096;

    // Bound on the presented stderr preview, in bytes. Zero presents no stderr;
    // the whole retained stderr stays retrievable by execution identity.
    std::size_t stderrBytes = 4096;

    // Any non-negative byte bound is a legitimate operator choice: zero states
    // "present nothing" and the streams stay retrievable by identity. No bound
    // here is arbitrary; it is the operator's configured delivery budget.
};

// ---------------------------------------------------------------------------
// The persistent Bash session worker.
// ---------------------------------------------------------------------------

// One command delivered to an existing persistent worker instance.
struct BashWorkItem
{
    // The durable invocation record identity this command's result is
    // committed against.
    std::string invocationRecordId;

    // The command to execute.
    std::string command;

    // The operation address this command's invocation carries, for the
    // repetition admission's effective-operation identity.
    std::string operation;

    // The invocation's committed argument set, for normalized equivalence.
    protocol::Value arguments;

    // The deadline this command's execution is given, taken from the one
    // authoritative deadline policy for its operation address. Zero leaves the
    // execution unbounded, and the policy says so when it does.
    std::chrono::milliseconds deadline{ 0 };

    // The emitter and correlation identity of the deferred invocation that
    // produced this command. The command settles into them when it finishes;
    // the publication of its result and execution evidence belongs to that
    // invocation's worker, through the existing non-blocking persistence path.
    protocol::InvocationEmitter* emitter = nullptr;
    std::string correlationId;

    // Explicit session working-directory control for this command. Empty
    // leaves the session's working directory as it stands.
    std::string cwdOverride;

    // The corrective native-capability guidance of the Advisory disposition (Mission
    // 11). Empty in every other disposition. It accompanies the command's real
    // output through the model-facing presentation; the command itself is never
    // rewritten, substituted or refused by it.
    std::string nativePreferenceGuidance;
};

// Implementation-specific states of one persistent Bash session worker.
namespace bash
{

enum State : StateValue
{
    // Wait for the next command delivered to this existing instance. The wait
    // is non-blocking: an empty queue is a stay, and the instance's own bounded
    // interval paces its opportunities. Outgoing: EXECUTE, or SHUTDOWN.
    WAIT = 0x0100,

    // Admit the delivered command into the session's persistent shell: the
    // shell is started once on the first command, and the dispatch line is
    // written in bounded increments. Outgoing: RUNNING, or the truthful
    // settlement of a command that could not be admitted.
    EXECUTE = 0x0101,

    // Progress one bounded, non-blocking increment of the command's dispatch:
    // it reads the control channel and both output streams, applies a
    // cancellation request and enforces the dispatch deadline, and publishes
    // bounded output increments to NOW. Outgoing: WAIT once the dispatch has
    // settled through its verified reuse boundary.
    RUNNING = 0x0102,

    // Settle and finish: the shell is ended and every queued command is settled
    // truthfully through its own deferred identity. Outgoing: FINISHED.
    SHUTDOWN = 0x0103
};

}

//
// One persistent Bash session worker. Its state machine and its execution
// thread persist until the session is closed. Subsequent commands are
// delivered to that existing instance; it does not reinitialize for every
// inference turn. Each command runs in the session's one genuine persistent
// shell process, so shell state, the working directory and the environment
// survive between invocations.
//
class BashSessionWorker final : public StateMachine
{
public:
    BashSessionWorker(std::string sessionId,
                      std::shared_ptr<session::SessionStore> store,
                      std::string workingDirectory,
                      std::chrono::milliseconds pollInterval = std::chrono::milliseconds(50),
                      const ::alice::engine::execution::ShellSessionSettings&
                          shellSettings = ::alice::engine::execution::ShellSessionSettings{},
                      session::NowTracker* nowTracker = nullptr,
                      std::size_t maximumQueueDepth = 64,
                      const BashPresentationSettings& presentationSettings = BashPresentationSettings{});

    ~BashSessionWorker() override;

    BashSessionWorker(const BashSessionWorker&) = delete;
    BashSessionWorker& operator=(const BashSessionWorker&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    // Deliver one command to this existing instance. Never blocks. Refused
    // explicitly when the queue bound is exhausted or the session is closing.
    bool submitWork(const BashWorkItem& item);

    // Request the session close: the instance settles through its own shutdown
    // state, ending the shell and settling every queued command truthfully.
    void requestShutdown();
    bool shutdownRequested() const;

    std::size_t commandsExecuted() const;

    // Termination of the command this instance is currently executing, or the
    // truthful settlement of one still queued. It requests termination and
    // reports what actually happened: an identity that is neither executing nor
    // queued is refused rather than reported as terminated.
    bool cancelExecution(const std::string& invocationRecordId, std::string& report);

    // The execution this instance currently runs, when one is: its invocation
    // record identity, when it started in epoch milliseconds and how long it has
    // been running. Absence stays absence; nothing is estimated.
    bool runningExecution(std::string& invocationRecordId,
                          std::int64_t& startedAtMillis,
                          std::int64_t& elapsedMillis) const;

    // The session's observable depth and identities: how many commands are
    // queued and which invocations they carry. Reported, never silently exceeded.
    std::size_t queueDepth() const;
    std::vector<std::string> queuedInvocations() const;

    // The session's current working directory: the directory the persistent
    // shell most recently reported.
    std::string workingDirectory() const;

    // The shell's process identity while it is alive; zero when none is.
    int shellProcessId() const;
    int shellProcessGroup() const;

protected:
    void execute() override;

    std::chrono::milliseconds executionWait() const override;

private:
    // Settle one delivered command into its deferred identity, reporting what
    // actually happened.
    void settleCurrent(const protocol::InvocationOutcome& outcome);

    // Settle every queued command truthfully through its own deferred identity.
    void settleQueued(const std::string& reason, bool executed);

    std::string sessionId_;
    std::shared_ptr<session::SessionStore> store_;
    std::chrono::milliseconds pollInterval_;
    session::NowTracker* nowTracker_ = nullptr;
    std::size_t maximumQueueDepth_;
    // The independently configurable model-facing presentation bound of a settled
    // command. It bounds delivery only; it never bounds durable retention.
    BashPresentationSettings presentationSettings_;

    // The session's one genuine persistent shell process. It owns the shell,
    // its dispatches, its independently captured streams, its deadline, its
    // cancellation and its reaping; this worker keeps its own lifecycle and
    // settlement.
    ::alice::engine::execution::PersistentShellSession shell_;

    bool shellStarted_ = false;

    std::atomic<bool> shutdownRequested_{ false };
    std::atomic<std::size_t> commandsExecuted_{ 0 };

    mutable std::mutex workMutex_;
    std::vector<BashWorkItem> workQueue_;

    // The command currently dispatched and its running identity.
    BashWorkItem currentWork_;
    mutable std::mutex executionMutex_;
    std::string runningInvocationId_;
    std::atomic<std::int64_t> executionStartedAtMillis_{ 0 };

    // Live output publication accounting: how many bytes of each stream have
    // already been published to NOW for the running command.
    std::size_t publishedStdoutBytes_ = 0;
    std::size_t publishedStderrBytes_ = 0;
};

}

#endif // ALICE_ENGINE_TOOL_WORKERS_H