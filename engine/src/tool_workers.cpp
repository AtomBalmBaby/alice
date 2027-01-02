//
// Tool worker implementations (Mission 11.1, §8).
//
// Each worker runs in its own execution thread, owns its own progression and
// publishes its result through the existing persistence boundary. The simple
// worker finishes once its result is published; the persistent Bash worker
// retains its identity and execution context for the lifetime of its session.
//

#include "alice/engine/tool_workers.h"
#include "alice/engine/project_registry.h"
#include "alice/engine/tool_repetition.h"
#include "alice/engine/text_sanitize.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <thread>

#include <unistd.h>
#include <sys/wait.h>

namespace alice::engine::workers
{

namespace
{

// Admission-integrity deferral accounting (the documented correction). The
// admission retrieval is retried a bounded number of times, paced by the
// retry interval: admission evaluation is never silently discarded while the
// engine is under load, and the deferral never busy-retries. The bound defers
// admission only — it is not a tool-call limit and not an execution-time
// limit; once exhausted the invocation proceeds and its result metadata
// reports truthfully that the admission boundary was not evaluated.
constexpr std::uint64_t admissionMaximumAttempts = 5;
constexpr std::chrono::milliseconds admissionRetryInterval{ 250 };

}


// ---------------------------------------------------------------------------
// ToolWorker
// ---------------------------------------------------------------------------

ToolWorker::ToolWorker(std::string sessionId,
                       std::string invocationRecordId,
                       std::string operation,
                       std::string functionName,
                       std::string callId,
                       protocol::Value arguments,
                       protocol::CapabilityRegistry* registry,
                       std::shared_ptr<session::SessionStore> store,
                       ToolRepetitionGuard* repetitionGuard,
                       std::string receiver)
    : sessionId_(std::move(sessionId)),
      invocationRecordId_(std::move(invocationRecordId)),
      operation_(std::move(operation)),
      functionName_(std::move(functionName)),
      callId_(std::move(callId)),
      arguments_(std::move(arguments)),
      registry_(registry),
      store_(std::move(store)),
      receiver_(std::move(receiver)),
      repetitionGuard_(repetitionGuard)
{
    state = worker::INITIALISE;
}

ToolWorker::~ToolWorker() = default;

std::string ToolWorker::implementationName() const
{
    return "native-tool-worker";
}

std::string ToolWorker::describeState(StateValue value) const
{
    switch (value)
    {
        case system::INITIALIZING:
            return "initializing";
        case worker::INITIALISE:
            return "initialise: resolving the invocation through the capability registry";
        case worker::EXECUTE:
            return "execute: invoking the assigned operation";
        case worker::AWAIT_SETTLEMENT:
            return "await-settlement: observing the deferred capability settlement";
        case worker::PUBLISH_RESULT:
            return "publish-result: committing the result and its execution evidence";
        case worker::ADMIT:
            return "admit: observing the session's lookback-window actual tool executions";
        case system::SHUTDOWN:
            return "shutdown";
        case system::ERROR:
            return "error";
        case system::FINISHED:
            return "finished";
        default:
            return "unknown";
    }
}

const std::string& ToolWorker::invocationRecordId() const
{
    return invocationRecordId_;
}

void ToolWorker::requestCancellation()
{
    // Cancellation is requested, not asserted: the request reaches the
    // deferred capability's own execution through the cancellation it
    // supplied through defer(); that execution reports what actually
    // happened.
    cancellationRequested_.store(true);

    protocol::InvocationCancellation cancellation;

    {
        std::lock_guard<std::mutex> lock(settlementMutex_);
        cancellation = deferredCancellation_;
    }

    if (cancellation)
        cancellation();
}

bool ToolWorker::settled() const
{
    std::lock_guard<std::mutex> lock(settlementMutex_);
    return settled_;
}

const std::string& ToolWorker::resultStatus() const
{
    // The settled values are written once under the settlement mutex before
    // the settlement becomes visible and are never rewritten, so the
    // returned reference stays valid for the instance's lifetime.
    std::lock_guard<std::mutex> lock(settlementMutex_);
    return resultStatus_;
}

const std::string& ToolWorker::resultContent() const
{
    std::lock_guard<std::mutex> lock(settlementMutex_);
    return resultContent_;
}

void ToolWorker::emit(std::string_view, std::string_view, protocol::StreamPhase,
                      const protocol::Value&)
{
    // The worker is not a stream producer for presentation; its result is
    // published through the existing persistence boundary.
}

bool ToolWorker::defer(std::string_view correlationId,
                       const protocol::InvocationCancellation& cancellation)
{
    if (correlationId.empty())
        return false;

    // The capability claims this worker's correlation identity for deferred
    // settlement, optionally with a cancellation request that reaches the
    // capability's own execution. The request is retained here so a
    // cancellation requested afterwards propagates through it.
    std::lock_guard<std::mutex> lock(settlementMutex_);

    deferredCancellation_ = cancellation;

    if (cancellationRequested_.load() && cancellation)
        cancellation();

    return true;
}

void ToolWorker::settle(std::string_view correlationId, const protocol::InvocationOutcome& outcome)
{
    // The settlement arrives from the capability's own execution context. It
    // establishes nothing about the outcome; the worker reports what actually
    // happened.
    if (std::string(correlationId) != "tool-worker-" + invocationRecordId_)
        return;

    std::lock_guard<std::mutex> lock(settlementMutex_);

    settled_ = true;
    settledOutcome_ = outcome;

    resultStatus_ = outcome.succeeded ? "succeeded" : "failed";
    resultContent_ = outcome.succeeded ? outcome.result.serialize() : outcome.error.describe();
    presentation_ = outcome.presentation;
}

std::chrono::milliseconds ToolWorker::executionWait() const
{
    return std::chrono::milliseconds(10);
}

void ToolWorker::execute()
{
    switch (state)
    {
        case worker::INITIALISE:
        {
            if (registry_ == nullptr)
            {
                resultStatus_ = "unrecognized";
                resultContent_ = "the capability registry is unavailable";
                state = worker::PUBLISH_RESULT;
                break;
            }

            bool local = false;
            protocol::ProtocolError error;

            if (!registry_->hasOperationForSession(operation_, sessionId_, local, error))
            {
                resultStatus_ = "unrecognized";
                resultContent_ = "the operation was not available for this session's project: " + error.describe();
                state = worker::PUBLISH_RESULT;
                break;
            }

            // The repetition admission boundary is consulted before execution
            // when a guard is established; otherwise the invocation proceeds
            // exactly as before.
            state = (repetitionGuard_ != nullptr && store_ != nullptr)
                ? worker::ADMIT : worker::EXECUTE;
        }

        break;

        case worker::ADMIT:
        {
            // Cancellation and operator control stay responsive: a requested
            // cancellation ends the deferral at once, and the invocation then
            // proceeds through the ordinary execution path, which carries the
            // cancellation truthfully.
            if (cancellationRequested_.load())
            {
                admissionDegraded_ = true;
                state = worker::EXECUTE;
                break;
            }

            const auto now = std::chrono::steady_clock::now();

            // The bounded, paced deferral: an attempt stands until its retry
            // interval elapses. Admission evaluation is never busy-retried and
            // never silently abandoned under load.
            if (admissionAttemptCount_ > 0 && now < admissionRetryAt_)
                return;

            if (!admissionSubmission_.submitted())
            {
                admissionOwner_ = "tool-admit-" + invocationRecordId_ + "-" +
                                  std::to_string(++admissionSubmitCount_);

                admissionSubmission_ = repetitionGuard_->observe(*store_, sessionId_,
                                                               admissionOwner_);

                if (!admissionSubmission_.submitted())
                {
                    ++admissionAttemptCount_;

                    if (admissionAttemptCount_ >= admissionMaximumAttempts)
                    {
                        // The bounded deferral is exhausted: the invocation
                        // proceeds, and its result metadata reports truthfully
                        // that the admission boundary was not evaluated. The
                        // absence is reported by its absence, never silent.
                        admissionDegraded_ = true;
                        state = worker::EXECUTE;
                    }
                    else
                    {
                        admissionRetryAt_ = now + admissionRetryInterval;
                    }

                    break;
                }
            }

            database::CompletedOperation record;

            if (!store_->scope()->takeCompletedFor(admissionOwner_, record))
                return;

            const bool observed = record.status == database::OperationStatus::Succeeded &&
                                 admissionSubmission_.outcome != nullptr &&
                                 admissionSubmission_.outcome->succeeded;

            // The observed outcome is held before the submission is consumed.
            const std::shared_ptr<session::RecentExecutionsOutcome> outcome =
                admissionSubmission_.outcome;

            // The submission is consumed here whatever the observation reported.
            admissionSubmission_ = session::Submitted<session::RecentExecutionsOutcome>{};

            if (!observed)
            {
                // A retrieval that failed is not silently accommodated: the
                // bounded, paced deferral retries it, and once its attempts
                // are exhausted the invocation proceeds with the truthful
                // result-metadata report that admission was not evaluated.
                ++admissionAttemptCount_;

                if (admissionAttemptCount_ >= admissionMaximumAttempts)
                {
                    admissionDegraded_ = true;
                    state = worker::EXECUTE;
                    break;
                }

                admissionRetryAt_ = now + admissionRetryInterval;
                return;
            }
            // The authoritative retrieval refreshes the guard's reported
            // per-session lookback setting.
            repetitionGuard_->rememberLookback(sessionId_, outcome->lookback,
                                              outcome->lookbackPersisted);

            const RepetitionDecision decision = repetitionGuard_->decide(
                operation_, arguments_, outcome->executions);

            if (decision.intercepted)
            {
                // The occurrence is published for the Mission Commander before
                // the refusal is committed; the intervention proceeds regardless
                // of Auto-continue and of the commander's availability.
                const commander::InterventionLevel interventionLevel =
                    repetitionGuard_->publishIntervention(sessionId_, invocationRecordId_,
                                                           operation_, decision);
                repetitionInterventionLevel_ = interventionLevel;

                repetitionIntercepted_ = true;

                std::lock_guard<std::mutex> lock(settlementMutex_);

                // The redundant invocation was never executed. Its correlated
                // result records the truthful refusal status only: no repetition
                // warning is injected into its content. The corrective direction
                // is the Mission Commander's supervisor instruction, delivered
                // through the existing instruction path at the next eligible
                // inference boundary — never embedded in a tool result.
                resultStatus_ = "refused";
                resultContent_ = repetitionRefusalContent;
                if (interventionLevel == commander::InterventionLevel::Corrective)
                    presentation_ = commander::repetitionCorrectivePresentation;

                state = worker::PUBLISH_RESULT;
                break;
            }

            // HOTFIX — Fragmented File Read Detection: the read-fragmentation
            // detection is advisory. The invocation still executes and commits
            // its real result; only the detection occurrence is published for
            // the Mission Commander, which establishes the corrective supervisor
            // instruction through the existing instruction path. No read is
            // discarded, refused, expanded or gated, and no minimum read size is
            // imposed. The detection proceeds regardless of the commander's
            // availability.
            const workers::ReadFragmentationDecision fragmentation =
                repetitionGuard_->decideReadFragmentation(
                    operation_, arguments_, outcome->executions,
                    repetitionGuard_->readFragmentationPolicy());

            if (fragmentation.detected)
                repetitionGuard_->publishReadFragmentation(sessionId_, invocationRecordId_,
                                                            operation_, fragmentation);

            state = worker::EXECUTE;
        }

        break;

        case worker::EXECUTE:
        {
            protocol::InvocationRequest request;

            request.operation = operation_;
            request.arguments = arguments_;
            request.correlationId = "tool-worker-" + invocationRecordId_;
            // The session this worker executes for. Capabilities that resolve a
            // workspace use it through the project association (Mission 11.7, §5).
            request.sessionId = sessionId_;
            request.receiver = receiver_;
            request.emitter = this;

            protocol::InvocationOutcome outcome;
            protocol::ProtocolError error;

            if (!registry_->invoke(request, outcome, error))
            {
                resultStatus_ = "refused";
                resultContent_ = "capability invocation was refused: " + error.describe();
                // A refusal that states nothing was executed commits no
                // execution record: the refusal itself is the truthful record
                // of the attempted invocation.
                if (!error.executed)
                    refusedBeforeExecution_ = true;
                state = worker::PUBLISH_RESULT;
                break;
            }

            // Mission 11.8 execution provenance: established by the registry at
            // dispatch — the participant that actually executed and the project it
            // acted against. A deferred settlement later reports what happened;
            // the provenance is this dispatch's established fact.

            executionOrigin_ = outcome.executionOrigin;
            executionProject_ = outcome.executionProject;

            if (outcome.deferred)
            {
                state = worker::AWAIT_SETTLEMENT;
                break;
            }

            std::lock_guard<std::mutex> lock(settlementMutex_);

            settled_ = true;
            settledOutcome_ = outcome;
            resultStatus_ = outcome.succeeded ? "succeeded" : "failed";
            resultContent_ = outcome.succeeded ? outcome.result.serialize()
                                              : outcome.error.describe();
    presentation_ = outcome.presentation;

            state = worker::PUBLISH_RESULT;
        }

        break;

        case worker::AWAIT_SETTLEMENT:
        {
            // No own work: the settlement arrives from the capability's own
            // execution context. The worker returns promptly while waiting.
            if (settled())
                state = worker::PUBLISH_RESULT;
        }

        break;

        case worker::PUBLISH_RESULT:
        {
            publishStep();
        }

        break;

        case system::SHUTDOWN:
        {
            requestCancellation();
            state = system::FINISHED;
        }

        break;

        case system::ERROR:
        {
            requestCancellation();
            state = system::FINISHED;
        }

        break;

        default:
        {
            state = system::ERROR;
        }

        break;
    }
}

void ToolWorker::publishStep()
{
    if (store_ == nullptr)
    {
        // No persistence boundary: the result stays missing and is reported by
        // its absence, never invented.
        state = system::FINISHED;
        return;
    }

    switch (publishStep_)
    {
        case PublishStep::Result:
        {
            if (!resultSubmission_.submitted())
            {
                resultOwner_ = "tool-worker-result-" + invocationRecordId_;

                std::string status;
                std::string content;

                {
                    std::lock_guard<std::mutex> lock(settlementMutex_);
                    status = resultStatus_;
                    content = resultContent_;
                }

                // Mission 11.8: the execution origin is recorded through the
                // existing result metadata, so the operator can establish whether
                // the operation ran natively or through a particular connected
                // participant. Absence stays absence.
                protocol::Value metadata = protocol::Value::object();

                if (!executionOrigin_.empty())
                    metadata.setMember("executionOrigin", protocol::Value::text(executionOrigin_));

                if (!executionProject_.empty())
                    metadata.setMember("executionProject", protocol::Value::text(executionProject_));

                // The capability's concise model-facing presentation, supplied
                // through the universal contract. It travels with the result
                // record so the inference delivery boundary honours it and a
                // rebuilt context preserves it. Absence stays absence: a
                // capability that supplies none keeps the compatible fallback.
                if (!presentation_.empty())
                    metadata.setMember("presentation",
                                       protocol::Value::text(presentation_));

                // The truthful refusal marker: the repetition intervention
                // refused this invocation before execution. The corrective
                // direction is not this result's content: it is the Mission
                // Commander's supervisor instruction, delivered separately.
                // This marker records the intervention fact only.
                if (repetitionIntercepted_)
                    metadata.setMember("intervention",
                                       protocol::Value::text("tool-repetition-refused"));
                if (repetitionIntercepted_ &&
                    repetitionInterventionLevel_ != commander::InterventionLevel::None)
                    metadata.setMember("interventionLevel",
                                       protocol::Value::integer(
                                           static_cast<std::int64_t>(repetitionInterventionLevel_)));

                // The admission-integrity report: the repetition admission
                // boundary could not be evaluated for this invocation under
                // load. The fact is truthful and additive; it never changes
                // the result's own status or content.
                if (admissionDegraded_)
                    metadata.setMember("repetitionAdmission",
                                       protocol::Value::text("unobserved"));

                resultSubmission_ = store_->recordToolResult(sessionId_, invocationRecordId_,
                                                              status, content, metadata.serialize(),
                                                              resultOwner_);

                if (!resultSubmission_.submitted())
                {
                    state = system::FINISHED;
                    return;
                }
            }

            database::CompletedOperation record;

            if (!store_->scope()->takeCompletedFor(resultOwner_, record))
                return;

            if (record.status != database::OperationStatus::Succeeded ||
                resultSubmission_.outcome == nullptr || !resultSubmission_.outcome->succeeded)
            {
                // The commitment failure is truthful: the result stays missing.
                state = system::FINISHED;
                return;
            }

            // An intercepted invocation was never executed: no execution
            // record is committed for it. The corrective result stands as the
            // truthful correlated record and the worker finishes.
            publishStep_ = (repetitionIntercepted_ || refusedBeforeExecution_)
                ? PublishStep::Done : PublishStep::Execution;
        }

        break;

        case PublishStep::Execution:
        {
            if (!executionSubmission_.submitted())
            {
                executionOwner_ = "tool-worker-exec-" + invocationRecordId_;

                const std::string fingerprint = operation_ + ":" + arguments_.serialize();

                std::string status;
                std::string content;

                {
                    std::lock_guard<std::mutex> lock(settlementMutex_);
                    status = resultStatus_;
                    content = resultContent_;
                }

                executionSubmission_ = store_->recordExecution(sessionId_, operation_,
                                                                invocationRecordId_, fingerprint,
                                                                status + ":" + content,
                                                                status, executionOwner_);

                if (!executionSubmission_.submitted())
                {
                    state = system::FINISHED;
                    return;
                }
            }

            database::CompletedOperation record;

            if (!store_->scope()->takeCompletedFor(executionOwner_, record))
                return;

            if (record.status != database::OperationStatus::Succeeded ||
                executionSubmission_.outcome == nullptr || !executionSubmission_.outcome->succeeded)
            {
                state = system::FINISHED;
                return;
            }

            state = system::FINISHED;
        }

        break;

        default:
        {
            state = system::FINISHED;
        }

        break;
    }
}

// ---------------------------------------------------------------------------
// BashSessionWorker
// ---------------------------------------------------------------------------

// The wall-clock time in epoch milliseconds, when one execution started.
// Elapsed measurement uses the monotonic clock the dispatch owns; this is only
// the durable wall-clock stamp an outstanding invocation carries across a
// restart.
std::int64_t epochMillisNow()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>
        (std::chrono::system_clock::now().time_since_epoch()).count();
}

