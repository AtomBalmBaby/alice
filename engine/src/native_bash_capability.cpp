//
// Native bash capability implementation (Mission 7).
// Mission 11 decomposition of native_capabilities.cpp: the managed bash
// execution lives here as its own translation unit. The genuinely shared
// primitives are declared through
// engine/include/alice/engine/native_capability_support.h; no duplicate
// definition of any primitive exists in this file.
//

#include "alice/engine/native_capabilities.h"
#include "alice/engine/native_capability_support.h"
#include "alice/engine/process_execution.h"
#include "alice/engine/text_sanitize.h"
#include "alice/engine/command_policy.h"
#include "alice/engine/json.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <poll.h>
#include <regex>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

namespace alice::engine::capabilities
{
// ---------------------------------------------------------------------------
// The native bash capability implementation (Mission 7, Stage 2).
//
// One execution authority for bash: an invocation is admitted through this
// capability into the originating session's one genuine persistent shell
// session, owned here. The command's completion and its actual exit status
// arrive through the session's independent control channel; stdout and stderr
// are captured independently from the dispatch. The verified reuse boundary is
// established before another command is admitted.
//
// Mission 7, Stage 3: the one authoritative structural command classification
// is applied before any execution is admitted. Refusals are actionable: they
// name the registered native capability and its usable arguments, state that
// nothing was executed, and never rewrite or substitute the command.
//
// Every refused attempt is recorded truthfully with executed:false. No second
// evidence database exists: execution evidence is committed through the
// existing persistence boundary by the invocation's own tool worker, and
// retrieval reads those committed records by execution identity without ever
// re-executing the command.
// ---------------------------------------------------------------------------

bool NativeBashSettings::validate(std::string& message) const
{
    if (transferChunkBytes == 0)
    {
        message = "the bash output transfer chunk must be positive";
        return false;
    }

    // Zero states unbounded durable retention explicitly: it is a legitimate
    // operator choice, never an unusable bound.

    if (outputReadPageBytes == 0)
    {
        message = "the retained-output retrieval page bound must be positive";
        return false;
    }

    if (outputSearchMatches == 0)
    {
        message = "the retained-output search match bound must be positive";
        return false;
    }

    if (maximumConcurrentSessions == 0)
    {
        message = "the concurrent bash session bound must be positive";
        return false;
    }

    if (maximumQueueDepth == 0)
    {
        message = "the bash session queue bound must be positive";
        return false;
    }

    std::string policyMessage;

    if (!deadlinePolicy.validate(policyMessage))
    {
        message = "the bash execution deadline policy is not usable: " + policyMessage;
        return false;
    }

    if (boundaryGrace.count() < 0)
    {
        message = "the reuse boundary grace must not be negative";
        return false;
    }

    if (cancelGrace.count() < 0)
    {
        message = "the cancellation grace must not be negative";
        return false;
    }

    return true;
}

NativeBashCapability::NativeBashCapability(StateMachineList& machines,
                                           NativeBashSettings settings)
    : machines_(machines), settings_(std::move(settings))
{
}

const protocol::CapabilityDeclaration& NativeBashCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;

        declaration.namespaceName = bashNamespace;
        declaration.description =
            "Managed Bash execution by the C++ engine against the machine hosting the "
            "engine. Each session holds one genuine persistent shell process: shell state, "
            "the working directory and the environment survive between invocations. stdout "
            "and stderr are captured independently and the actual exit status is reported "
            "through the session's own control channel. One command runs per invocation: "
            "command chaining, pipelines, shell redirection, sleep-based waiting, unmanaged "
            "background execution and shell wrappers are refused. Native file reading "
            "(file.read) and file searching (file.search) are the preferred mechanisms for "
            "source inspection and discovery; high-confidence shell equivalents are refused "
            "with the registered capability and its usable arguments. Nothing is silently "
            "rewritten or substituted.";
        declaration.origin = nativeHostingOrigin;

        declaration.operations.push_back(operation(
            "run",
            "Run one command in this session's persistent shell and report its separately "
            "captured stdout and stderr and its actual exit status. Shell state, the working "
            "directory and the environment are preserved between invocations. One command "
            "only per invocation: chaining, pipelines, shell redirection, sleep-based "
            "waiting, unmanaged background execution and shell wrappers are refused. Use "
            "the cwd parameter for explicit session working-directory control. Native file "
            "reading (file.read) and file searching (file.search) are the preferred "
            "mechanisms for source inspection and discovery. "
            "Example: {\"command\":\"pwd\",\"cwd\":\"docs\"}.",
            "bash_run",
            {
                parameter("command", "string", "The command to run. One command only.", true),
                parameter("cwd", "string", "Explicit session working-directory control for "
                          "this command. Absolute, or relative to the session's current "
                          "working directory. Omit to keep the session's working directory "
                          "as it stands.", false)
            },
            false));

        declaration.operations.push_back(operation(
            "sessions",
            "List the persistent bash sessions this engine holds, with their working "
            "directories, queue depths, executed command counts and liveness. A session is "
            "a container for commands, never a single aggregated evidence object.",
            "bash_sessions",
            {},
            false));

        // The session resource: one persistent bash session holding shell state,
        // its working directory and its environment.
        protocol::ResourceDeclaration sessionResource;

        sessionResource.name = "session";
        sessionResource.description =
            "One persistent bash session holding shell state, its working directory and "
            "its environment.";
        sessionResource.selectorParameter = "sessionId";

        protocol::OperationDeclaration sessionRun;

        sessionRun.name = "run";
        sessionRun.description =
            "Run one command in the selected persistent session and report its separately "
            "captured stdout and stderr and its actual exit status. One command only per "
            "invocation: chaining, pipelines, shell redirection, sleep-based waiting, "
            "unmanaged background execution and shell wrappers are refused. Use the cwd "
            "parameter for explicit session working-directory control.",
        sessionRun.resultType = "bash_session_run";
        sessionRun.parameters = {
            parameter("sessionId", "string", "The selected session's discriminator.", true),
            parameter("command", "string", "The command to run. One command only.", true),
            parameter("cwd", "string", "Explicit session working-directory control for "
                      "this command. Absolute, or relative to the session's current "
                      "working directory. Omit to keep the session's working directory "
                      "as it stands.", false)
        };
        sessionRun.receiverDependent = true;

        sessionResource.operations.push_back(std::move(sessionRun));

        protocol::OperationDeclaration sessionStatus;

        sessionStatus.name = "status";
        sessionStatus.description =
            "Report the selected persistent session's state: its current working directory, "
            "queue depth, executed command count, liveness and its currently executing "
            "command. Absence stays absence; nothing is estimated.",
        sessionStatus.resultType = "bash_session_status";
        sessionStatus.parameters = {
            parameter("sessionId", "string", "The selected session's discriminator.", true)
        };
        sessionStatus.receiverDependent = true;

        sessionResource.operations.push_back(std::move(sessionStatus));

        protocol::OperationDeclaration sessionClose;

        sessionClose.name = "close";
        sessionClose.description =
            "Close the selected persistent session: its shell is ended and every queued "
            "command is settled truthfully through its own deferred identity. Nothing is "
            "orphaned silently.",
        sessionClose.resultType = "bash_session_close";
        sessionClose.parameters = {
            parameter("sessionId", "string", "The selected session's discriminator.", true)
        };
        sessionClose.receiverDependent = true;

        sessionResource.operations.push_back(std::move(sessionClose));

        declaration.resources.push_back(std::move(sessionResource));

        // The execution resource: one command execution within a persistent
        // session, addressed by its execution identity.
        protocol::ResourceDeclaration executionResource;

        executionResource.name = "execution";
        executionResource.description =
            "One command execution within a persistent session, addressed by its execution "
            "(invocation record) identity.";
        executionResource.selectorParameter = "executionId";

        protocol::OperationDeclaration executionStatusOperation;

        executionStatusOperation.name = "status";
        executionStatusOperation.description =
            "Report the selected execution's state: running, with its elapsed time, or "
            "settled, with its committed status. It never re-executes the command.",
        executionStatusOperation.resultType = "bash_execution_status";
        executionStatusOperation.parameters = {
            parameter("executionId", "string", "The selected execution's identity.", true)
        };
        executionStatusOperation.receiverDependent = true;

        executionResource.operations.push_back(std::move(executionStatusOperation));

        protocol::OperationDeclaration executionCancelOperation;

        executionCancelOperation.name = "cancel";
        executionCancelOperation.description =
            "Cancel the selected execution: the running command's descendants are terminated, "
            "or a still-queued command is settled truthfully before it executes. It reports "
            "what actually happened; an identity that is neither executing nor queued is "
            "refused rather than reported as terminated.",
        executionCancelOperation.resultType = "bash_execution_cancel";
        executionCancelOperation.parameters = {
            parameter("executionId", "string", "The selected execution's identity.", true)
        };
        executionCancelOperation.receiverDependent = true;

        executionResource.operations.push_back(std::move(executionCancelOperation));

        protocol::OperationDeclaration outputReadOperation;

        outputReadOperation.name = "output.read";
        outputReadOperation.description =
            "Read the selected execution's captured stdout or stderr in bounded pages, "
            "with continuation by position. It never re-executes the command; a result "
            "that was never committed stays missing, and an empty page at the end is "
            "not a failure. The configured retrieval page bound is a model-facing "
            "delivery limit, separate from the durable retention bound. discardedBytes "
            "reports the bytes drained beyond retention: they are not retained and are "
            "not retrievable.";
        outputReadOperation.resultType = "bash_output_read";
        outputReadOperation.parameters = {
            parameter("executionId", "string", "The selected execution's identity.", true),
            parameter("stream", "string", "The captured stream: stdout or stderr.", false),
            parameter("offset", "integer", "The byte offset to read from. Default 0.", false),
            parameter("limit", "integer", "The maximum bytes to return in this page. "
                      "Default 5000; the configured retrieval page bound caps it and "
                      "reports when it did.", false)
        };
        outputReadOperation.receiverDependent = true;

        executionResource.operations.push_back(std::move(outputReadOperation));

        protocol::OperationDeclaration outputGrepOperation;

        outputGrepOperation.name = "output.grep";
        outputGrepOperation.description =
            "Search the selected execution's captured stdout or stderr over its whole "
            "retained stream, returning complete matching lines with line numbers and "
            "byte offsets. Exactly one of regex or literal must be supplied. matchCount "
            "is the number of matching lines this page presents; totalMatches is the "
            "truthful total over the whole retained stream, so a bounded page is never "
            "described as the total. afterLine continues a previous search. It never "
            "re-executes the command, and zero matches is a success, never a failure.";
        outputGrepOperation.resultType = "bash_output_search";
        outputGrepOperation.parameters = {
            parameter("executionId", "string", "The selected execution's identity.", true),
            parameter("stream", "string", "The captured stream: stdout or stderr.", false),
            parameter("regex", "string", "The regular expression to match.", false),
            parameter("literal", "string", "The literal text to match.", false),
            parameter("limit", "integer", "The maximum number of matching lines to "
                      "present in this page. The default is the configured search "
                      "bound.", false),
            parameter("after_line", "integer", "Continue a previous search: present only "
                      "matching lines after this line number. Default 0 presents from "
                      "the top.", false)
        };
        outputGrepOperation.receiverDependent = true;

        executionResource.operations.push_back(std::move(outputGrepOperation));

        declaration.resources.push_back(std::move(executionResource));

        return declaration;
    }();

    return declared;
}

std::size_t NativeBashCapability::invocationCount() const
{
    return invocationCount_;
}

std::size_t NativeBashCapability::spawnedExecutionCount() const
{
    return spawnedExecutionCount_;
}

std::size_t NativeBashCapability::refusedExecutionCount() const
{
    return refusedExecutionCount_;
}

std::size_t NativeBashCapability::sessionCount() const
{
    std::lock_guard<std::mutex> lock(sessionsMutex_);

    return sessions_.size();
}

std::size_t NativeBashCapability::maximumConcurrentSessions() const
{
    return settings_.maximumConcurrentSessions;
}