BashSessionWorker::BashSessionWorker(std::string sessionId,
                      std::shared_ptr<session::SessionStore> store,
                      std::string workingDirectory,
                      std::chrono::milliseconds pollInterval,
                      const ::alice::engine::execution::ShellSessionSettings&
                          shellSettings,
                      session::NowTracker* nowTracker,
                      std::size_t maximumQueueDepth,
                      const BashPresentationSettings& presentationSettings)
    : sessionId_(std::move(sessionId)),
      store_(std::move(store)),
      pollInterval_(pollInterval),
      nowTracker_(nowTracker),
      maximumQueueDepth_(maximumQueueDepth),
      // The independently configurable model-facing presentation bound: a delivery
      // budget only, never a retention bound.
      presentationSettings_(presentationSettings),
      // The session's one genuine persistent shell process. This worker keeps
      // its own lifecycle and settlement; the shell, its dispatches, its
      // independently captured streams, its deadline, its cancellation and its
      // reaping belong to the persistent shell session.
      shell_(shellSettings, workingDirectory)
{
    state = bash::WAIT;
}

BashSessionWorker::~BashSessionWorker() = default;

std::string BashSessionWorker::implementationName() const
{
    return "native-bash-session-worker";
}

std::string BashSessionWorker::describeState(StateValue value) const
{
    switch (value)
    {
        case system::INITIALIZING:
            return "initializing";
        case bash::WAIT:
            return "wait: awaiting the next command delivered to this session";
        case bash::EXECUTE:
            return "execute: admitting the delivered command into the persistent shell";
        case bash::RUNNING:
            return "running: progressing one bounded increment of the dispatch";
        case bash::SHUTDOWN:
            return "shutdown: settling the session and its queued commands";
        case system::SHUTDOWN:
            return "shutdown";
        case system::ERROR:
            return "error";
        case system::FINISHED:
            return "finished";
        default:
            return "unknown";
    }
}