void NativeBashCapability::requestShutdown()
{
    // Every held session is asked to close: each settles its queued commands
    // truthfully through their own deferred identities and ends its shell, so
    // no session outlives the engine silently.
    std::vector<std::shared_ptr<workers::BashSessionWorker>> sessions;

    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);

        for (const auto& entry : sessions_)
            sessions.push_back(entry.second);
    }

    for (const std::shared_ptr<workers::BashSessionWorker>& session : sessions)
        session->requestShutdown();
}

protocol::InvocationOutcome NativeBashCapability::invoke(const protocol::InvocationRequest& request,
                                                          protocol::ProtocolError& error)
{
    error = protocol::ProtocolError();

    ++invocationCount_;

    std::string message;

    if (!settings_.validate(message))
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal, message, false, false);
    }

    // The operation is dispatched on its own address within the namespace, so
    // one registration serves the operations and the resources and no separate
    // protocol path exists per operation.
    if (request.operation == std::string(bashNamespace) + ".run")
        return runCommand(request, std::string(), error);

    if (request.operation == std::string(bashNamespace) + ".session.run")
        return runCommand(request, request.receiver, error);

    if (request.operation == std::string(bashNamespace) + ".sessions")
        return listSessions(request, error);

    if (request.operation == std::string(bashNamespace) + ".session.status")
        return sessionStatus(request, error);

    if (request.operation == std::string(bashNamespace) + ".session.close")
        return sessionClose(request, error);

    if (request.operation == std::string(bashNamespace) + ".execution.status")
        return executionStatus(request, error);

    if (request.operation == std::string(bashNamespace) + ".execution.cancel")
        return executionCancel(request, error);

    if (request.operation == std::string(bashNamespace) + ".execution.output.read")
        return outputRead(request, error);

    if (request.operation == std::string(bashNamespace) + ".execution.output.grep")
        return outputGrep(request, error);

    ++refusedExecutionCount_;

    return refusal(error, protocol::ProtocolFailure::UnknownOperation,
                    "the bash capability does not provide " + request.operation,
                    false, false);
}

protocol::InvocationOutcome NativeBashCapability::runCommand(const protocol::InvocationRequest& request,
                                                              const std::string& sessionKey,
                                                              protocol::ProtocolError& error)
{
    const std::string command = stringArgument(request.arguments, "command", std::string());

    if (command.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        "a non-empty command is required", false, false);
    }

    // Mission 7, Stage 3: the one authoritative structural classification,
    // applied before any execution is admitted. The classifier refuses; it
    // never rewrites the command and never substitutes an operation. A refusal
    // names the restriction and, for a native equivalent, the registered
    // capability and its usable arguments.
    const policy::CommandDecision decision = policy::evaluateCommand(command, settings_.nativePreference);

    if (!decision.allowed)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        decision.reason, false, false);
    }

    const std::string key = sessionKey.empty() ? request.sessionId : sessionKey;

    // Explicit session working-directory control: absolute, or relative to the
    // session's current working directory. It is never a model-authored cd
    // prefix inside the command.
    std::string cwdOverride = stringArgument(request.arguments, "cwd", std::string());

    if (!cwdOverride.empty())
    {
        std::string baseDirectory;

        {
            std::lock_guard<std::mutex> lock(sessionsMutex_);

            const auto found = sessions_.find(key);

            if (found != sessions_.end())
                baseDirectory = found->second->workingDirectory();
        }

        if (baseDirectory.empty() && settings_.workspaceResolver != nullptr &&
            !request.sessionId.empty())
        {
            const projects::WorkspaceResolution resolution =
                settings_.workspaceResolver->resolve(request.sessionId);

            if (resolution.resolved)
                baseDirectory = resolution.workspaceRoot;
        }

        std::filesystem::path resolved(cwdOverride);

        if (!resolved.is_absolute() && !baseDirectory.empty())
            resolved = std::filesystem::path(baseDirectory) / resolved;

        std::error_code directoryError;

        if (!std::filesystem::is_directory(resolved, directoryError) || directoryError)
        {
            ++refusedExecutionCount_;

            return refusal(error, protocol::ProtocolFailure::Internal,
                            "the requested working directory does not name an existing "
                            "directory: " + cwdOverride, false, true);
        }

        cwdOverride = resolved.string();
    }

    std::shared_ptr<workers::BashSessionWorker> session;

    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);

        const auto found = sessions_.find(key);

        if (found != sessions_.end())
        {
            // A finished instance holds no execution thread, so a command queued
            // into it could never be progressed or settled. A session that
            // finished because its shell ended is therefore treated as absent
            // here: this command re-establishes it below. A session that was
            // explicitly closed stays closed, so its next command is refused
            // truthfully at admission rather than silently re-opened.
            if (!found->second->isFinished() || found->second->shutdownRequested())
                session = found->second;
        }
        else if (sessions_.size() >= settings_.maximumConcurrentSessions)
        {
            // The explicit concurrency boundary: a session beyond it is refused
            // explicitly rather than accommodated, and nothing is invented
            // about it.
            ++refusedExecutionCount_;

            return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                            "the concurrent bash session bound of "
                            + std::to_string(settings_.maximumConcurrentSessions)
                            + " is exhausted", false, true);
        }
    }

    if (session == nullptr)
        session = ensureSession(key, request.sessionId);

    if (session == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                        "the persistent bash session could not be established",
                        false, false);
    }

    if (request.emitter == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                        "this invocation provides no emitter to settle its outcome",
                        false, false);
    }

    if (request.correlationId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidMessage,
                        "this invocation carries no correlation identity to settle",
                        false, false);
    }

    // The invocation record identity this command's settlement correlates to.
    // The established convention derives it from the correlation identity.
    const std::string invocationRecordId =
        request.correlationId.rfind("tool-worker-", 0) == 0
            ? request.correlationId.substr(std::string("tool-worker-").size())
            : request.correlationId;

    // The identity is claimed before any execution is admitted, so an execution
    // can never exist whose outcome has no correlated destination. The
    // cancellation request reaches the session's own execution.
    std::weak_ptr<workers::BashSessionWorker> sessionReference = session;

    if (!request.emitter->defer(request.correlationId,
                               [sessionReference, invocationRecordId] {
        const std::shared_ptr<workers::BashSessionWorker> target = sessionReference.lock();

        if (target != nullptr)
        {
            std::string report;

            target->cancelExecution(invocationRecordId, report);
        }
    }))
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                        "the deferred settlement capacity is exhausted", false, true);
    }

    workers::BashWorkItem item;

    item.invocationRecordId = invocationRecordId;
    item.command = command;
    item.operation = request.operation;
    item.arguments = request.arguments;
    // The deadline this command's execution is given, taken from the one
    // authoritative deadline policy for its operation address.
    item.deadline = settings_.deadlinePolicy.deadlineFor(request.operation);
    item.emitter = request.emitter;
    item.correlationId = request.correlationId;
    item.cwdOverride = cwdOverride;
    // The corrective native-capability guidance of the Advisory disposition, when
    // one was established: the command executes as requested and the guidance
    // accompanies its real output. Nothing is translated or substituted.
    item.nativePreferenceGuidance = decision.guidance;

    if (!session->submitWork(item))
    {
        // The admission was refused: the claimed identity is settled truthfully
        // rather than left deferred without an execution, and nothing is
        // fabricated about an outcome that never began.
        protocol::InvocationOutcome settled;

        settled.succeeded = false;
        settled.error = failure(protocol::ProtocolFailure::CapacityExhausted,
                                "the command could not be admitted: the session queue is "
                                "full or the session is closing", false, true);

        request.emitter->settle(request.correlationId, settled);

        ++refusedExecutionCount_;

        return settled;
    }

    trackExecution(invocationRecordId, key);

    ++spawnedExecutionCount_;

    protocol::InvocationOutcome outcome;

    outcome.deferred = true;

    return outcome;
}

std::shared_ptr<workers::BashSessionWorker> NativeBashCapability::ensureSession(
    const std::string& key, const std::string& originatingSession)
{
    std::lock_guard<std::mutex> lock(sessionsMutex_);

    const auto found = sessions_.find(key);

    if (found != sessions_.end())
    {
        // The same boundary as admission: a finished instance has no execution
        // thread left and would never settle a command queued into it. A session
        // whose shell ended is retired here and this command establishes its
        // replacement, so a dead shell is never a dead end for the session.
        if (!found->second->isFinished() || found->second->shutdownRequested())
            return found->second;

        sessions_.erase(found);
    }

    if (sessions_.size() >= settings_.maximumConcurrentSessions)
        return nullptr;

    // The session's working directory: the originating session's resolved
    // project workspace (Mission 11.7). An unresolved association leaves the
    // session running in the engine's working directory as before; the
    // engine's process-wide working directory is never changed.
    std::string workingDirectory;

    if (settings_.workspaceResolver != nullptr && !originatingSession.empty())
    {
        const projects::WorkspaceResolution resolution =
            settings_.workspaceResolver->resolve(originatingSession);

        if (resolution.resolved)
            workingDirectory = resolution.workspaceRoot;
    }

    ::alice::engine::execution::ShellSessionSettings shellSettings;

    shellSettings.transferChunkBytes = settings_.transferChunkBytes;
    shellSettings.maximumOutputBytes = settings_.maximumOutputBytes;
    shellSettings.boundaryGrace = settings_.boundaryGrace;
    shellSettings.cancelGrace = settings_.cancelGrace;

    // The session's one genuine persistent shell process, owned here and
    // progressed by its own independently registered state machine.
    const std::shared_ptr<workers::BashSessionWorker> session =
        machines_.create<workers::BashSessionWorker>(
            key, std::shared_ptr<session::SessionStore>(), workingDirectory,
            std::chrono::milliseconds(50), shellSettings, settings_.nowTracker,
            settings_.maximumQueueDepth, settings_.presentation);

    sessions_[key] = session;

    return session;
}

void NativeBashCapability::trackExecution(const std::string& executionId,
                                           const std::string& sessionId)
{
    std::lock_guard<std::mutex> lock(sessionsMutex_);

    TrackedExecution tracked;
    tracked.sessionId = sessionId;
    tracked.sequence = ++executionSequence_;

    executionSessions_[executionId] = tracked;

    if (executionSessions_.size() > maximumTrackedExecutions)
    {
        // The bounded tracking set evicts its oldest identity. Eviction is
        // reported by absence for that identity, never invented.
        std::string oldestId;
        std::uint64_t oldestSequence = ~std::uint64_t{ 0 };

        for (const auto& entry : executionSessions_)
            if (entry.second.sequence < oldestSequence)
            {
                oldestSequence = entry.second.sequence;
                oldestId = entry.first;
            }

        if (!oldestId.empty())
            executionSessions_.erase(oldestId);
    }
}

std::string NativeBashCapability::sessionForExecution(const std::string& executionId)
{
    std::lock_guard<std::mutex> lock(sessionsMutex_);

    const auto found = executionSessions_.find(executionId);

    return found == executionSessions_.end() ? std::string() : found->second.sessionId;
}

protocol::InvocationOutcome NativeBashCapability::sessionStatus(const protocol::InvocationRequest& request,
                                                                 protocol::ProtocolError& error)
{
    const std::string sessionId = request.receiver;

    if (sessionId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        "the invocation does not supply its session identity",
                        false, false);
    }

    std::shared_ptr<workers::BashSessionWorker> session;

    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);

        const auto found = sessions_.find(sessionId);

        if (found != sessions_.end())
            session = found->second;
    }

    if (session == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::NotFound,
                        "this engine holds no persistent bash session with that identity: "
                        + sessionId, false, false);
    }

    protocol::Value result = protocol::Value::object();

    result.setMember("sessionId", protocol::Value::text(sessionId));
    result.setMember("state", protocol::Value::text(session->describeState(session->currentState())));
    result.setMember("cwd", protocol::Value::text(session->workingDirectory()));
    result.setMember("queueDepth", protocol::Value::integer(static_cast<std::int64_t>(session->queueDepth())));
    result.setMember("commandsExecuted", protocol::Value::integer(static_cast<std::int64_t>(session->commandsExecuted())));
    result.setMember("alive", protocol::Value::boolean(session->shellProcessId() > 0));
    result.setMember("shellProcessId", protocol::Value::integer(session->shellProcessId()));
    result.setMember("shellProcessGroup", protocol::Value::integer(session->shellProcessGroup()));

    std::string running;
    std::int64_t startedAtMillis = 0;
    std::int64_t elapsedMillis = 0;

    if (session->runningExecution(running, startedAtMillis, elapsedMillis))
    {
        result.setMember("runningInvocationId", protocol::Value::text(running));
        result.setMember("runningStartedAtMillis", protocol::Value::integer(startedAtMillis));
        result.setMember("runningElapsedMillis", protocol::Value::integer(elapsedMillis));
    }

    protocol::InvocationOutcome outcome;

    outcome.succeeded = true;
    outcome.resultType = "bash_session_status";
    outcome.result = std::move(result);

    return outcome;
}