bool BashSessionWorker::submitWork(const BashWorkItem& item)
{
    if (shutdownRequested_.load())
        return false;

    // An instance that has finished holds no execution thread left: work queued
    // into it could never be progressed and could never settle, so it is refused
    // truthfully rather than admitted into an instance that is already gone.
    if (isFinished())
        return false;

    {
        std::lock_guard<std::mutex> lock(workMutex_);

        // The queue bound is an explicit resource boundary: a command beyond
        // it is refused explicitly by the caller rather than accommodated,
        // and the bound is never silently exceeded.
        if (workQueue_.size() >= maximumQueueDepth_)
            return false;

        workQueue_.push_back(item);
    }

    return true;
}

void BashSessionWorker::requestShutdown()
{
    shutdownRequested_.store(true);
}

bool BashSessionWorker::shutdownRequested() const
{
    return shutdownRequested_.load();
}

std::size_t BashSessionWorker::commandsExecuted() const
{
    return commandsExecuted_.load(std::memory_order_relaxed);
}

std::size_t BashSessionWorker::queueDepth() const
{
    std::lock_guard<std::mutex> lock(workMutex_);

    return workQueue_.size();
}

std::vector<std::string> BashSessionWorker::queuedInvocations() const
{
    std::lock_guard<std::mutex> lock(workMutex_);

    std::vector<std::string> identities;

    for (const BashWorkItem& item : workQueue_)
        identities.push_back(item.invocationRecordId);

    return identities;
}