protocol::InvocationOutcome NativeBashCapability::sessionClose(const protocol::InvocationRequest& request,
                                                                protocol::ProtocolError& error)
{
    const std::string sessionId = request.receiver;

    if (sessionId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        "the invocation does not supply its session identity",
                        false, false);
    }

    std::shared_ptr<workers::BashSessionWorker> session;

    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);

        const auto found = sessions_.find(sessionId);

        if (found != sessions_.end())
            session = found->second;
    }

    if (session == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::NotFound,
                        "this engine holds no persistent bash session with that identity: "
                        + sessionId, false, false);
    }

    // The session settles through its own shutdown state: its shell is ended
    // and every queued command is settled truthfully through its own deferred
    // identity. Nothing is orphaned silently.
    session->requestShutdown();

    protocol::Value result = protocol::Value::object();

    result.setMember("sessionId", protocol::Value::text(sessionId));
    result.setMember("closed", protocol::Value::boolean(true));

    protocol::InvocationOutcome outcome;

    outcome.succeeded = true;
    outcome.resultType = "bash_session_close";
    outcome.result = std::move(result);

    return outcome;
}

protocol::InvocationOutcome NativeBashCapability::listSessions(const protocol::InvocationRequest& request,
                                                                protocol::ProtocolError& error)
{
    (void)request;
    (void)error;

    std::vector<protocol::Value> entries;

    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);

        for (const auto& entry : sessions_)
        {
            const std::shared_ptr<workers::BashSessionWorker>& session = entry.second;

            protocol::Value value = protocol::Value::object();

            value.setMember("sessionId", protocol::Value::text(entry.first));
            value.setMember("state", protocol::Value::text(session->describeState(session->currentState())));
            value.setMember("cwd", protocol::Value::text(session->workingDirectory()));
            value.setMember("queueDepth", protocol::Value::integer(static_cast<std::int64_t>(session->queueDepth())));
            value.setMember("commandsExecuted", protocol::Value::integer(static_cast<std::int64_t>(session->commandsExecuted())));
            value.setMember("alive", protocol::Value::boolean(session->shellProcessId() > 0));
            value.setMember("shellProcessId", protocol::Value::integer(session->shellProcessId()));

            entries.push_back(std::move(value));
        }
    }

    protocol::Value result = protocol::Value::object();

    result.setMember("sessions", protocol::Value::array(std::move(entries)));

    protocol::InvocationOutcome outcome;

    outcome.succeeded = true;
    outcome.resultType = "bash_sessions";
    outcome.result = std::move(result);

    return outcome;
}