std::string BashSessionWorker::workingDirectory() const
{
    return shell_.workingDirectory();
}

int BashSessionWorker::shellProcessId() const
{
    return shell_.shellProcessId();
}

int BashSessionWorker::shellProcessGroup() const
{
    return shell_.shellProcessGroup();
}

bool BashSessionWorker::cancelExecution(const std::string& invocationRecordId,
                                         std::string& report)
{
    report.clear();

    if (shutdownRequested_.load())
    {
        report = "the bash session is closing; no execution can be terminated";
        return false;
    }

    // The active dispatch: the request reaches the command's descendants;
    // the shell survives wherever the command ends. It requests termination;
    // it does not assert it, and the shell's own completion is reported
    // through its control channel.
    if (shell_.dispatchInFlight())
    {
        std::string running;

        {
            std::lock_guard<std::mutex> lock(executionMutex_);
            running = runningInvocationId_;
        }

        if (running == invocationRecordId)
        {
            shell_.requestCancellation();

            report = "termination requested for the execution of " + running;
            return true;
        }
    }

    // A command still queued is settled truthfully before it executes: its
    // deferred identity receives a cancelled settlement, so the command is
    // never later executed against a settlement that already committed and
    // its real output is never lost to a duplicate-record refusal.
    {
        std::lock_guard<std::mutex> lock(workMutex_);

        for (std::size_t index = 0; index < workQueue_.size(); ++index)
        {
            if (workQueue_[index].invocationRecordId != invocationRecordId)
                continue;

            BashWorkItem item = std::move(workQueue_[index]);
            workQueue_.erase(workQueue_.begin() + static_cast<std::ptrdiff_t>(index));

            protocol::InvocationOutcome outcome;
            outcome.succeeded = false;
            outcome.error.failure = protocol::ProtocolFailure::Cancelled;
            outcome.error.message = "the command was cancelled before it executed";
            outcome.error.executed = false;
            outcome.error.retryable = false;

            if (item.emitter != nullptr && !item.correlationId.empty())
                item.emitter->settle(item.correlationId, outcome);

            report = "the queued command for that invocation was settled"
                     " as cancelled before execution";
            return true;
        }
    }

    report = "no command of this session is executing for that invocation";
    return false;
}

bool BashSessionWorker::runningExecution(std::string& invocationRecordId,
                                          std::int64_t& startedAtMillis,
                                          std::int64_t& elapsedMillis) const
{
    invocationRecordId.clear();
    startedAtMillis = 0;
    elapsedMillis = 0;

    if (!shell_.dispatchInFlight())
        return false;

    std::lock_guard<std::mutex> lock(executionMutex_);

    invocationRecordId = runningInvocationId_;
    startedAtMillis = executionStartedAtMillis_.load();
    elapsedMillis = shell_.dispatchElapsedMillis();

    return !invocationRecordId.empty();
}

std::chrono::milliseconds BashSessionWorker::executionWait() const
{
    // The WAIT state is non-blocking: an empty queue is a stay, and the
    // interval between opportunities stays short.
    return pollInterval_;
}

void BashSessionWorker::settleCurrent(const protocol::InvocationOutcome& outcome)
{
    // The command settles into the deferred invocation that produced it.
    // The publication of its result and its execution evidence belongs to
    // that invocation's worker, through the existing non-blocking persistence
    // path; this worker commits nothing itself.
    if (currentWork_.emitter != nullptr && !currentWork_.correlationId.empty())
        currentWork_.emitter->settle(currentWork_.correlationId, outcome);

    currentWork_ = BashWorkItem();
}

void BashSessionWorker::settleQueued(const std::string& reason, bool executed)
{
    // Every queued command is settled truthfully through its own deferred
    // identity: nothing is orphaned silently and no invented settlement is
    // committed for a command that never ran.
    std::vector<BashWorkItem> queued;

    {
        std::lock_guard<std::mutex> lock(workMutex_);
        queued = std::move(workQueue_);
        workQueue_.clear();
    }

    for (const BashWorkItem& item : queued)
    {
        protocol::InvocationOutcome outcome;
        outcome.succeeded = false;
        outcome.error.failure = protocol::ProtocolFailure::Internal;
        outcome.error.message = reason;
        outcome.error.executed = executed;
        outcome.error.retryable = false;

        if (item.emitter != nullptr && !item.correlationId.empty())
            item.emitter->settle(item.correlationId, outcome);
    }
}
// One bounded, model-facing preview of one retained stream. The preview is a
// delivery bound only: it never removes durable retained content, and the omitted
// remainder is reported by its byte count so the model can decide whether further
// inspection is necessary. A cut never falls inside a multibyte character.
std::string boundedStreamPreview(const std::string& data, std::size_t boundBytes,
                                 std::size_t& presentedBytes)
{
    presentedBytes = 0;

    if (data.empty())
        return std::string();

    const std::size_t requested = boundBytes < data.size() ? boundBytes : data.size();

    std::string preview = data.substr(0, ::alice::engine::text::truncateAtCharacterBoundary(
        std::string_view(data), requested));

    presentedBytes = preview.size();

    return preview;
}