bool NativeBashCapability::observeStoreOperation(session::Submitted<session::ToolResultOutcome>& submitted,
                                                 const std::shared_ptr<session::SessionStore>& store,
                                                 const std::string& owner,
                                                 session::ToolResultOutcome& outcome,
                                                 std::string& failureMessage)
{
    failureMessage.clear();

    if (!submitted.submitted())
    {
        failureMessage = submitted.failureMessage;
        return false;
    }

    // Bounded synchronous observation on this caller's own explicit deadline:
    // retrieval is a small indexed read over the existing records; the bound is
    // stated, not silent, and the scheduling path is never blocked.
    constexpr std::chrono::milliseconds observationDeadline{ 5000 };

    const auto deadline = std::chrono::steady_clock::now() + observationDeadline;

    database::CompletedOperation record;

    for (;;)
    {
        if (store->scope()->takeCompletedFor(owner, record) && record.id == submitted.handle)
            break;

        if (std::chrono::steady_clock::now() >= deadline)
        {
            failureMessage = "the evidence retrieval did not complete within its "
                             "observation deadline";
            return false;
        }

        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    if (record.status != database::OperationStatus::Succeeded ||
        submitted.outcome == nullptr || !submitted.outcome->succeeded)
    {
        failureMessage = submitted.outcome != nullptr && !submitted.outcome->message.empty()
                             ? submitted.outcome->message : record.message;
        return false;
    }

    outcome = *submitted.outcome;

    return true;
}

namespace
{

// The committed evidence of one execution, parsed from its committed result
// record: the separately retained stdout and stderr and their truthful
// discarded counts. Absence stays absence; nothing is invented in its place.
bool committedStreams(const session::ToolResultOutcome& record,
                      CommittedExecutionEvidence& evidence, std::string& message)
{
    message.clear();

    json::Document document;
    std::string parseMessage;

    if (!json::Document::parse(record.content, document, parseMessage) || !document.valid())
    {
        message = "the committed evidence could not be read: " + parseMessage;
        return false;
    }

    const json::Node& root = document.root();

    if (const json::Node* output = root.member("output"))
        output->asString(evidence.stdoutData, parseMessage);

    if (const json::Node* error = root.member("stderr"))
        error->asString(evidence.stderrData, parseMessage);

    std::int64_t discarded = 0;

    if (const json::Node* count = root.member("stdoutDiscarded"))
        if (count->asInteger(discarded, parseMessage) && discarded > 0)
            evidence.stdoutDiscarded = static_cast<std::uint64_t>(discarded);

    discarded = 0;

    if (const json::Node* count = root.member("stderrDiscarded"))
        if (count->asInteger(discarded, parseMessage) && discarded > 0)
            evidence.stderrDiscarded = static_cast<std::uint64_t>(discarded);

    return true;
}

} // namespace

bool NativeBashCapability::retrieveCommittedStreams(const protocol::InvocationRequest& request,
                                                    CommittedExecutionEvidence& evidence,
                                                    std::string& stream,
                                                    protocol::ProtocolError& error)
{
    const std::string executionId = request.receiver;

    if (executionId.empty())
    {
        ++refusedExecutionCount_;

        error = failure(protocol::ProtocolFailure::InvalidArgument,
                        "the invocation does not supply its execution identity",
                        false, false);
        return false;
    }

    stream = stringArgument(request.arguments, "stream", "stdout");

    if (stream != "stdout" && stream != "stderr")
    {
        ++refusedExecutionCount_;

        error = failure(protocol::ProtocolFailure::InvalidArgument,
                        "the stream must be stdout or stderr", false, false);
        return false;
    }

    const std::string sessionId = sessionForExecution(executionId);

    if (sessionId.empty())
    {
        ++refusedExecutionCount_;

        error = failure(protocol::ProtocolFailure::NotFound,
                        "this engine holds no tracked execution with that identity: "
                        + executionId, false, false);
        return false;
    }

    if (settings_.storeResolver == nullptr)
    {
        ++refusedExecutionCount_;

        error = failure(protocol::ProtocolFailure::Internal,
                        "the session store is unavailable for evidence retrieval",
                        false, false);
        return false;
    }

    const std::shared_ptr<session::SessionStore> store = settings_.storeResolver(sessionId);

    if (store == nullptr)
    {
        ++refusedExecutionCount_;

        error = failure(protocol::ProtocolFailure::Internal,
                        "the session store is unavailable for evidence retrieval",
                        false, false);
        return false;
    }

    const std::string owner =
        "bash-evidence-" + executionId + "-" + std::to_string(invocationCount_);

    session::Submitted<session::ToolResultOutcome> submitted =
        store->fetchToolResult(sessionId, executionId, owner);

    session::ToolResultOutcome record;
    std::string failureMessage;

    if (!observeStoreOperation(submitted, store, owner, record, failureMessage))
    {
        ++refusedExecutionCount_;

        error = failure(protocol::ProtocolFailure::Internal, failureMessage,
                        false, false);
        return false;
    }

    if (!record.found)
    {
        ++refusedExecutionCount_;

        error = failure(protocol::ProtocolFailure::NotFound,
                        "no committed result exists for that execution identity; it may "
                        "still be settling", false, false);
        return false;
    }

    std::string message;

    if (!committedStreams(record, evidence, message))
    {
        ++refusedExecutionCount_;

        error = failure(protocol::ProtocolFailure::Internal, message, false, false);
        return false;
    }

    return true;
}

protocol::InvocationOutcome NativeBashCapability::executionStatus(const protocol::InvocationRequest& request,
                                                                  protocol::ProtocolError& error)
{
    const std::string executionId = request.receiver;

    if (executionId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        "the invocation does not supply its execution identity",
                        false, false);
    }

    const std::string sessionId = sessionForExecution(executionId);

    if (sessionId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::NotFound,
                        "this engine holds no tracked execution with that identity: "
                        + executionId, false, false);
    }

    std::shared_ptr<workers::BashSessionWorker> session;

    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);

        const auto found = sessions_.find(sessionId);

        if (found != sessions_.end())
            session = found->second;
    }

    if (session == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::NotFound,
                        "the session of that execution is no longer held: " + sessionId,
                        false, false);
    }

    std::string running;
    std::int64_t startedAtMillis = 0;
    std::int64_t elapsedMillis = 0;

    if (session->runningExecution(running, startedAtMillis, elapsedMillis) &&
        running == executionId)
    {
        protocol::Value result = protocol::Value::object();

        result.setMember("executionId", protocol::Value::text(executionId));
        result.setMember("status", protocol::Value::text("running"));
        result.setMember("startedAtMillis", protocol::Value::integer(startedAtMillis));
        result.setMember("elapsedMillis", protocol::Value::integer(elapsedMillis));
        result.setMember("shellProcessId", protocol::Value::integer(session->shellProcessId()));

        protocol::InvocationOutcome outcome;

        outcome.succeeded = true;
        outcome.resultType = "bash_execution_status";
        outcome.result = std::move(result);

        return outcome;
    }

    // The committed evidence of the execution, read by its identity. It never
    // re-executes the command; a result that was never committed stays missing.
    if (settings_.storeResolver == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                        "the session store is unavailable for evidence retrieval",
                        false, false);
    }

    const std::shared_ptr<session::SessionStore> store = settings_.storeResolver(sessionId);

    if (store == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                        "the session store is unavailable for evidence retrieval",
                        false, false);
    }

    const std::string owner =
        "bash-execution-status-" + executionId + "-" + std::to_string(invocationCount_);

    session::Submitted<session::ToolResultOutcome> submitted =
        store->fetchToolResult(sessionId, executionId, owner);

    session::ToolResultOutcome record;
    std::string failureMessage;

    if (!observeStoreOperation(submitted, store, owner, record, failureMessage))
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal, failureMessage,
                        false, false);
    }

    if (!record.found)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::NotFound,
                        "no committed result exists for that execution identity; it may "
                        "still be settling", false, false);
    }

    // The committed status, read from the record's own payload. Absence stays
    // absence; nothing is invented in its place.
    std::string resultStatus;

    json::Document document;
    std::string parseMessage;

    if (json::Document::parse(record.payload, document, parseMessage) && document.valid())
    {
        if (const json::Node* status = document.root().member("status"))
            status->asString(resultStatus, parseMessage);
    }

    protocol::Value result = protocol::Value::object();

    result.setMember("executionId", protocol::Value::text(executionId));
    result.setMember("status", protocol::Value::text("settled"));

    if (!resultStatus.empty())
        result.setMember("resultStatus", protocol::Value::text(resultStatus));

    protocol::InvocationOutcome outcome;

    outcome.succeeded = true;
    outcome.resultType = "bash_execution_status";
    outcome.result = std::move(result);

    return outcome;
}

protocol::InvocationOutcome NativeBashCapability::executionCancel(const protocol::InvocationRequest& request,
                                                                  protocol::ProtocolError& error)
{
    const std::string executionId = request.receiver;