// The concise model-facing presentation of one settled command execution, supplied
// through the universal result presentation channel. Mission 12: the actionable
// facts the model needs — the execution identity, the disposition, the actual exit
// status where it was established, the execution timing, concise stdout and stderr
// previews, the produced/retained/presented/discarded byte counts, the explicit
// indication of omitted output, and the applicable retained-stream retrieval and
// search capabilities. The authoritative structured result is never altered by it,
// and the presentation is bounded independently of durable retention: increasing
// retention never increases what is presented here.
std::string presentCommandOutcome(const ::alice::engine::execution::DispatchOutcome& outcome,
                                 const std::string& executionId,
                                 const std::string& nativePreferenceGuidance,
                                 const BashPresentationSettings& bounds,
                                 std::int64_t elapsedMillis)
{
    std::string presentation = "Command execution completed (disposition: exited).";

    if (outcome.exitStatusKnown)
        presentation += " Actual exit status: " + std::to_string(outcome.exitStatus) + ".";
    else
        presentation += " No exit status was reported; none was earned for it.";

    if (!executionId.empty())
        presentation += "\nExecution identity: " + executionId;

    if (elapsedMillis >= 0)
        presentation += "\nElapsed: " + std::to_string(elapsedMillis) + " ms";

    std::size_t stdoutPresented = 0;
    std::size_t stderrPresented = 0;

    const std::string stdoutPreview =
        boundedStreamPreview(outcome.stdoutData, bounds.stdoutBytes, stdoutPresented);

    const std::string stderrPreview =
        boundedStreamPreview(outcome.stderrData, bounds.stderrBytes, stderrPresented);

    // Produced, retained, presented and discarded are each an observed fact.
    presentation += "\nstdout: " + std::to_string(outcome.stdoutBytesRead)
                  + " bytes produced, " + std::to_string(outcome.stdoutData.size())
                  + " retained, " + std::to_string(stdoutPresented)
                  + " presented, " + std::to_string(outcome.stdoutDiscarded)
                  + " discarded.";

    presentation += "\nstderr: " + std::to_string(outcome.stderrBytesRead)
                  + " bytes produced, " + std::to_string(outcome.stderrData.size())
                  + " retained, " + std::to_string(stderrPresented)
                  + " presented, " + std::to_string(outcome.stderrDiscarded)
                  + " discarded.";

    if (!stdoutPreview.empty())
    {
        presentation += "\nstdout preview:";
        presentation += "\n";
        presentation += stdoutPreview;
    }

    // stderr stays accessible, including when the command exited unsuccessfully.
    if (!stderrPreview.empty())
    {
        presentation += "\nstderr preview:";
        presentation += "\n";
        presentation += stderrPreview;
    }

    // Omission is stated explicitly and truthfully. Preview omission is not
    // durable deletion, and discarded bytes are not retained and are never
    // claimed as retrievable.
    if (stdoutPresented < outcome.stdoutData.size())
        presentation += "\nstdout omitted: "
                      + std::to_string(outcome.stdoutData.size() - stdoutPresented)
                      + " retained bytes were not presented.";

    if (stderrPresented < outcome.stderrData.size())
        presentation += "\nstderr omitted: "
                      + std::to_string(outcome.stderrData.size() - stderrPresented)
                      + " retained bytes were not presented.";

    if (outcome.stdoutBounded || outcome.stderrBounded)
        presentation += "\nThe durable retention bound was reached on at least one stream;"
                        " discarded bytes are not retained and are not retrievable.";

    if (!executionId.empty())
    {
        presentation += "\nRetained output retrieval: bash.execution.output.read with"
                        " executionId=" + executionId + " and stream=stdout or stderr.";
        presentation += "\nRetained output search: bash.execution.output.grep with"
                        " executionId=" + executionId + ", stream=stdout or stderr, and"
                        " exactly one of regex or literal.";
    }

    // The Advisory disposition's corrective native-capability guidance accompanies
    // the real output. The command was executed as requested; nothing was
    // translated or substituted, and the guidance never alters the structured result.
    if (!nativePreferenceGuidance.empty())
        presentation += "\n" + nativePreferenceGuidance;

    return presentation;
}

// The concise model-facing presentation of one unsettled command execution
// condition: the distinct classification and its diagnostic, delivered through
// the universal presentation channel so the model receives actionable
// information rather than only an internal failure code.
std::string presentCommandFailure(const std::string& message, bool executed)
{
    std::string presentation = "Command execution condition: " + message;

    presentation += executed ? "\nThe command was executed; no output is claimed beyond it."
                             : "\nThe command was never executed.";

    return presentation;
}