    if (executionId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        "the invocation does not supply its execution identity",
                        false, false);
    }

    const std::string sessionId = sessionForExecution(executionId);

    if (sessionId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::NotFound,
                        "this engine holds no tracked execution with that identity: "
                        + executionId, false, false);
    }

    std::shared_ptr<workers::BashSessionWorker> session;

    {
        std::lock_guard<std::mutex> lock(sessionsMutex_);

        const auto found = sessions_.find(sessionId);

        if (found != sessions_.end())
            session = found->second;
    }

    if (session == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::NotFound,
                        "the session of that execution is no longer held: " + sessionId,
                        false, false);
    }

    // The request reaches the session's own execution: the running command's
    // descendants are terminated, or a still-queued command is settled
    // truthfully before it executes. It reports what actually happened.
    std::string report;

    if (!session->cancelExecution(executionId, report))
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::NotFound, report,
                        false, false);
    }

    protocol::Value result = protocol::Value::object();

    result.setMember("executionId", protocol::Value::text(executionId));
    result.setMember("cancelled", protocol::Value::boolean(true));
    result.setMember("report", protocol::Value::text(report));

    protocol::InvocationOutcome outcome;

    outcome.succeeded = true;
    outcome.resultType = "bash_execution_cancel";
    outcome.result = std::move(result);

    return outcome;
}

protocol::InvocationOutcome NativeBashCapability::outputRead(const protocol::InvocationRequest& request,
                                                              protocol::ProtocolError& error)
{
    CommittedExecutionEvidence evidence;
    std::string stream;

    if (!retrieveCommittedStreams(request, evidence, stream, error))
        return refusal(error, error.failure, error.message, error.executed, error.retryable);

    const std::int64_t offset = integerArgument(request.arguments, "offset", 0);

    if (offset < 0)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        "the offset must not be negative", false, false);
    }

    std::int64_t limit = integerArgument(request.arguments, "limit", 5000);

    if (limit <= 0)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        "the limit must be positive", false, false);
    }

    // The model-facing delivery page bound is separately configured and separate
    // from the durable output retention bound: it caps this page and reports
    // when it did, never silently. It is read from the engine configuration
    // rather than from a hardcoded limit.
    const std::int64_t maximumPageBytes =
        static_cast<std::int64_t>(settings_.outputReadPageBytes);

    bool pageCapped = false;

    if (limit > maximumPageBytes)
    {
        limit = maximumPageBytes;
        pageCapped = true;
    }

    const std::string& data =
        (stream == "stderr") ? evidence.stderrData : evidence.stdoutData;

    std::string page;
    std::size_t bytesRead = 0;

    if (static_cast<std::size_t>(offset) < data.size())
    {
        page = data.substr(static_cast<std::size_t>(offset));

        const std::size_t take =
            static_cast<std::size_t>(limit) < page.size() ? static_cast<std::size_t>(limit)
                                                           : page.size();

        page = page.substr(0, take);

        // A page never ends mid-code-point: the bound is applied at a complete
        // character boundary, exactly as the established truncation rule.
        const std::size_t boundary = text::truncateAtCharacterBoundary(page, page.size());
        page.resize(boundary);

        bytesRead = page.size();
    }

    protocol::Value result = protocol::Value::object();

    result.setMember("executionId", protocol::Value::text(request.receiver));
    result.setMember("stream", protocol::Value::text(stream));
    result.setMember("position", protocol::Value::integer(offset + static_cast<std::int64_t>(bytesRead)));
    result.setMember("bytesRead", protocol::Value::integer(static_cast<std::int64_t>(bytesRead)));
    result.setMember("text", protocol::Value::text(page));
    result.setMember("availableBytes", protocol::Value::integer(static_cast<std::int64_t>(data.size())));
    // The discarded count of this stream: those bytes were drained beyond the
    // durable retention bound, so they are not retained and are never reported
    // as retrievable.
    result.setMember("discardedBytes",
                     protocol::Value::integer(stream == "stderr"
                         ? static_cast<std::int64_t>(evidence.stderrDiscarded)
                         : static_cast<std::int64_t>(evidence.stdoutDiscarded)));

    if (pageCapped)
        result.setMember("pageCapped", protocol::Value::boolean(true));

    protocol::InvocationOutcome outcome;

    outcome.succeeded = true;
    outcome.resultType = "bash_output_read";
    outcome.result = std::move(result);

    return outcome;
}

protocol::InvocationOutcome NativeBashCapability::outputGrep(const protocol::InvocationRequest& request,
                                                             protocol::ProtocolError& error)
{
    CommittedExecutionEvidence evidence;
    std::string stream;

    if (!retrieveCommittedStreams(request, evidence, stream, error))
        return refusal(error, error.failure, error.message, error.executed, error.retryable);

    const protocol::Value* regexValue = request.arguments.member("regex");
    const protocol::Value* literalValue = request.arguments.member("literal");

    const bool hasRegex = regexValue != nullptr && !regexValue->isNull();
    const bool hasLiteral = literalValue != nullptr && !literalValue->isNull();

    // Exactly one of regex or literal: the established contract. An invalid
    // regular expression is refused at this boundary rather than thrown out of
    // the handler.
    if (hasRegex == hasLiteral)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        "exactly one of regex or literal must be supplied", false, false);
    }

    std::string pattern;

    if (hasRegex)
        regexValue->asString(pattern);
    else
        literalValue->asString(pattern);

    std::regex expression;

    if (hasRegex)
    {
        try
        {
            expression = std::regex(pattern, std::regex::ECMAScript);
        }
        catch (const std::regex_error& rejection)
        {
            ++refusedExecutionCount_;

            return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                            std::string("the regular expression is not valid: ") + rejection.what(),
                            false, false);
        }
    }

    std::int64_t matchLimit =
        integerArgument(request.arguments, "limit",
                        static_cast<std::int64_t>(settings_.outputSearchMatches));

    if (matchLimit <= 0)
        matchLimit = static_cast<std::int64_t>(settings_.outputSearchMatches);

    // Continuation: only matching lines after this line number are presented.
    const std::int64_t afterLine = integerArgument(request.arguments, "after_line", 0);

    if (afterLine < 0)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                        "after_line must not be negative", false, false);
    }

    const std::string& data =
        (stream == "stderr") ? evidence.stderrData : evidence.stdoutData;

    // The model-facing presented-text bound, configured independently of the
    // durable retention bound and of the retained stream's own size.
    const std::int64_t presentationBytes =
        static_cast<std::int64_t>(settings_.outputReadPageBytes);

    std::vector<protocol::Value> matches;
    std::string rendered;

    std::int64_t scannedLines = 0;
    std::int64_t totalMatches = 0;
    std::int64_t cursor = afterLine;
    bool bounded = false;

    // The whole retained stream is scanned, so the reported total is the truthful
    // total and never a count derived from a truncated page. The presented
    // portion is bounded independently, and the retained output is never copied
    // into a temporary file or anywhere else to search it.
    //
    // The scan position is deliberately independent of the continuation cursor.
    // Continuing to scan in order to account for the aggregate total must never
    // advance the pagination cursor beyond unpresented matches: the cursor is the
    // last presented match, so continuation resumes exactly after this page and
    // the remaining matching lines are never skipped past it. The one exception
    // is a byte-bound cut, where the cursor advances past the cut line so
    // continuation cannot stall on an oversized line.
    std::size_t line = 1;
    std::size_t lineStart = 0;

    for (std::size_t at = 0; at <= data.size(); ++at)
    {
        const bool boundary = (at == data.size()) || data[at] == '\n';

        if (!boundary)
            continue;

        // A terminal newline is not an extra source line, and an empty stream
        // has no lines: the scanned count states the actual line count rather
        // than counting an empty trailing segment.
        if (at == data.size() && (data.empty() || data[at - 1] == '\n'))
            break;

        const std::string lineText = data.substr(lineStart, at - lineStart);

        ++scannedLines;

        const bool matched = hasRegex
            ? std::regex_search(lineText, expression)
            : lineText.find(pattern) != std::string::npos;

        if (matched)
        {
            ++totalMatches;

            const std::int64_t lineNumber = static_cast<std::int64_t>(line);

            if (lineNumber > afterLine)
            {
                const bool presented =
                    static_cast<std::int64_t>(matches.size()) < matchLimit;

                const std::string row = std::to_string(lineNumber) + ": " + lineText + "\n";

                if (presented &&
                    static_cast<std::int64_t>(rendered.size()) +
                        static_cast<std::int64_t>(row.size()) <= presentationBytes)
                {
                    rendered += row;

                    protocol::Value match = protocol::Value::object();

                    match.setMember("line", protocol::Value::integer(lineNumber));
                    match.setMember("byteOffset",
                                    protocol::Value::integer(static_cast<std::int64_t>(lineStart)));
                    match.setMember("byteLength",
                                    protocol::Value::integer(static_cast<std::int64_t>(lineText.size())));
                    match.setMember("text", protocol::Value::text(lineText));

                    matches.push_back(std::move(match));

                    // The continuation cursor is the last presented match, so
                    // continuation resumes exactly after this page.
                    cursor = lineNumber;
                }
                else if (!presented)
                {
                    // The match-count bound cut this page: reported rather than
                    // concealed, and the retained stream is untouched by it. The
                    // cursor stays at the last presented match, so the remaining
                    // matching lines are not skipped past the page.
                    bounded = true;
                }
                else
                {
                    // The presented byte bound cut this page: the cursor advances
                    // past this line so continuation never stalls on an oversized
                    // line, and the cut is reported.
                    bounded = true;
                    cursor = lineNumber;
                }
            }
        }

        ++line;
        lineStart = at + 1;
    }

    const std::int64_t presentedCount = static_cast<std::int64_t>(matches.size());

    protocol::Value result = protocol::Value::object();

    result.setMember("executionId", protocol::Value::text(request.receiver));
    result.setMember("stream", protocol::Value::text(stream));
    result.setMember("pattern", protocol::Value::text(pattern));
    result.setMember("regex", protocol::Value::boolean(hasRegex));
    result.setMember("matches", protocol::Value::array(std::move(matches)));
    // matchCount is what this page presents; it is never described as the total.
    result.setMember("matchCount", protocol::Value::integer(presentedCount));
    // The truthful total over the whole retained stream.
    result.setMember("totalMatches", protocol::Value::integer(totalMatches));
    result.setMember("scannedLines", protocol::Value::integer(scannedLines));
    result.setMember("complete", protocol::Value::boolean(!bounded));
    result.setMember("bounded", protocol::Value::boolean(bounded));
    result.setMember("afterLine", protocol::Value::integer(cursor));
    result.setMember("discardedBytes",
                     protocol::Value::integer(stream == "stderr"
                         ? static_cast<std::int64_t>(evidence.stderrDiscarded)
                         : static_cast<std::int64_t>(evidence.stdoutDiscarded)));

    // The concise model-facing presentation: the truthful accounting, the bounded
    // matching lines and the actionable continuation. The structured evidence
    // above stays queryable through WAS and is never transmitted alongside it.
    std::string presentation =
        "Retained " + stream + " search for \"" + pattern + "\" ("
        + (hasRegex ? "regex" : "literal") + "): " + std::to_string(totalMatches)
        + " matching lines of " + std::to_string(scannedLines) + " scanned; "
        + std::to_string(presentedCount) + " presented.";

    if (!rendered.empty())
        presentation += "\n" + rendered;

    if (bounded)
    {
        presentation += "\nMore matching lines are available; the presented bound cut"
                        " this page.";
        presentation += "\nContinuation: bash.execution.output.grep executionId="
                        + request.receiver + " afterLine=" + std::to_string(cursor);
    }

    const std::int64_t discarded = stream == "stderr"
        ? static_cast<std::int64_t>(evidence.stderrDiscarded)
        : static_cast<std::int64_t>(evidence.stdoutDiscarded);

    if (discarded > 0)
        presentation += "\nDiscarded bytes (" + std::to_string(discarded)
                      + ") are not retained and are not retrievable.";

    protocol::InvocationOutcome outcome;

    outcome.succeeded = true;
    outcome.resultType = "bash_output_search";
    outcome.result = std::move(result);
    outcome.presentation = std::move(presentation);

    return outcome;
}
} // namespace alice::engine::capabilities