void BashSessionWorker::execute()
{
    switch (state)
    {
        case bash::WAIT:
        {
            if (shutdownRequested_.load())
            {
                state = bash::SHUTDOWN;
                break;
            }

            BashWorkItem item;

            {
                std::lock_guard<std::mutex> lock(workMutex_);

                // The wait is non-blocking: an empty queue is a stay, and the
                // instance's own bounded interval paces its opportunities.
                if (workQueue_.empty())
                    break;

                item = std::move(workQueue_.front());
                workQueue_.erase(workQueue_.begin());
            }

            currentWork_ = std::move(item);
            state = bash::EXECUTE;
        }

        break;

        case bash::EXECUTE:
        {
            // The session's one genuine persistent shell process is started
            // once, on the first command: shell state, the working directory
            // and the environment survive between invocations.
            if (!shellStarted_)
            {
                std::string failureMessage;

                if (!shell_.startShell(failureMessage))
                {
                    protocol::InvocationOutcome outcome;

                    outcome.succeeded = false;
                    outcome.error.failure = protocol::ProtocolFailure::Internal;
                    outcome.error.message =
                        "the persistent shell could not be started: " + failureMessage;
                    outcome.error.executed = false;
                    outcome.error.retryable = false;

                    settleCurrent(outcome);

                    state = bash::SHUTDOWN;
                    break;
                }

                shellStarted_ = true;
            }

            // The deadline this command's execution is given, taken from the
            // one authoritative deadline policy for its operation address.
            shell_.setDispatchDeadline(currentWork_.deadline);

            std::string failureMessage;

            if (!shell_.dispatch(currentWork_.command, currentWork_.cwdOverride,
                                 failureMessage))
            {
                protocol::InvocationOutcome outcome;

                outcome.succeeded = false;
                outcome.error.failure = protocol::ProtocolFailure::Internal;
                outcome.error.message =
                    "the command could not be dispatched: " + failureMessage;
                outcome.error.executed = false;
                outcome.error.retryable = false;

                settleCurrent(outcome);

                // A shell that is gone ends the session: every queued command
                // is settled truthfully and nothing is orphaned silently.
                state = shell_.shellAlive() ? bash::WAIT : bash::SHUTDOWN;

                break;
            }

            commandsExecuted_.fetch_add(1, std::memory_order_relaxed);

            // The execution this instance currently runs, so an operator can
            // cancel it and the deadline monitor can age it.
            {
                std::lock_guard<std::mutex> lock(executionMutex_);
                runningInvocationId_ = currentWork_.invocationRecordId;
                executionStartedAtMillis_.store(epochMillisNow());
            }

            publishedStdoutBytes_ = 0;
            publishedStderrBytes_ = 0;

            state = bash::RUNNING;
        }

        break;

        case bash::RUNNING:
        {
            // One bounded, non-blocking pumping opportunity of the persistent
            // shell: it reads the control channel and both output streams,
            // applies a cancellation request and enforces the dispatch
            // deadline. No blocking work occupies the processing context.
            shell_.pump();

            // A requested session close ends the running dispatch truthfully:
            // its deferred identity receives a cancelled settlement and the
            // shell is ended, so no obligation dangles and nothing is orphaned
            // silently. The dispatch's settlement is committed exactly once.
            if (shutdownRequested_.load() && shell_.dispatchInFlight())
            {
                protocol::InvocationOutcome outcome;
                outcome.succeeded = false;
                outcome.error.failure = protocol::ProtocolFailure::Cancelled;
                outcome.error.message = "the session ended while the command was executing";
                outcome.error.executed = true;
                outcome.error.retryable = false;

                settleCurrent(outcome);

                shell_.terminate();

                state = bash::SHUTDOWN;
                break;
            }

            // Live output publication through NOW: bounded increments of what
            // the dispatch has actually produced, published non-blocking. The
            // settled record is unaffected by live consumers.
            if (nowTracker_ != nullptr)
            {
                const ::alice::engine::execution::DispatchOutcome outcome =
                    shell_.outcome();

                std::string running;

                {
                    std::lock_guard<std::mutex> lock(executionMutex_);
                    running = runningInvocationId_;
                }

                if (outcome.stdoutData.size() > publishedStdoutBytes_)
                {
                    nowTracker_->commandOutput(sessionId_, running, "stdout",
                                              outcome.stdoutData.substr(publishedStdoutBytes_));

                    publishedStdoutBytes_ = outcome.stdoutData.size();
                }

                if (outcome.stderrData.size() > publishedStderrBytes_)
                {
                    nowTracker_->commandOutput(sessionId_, running, "stderr",
                                              outcome.stderrData.substr(publishedStderrBytes_));

                    publishedStderrBytes_ = outcome.stderrData.size();
                }
            }

            if (!shell_.settled())
                break;

            // The dispatch settled through its verified reuse boundary. The
            // outcome is composed from the shell's observed facts, never
            // invented: a cancellation, a timeout and a loss claim no exit
            // status, because none was earned for them.
            const ::alice::engine::execution::DispatchOutcome outcome =
                shell_.outcome();

            protocol::InvocationOutcome settledOutcome;

            switch (outcome.disposition)
            {
                case ::alice::engine::execution::DispatchDisposition::Exited:
                {
                    // The command completed and the shell reported its disposition.
                    // The capability executed the requested command: a nonzero
                    // process exit is the command's own outcome, never a failure of
                    // the capability to execute it. The execution identity, the
                    // actual exit status, the separately captured stdout and stderr,
                    // the retention metadata and the truncation information are
                    // preserved regardless of the process exit code.
                    settledOutcome.succeeded = true;
                    settledOutcome.resultType = "bash_run";

                    protocol::Value result = protocol::Value::object();

                    if (outcome.exitStatusKnown)
                        result.setMember("exitStatus",
                                         protocol::Value::integer(outcome.exitStatus));
                    else
                        result.setMember("exitStatusKnown", protocol::Value::boolean(false));

                    result.setMember("output", protocol::Value::text(outcome.stdoutData));
                    result.setMember("stderr", protocol::Value::text(outcome.stderrData));

                    // The durable retention bound is stated truthfully:
                    // output beyond it was drained, and its discarded count
                    // is reported rather than concealed.
                    result.setMember("bounded",
                                     protocol::Value::boolean(outcome.stdoutBounded
                                                              || outcome.stderrBounded));
                    result.setMember("stdoutDiscarded",
                                     protocol::Value::integer(static_cast<std::int64_t>(outcome.stdoutDiscarded)));
                    result.setMember("stderrDiscarded",
                                     protocol::Value::integer(static_cast<std::int64_t>(outcome.stderrDiscarded)));
                    result.setMember("chunks",
                                     protocol::Value::integer(static_cast<std::int64_t>(outcome.chunkCount)));

                    if (outcome.capturePartial)
                        result.setMember("capturePartial", protocol::Value::boolean(true));

                    if (!outcome.cwd.empty())
                        result.setMember("cwd", protocol::Value::text(outcome.cwd));

                    // The shell's process identity where it is alive:
                    // absence stays absence.
                    if (shell_.shellProcessId() > 0)
                        result.setMember("shellProcessId",
                                         protocol::Value::integer(shell_.shellProcessId()));

                    settledOutcome.result = std::move(result);

                    // The concise model-facing presentation through the universal
                    // channel: the actual exit status, both streams and the
                    // retained-output retrieval identity. The authoritative
                    // structured result above is never altered by it.
                    std::string running;

                    {
                        std::lock_guard<std::mutex> lock(executionMutex_);
                        running = runningInvocationId_;
                    }

                    settledOutcome.presentation =
                        presentCommandOutcome(outcome, running, currentWork_.nativePreferenceGuidance,
                                              presentationSettings_,
                                              shell_.dispatchElapsedMillis());

                    break;
                }

                case ::alice::engine::execution::DispatchDisposition::Cancelled:
                {
                    // Cancellation was requested and applied: reported
                    // distinctly, never folded into an internal condition. No
                    // exit status is claimed; none was earned.
                    settledOutcome.succeeded = false;
                    settledOutcome.error.failure = protocol::ProtocolFailure::Cancelled;
                    settledOutcome.error.message =
                        "the command execution was terminated by cancellation";
                    settledOutcome.error.executed = true;
                    settledOutcome.error.retryable = false;
                    settledOutcome.presentation =
                        presentCommandFailure(settledOutcome.error.message, true);

                    break;
                }

                case ::alice::engine::execution::DispatchDisposition::TimedOut:
                {
                    // The dispatch deadline expired: an observed execution
                    // condition, reported distinctly rather than folded into an
                    // internal failure. No exit status is claimed; none was earned.
                    settledOutcome.succeeded = false;
                    settledOutcome.error.failure = protocol::ProtocolFailure::TimedOut;
                    settledOutcome.error.message =
                        "the command execution exceeded its deadline";
                    settledOutcome.error.executed = true;
                    settledOutcome.error.retryable = false;
                    settledOutcome.presentation =
                        presentCommandFailure(settledOutcome.error.message, true);

                    break;
                }

                case ::alice::engine::execution::DispatchDisposition::LaunchFailure:
                {
                    // The shell could not be started for this dispatch: a launch
                    // failure, reported distinctly. Nothing was executed and no
                    // exit status is claimed.
                    settledOutcome.succeeded = false;
                    settledOutcome.error.failure = protocol::ProtocolFailure::LaunchFailure;
                    settledOutcome.error.message = outcome.failure.empty()
                        ? "the command could not be dispatched: the persistent shell could not be started"
                        : "the command could not be dispatched: " + outcome.failure;
                    settledOutcome.error.executed = false;
                    settledOutcome.error.retryable = false;
                    settledOutcome.presentation =
                        presentCommandFailure(settledOutcome.error.message, false);

                    break;
                }

                case ::alice::engine::execution::DispatchDisposition::Lost:
                {
                    // The shell died or its control channel was lost. The dispatch
                    // happened; the outcome is genuinely unknown and is reported as
                    // such — never claimed beyond the dispatch and never folded
                    // into a fabricated settlement.
                    settledOutcome.succeeded = false;
                    settledOutcome.error.failure = protocol::ProtocolFailure::Internal;
                    settledOutcome.error.message = outcome.failure.empty()
                        ? "the command execution was lost"
                        : "the command execution was lost: " + outcome.failure;
                    settledOutcome.error.executed = true;
                    settledOutcome.error.retryable = false;
                    settledOutcome.presentation =
                        presentCommandFailure(settledOutcome.error.message, true);

                    break;
                }

                case ::alice::engine::execution::DispatchDisposition::None:
                default:
                {
                    // Genuinely unknown execution outcome: no disposition was
                    // established, so nothing is claimed and nothing is invented.
                    settledOutcome.succeeded = false;
                    settledOutcome.error.failure = protocol::ProtocolFailure::Internal;
                    settledOutcome.error.message =
                        "the command execution ended without a settled outcome";
                    settledOutcome.error.executed = false;
                    settledOutcome.error.retryable = false;
                    settledOutcome.presentation =
                        presentCommandFailure(settledOutcome.error.message, false);

                    break;
                }
            }

            {
                std::lock_guard<std::mutex> lock(executionMutex_);
                runningInvocationId_.clear();
                executionStartedAtMillis_.store(0);
            }

            settleCurrent(settledOutcome);

            // A session whose persistent shell has ended ends here: no command
            // can be dispatched into a shell that is gone, so the session
            // settles its queue truthfully rather than staying in a state where
            // every next command is refused and the instance finishes anyway.
            state = shutdownRequested_.load() || !shell_.shellAlive()
                        ? bash::SHUTDOWN
                        : bash::WAIT;
        }

        break;

        case bash::SHUTDOWN:
        {
            // The running dispatch is settled truthfully: its deferred identity
            // receives a cancelled settlement, so no obligation dangles and no
            // fabricated settlement is committed for it.
            if (shell_.dispatchInFlight())
            {
                protocol::InvocationOutcome outcome;
                outcome.succeeded = false;
                outcome.error.failure = protocol::ProtocolFailure::Cancelled;
                outcome.error.message = "the session ended while the command was executing";
                outcome.error.executed = true;
                outcome.error.retryable = false;
                settleCurrent(outcome);
            }

            // Every queued command is settled truthfully through its own
            // deferred identity: nothing is orphaned silently.
            settleQueued("the session ended before the command executed", false);

            // Cleanup still receives its opportunities: the shell is ended and
            // reaped, so no command or descendant outlives its session.
            if (shellStarted_)
                shell_.terminate();

            state = system::FINISHED;
        }

        break;

        case system::SHUTDOWN:
        {
            // The running dispatch is settled truthfully: its deferred identity
            // receives a cancelled settlement, so no obligation dangles and no
            // fabricated settlement is committed for it.
            if (shell_.dispatchInFlight())
            {
                protocol::InvocationOutcome outcome;
                outcome.succeeded = false;
                outcome.error.failure = protocol::ProtocolFailure::Cancelled;
                outcome.error.message = "the session ended while the command was executing";
                outcome.error.executed = true;
                outcome.error.retryable = false;
                settleCurrent(outcome);
            }

            settleQueued("the session ended before the command executed", false);

            if (shellStarted_)
                shell_.terminate();

            state = system::FINISHED;
        }

        break;

        case system::ERROR:
        {
            // The running dispatch is settled truthfully: its deferred identity
            // receives a cancelled settlement, so no obligation dangles and no
            // fabricated settlement is committed for it.
            if (shell_.dispatchInFlight())
            {
                protocol::InvocationOutcome outcome;
                outcome.succeeded = false;
                outcome.error.failure = protocol::ProtocolFailure::Cancelled;
                outcome.error.message = "the session entered error handling while the command was executing";
                outcome.error.executed = true;
                outcome.error.retryable = false;
                settleCurrent(outcome);
            }

            settleQueued("the session entered error handling before the command executed",
                        false);

            if (shellStarted_)
                shell_.terminate();

            state = system::FINISHED;
        }

        break;

        default:
        {
            state = system::ERROR;
        }

        break;
    }
}


}