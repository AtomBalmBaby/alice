//
// Native file capability implementation (Mission 8 consolidation).
//
// The consolidated file-manipulation capability (write, edit, append, delete, move,
// copy, list, stat), the one authoritative file-reading capability (Mission 3) and
// the one authoritative file-search capability (Mission 4) live here. Standard C++
// and operating-system facilities are used directly. No VS Code file-operation
// restriction is reproduced: the operating system and each capability's own explicit
// resource boundaries apply. Every actual operating-system result is returned, including a
// genuine failure, and a nonexistent file is reported as such rather than accommodated.
//
// Each execution is an ordinary independently registered state machine that owns its own
// progression, timeout, result and cleanup. Blocking file work is progressed in bounded
// increments across scheduling opportunities, so it never obstructs unrelated state
// machines and never blocks the processing context.
//

#include "alice/engine/native_capabilities.h"
#include "alice/engine/process_execution.h"
#include "alice/engine/text_sanitize.h"
#include "alice/engine/command_policy.h"
#include "alice/engine/json.h"
#include <fstream>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <regex>
#include <algorithm>
#include <openssl/evp.h>
#include <chrono>
#include <thread>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alice::engine::capabilities
{

namespace
{

protocol::ParameterDeclaration parameter(const std::string& name, const std::string& type,
                                         const std::string& description, bool required,
                                         bool hasDefault = false, protocol::Value defaultValue = protocol::Value())
{
    protocol::ParameterDeclaration declaration;

    declaration.name = name;
    declaration.type = type;
    declaration.description = description;
    declaration.required = required;
    declaration.hasDefault = hasDefault;

    if (hasDefault)
        declaration.defaultValue = std::move(defaultValue);

    return declaration;
}

protocol::OperationDeclaration operation(const std::string& name, const std::string& description,
                                         const std::string& resultType,
                                         std::vector<protocol::ParameterDeclaration> parameters,
                                         bool streamed)
{
    protocol::OperationDeclaration declaration;

    declaration.name = name;
    declaration.description = description;
    declaration.resultType = resultType;
    declaration.parameters = std::move(parameters);
    declaration.streamed = streamed;
    declaration.receiverDependent = false;

    return declaration;
}

protocol::ProtocolError failure(protocol::ProtocolFailure kind, const std::string& message,
                                bool executed, bool retryable)
{
    protocol::ProtocolError error;

    error.failure = kind;
    error.message = message;
    error.executed = executed;
    error.retryable = retryable;

    return error;
}


std::int64_t integerArgument(const protocol::Value& arguments, const std::string& name, std::int64_t fallback)
{
    const protocol::Value* value = arguments.member(name);

    if (value == nullptr || value->isNull())
        return fallback;

    std::int64_t integer = 0;

    if (value->isInteger() && value->asInteger(integer))
        return integer;

    return fallback;
}

std::string stringArgument(const protocol::Value& arguments, const std::string& name, const std::string& fallback)
{
    const protocol::Value* value = arguments.member(name);

    if (value == nullptr || value->isNull())
        return fallback;

    std::string text;

    if (value->isString() && value->asString(text))
        return text;

    return fallback;
}

bool booleanArgument(const protocol::Value& arguments, const std::string& name, bool fallback)
{
    const protocol::Value* value = arguments.member(name);

    if (value == nullptr || value->isNull())
        return fallback;

    bool boolean = false;

    if (value->isBoolean() && value->asBoolean(boolean))
        return boolean;

    return fallback;
}

// One refusal. The outcome carries the structured failure and the caller's error reports the
// same failure, so a refusal is stated consistently at both surfaces rather than only at
// one of them.
protocol::InvocationOutcome refusal(protocol::ProtocolError& error, protocol::ProtocolFailure kind,
                                   const std::string& message, bool executed, bool retryable)
{
    error = failure(kind, message, executed, retryable);

    protocol::InvocationOutcome outcome;

    outcome.succeeded = false;
    outcome.error = error;

    return outcome;
}

void closeFile(std::FILE*& file)
{
    if (file == nullptr)
        return;

    std::fclose(file);
    file = nullptr;
}

std::string posixError(int code)
{
    return "operating-system error " + std::to_string(code);
}

// The requested bound, limited by the configured maximum rather than silently
// accommodated beyond it.
std::size_t boundedRequest(std::int64_t requested, std::size_t maximum)
{
    if (requested <= 0)
        return maximum;

    const std::size_t value = static_cast<std::size_t>(requested);

    return value < maximum ? value : maximum;
}

}

FileOperation fileOperationFromName(std::string_view name)
{
    if (name == "write")
        return FileOperation::Write;

    if (name == "edit")
        return FileOperation::Edit;

    if (name == "append")
        return FileOperation::Append;

    if (name == "delete")
        return FileOperation::Delete;

    if (name == "move")
        return FileOperation::Move;

    if (name == "copy")
        return FileOperation::Copy;

    if (name == "list")
        return FileOperation::List;

    if (name == "stat")
        return FileOperation::Stat;

    return FileOperation::Unknown;
}

bool FileManipulationSettings::validate(std::string& message) const
{
    message.clear();

    if (maximumReadBytes == 0 || maximumWriteBytes == 0 || maximumListEntries == 0)
    {
        message = "a file-manipulation boundary must be positive";
        return false;
    }

    if (maximumEdits == 0)
    {
        message = "the edit bound must be positive";
        return false;
    }

    if (transferChunkBytes == 0)
    {
        message = "the transfer increment must be positive";
        return false;
    }

    if (maximumConcurrentWorkers == 0)
    {
        message = "the concurrent execution bound must be positive";
        return false;
    }

    if (operationTimeout.count() <= 0)
    {
        message = "the execution timeout must be positive";
        return false;
    }

    return true;
}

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

    if (maximumOutputBytes == 0)
    {
        message = "the bash output bound must be positive";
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
            "Read the selected execution's captured stdout or stderr in bounded pages, with "
            "continuation by position. It never re-executes the command; a result that was "
            "never committed stays missing, and an empty page at the end is not a failure. "
            "The page bound is a model-facing delivery limit, separate from the durable "
            "output retention bound.",
        outputReadOperation.resultType = "bash_output_read";
        outputReadOperation.parameters = {
            parameter("executionId", "string", "The selected execution's identity.", true),
            parameter("stream", "string", "The captured stream: stdout or stderr.", false),
            parameter("offset", "integer", "The byte offset to read from. Default 0.", false),
            parameter("limit", "integer", "The maximum bytes to return in this page. "
                      "Default 5000; the page bound caps it and reports when it did.", false)
        };
        outputReadOperation.receiverDependent = true;

        executionResource.operations.push_back(std::move(outputReadOperation));

        protocol::OperationDeclaration outputGrepOperation;

        outputGrepOperation.name = "output.grep";
        outputGrepOperation.description =
            "Search the selected execution's captured stdout or stderr, returning complete "
            "matching lines with byte offsets and line numbers. Exactly one of regex or "
            "literal must be supplied. It never re-executes the command, and zero matches "
            "is a success, never a failure.",
        outputGrepOperation.resultType = "bash_output_search";
        outputGrepOperation.parameters = {
            parameter("executionId", "string", "The selected execution's identity.", true),
            parameter("stream", "string", "The captured stream: stdout or stderr.", false),
            parameter("regex", "string", "The regular expression to match.", false),
            parameter("literal", "string", "The literal text to match.", false),
            parameter("limit", "integer", "The maximum number of matching lines to return. "
                      "Default 1000.", false)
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
    const policy::CommandDecision decision = policy::evaluateCommand(command);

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
        return found->second;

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
            settings_.maximumQueueDepth);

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

// The committed stdout and stderr of one execution, parsed from its committed
// result record. Absence stays absence; nothing is invented in its place.
bool committedStreams(const session::ToolResultOutcome& record,
                      std::string& stdoutData, std::string& stderrData, std::string& message)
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
        output->asString(stdoutData, parseMessage);

    if (const json::Node* error = root.member("stderr"))
        error->asString(stderrData, parseMessage);

    return true;
}

} // namespace

bool NativeBashCapability::retrieveCommittedStreams(const protocol::InvocationRequest& request,
                                                    std::string& stdoutData,
                                                    std::string& stderrData,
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

    if (!committedStreams(record, stdoutData, stderrData, message))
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
    std::string stdoutData;
    std::string stderrData;
    std::string stream;

    if (!retrieveCommittedStreams(request, stdoutData, stderrData, stream, error))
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

    // The model-facing delivery page bound is separate from the durable output
    // retention bound: it caps this page and reports when it did, never
    // silently.
    constexpr std::int64_t maximumPageBytes = 64 * 1024;

    bool pageCapped = false;

    if (limit > maximumPageBytes)
    {
        limit = maximumPageBytes;
        pageCapped = true;
    }

    const std::string& data = (stream == "stderr") ? stderrData : stdoutData;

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
    std::string stdoutData;
    std::string stderrData;
    std::string stream;

    if (!retrieveCommittedStreams(request, stdoutData, stderrData, stream, error))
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

    const std::string& data = (stream == "stderr") ? stderrData : stdoutData;

    std::vector<protocol::Value> matches;
    std::int64_t matchLimit = integerArgument(request.arguments, "limit", 1000);

    if (matchLimit <= 0)
        matchLimit = 1000;

    if (matchLimit > 1000)
        matchLimit = 1000;

    // Complete matching lines with byte offsets and line numbers, over the
    // committed bytes. Zero matches is a success, never a failure.
    std::size_t line = 1;
    std::size_t lineStart = 0;

    if (hasRegex)
    {
        try
        {
            const std::regex expression(pattern, std::regex::ECMAScript);

            for (std::size_t i = 0; i <= data.size(); ++i)
            {
                const bool boundary = (i == data.size()) || data[i] == '\n';

                if (!boundary)
                    continue;

                const std::string lineText = data.substr(lineStart, i - lineStart);

                if (std::regex_search(lineText, expression))
                {
                    protocol::Value match = protocol::Value::object();

                    match.setMember("line", protocol::Value::integer(static_cast<std::int64_t>(line)));
                    match.setMember("byteOffset", protocol::Value::integer(static_cast<std::int64_t>(lineStart)));
                    match.setMember("byteLength", protocol::Value::integer(static_cast<std::int64_t>(lineText.size())));
                    match.setMember("text", protocol::Value::text(lineText));

                    matches.push_back(std::move(match));

                    if (static_cast<std::int64_t>(matches.size()) >= matchLimit)
                        break;
                }

                ++line;
                lineStart = i + 1;
            }
        }
        catch (const std::regex_error& rejection)
        {
            ++refusedExecutionCount_;

            return refusal(error, protocol::ProtocolFailure::InvalidArgument,
                            std::string("the regular expression is not valid: ") + rejection.what(),
                            false, false);
        }
    }
    else
    {
        for (std::size_t i = 0; i <= data.size(); ++i)
        {
            const bool boundary = (i == data.size()) || data[i] == '\n';

            if (!boundary)
                continue;

            const std::string lineText = data.substr(lineStart, i - lineStart);

            if (lineText.find(pattern) != std::string::npos)
            {
                protocol::Value match = protocol::Value::object();

                match.setMember("line", protocol::Value::integer(static_cast<std::int64_t>(line)));
                match.setMember("byteOffset", protocol::Value::integer(static_cast<std::int64_t>(lineStart)));
                match.setMember("byteLength", protocol::Value::integer(static_cast<std::int64_t>(lineText.size())));
                match.setMember("text", protocol::Value::text(lineText));

                matches.push_back(std::move(match));

                if (static_cast<std::int64_t>(matches.size()) >= matchLimit)
                    break;
            }

            ++line;
            lineStart = i + 1;
        }
    }

    protocol::Value result = protocol::Value::object();

    result.setMember("executionId", protocol::Value::text(request.receiver));
    result.setMember("stream", protocol::Value::text(stream));
    // The match count is computed before the matches vector is moved: the
    // move empties it, and a count read afterwards would be zero — a fabricated
    // absence rather than the observed fact.
    const std::int64_t matchCountValue = static_cast<std::int64_t>(matches.size());

    result.setMember("matches", protocol::Value::array(std::move(matches)));
    result.setMember("matchCount", protocol::Value::integer(matchCountValue));

    protocol::InvocationOutcome outcome;

    outcome.succeeded = true;
    outcome.resultType = "bash_output_search";
    outcome.result = std::move(result);

    return outcome;
}



// ---------------------------------------------------------------------------
// Native file-manipulation shared primitives (Mission 8 consolidation).
//
// The edit semantics ported from the legacy implementation are preserved:
// fingerprint verification before planning, per-operation validation with
// actionable recovery messages, rejection of overlapping or ambiguously
// targeted edits, deterministic bottom-to-top application against the original
// snapshot, no-mutation detection, and atomic replacement through a temporary
// file and rename. Whitespace, indentation, line endings, UTF-8 content and
// trailing-newline semantics are preserved exactly: a terminal newline is not an
// extra source line, and inserted or replaced lines carry the document's own
// line ending.
// ---------------------------------------------------------------------------

std::string contentFingerprint(const std::string& bytes)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLength = 0;

    EVP_MD_CTX* context = EVP_MD_CTX_new();

    if (context == nullptr)
        return std::string();

    EVP_DigestInit_ex(context, EVP_sha256(), nullptr);
    EVP_DigestUpdate(context, bytes.data(), bytes.size());
    EVP_DigestFinal_ex(context, digest, &digestLength);
    EVP_MD_CTX_free(context);

    static const char* hexadecimalDigits = "0123456789abcdef";

    std::string hex;
    hex.reserve(digestLength * 2);

    for (unsigned int index = 0; index < digestLength; ++index)
    {
        hex.push_back(hexadecimalDigits[(digest[index] >> 4) & 0x0f]);
        hex.push_back(hexadecimalDigits[digest[index] & 0x0f]);
    }

    return "sha256:" + hex;
}

bool verifyContentFingerprint(const std::string& bytes, const std::string& fingerprint,
                              std::string& message)
{
    message.clear();

    std::string algorithm;
    std::string digest;

    const std::size_t separator = fingerprint.find(':');

    if (separator == std::string::npos)
    {
        // A bare digest: its length names the algorithm.
        if (fingerprint.size() == 64)
            algorithm = "sha256";
        else
        {
            message = "the fingerprint is not a content fingerprint this capability can check";
            return false;
        }

        digest = fingerprint;
    }
    else
    {
        algorithm = fingerprint.substr(0, separator);
        digest = fingerprint.substr(separator + 1);

        for (char& character : algorithm)
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }

    if (algorithm != "sha256")
    {
        message = "unsupported content fingerprint algorithm: " + algorithm +
                  "; this capability fingerprints documents with sha256";
        return false;
    }

    if (digest.size() != 64)
    {
        message = "invalid sha256 content fingerprint";
        return false;
    }

    for (char character : digest)
    {
        const bool hexadecimal = (character >= '0' && character <= '9') ||
                                 (character >= 'a' && character <= 'f') ||
                                 (character >= 'A' && character <= 'F');

        if (!hexadecimal)
        {
            message = "invalid sha256 content fingerprint";
            return false;
        }
    }

    std::string lowered = digest;

    for (char& character : lowered)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));

    return contentFingerprint(bytes) == "sha256:" + lowered;
}


namespace
{

// The document split: a terminal newline is not an extra source line, every
// line keeps its own content exactly, and each line's offsets address the
// original text.
struct SourceDocument
{
    std::string text;
    std::vector<std::string> lines;
    std::vector<std::size_t> starts;
    std::vector<std::size_t> ends;
    bool terminated = false;
};

std::string documentEol(const std::string& text)
{
    if (text.find("\r\n") != std::string::npos)
        return "\r\n";

    if (text.find('\r') != std::string::npos)
        return "\r";

    return "\n";
}

SourceDocument splitSourceDocument(const std::string& text)
{
    SourceDocument document;
    document.text = text;

    if (text.empty())
        return document;

    std::size_t position = 0;

    while (position < text.size())
    {
        const std::size_t newline = text.find('\n', position);
        const std::size_t carriage = text.find('\r', position);

        if (newline == std::string::npos && carriage == std::string::npos)
        {
            document.lines.push_back(text.substr(position));
            document.starts.push_back(position);
            document.ends.push_back(text.size());
            document.terminated = false;
            position = text.size();
            break;
        }

        const std::size_t terminator = (newline == std::string::npos) ? carriage
                                      : (carriage == std::string::npos) ? newline
                                      : std::min(newline, carriage);

        document.lines.push_back(text.substr(position, terminator - position));
        document.starts.push_back(position);

        const std::size_t terminatorLength =
            (text[terminator] == '\r' && terminator + 1 < text.size() &&
             text[terminator + 1] == '\n') ? 2 : 1;

        document.ends.push_back(terminator + terminatorLength);
        document.terminated = true;
        position = terminator + terminatorLength;
    }

    return document;
}

// One planned edit. Every offset addresses the original snapshot.
struct SourceEditPatch
{
    std::size_t start = 0;
    std::size_t end = 0;
    std::string text;
    std::string operation;
    int editIndex = 0;
    long long startLine = 0;
    long long endLine = 0;
    long long line = 0;
};

// How many times needle appears in haystack, counted left to right; the first
// offset is reported when at least one occurrence exists.
std::size_t countOccurrences(const std::string& haystack, const std::string& needle,
                             std::size_t& firstOffset)
{
    std::size_t count = 0;
    firstOffset = std::string::npos;

    if (needle.empty() || needle.size() > haystack.size())
        return 0;

    for (std::size_t from = 0; from <= haystack.size() - needle.size();)
    {
        const std::size_t offset = haystack.find(needle, from);

        if (offset == std::string::npos)
            break;

        if (count == 0)
            firstOffset = offset;

        ++count;
        from = offset + 1;
    }

    return count;
}

// The one-based line containing a zero-based offset in the original text.
long long lineOfOffset(const SourceDocument& document, std::size_t offset)
{
    long long line = 1;

    for (std::size_t index = 0; index < document.starts.size(); ++index)
    {
        if (document.starts[index] <= offset)
            line = static_cast<long long>(index) + 1;
        else
            break;
    }

    return line;
}

bool memberIsPresent(const protocol::Value& object, const std::string& name)
{
    const protocol::Value* member = object.member(name);
    return member != nullptr && !member->isNull();
}

bool integerMember(const protocol::Value& object, const std::string& name, long long& output)
{
    const protocol::Value* member = object.member(name);

    if (member == nullptr || member->isNull())
        return false;

    std::int64_t integer = 0;

    if (!member->isInteger() || !member->asInteger(integer))
        return false;

    if (integer < -9007199254740955LL || integer > 9007199254740955LL)
        return false;

    output = static_cast<long long>(integer);

    return true;
}

// Plans every edit against the original snapshot. All edits are validated
// before any patch is produced; overlapping or ambiguously targeted edits are
// rejected; the successful result is normalised bottom-to-top, so a range that
// changes the line count cannot move a range above it and the caller need not
// supply ranges in any order.
std::vector<SourceEditPatch> planSourceEdits(const SourceDocument& document,
                                             const protocol::Value& edits,
                                             std::size_t maximumEdits,
                                             protocol::ProtocolError& error)
{
    error = protocol::ProtocolError();

    std::vector<SourceEditPatch> patches;

    auto invalid = [&](const std::string& message)
    {
        error = failure(protocol::ProtocolFailure::InvalidArgument, message, false, true);
        return false;
    };

    if (!edits.isArray() || edits.size() == 0)
    {
        invalid("edits must be a nonempty JSON array of operation objects, not a string or another value.");
        return patches;
    }

    if (edits.size() > maximumEdits)
    {
        error = failure(protocol::ProtocolFailure::CapacityExhausted,
                        "the invocation supplies more edits than the configured bound of " +
                        std::to_string(maximumEdits), false, true);
        return patches;
    }

    const std::string eol = documentEol(document.text);
    const std::size_t totalLines = document.lines.size();

    for (std::size_t index = 0; index < edits.size(); ++index)
    {
        const std::string name = "Edit " + std::to_string(index + 1) + ": ";
        const protocol::Value* element = edits.element(index);

        if (element == nullptr || !element->isObject())
        {
            invalid(name + "each edit must be an operation object.");
            return patches;
        }

        const protocol::Value& edit = *element;

        const protocol::Value* operationValue = edit.member("operation");

        if (operationValue == nullptr || operationValue->isNull())
        {
            invalid(name + "Unknown line operation (no \"operation\" field). Set \"operation\" to one of"
                          " replace, delete, insert_before, insert_after, replace_text.");
            return patches;
        }

        std::string operation;

        if (!operationValue->isString() || !operationValue->asString(operation))
        {
            invalid(name + "operation must be a string; use \"operation\", not \"type\" or \"op\".");
            return patches;
        }

        const bool insertion = operation == "insert_before" || operation == "insert_after";
        const bool substring = operation == "replace_text";

        if (!insertion && !substring && operation != "replace" && operation != "delete")
        {
            invalid(name + "Unknown line operation (\"operation\": " + operation + "). Set \"operation\" to"
                          " one of replace, delete, insert_before, insert_after, replace_text.");
            return patches;
        }

        // The fields this operation accepts; nothing else is read, and no
        // operation falls back to another.
        std::vector<std::string> allowed = { "operation" };

        if (substring)
            allowed = { "operation", "line", "match_scope", "old_text", "content" };
        else if (insertion)
            allowed = { "operation", "line", "content" };
        else
            allowed = { "operation", "line", "start_line", "end_line" };

        if (operation != "delete")
            allowed.push_back("content");

        std::vector<std::string> unexpected;

        for (const std::string& key : edit.keys())
        {
            if (std::find(allowed.begin(), allowed.end(), key) == allowed.end())
                unexpected.push_back(key);
        }

        if (!unexpected.empty())
        {
            std::string joined;
            for (const std::string& key : unexpected)
                joined += (joined.empty() ? "" : ", ") + key;

            std::string allowedJoined;
            for (const std::string& key : allowed)
                allowedJoined += (allowedJoined.empty() ? "" : ", ") + key;

            invalid(name + "Unexpected field" + (unexpected.size() > 1 ? "s" : "") +
                      " for " + operation + " operation: " + joined +
                      ". Allowed fields: " + allowedJoined + ".");
            return patches;
        }

        if (substring)
        {
            const protocol::Value* contentValue = edit.member("content");

            if (contentValue == nullptr || contentValue->isNull() || !contentValue->isString())
            {
                invalid(name + "replace_text needs content as a string; an empty string removes old_text.");
                return patches;
            }

            std::string replacement;
            contentValue->asString(replacement);

            const protocol::Value* oldTextValue = edit.member("old_text");

            if (oldTextValue == nullptr || oldTextValue->isNull() || !oldTextValue->isString())
            {
                invalid(name + "replace_text needs a nonempty old_text.");
                return patches;
            }

            std::string oldText;
            oldTextValue->asString(oldText);

            if (oldText.empty())
            {
                invalid(name + "replace_text needs a nonempty old_text.");
                return patches;
            }

            if (oldText.find('\r') != std::string::npos || oldText.find('\n') != std::string::npos ||
                replacement.find('\r') != std::string::npos || replacement.find('\n') != std::string::npos)
            {
                invalid(name + "replace_text old_text and content cannot hold a carriage return or a"
                          " newline; the match must stay within one line.");
                return patches;
            }

            bool unique = false;

            if (memberIsPresent(edit, "match_scope"))
            {
                std::string scope;
                edit.member("match_scope")->asString(scope);

                if (scope != "unique")
                {
                    invalid(name + "match_scope must be \"unique\" or omitted.");
                    return patches;
                }

                unique = true;
            }

            if (unique && memberIsPresent(edit, "line"))
            {
                invalid(name + "conflicting replace_text targeting: use line for line-specific matching"
                          " or match_scope=\"unique\" for document-wide matching, never both.");
                return patches;
            }

            SourceEditPatch patch;
            patch.operation = "replace_text";
            patch.editIndex = static_cast<int>(index) + 1;
            patch.text = replacement;

            if (unique)
            {
                std::size_t firstOffset = 0;
                const std::size_t count = countOccurrences(document.text, oldText, firstOffset);

                if (count == 0)
                {
                    invalid(name + "replace_text found no exact, case-sensitive match for old_text in the"
                              " fingerprint-verified document snapshot. Nothing was changed.");
                    return patches;
                }

                if (count > 1)
                {
                    std::vector<long long> candidateLines;
                    bool omitted = false;

                    for (std::size_t from = 0; from <= document.text.size() - oldText.size();)
                    {
                        const std::size_t offset = document.text.find(oldText, from);

                        if (offset == std::string::npos)
                            break;

                        const long long candidate = lineOfOffset(document, offset);

                        if (candidateLines.size() < 20)
                        {
                            if (std::find(candidateLines.begin(), candidateLines.end(), candidate)
                                == candidateLines.end())
                                candidateLines.push_back(candidate);
                        }
                        else
                            omitted = true;

                        from = offset + 1;
                    }

                    std::string joined;
                    for (long long candidate : candidateLines)
                        joined += (joined.empty() ? "" : ", ") + std::to_string(candidate);

                    invalid(name + "replace_text found " + std::to_string(count) +
                              " matching occurrences on candidate line" +
                              (candidateLines.size() > 1 ? "s " : " ") + joined +
                              (omitted ? ", with additional candidate lines omitted" : "") +
                              ". Refine or use line-specific replace_text; nothing was changed.");
                    return patches;
                }

                patch.start = firstOffset;
                patch.end = firstOffset + oldText.size();
                patch.line = lineOfOffset(document, firstOffset);
                patches.push_back(patch);
                continue;
            }

            long long line = 0;

            if (!integerMember(edit, "line", line))
            {
                invalid(name + "replace_text line must be an integer.");
                return patches;
            }

            if (line < 1 || line > static_cast<long long>(totalLines))
            {
                invalid(name + "replace_text needs a line from 1 through " +
                          std::to_string(totalLines) + " in the snapshot expected_hash names.");
                return patches;
            }

            const std::size_t lineStart = document.starts[static_cast<std::size_t>(line) - 1];
            const std::size_t lineEnd = document.ends[static_cast<std::size_t>(line) - 1];
            const std::string lineContent = document.text.substr(lineStart, lineEnd - lineStart);

            std::size_t matchOffset = 0;
            const std::size_t hits = countOccurrences(lineContent, oldText, matchOffset);

            if (hits == 0)
            {
                std::vector<long long> elsewhere;

                for (std::size_t other = 0; other < document.lines.size(); ++other)
                {
                    if (static_cast<long long>(other) + 1 == line)
                        continue;

                    if (document.lines[other].find(oldText) != std::string::npos)
                        elsewhere.push_back(static_cast<long long>(other) + 1);
                }

                std::string note;

                if (!elsewhere.empty())
                {
                    std::string joined;
                    for (long long entry : elsewhere)
                        joined += (joined.empty() ? "" : ", ") + std::to_string(entry);

                    note = std::string(" (it is on line") + (elsewhere.size() > 1 ? "s " : " ") + joined + ")";
                }

                invalid(name + "old_text is not on line " + std::to_string(line) + note +
                          ". Matching is literal and case-sensitive, and no other line is searched."
                          " Nothing was changed.");
                return patches;
            }

            if (hits > 1)
            {
                invalid(name + "old_text occurs " + std::to_string(hits) +
                          " times on line " + std::to_string(line) +
                          ", so it names no single target. Use a substring that matches once; nothing"
                          " was changed.");
                return patches;
            }

            patch.start = lineStart + matchOffset;
            patch.end = patch.start + oldText.size();
            patch.line = line;
            patches.push_back(patch);
            continue;
        }

        std::string content;

        if (operation != "delete")
        {
            // Mission 20: content accepts an ordinary multiline string — the
            // preferred shape — or the legacy array of complete lines. A string's
            // newlines are preserved as line separators and its lines are rejoined
            // with the document's own line ending, so indentation, blank lines and
            // intended source formatting survive exactly. A trailing newline is not
            // an extra line. The array shape stays accepted unchanged.
            const protocol::Value* contentValue = edit.member("content");

            if (contentValue == nullptr || contentValue->isNull())
            {
                invalid(name + "content is mandatory for " + operation + "; supply an ordinary"
                          " multiline string, for example \"content\": \"first line\nsecond line\n\","
                          " or the legacy array of complete lines. Use delete to remove lines.");
                return patches;
            }

            std::vector<std::string> contentLines;

            if (contentValue->isString())
            {
                std::string contentText;
                contentValue->asString(contentText);

                if (contentText.empty())
                {
                    invalid(name + "content must not be empty; use delete to remove lines.");
                    return patches;
                }

                contentLines = splitSourceDocument(contentText).lines;
            }
            else if (contentValue->isArray() && contentValue->size() > 0)
            {
                for (const protocol::Value& line : contentValue->elements())
                {
                    if (!line.isString())
                    {
                        invalid("content must be a nonempty array of complete lines without newline"
                                " characters; use delete to remove lines.");
                        return patches;
                    }

                    std::string lineText;
                    line.asString(lineText);

                    if (lineText.find('\r') != std::string::npos || lineText.find('\n') != std::string::npos)
                    {
                        invalid("content lines cannot hold a carriage return or a newline; send complete"
                                " lines and use delete to remove lines.");
                        return patches;
                    }

                    contentLines.push_back(lineText);
                }
            }
            else
            {
                invalid(name + "content must be a string or a nonempty array of complete lines."
                        " An ordinary multiline string is preferred, for example"
                        " \"content\": \"first line\nsecond line\n\"; use delete to remove lines.");
                return patches;
            }

            for (std::size_t position = 0; position < contentLines.size(); ++position)
            {
                if (position != 0)
                    content += eol;

                content += contentLines[position];
            }
        }

        if (insertion)
        {
            const bool before = operation == "insert_before";
            long long line = 0;

            if (!integerMember(edit, "line", line))
            {
                invalid(name + operation + " line must be an integer.");
                return patches;
            }

            const long long minimum = before ? 1 : (totalLines > 0 ? 1 : 0);
            const long long maximum = before ? static_cast<long long>(totalLines) + 1
                                             : static_cast<long long>(totalLines);

            if (line < minimum || line > maximum)
            {
                invalid(name + "Invalid insertion line; expected " + std::to_string(minimum) +
                          " through " + std::to_string(maximum) + ".");
                return patches;
            }

            SourceEditPatch patch;
            patch.operation = operation;
            patch.editIndex = static_cast<int>(index) + 1;
            patch.line = line;

            if (document.text.empty())
            {
                patch.text = content;
                patches.push_back(patch);
                continue;
            }

            const long long boundary = before ? line - 1 : line;
            const std::size_t offset =
                boundary < static_cast<long long>(document.lines.size())
                    ? document.starts[static_cast<std::size_t>(boundary)]
                    : document.text.size();

            patch.start = offset;
            patch.end = offset;

            // The inserted lines carry the document's own line ending, and an
            // insertion after an unterminated last line terminates that line.
            patch.text = (boundary < static_cast<long long>(document.lines.size()) ||
                          document.terminated) ? content + eol : eol + content;

            patches.push_back(patch);
            continue;
        }

        const bool hasLine = memberIsPresent(edit, "line");
        const bool hasStart = memberIsPresent(edit, "start_line");
        const bool hasEnd = memberIsPresent(edit, "end_line");

        if (hasLine && (hasStart || hasEnd))
        {
            invalid(name + "Ambiguous inclusive range: use line as shorthand for start_line=end_line,"
                      " or use start_line and end_line, never combine line with either range field.");
            return patches;
        }

        long long startLine = 0;
        long long endLine = 0;

        if (hasLine)
        {
            if (!integerMember(edit, "line", startLine))
            {
                invalid(name + "line must be an integer.");
                return patches;
            }

            if (startLine < 1 || startLine > static_cast<long long>(totalLines))
            {
                invalid(name + "Invalid line shorthand; expected 1 through " +
                          std::to_string(totalLines) + ".");
                return patches;
            }

            endLine = startLine;
        }
        else
        {
            if (!hasStart || !hasEnd)
            {
                invalid(name + "Invalid inclusive range: replace and delete require start_line and"
                          " end_line, or line as shorthand for both.");
                return patches;
            }

            if (!integerMember(edit, "start_line", startLine) ||
                !integerMember(edit, "end_line", endLine))
            {
                invalid(name + "start_line and end_line must be integers.");
                return patches;
            }

            if (startLine < 1 || startLine > static_cast<long long>(totalLines) ||
                endLine < startLine || endLine > static_cast<long long>(totalLines))
            {
                invalid(name + "Invalid inclusive range; expected lines 1 through " +
                          std::to_string(totalLines) + ".");
                return patches;
            }
        }

        SourceEditPatch patch;
        patch.operation = operation;
        patch.editIndex = static_cast<int>(index) + 1;
        patch.startLine = startLine;
        patch.endLine = endLine;

        patch.start = document.starts[static_cast<std::size_t>(startLine) - 1];
        patch.end = document.ends[static_cast<std::size_t>(endLine) - 1];

        if (operation == "delete")
        {
            // Removing an unterminated last line also removes its preceding separator.
            if (endLine == static_cast<long long>(totalLines) && !document.terminated &&
                patch.start > 0)
            {
                if (patch.start >= 2 && document.text.compare(patch.start - 2, 2, "\r\n") == 0)
                    patch.start -= 2;
                else
                    patch.start -= 1;
            }

            patch.text = std::string();
            patches.push_back(patch);
            continue;
        }

        patch.text = content + ((patch.end < document.text.size() || document.terminated)
                                ? eol : std::string());

        patches.push_back(patch);
    }

    // Deterministic ordering and overlap rejection, exactly as the legacy
    // semantics: edits that overlap or insert at the same or touched boundary
    // are refused rather than accommodated.
    std::stable_sort(patches.begin(), patches.end(),
                     [](const SourceEditPatch& left, const SourceEditPatch& right)
                     {
                         return left.start < right.start ||
                                (left.start == right.start && left.end < right.end);
                     });

    for (std::size_t position = 1; position < patches.size(); ++position)
    {
        const SourceEditPatch& previous = patches[position - 1];
        const SourceEditPatch& current = patches[position];

        if (current.start < previous.end ||
            (current.start == previous.end &&
             (previous.start == previous.end || current.start == current.end)))
        {
            error = failure(protocol::ProtocolFailure::InvalidArgument,
                            "Edits overlap or insert at the same/touched boundary. Combine them"
                            " into one operation; nothing was changed.", false, true);
            return std::vector<SourceEditPatch>();
        }
    }

    // Every range addresses the snapshot expected_hash names, so the order
    // applied is normalised bottom-to-top.
    std::reverse(patches.begin(), patches.end());

    return patches;
}

// Applies the patches, already normalised bottom-to-top, to the original text.
std::string applySourcePatches(const std::string& text, const std::vector<SourceEditPatch>& patches)
{
    std::string result = text;

    for (const SourceEditPatch& patch : patches)
        result = result.substr(0, patch.start) + patch.text + result.substr(patch.end);

    return result;
}

// The expected_hash precondition (Mission 20): absent and unusable are each
// reported as they are; a stale fingerprint is distinguished from an unusable
// one so the committed-history EXISTS recovery can run for it. The stale
// report still names the current fingerprint for recovery.
enum class FingerprintVerdict
{
    // The supplied fingerprint matches the current document bytes.
    Match,

    // No fingerprint was supplied.
    Missing,

    // The fingerprint is unusable: an unsupported algorithm or malformed digest.
    Unusable,

    // The fingerprint is well formed but does not match the current document.
    Stale
};

FingerprintVerdict resolveExpectedFingerprint(const std::string& fingerprint, const std::string& text,
                                              std::string& detail)
{
    detail.clear();

    if (fingerprint.empty())
        return FingerprintVerdict::Missing;

    std::string message;

    if (!verifyContentFingerprint(text, fingerprint, message))
    {
        if (!message.empty())
        {
            detail = message;
            return FingerprintVerdict::Unusable;
        }

        return FingerprintVerdict::Stale;
    }

    return FingerprintVerdict::Match;
}

// The refusal of an unusable or missing expected_hash, exactly as before.
protocol::ProtocolError expectedHashRefusal(FingerprintVerdict verdict, const std::string& detail)
{
    if (verdict == FingerprintVerdict::Missing)
        return failure(protocol::ProtocolFailure::InvalidArgument,
                        "expected_hash is mandatory; supply the whole-document fingerprint"
                        " from file.read.", false, true);

    return failure(protocol::ProtocolFailure::InvalidArgument,
                    "the expected_hash is not a usable content fingerprint: " + detail,
                    false, true);
}

// The stale refusal retained when no committed-history match exists: it names
// the current fingerprint for recovery.
protocol::ProtocolError staleFingerprintRefusal(const std::string& fingerprint, const std::string& text)
{
    return failure(protocol::ProtocolFailure::InvalidArgument,
                    "the file changed since the fingerprint was taken: expected " + fingerprint +
                    ", current " + contentFingerprint(text) +
                    ". Reread the file and use the current fingerprint; no changes were applied.",
                    false, true);
}

// The warning carried in the result when a stale fingerprint is recovered
// through the committed WAS records (Mission 20).
const char* staleFingerprintWarning =
    "WARNING: Your supplied file fingerprint was stale.\n"
    "Reading the file before further edits is recommended\n"
    "to prevent errors.";

// The atomic replacement: the complete content is written to a temporary file
// in the target's own directory, synchronised, and renamed over the target.
// A failure before the rename leaves the target untouched; the temporary file
// is removed. Nothing is partially modified.
std::atomic<std::uint64_t> temporarySequence{ 0 };

bool writeAtomically(const std::string& path, const std::string& content, std::string& message)
{
    message.clear();

    const std::string temporary = path + ".alice-file-edit-" +
        std::to_string(static_cast<unsigned long>(::getpid())) + "-" +
        std::to_string(temporarySequence.fetch_add(1));

    std::FILE* file = std::fopen(temporary.c_str(), "wb");

    if (file == nullptr)
    {
        message = "the temporary file could not be created: " + temporary +
                  " (" + posixError(errno) + ")";
        return false;
    }

    const std::size_t written = std::fwrite(content.data(), 1, content.size(), file);
    const bool flushed = std::fflush(file) == 0;
    const bool synchronised = ::fsync(::fileno(file)) == 0;

    std::fclose(file);

    if (written != content.size() || !flushed)
    {
        std::remove(temporary.c_str());
        message = "the content could not be written completely to " + temporary;
        return false;
    }

    if (!synchronised)
    {
        std::remove(temporary.c_str());
        message = "the content could not be synchronised: " + posixError(errno);
        return false;
    }

    if (::rename(temporary.c_str(), path.c_str()) != 0)
    {
        std::remove(temporary.c_str());
        message = "the replacement could not be committed to " + path +
                  " (" + posixError(errno) + ")";
        return false;
    }

    return true;
}

// Reads the whole file within the configured read bound. A file beyond it, a
// nonexistent file and an unreadable file are each reported as they are.
protocol::ProtocolError readWholeSourceFile(const std::string& path, std::size_t maximumBytes,
                                            std::string& text)
{
    std::error_code sizeError;
    const std::uintmax_t size = std::filesystem::file_size(path, sizeError);

    if (!sizeError && size > maximumBytes)
        return failure(protocol::ProtocolFailure::CapacityExhausted,
                        "the file exceeds the configured read bound of " +
                        std::to_string(maximumBytes) + " bytes: " + path, false, false);

    std::FILE* file = std::fopen(path.c_str(), "rb");

    if (file == nullptr)
    {
        const int code = errno;

        return failure(code == ENOENT ? protocol::ProtocolFailure::NotFound
                                      : protocol::ProtocolFailure::Internal,
                        code == ENOENT ? "no such file: " + path
                                       : "the file could not be opened: " + path +
                                         " (" + posixError(code) + ")",
                        false, code == ENOENT ? false : true);
    }

    text.clear();

    std::vector<char> buffer(64u * 1024u);

    while (true)
    {
        const std::size_t read = std::fread(buffer.data(), 1, buffer.size(), file);
        text.append(buffer.data(), read);

        if (ferror(file) != 0)
        {
            std::fclose(file);
            return failure(protocol::ProtocolFailure::Internal,
                            "the file could not be read completely: " + path, true, true);
        }

        if (read < buffer.size())
            break;
    }

    std::fclose(file);

    return failure(protocol::ProtocolFailure::None, std::string(), false, false);
}
    // Close the anonymous namespace: the execution and capability definitions below
    // belong to the capability namespace itself.
}

// ---------------------------------------------------------------------------
// The consolidated native file-manipulation execution (Mission 8)
//
// One independent execution state machine per invocation, serving the write,
// edit, append, delete, move, copy, list and stat operations of the file
// namespace. It owns its identity, state, timing, result and cleanup. Fingerprint-
// guarded operations verify the whole-document fingerprint established by
// file.read against the canonical path; a stale fingerprint is recovered through
// one SQL EXISTS query on the committed WAS records when it was previously
// issued for the same session and canonical path, with an explicit warning, and
// is otherwise refused. Every committed change is atomic: the complete content
// is written to a temporary file in the target's own directory, synchronised and
// renamed over the target, so a failure before the rename leaves the target
// untouched and nothing is partially modified.
// ---------------------------------------------------------------------------

FileManipulationWorker::FileManipulationWorker(const StateMachineList& machines,
                                               FileManipulationSettings settings,
                                               NativeFileManipulationCapability* owner,
                                               FileOperation operation,
                                               std::string path,
                                               protocol::Value arguments,
                                               std::string correlationId,
                                               protocol::InvocationEmitter* emitter,
                                               std::string sessionId)
    : machines_(machines),
      settings_(std::move(settings)),
      owner_(owner),
      operation_(operation),
      path_(std::move(path)),
      arguments_(std::move(arguments)),
      correlationId_(std::move(correlationId)),
      emitter_(emitter),
      sessionId_(std::move(sessionId))
{
    state = fileManipulation::VALIDATE;
}

FileManipulationWorker::~FileManipulationWorker() = default;

std::string FileManipulationWorker::implementationName() const
{
    return "file-manipulation-execution";
}

std::string FileManipulationWorker::describeState(StateValue value) const
{
    switch (value)
    {
        case fileManipulation::VALIDATE:
            return "file:VALIDATE";

        case fileManipulation::EXECUTE:
            return "file:EXECUTE";

        case fileManipulation::STALE_CHECK:
            return "file:STALE_CHECK";

        case fileManipulation::SETTLE:
            return "file:SETTLE";

        case alice::engine::system::SHUTDOWN:
            return "system:SHUTDOWN";

        case alice::engine::system::ERROR:
            return "system:ERROR";

        case alice::engine::system::FINISHED:
            return "system:FINISHED";

        default:
            return "file:unknown";
    }
}

FileOperation FileManipulationWorker::operation() const
{
    return operation_;
}

std::string FileManipulationWorker::path() const
{
    return path_;
}

void FileManipulationWorker::requestCancellation()
{
    // A request, not an assertion. The execution reports what actually happened.
    cancellationRequested_.store(true);
}

bool FileManipulationWorker::cancellationRequested() const
{
    return cancellationRequested_.load();
}

bool FileManipulationWorker::settled() const
{
    return settled_;
}

protocol::InvocationOutcome FileManipulationWorker::outcome() const
{
    return outcome_;
}

bool FileManipulationWorker::timedOut() const
{
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - enteredAt_);

    return elapsed >= settings_.operationTimeout;
}

void FileManipulationWorker::validate()
{
    if (path_.empty())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "a file operation requires a path", false, true);
        return;
    }

    // A relative path resolves against the resolved project workspace or the
    // configured base directory. An absolute path is used exactly as supplied.
    if (!std::filesystem::path(path_).is_absolute() && !settings_.baseDirectory.empty())
        path_ = (std::filesystem::path(settings_.baseDirectory) / std::filesystem::path(path_))
                    .lexically_normal().string();
}

void FileManipulationWorker::executeOperation()
{
    switch (operation_)
    {
        case FileOperation::Write:
            executeWrite();
            break;

        case FileOperation::Edit:
            executeEdit();
            break;

        case FileOperation::Append:
            executeAppend();
            break;

        case FileOperation::Delete:
            executeDelete();
            break;

        case FileOperation::Move:
            executeMove();
            break;

        case FileOperation::Copy:
            executeCopy();
            break;

        case FileOperation::List:
            executeList();
            break;

        case FileOperation::Stat:
            executeStat();
            break;

        default:
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::UnknownOperation,
                                     "the file capability does not provide this operation",
                                     false, false);
    }
}

// The whole-file creation and replacement operation. An absent file is created
// directly; an existing file is replaced only against its verified fingerprint.
// The superseded create-or-refuse and fingerprint-guarded replace semantics are
// reconciled into this one authoritative operation.
void FileManipulationWorker::executeWrite()
{
    std::error_code existenceError;

    // A guarded replacement names a fingerprint, so it applies only to an
    // existing file: an absent file is reported as such rather than created
    // behind a fingerprint that names no document.
    const bool guardedReplacement = !stringArgument(arguments_, "expected_hash", std::string()).empty();

    if (!std::filesystem::exists(path_, existenceError))
    {
        if (guardedReplacement)
        {
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::NotFound,
                                     "no such file: " + path_ +
                                     "; use file.write without expected_hash to create it",
                                     false, false);
            return;
        }
        const std::string content = stringArgument(arguments_, "content", std::string());

        if (content.size() > settings_.maximumWriteBytes)
        {
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::CapacityExhausted,
                                     "the content exceeds the configured write bound of " +
                                     std::to_string(settings_.maximumWriteBytes) + " bytes",
                                     false, false);
            return;
        }

        std::string message;

        if (!writeAtomically(path_, content, message))
        {
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                     "the file could not be created: " + message, false, true);
            return;
        }

        const SourceDocument document = splitSourceDocument(content);

        protocol::Value result = protocol::Value::object();
        result.setMember("path", protocol::Value::text(path_));
        result.setMember("bytes", protocol::Value::integer(static_cast<std::int64_t>(content.size())));
        result.setMember("content_hash", protocol::Value::text(contentFingerprint(content)));
        result.setMember("total_lines", protocol::Value::integer(static_cast<std::int64_t>(document.lines.size())));
        result.setMember("created", protocol::Value::boolean(true));
        result.setMember("atomic", protocol::Value::boolean(true));

        outcome_.succeeded = true;
        outcome_.resultType = "file_write";
        outcome_.result = std::move(result);
        return;
    }

    // An existing file: replacement is guarded by the whole-document fingerprint
    // established by file.read. expected_hash is mandatory here.
    std::string text;
    protocol::ProtocolError error = readWholeSourceFile(path_, settings_.maximumReadBytes, text);

    if (!error.isNone())
    {
        outcome_.succeeded = false;
        outcome_.error = std::move(error);
        return;
    }

    resolveFingerprint(stringArgument(arguments_, "expected_hash", std::string()), text);

    if (outcome_.error.isNone() && !staleCheckPending_)
        performWrite(text, std::string());
}

// The whole-content replacement performed against the current text, with the
// warning carried when the fingerprint was stale but recovered.
void FileManipulationWorker::performWrite(const std::string& text, const std::string& warning)
{
    const std::string content = stringArgument(arguments_, "content", std::string());

    if (content.size() > settings_.maximumWriteBytes)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::CapacityExhausted,
                                 "the content exceeds the configured write bound of " +
                                 std::to_string(settings_.maximumWriteBytes) + " bytes",
                                 false, false);
        return;
    }

    std::string message;

    if (!writeAtomically(path_, content, message))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the replacement could not be committed: " + message,
                                 false, true);
        return;
    }

    const SourceDocument document = splitSourceDocument(content);

    protocol::Value result = protocol::Value::object();
    result.setMember("path", protocol::Value::text(path_));
    result.setMember("previous_hash", protocol::Value::text(contentFingerprint(text)));
    result.setMember("content_hash", protocol::Value::text(contentFingerprint(content)));
    result.setMember("bytes", protocol::Value::integer(static_cast<std::int64_t>(content.size())));
    result.setMember("total_lines", protocol::Value::integer(static_cast<std::int64_t>(document.lines.size())));
    result.setMember("atomic", protocol::Value::boolean(true));

    if (!warning.empty())
        result.setMember("warning", protocol::Value::text(warning));

    outcome_.succeeded = true;
    outcome_.resultType = "file_write";
    outcome_.result = std::move(result);
}

// Mission 20: the shared stale-fingerprint resolution for the mutating
// operations. When the supplied fingerprint matches, the operation proceeds
// normally and no history query happens. When it is stale, one SQL EXISTS query
// against the committed WAS records establishes whether the fingerprint was
// previously issued by a successful native file operation for the same session
// and canonical path. A match proceeds against the current file with the
// warning; no match retains the refusal.
void FileManipulationWorker::resolveFingerprint(const std::string& expected, const std::string& text)
{
    std::string detail;
    const FingerprintVerdict verdict = resolveExpectedFingerprint(expected, text, detail);

    if (verdict == FingerprintVerdict::Match)
    {
        staleCheckPending_ = false;
        return;
    }

    if (verdict == FingerprintVerdict::Missing || verdict == FingerprintVerdict::Unusable)
    {
        outcome_.succeeded = false;
        outcome_.error = expectedHashRefusal(verdict, detail);
        return;
    }

    // Stale. The operator-controlled policy (Mission 10) decides whether the
    // committed-history recovery is attempted at all.
    //
    // When recovery is disabled, the supplied fingerprint must match the current
    // file: a stale fingerprint is refused with actionable recovery guidance and
    // never silently recovered. No history query runs in this mode.
    if (!settings_.allowStaleFingerprintRecovery)
    {
        outcome_.succeeded = false;
        outcome_.error = staleFingerprintRefusal(expected, text);
        return;
    }

    // Recovery enabled: the committed-history EXISTS recovery runs when a store
    // and a session identity are available; otherwise the refusal stands.
    std::shared_ptr<session::SessionStore> store;

    if (settings_.sessionStoreResolver != nullptr && !sessionId_.empty())
        store = settings_.sessionStoreResolver(sessionId_);

    if (store == nullptr)
    {
        outcome_.succeeded = false;
        outcome_.error = staleFingerprintRefusal(expected, text);
        return;
    }

    pendingText_ = text;
    staleStore_ = std::move(store);
    staleOwner_ = "file-stale-" + correlationId_;

    staleSubmission_ = staleStore_->fingerprintPreviouslyIssued(
        sessionId_, expected, path_, staleOwner_);

    if (!staleSubmission_.submitted())
    {
        outcome_.succeeded = false;
        outcome_.error = staleFingerprintRefusal(expected, text);
        return;
    }

    staleCheckPending_ = true;
}

// The coordinated edit performed against the current text, with the warning
// carried when the fingerprint was stale but recovered.
void FileManipulationWorker::performEdit(const std::string& text, const std::string& warning)
{
    const protocol::Value* editsValue = arguments_.member("edits");

    if (editsValue == nullptr || editsValue->isNull())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "edits is mandatory: a nonempty array of operation objects"
                                 " against the snapshot expected_hash names.", false, true);
        return;
    }

    const SourceDocument document = splitSourceDocument(text);

    protocol::ProtocolError planError;
    const std::vector<SourceEditPatch> patches =
        planSourceEdits(document, *editsValue, settings_.maximumEdits, planError);

    if (!planError.isNone())
    {
        outcome_.succeeded = false;
        outcome_.error = std::move(planError);
        return;
    }

    const std::string patched = applySourcePatches(document.text, patches);

    if (patched == document.text)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "No mutation was performed because the edits would leave the file"
                                 " content unchanged. Current fingerprint: " + contentFingerprint(text),
                                 false, false);
        return;
    }

    if (patched.size() > settings_.maximumWriteBytes)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::CapacityExhausted,
                                 "the edited content exceeds the configured write bound of " +
                                 std::to_string(settings_.maximumWriteBytes) + " bytes",
                                 false, false);
        return;
    }

    std::string message;

    if (!writeAtomically(path_, patched, message))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the edit could not be committed: " + message, false, true);
        return;
    }

    const SourceDocument resulting = splitSourceDocument(patched);

    // The changes actually applied, reported in the order the edits were
    // supplied, with their resolved coordinates in the original snapshot.
    std::vector<SourceEditPatch> ordered = patches;

    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const SourceEditPatch& left, const SourceEditPatch& right)
                     {
                         return left.editIndex < right.editIndex;
                     });

    protocol::Value changes = protocol::Value::array(std::vector<protocol::Value>());

    for (const SourceEditPatch& patch : ordered)
    {
        protocol::Value change = protocol::Value::object();
        change.setMember("index", protocol::Value::integer(patch.editIndex));
        change.setMember("operation", protocol::Value::text(patch.operation));

        if (patch.operation == "replace" || patch.operation == "delete")
        {
            change.setMember("start_line", protocol::Value::integer(patch.startLine));
            change.setMember("end_line", protocol::Value::integer(patch.endLine));
        }
        else
            change.setMember("line", protocol::Value::integer(patch.line));

        changes.push(std::move(change));
    }

    protocol::Value result = protocol::Value::object();
    result.setMember("path", protocol::Value::text(path_));
    result.setMember("previous_hash", protocol::Value::text(contentFingerprint(text)));
    result.setMember("content_hash", protocol::Value::text(contentFingerprint(patched)));
    result.setMember("bytes", protocol::Value::integer(static_cast<std::int64_t>(patched.size())));
    result.setMember("total_lines", protocol::Value::integer(static_cast<std::int64_t>(resulting.lines.size())));
    result.setMember("eol", protocol::Value::text(documentEol(text)));
    result.setMember("edits_applied", protocol::Value::integer(static_cast<std::int64_t>(patches.size())));
    result.setMember("changes", std::move(changes));
    result.setMember("atomic", protocol::Value::boolean(true));

    if (!warning.empty())
        result.setMember("warning", protocol::Value::text(warning));

    outcome_.succeeded = true;
    outcome_.resultType = "file_edit";
    outcome_.result = std::move(result);
}

void FileManipulationWorker::executeEdit()
{
    std::string text;
    protocol::ProtocolError error = readWholeSourceFile(path_, settings_.maximumReadBytes, text);

    if (!error.isNone())
    {
        if (error.failure == protocol::ProtocolFailure::NotFound)
            error.message = "no such file: " + path_ + "; use file.write to create it";

        outcome_.succeeded = false;
        outcome_.error = std::move(error);
        return;
    }

    resolveFingerprint(stringArgument(arguments_, "expected_hash", std::string()), text);

    if (outcome_.error.isNone() && !staleCheckPending_)
        performEdit(text, std::string());
}

// The append performed against the current text, with the warning carried when
// the fingerprint was stale but recovered.
void FileManipulationWorker::performAppend(const std::string& text, const std::string& warning)
{
    const std::string content = stringArgument(arguments_, "content", std::string());

    if (content.size() > settings_.maximumWriteBytes)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::CapacityExhausted,
                                 "the content exceeds the configured write bound of " +
                                 std::to_string(settings_.maximumWriteBytes) + " bytes",
                                 false, false);
        return;
    }

    // The appended content stays distinct from the existing lines: an existing
    // document without a terminal newline is terminated first, and appended
    // content is itself terminated so the next append starts on its own line.
    std::string appended = content;

    if (!text.empty())
    {
        const SourceDocument existing = splitSourceDocument(text);

        if (!existing.terminated)
            appended = documentEol(text) + appended;

        if (!appended.empty() && appended.back() != '\n' && appended.back() != '\r')
            appended += documentEol(text);
    }

    const std::string resultText = text + appended;

    if (resultText.size() > settings_.maximumWriteBytes)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::CapacityExhausted,
                                 "the appended content exceeds the configured write bound of " +
                                 std::to_string(settings_.maximumWriteBytes) + " bytes",
                                 false, false);
        return;
    }

    std::string message;

    if (!writeAtomically(path_, resultText, message))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the append could not be committed: " + message, false, true);
        return;
    }

    const SourceDocument document = splitSourceDocument(resultText);

    protocol::Value result = protocol::Value::object();
    result.setMember("path", protocol::Value::text(path_));
    result.setMember("previous_hash", protocol::Value::text(contentFingerprint(text)));
    result.setMember("content_hash", protocol::Value::text(contentFingerprint(resultText)));
    result.setMember("bytes", protocol::Value::integer(static_cast<std::int64_t>(resultText.size())));
    result.setMember("total_lines", protocol::Value::integer(static_cast<std::int64_t>(document.lines.size())));
    result.setMember("appended", protocol::Value::boolean(true));
    result.setMember("atomic", protocol::Value::boolean(true));

    if (!warning.empty())
        result.setMember("warning", protocol::Value::text(warning));

    outcome_.succeeded = true;
    outcome_.resultType = "file_append";
    outcome_.result = std::move(result);
}

void FileManipulationWorker::executeAppend()
{
    std::string text;
    protocol::ProtocolError error = readWholeSourceFile(path_, settings_.maximumReadBytes, text);

    if (!error.isNone())
    {
        if (error.failure == protocol::ProtocolFailure::NotFound)
            error.message = "no such file: " + path_ + "; use file.write to create it";

        outcome_.succeeded = false;
        outcome_.error = std::move(error);
        return;
    }

    // expected_hash is optional for append: an absent fingerprint appends
    // directly; a supplied one follows the same match/stale semantics.
    const std::string expected = stringArgument(arguments_, "expected_hash", std::string());

    if (expected.empty())
    {
        performAppend(text, std::string());
        return;
    }

    resolveFingerprint(expected, text);

    if (outcome_.error.isNone() && !staleCheckPending_)
        performAppend(text, std::string());
}

void FileManipulationWorker::executeDelete()
{
    std::error_code error;

    const bool existed = std::filesystem::exists(path_, error);

    if (error)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the path could not be examined: " + path_ + " (" + error.message() + ")",
                                 false, true);
        return;
    }

    if (!existed)
    {
        // A nonexistent file is a real result, reported as such rather than
        // accommodated into a success.
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::NotFound,
                                 "no such file: " + path_, false, false);
        return;
    }

    const bool removed = std::filesystem::remove(path_, error);

    if (!removed)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the file could not be deleted: " + path_ + " (" + error.message() + ")",
                                 true, true);
        return;
    }

    protocol::Value result = protocol::Value::object();
    result.setMember("path", protocol::Value::text(path_));
    result.setMember("deleted", protocol::Value::boolean(true));

    outcome_.succeeded = true;
    outcome_.resultType = "file_delete";
    outcome_.result = std::move(result);
}

void FileManipulationWorker::executeMove()
{
    std::string destination = stringArgument(arguments_, "destination", std::string());

    if (destination.empty())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "move requires a destination path", false, true);
        return;
    }

    if (!std::filesystem::path(destination).is_absolute() && !settings_.baseDirectory.empty())
        destination = (std::filesystem::path(settings_.baseDirectory) / std::filesystem::path(destination))
                        .lexically_normal().string();

    std::error_code error;

    if (!std::filesystem::exists(path_, error))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::NotFound,
                                 "no such file: " + path_, false, false);
        return;
    }

    // The moved file's content is unchanged, so its whole-document fingerprint is
    // read once to report an accurate resulting fingerprint.
    std::string text;
    protocol::ProtocolError readError = readWholeSourceFile(path_, settings_.maximumReadBytes, text);

    if (!readError.isNone())
    {
        outcome_.succeeded = false;
        outcome_.error = std::move(readError);
        return;
    }

    std::filesystem::rename(path_, destination, error);
    const bool moved = !error;

    if (!moved)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the file could not be moved: " + path_ + " to " + destination +
                                 " (" + error.message() + ")", true, true);
        return;
    }

    protocol::Value result = protocol::Value::object();
    result.setMember("path", protocol::Value::text(path_));
    result.setMember("destination", protocol::Value::text(destination));
    result.setMember("bytes", protocol::Value::integer(static_cast<std::int64_t>(text.size())));
    result.setMember("content_hash", protocol::Value::text(contentFingerprint(text)));
    result.setMember("moved", protocol::Value::boolean(true));

    outcome_.succeeded = true;
    outcome_.resultType = "file_move";
    outcome_.result = std::move(result);
}

void FileManipulationWorker::executeCopy()
{
    std::string destination = stringArgument(arguments_, "destination", std::string());

    if (destination.empty())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "copy requires a destination path", false, true);
        return;
    }

    if (!std::filesystem::path(destination).is_absolute() && !settings_.baseDirectory.empty())
        destination = (std::filesystem::path(settings_.baseDirectory) / std::filesystem::path(destination))
                        .lexically_normal().string();

    std::error_code error;

    if (!std::filesystem::exists(path_, error))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::NotFound,
                                 "no such file: " + path_, false, false);
        return;
    }

    std::string text;
    protocol::ProtocolError readError = readWholeSourceFile(path_, settings_.maximumReadBytes, text);

    if (!readError.isNone())
    {
        outcome_.succeeded = false;
        outcome_.error = std::move(readError);
        return;
    }

    std::string message;

    if (!writeAtomically(destination, text, message))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the copy could not be committed: " + message, false, true);
        return;
    }

    protocol::Value result = protocol::Value::object();
    result.setMember("path", protocol::Value::text(path_));
    result.setMember("destination", protocol::Value::text(destination));
    result.setMember("bytes", protocol::Value::integer(static_cast<std::int64_t>(text.size())));
    result.setMember("content_hash", protocol::Value::text(contentFingerprint(text)));
    result.setMember("copied", protocol::Value::boolean(true));
    result.setMember("atomic", protocol::Value::boolean(true));

    outcome_.succeeded = true;
    outcome_.resultType = "file_copy";
    outcome_.result = std::move(result);
}

void FileManipulationWorker::executeList()
{
    std::error_code error;

    if (!std::filesystem::is_directory(path_, error))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(error ? protocol::ProtocolFailure::Internal
                                      : protocol::ProtocolFailure::NotFound,
                                 error ? "the directory could not be examined: " + path_ + " (" + error.message() + ")"
                                      : "not a directory: " + path_,
                                 false, error ? true : false);
        return;
    }

    const std::size_t bound = boundedRequest(integerArgument(arguments_, "limit",
                                                            static_cast<std::int64_t>(settings_.maximumListEntries)),
                                            settings_.maximumListEntries);
    const std::string pattern = stringArgument(arguments_, "pattern", std::string());

    protocol::Value entries = protocol::Value::array(std::vector<protocol::Value>());
    std::size_t listed = 0;
    std::size_t skipped = 0;

    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(path_, error))
    {
        if (error)
            break;

        const std::string name = entry.path().filename().string();

        if (!pattern.empty() && name.find(pattern) == std::string::npos)
        {
            ++skipped;
            continue;
        }

        if (listed >= bound)
        {
            ++skipped;
            continue;
        }

        protocol::Value item = protocol::Value::object();
        item.setMember("name", protocol::Value::text(name));
        item.setMember("isDirectory", protocol::Value::boolean(entry.is_directory()));
        item.setMember("isRegular", protocol::Value::boolean(entry.is_regular_file()));

        std::error_code sizeError;
        const std::uintmax_t size = entry.is_regular_file() ? entry.file_size(sizeError) : 0;
        const std::int64_t asInteger = static_cast<std::int64_t>(size);

        if (!sizeError && protocol::integerIsExactlyRepresentable(asInteger))
            item.setMember("sizeBytes", protocol::Value::integer(asInteger));

        entries.push(std::move(item));
        ++listed;
    }

    protocol::Value result = protocol::Value::object();
    result.setMember("path", protocol::Value::text(path_));
    result.setMember("entries", std::move(entries));
    result.setMember("count", protocol::Value::integer(static_cast<std::int64_t>(listed)));
    result.setMember("skipped", protocol::Value::integer(static_cast<std::int64_t>(skipped)));
    result.setMember("bounded", protocol::Value::boolean(skipped > 0));

    outcome_.succeeded = true;
    outcome_.resultType = "file_list";
    outcome_.result = std::move(result);
}

void FileManipulationWorker::executeStat()
{
    std::error_code error;

    const std::filesystem::file_status status = std::filesystem::status(path_, error);

    if (error || status.type() == std::filesystem::file_type::not_found)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::NotFound,
                                 "no such file: " + path_, false, false);
        return;
    }

    protocol::Value result = protocol::Value::object();

    result.setMember("path", protocol::Value::text(path_));
    result.setMember("exists", protocol::Value::boolean(true));
    result.setMember("isDirectory",
                     protocol::Value::boolean(status.type() == std::filesystem::file_type::directory));
    result.setMember("isRegular",
                     protocol::Value::boolean(status.type() == std::filesystem::file_type::regular));

    std::error_code symlinkError;
    result.setMember("isSymbolicLink", protocol::Value::boolean(std::filesystem::is_symlink(path_, symlinkError)));

    std::uintmax_t size = 0;

    std::error_code sizeError;

    // A regular file's exact size is always reported; a failing stat query
    // leaves the member absent rather than reporting an invented zero.
    if (status.type() == std::filesystem::file_type::regular)
        size = std::filesystem::file_size(path_, sizeError);
    const std::int64_t asInteger = static_cast<std::int64_t>(size);

    if (protocol::integerIsExactlyRepresentable(asInteger))
        result.setMember("sizeBytes", protocol::Value::integer(asInteger));

    std::error_code timeError;
    const auto written = std::filesystem::last_write_time(path_, timeError);

    if (!timeError)
    {
        const std::int64_t milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
            written.time_since_epoch()).count();

        if (protocol::integerIsExactlyRepresentable(milliseconds))
            result.setMember("modifiedAtMs", protocol::Value::integer(milliseconds));
    }

    outcome_.succeeded = true;
    outcome_.resultType = "file_stat";
    outcome_.result = std::move(result);
}

void FileManipulationWorker::settle(const protocol::InvocationOutcome& settledOutcome)
{
    if (settled_)
        return;

    settled_ = true;
    outcome_ = settledOutcome;

    if (emitter_ != nullptr && !correlationId_.empty())
        emitter_->settle(correlationId_, outcome_);

    if (owner_ != nullptr)
        owner_->recordExecutionSettled();
}

void FileManipulationWorker::execute()
{
    switch (state)
    {
        case fileManipulation::VALIDATE:
        {
            validate();

            if (!outcome_.error.isNone())
                state = fileManipulation::SETTLE;
            else
            {
                enteredAt_ = std::chrono::steady_clock::now();
                state = fileManipulation::EXECUTE;
            }
        }

        break;

        case fileManipulation::EXECUTE:
        {
            if (cancellationRequested_.load())
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Cancelled,
                                         "the file-manipulation execution was cancelled",
                                         false, false);

                state = fileManipulation::SETTLE;

                break;
            }

            if (timedOut())
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file-manipulation execution exceeded its own timeout of " +
                                         std::to_string(settings_.operationTimeout.count()) + " ms",
                                         false, true);

                state = fileManipulation::SETTLE;

                break;
            }

            executeOperation();

            // A stale fingerprint whose committed-history EXISTS query is
            // outstanding moves to its own state; the execution returns
            // promptly while the query runs on the database boundary.
            if (outcome_.error.isNone() && staleCheckPending_)
                state = fileManipulation::STALE_CHECK;
            else
                state = fileManipulation::SETTLE;
        }

        break;

        case fileManipulation::STALE_CHECK:
        {
            if (cancellationRequested_.load())
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Cancelled,
                                         "the file-manipulation execution was cancelled"
                                         " while its stale fingerprint was verified",
                                         false, false);

                state = fileManipulation::SETTLE;

                break;
            }

            if (timedOut())
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file-manipulation execution exceeded its own timeout of " +
                                         std::to_string(settings_.operationTimeout.count()) + " ms"
                                         " while its stale fingerprint was verified",
                                         false, true);

                state = fileManipulation::SETTLE;

                break;
            }

            // Observe the EXISTS query completion. Return promptly while it
            // runs; the machine owns its own waiting.
            database::CompletedOperation record;

            if (!staleStore_->scope()->takeCompletedFor(staleOwner_, record))
                return;

            // The query could not be performed: the refusal stands and is
            // reported by its real reason.
            if (record.status != database::OperationStatus::Succeeded ||
                staleSubmission_.outcome == nullptr || !staleSubmission_.outcome->succeeded)
            {
                outcome_.succeeded = false;
                outcome_.error = staleFingerprintRefusal(
                    stringArgument(arguments_, "expected_hash", std::string()), pendingText_);

                state = fileManipulation::SETTLE;

                break;
            }

            const bool issued = staleSubmission_.outcome->issued;

            staleSubmission_ = session::Submitted<session::SourceFingerprintOutcome>{};
            staleCheckPending_ = false;

            if (!issued)
            {
                // No committed record establishes prior issuance: the
                // fingerprint refusal is retained.
                outcome_.succeeded = false;
                outcome_.error = staleFingerprintRefusal(
                    stringArgument(arguments_, "expected_hash", std::string()), pendingText_);

                state = fileManipulation::SETTLE;

                break;
            }

            // A match exists: the operation proceeds against the current file
            // contents, subject to normal validation, with the warning.
            switch (operation_)
            {
                case FileOperation::Write:
                    performWrite(pendingText_, staleFingerprintWarning);
                    break;

                case FileOperation::Append:
                    performAppend(pendingText_, staleFingerprintWarning);
                    break;

                case FileOperation::Edit:
                    performEdit(pendingText_, staleFingerprintWarning);
                    break;

                default:
                    outcome_.succeeded = false;
                    outcome_.error = failure(protocol::ProtocolFailure::UnknownOperation,
                                             "the file capability does not provide this operation",
                                             false, false);
                    break;
            }

            state = fileManipulation::SETTLE;
        }

        break;

        case fileManipulation::SETTLE:
        {
            settle(outcome_);

            state = alice::engine::system::FINISHED;
        }

        break;

        case alice::engine::system::SHUTDOWN:
        {
            // Shutdown does not relieve an execution of settling its
            // responsibilities.
            if (!settled_)
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file-manipulation execution was shut down before it settled",
                                         false, false);
            }

            state = fileManipulation::SETTLE;
        }

        break;

        case alice::engine::system::ERROR:
        {
            if (!settled_)
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file-manipulation execution entered error handling",
                                         false, false);
            }

            state = fileManipulation::SETTLE;
        }

        break;

        default:
        {
            state = alice::engine::system::ERROR;
        }

        break;
    }
}

// ---------------------------------------------------------------------------
// The consolidated native file-manipulation capability (Mission 8)
//
// One registration describes every file-manipulation operation, served through
// the same universal capability contract as the file-reading and file-search
// capabilities. Reading is deliberately absent: the one authoritative file-
// reading implementation is the file capability's read operation, so no second
// file reader exists here.
// ---------------------------------------------------------------------------

NativeFileManipulationCapability::NativeFileManipulationCapability(StateMachineList& machines,
                                                                   FileManipulationSettings settings)
    : machines_(machines), settings_(std::move(settings))
{
}

const protocol::CapabilityDeclaration& NativeFileManipulationCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;

        declaration.namespaceName = fileNamespace;
        declaration.description =
            "Native file manipulation performed by the C++ engine against the filesystem of the"
            " machine hosting the engine. Whole-file creation and fingerprint-guarded replacement,"
            " coordinated line edits, appends, deletion, movement, copying, directory listing and"
            " path inspection are real operating-system operations, committed atomically. Reading"
            " is provided by the file capability's read operation, so no second file reader exists"
            " here. expected_hash is the whole-document fingerprint from file.read; a stale"
            " fingerprint is recovered through the committed WAS records when it was previously"
            " issued for the same file, with an explicit warning, and is otherwise refused. Every"
            " successful operation returns the resulting fingerprint.";
        declaration.origin = nativeHostingOrigin;

        declaration.operations.push_back(operation(
            "write",
            "Write a file's complete content atomically. An absent file is created; an existing"
            " file is replaced only against its verified whole-document fingerprint. Example:"
            " {\"path\":\"src/app.py\",\"content\":\"def main():\\n    print(\\\"hi\\\")\\n\"}."
            " To replace an existing file supply expected_hash from file.read. The result reports"
            " the whole-document content_hash of the written file.",
            "file_write",
            {
                parameter("path", "string", "The file to write. Absolute, or relative to the"
                          " session's project workspace.", true),
                parameter("content", "string", "The complete content as an ordinary multiline"
                          " string. Unicode, indentation, blank lines and trailing newline"
                          " semantics are preserved exactly.", true),
                parameter("expected_hash", "string", "The whole-document fingerprint from"
                          " file.read. Required to replace an existing file; a stale fingerprint"
                          " is recovered through the committed history when previously issued.",
                          false)
            },
            false));

        declaration.operations.push_back(operation(
            "edit",
            "Apply coordinated line edits against the snapshot expected_hash names. Each edit"
            " object names its operation: replace (one line via \"line\", a range via"
            " \"start_line\" and \"end_line\"), delete (line or range), insert_before /"
            " insert_after (\"line\"), replace_text (\"line\" + \"old_text\", or"
            " \"match_scope\":\"unique\" for document-wide matching). content is an ordinary"
            " multiline string — newlines, indentation and blank lines are preserved exactly —"
            " or the legacy array of complete lines. Example:"
            " {\"path\":\"src/app.py\",\"expected_hash\":\"sha256:...\",\"edits\":["
            "{\"operation\":\"replace\",\"start_line\":2,\"end_line\":3,"
            "\"content\":\"new definition\\n\\tindented body\\n\"}]}. All edits are"
            " validated before the file is modified; overlapping, ambiguous or stale requests are"
            " refused without partial modification. The result reports every applied change and"
            " the resulting content_hash.",
            "file_edit",
            {
                parameter("path", "string", "The file to edit.", true),
                parameter("expected_hash", "string", "The whole-document fingerprint from file.read.", true),
                parameter("edits", "array", "The edit operations. Each names its own fields;"
                          " operation-dependent rules are validated by the operation, and the"
                          " validation names the accepted shape with an example.", true)
            },
            false));

        declaration.operations.push_back(operation(
            "append",
            "Append content to the end of an existing file, atomically. expected_hash is"
            " optional: omit it to append directly, or supply the whole-document fingerprint"
            " from file.read to verify the file is unchanged. Example:"
            " {\"path\":\"src/app.py\",\"content\":\"# notes\\n\"}. The result reports"
            " previous_hash and the resulting content_hash.",
            "file_append",
            {
                parameter("path", "string", "The file to append to. Absolute, or relative to the"
                          " session's project workspace.", true),
                parameter("expected_hash", "string", "The whole-document fingerprint from"
                          " file.read. Optional: append proceeds when it matches or when the"
                          " committed history establishes it was previously issued for this file.",
                          false),
                parameter("content", "string", "The content appended as an ordinary multiline"
                          " string, preserved exactly; the appended content is terminated so the"
                          " next append starts on its own line.", true)
            },
            false));

        declaration.operations.push_back(operation(
            "delete",
            "Delete a file. A nonexistent file is reported as such rather than accommodated.",
            "file_delete",
            {
                parameter("path", "string", "The file to delete.", true)
            },
            false));

        declaration.operations.push_back(operation(
            "move",
            "Move or rename a file. The destination is resolved relative to the session's project"
            " workspace when it is relative. The result reports the source path, the destination"
            " and the moved file's unchanged content_hash.",
            "file_move",
            {
                parameter("path", "string", "The file to move.", true),
                parameter("destination", "string", "The destination path. Absolute, or relative"
                          " to the session's project workspace.", true)
            },
            false));

        declaration.operations.push_back(operation(
            "copy",
            "Copy a file to a destination, committed atomically. The result reports the source"
            " path, the destination and the copied content's content_hash.",
            "file_copy",
            {
                parameter("path", "string", "The file to copy.", true),
                parameter("destination", "string", "The destination path. Absolute, or relative"
                          " to the session's project workspace.", true)
            },
            false));

        declaration.operations.push_back(operation(
            "list",
            "List the entries of a directory, bounded by the requested and configured limits.",
            "file_list",
            {
                parameter("path", "string", "The directory to list.", true),
                parameter("pattern", "string", "A substring each entry name must contain.", false, false),
                parameter("limit", "integer", "The maximum number of entries to report.", false, false)
            },
            false));

        declaration.operations.push_back(operation(
            "stat",
            "Inspect a path: existence, kind, size and last modification.",
            "file_stat",
            {
                parameter("path", "string", "The path to inspect.", true)
            },
            false));

        return declaration;
    }();

    return declared;
}

std::size_t NativeFileManipulationCapability::invocationCount() const
{
    return invocationCount_;
}

std::size_t NativeFileManipulationCapability::spawnedExecutionCount() const
{
    return spawnedExecutionCount_;
}

std::size_t NativeFileManipulationCapability::settledExecutionCount() const
{
    return settledExecutionCount_;
}

std::size_t NativeFileManipulationCapability::refusedExecutionCount() const
{
    return refusedExecutionCount_;
}

std::size_t NativeFileManipulationCapability::deferredRefusalCount() const
{
    return deferredRefusalCount_;
}

std::size_t NativeFileManipulationCapability::maximumConcurrentExecutions() const
{
    return settings_.maximumConcurrentWorkers;
}

void NativeFileManipulationCapability::recordExecutionSettled()
{
    if (inFlight_ > 0)
        --inFlight_;

    ++settledExecutionCount_;
}

protocol::InvocationOutcome NativeFileManipulationCapability::invoke(const protocol::InvocationRequest& request,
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

    // The operation is dispatched on its own name within the namespace, so one
    // registration serves every operation and no separate protocol path exists.
    const std::string suffix = request.operation.size() > std::string(fileNamespace).size() + 1
                                ? request.operation.substr(std::string(fileNamespace).size() + 1)
                                : std::string();

    const FileOperation operation = fileOperationFromName(suffix);

    if (operation == FileOperation::Unknown)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::UnknownOperation,
                        "the file capability does not provide " + request.operation,
                        false, false);
    }

    // The explicit concurrency boundary. An execution beyond it is refused
    // explicitly rather than accommodated.
    if (inFlight_ >= settings_.maximumConcurrentWorkers)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                        "the concurrent file-manipulation execution bound of " +
                        std::to_string(settings_.maximumConcurrentWorkers) + " is exhausted",
                        false, true);
    }

    if (request.emitter == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                        "this invocation provides no emitter to settle its outcome", false, false);
    }

    if (request.correlationId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidMessage,
                        "this invocation carries no correlation identity to settle", false, false);
    }

    // The identity is claimed before any execution is admitted, so an execution
    // can never exist whose outcome has no correlated destination.
    auto workerReference = std::make_shared<std::weak_ptr<FileManipulationWorker>>();

    if (!request.emitter->defer(request.correlationId, [workerReference] {
            const std::shared_ptr<FileManipulationWorker> execution = workerReference->lock();

            if (execution != nullptr)
                execution->requestCancellation();
        }))
    {
        ++deferredRefusalCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                        "the deferred settlement capacity is exhausted", false, true);
    }

    // Workspace-relative paths resolve against the originating session's
    // project workspace when the association resolves. An absolute path is used
    // exactly as supplied; the engine's process working directory is never
    // consulted.
    FileManipulationSettings workerSettings = settings_;

    if (settings_.workspaceResolver != nullptr && !request.sessionId.empty())
    {
        const projects::WorkspaceResolution resolution =
            settings_.workspaceResolver->resolve(request.sessionId);

        if (resolution.resolved)
            workerSettings.baseDirectory = resolution.workspaceRoot;
    }

    // One independent execution per invocation. It owns its own progression,
    // timing, result and cleanup, and it settles this identity when it finishes.
    const std::shared_ptr<FileManipulationWorker> worker = machines_.create<FileManipulationWorker>(
        machines_, workerSettings, this, operation,
        stringArgument(request.arguments, "path", std::string()),
        request.arguments, request.correlationId, request.emitter, request.sessionId);

    *workerReference = worker;

    ++spawnedExecutionCount_;
    ++inFlight_;

    protocol::InvocationOutcome outcome;

    outcome.deferred = true;

    return outcome;
}


// ---------------------------------------------------------------------------
// The one authoritative native file-reading capability (Mission 3)
//
// One registration through the universal capability contract with a single read
// operation. It accepts a file path and an optional inclusive line range, reads
// the file as real operating-system work progressed in bounded increments on its
// own independent execution state machine, and returns human-readable
// line-numbered plain text together with the canonical path, the whole-document
// content fingerprint, the total line count and the actual returned range. It
// replaces the superseded filesystem.read and source.read readers: exactly one
// file-reading implementation exists.
//
// The structured result keeps path and content_hash as queryable members of the
// committed WAS result content, so SQLite can query the canonical path and
// fingerprint directly and the existing stale-fingerprint recovery used by
// file editing stays compatible.
// ---------------------------------------------------------------------------

bool FileReadSettings::validate(std::string& message) const
{
    message.clear();

    if (maximumReadBytes == 0)
    {
        message = "the read bound must be positive";
        return false;
    }

    if (transferChunkBytes == 0)
    {
        message = "the transfer increment must be positive";
        return false;
    }

    if (maximumConcurrentWorkers == 0)
    {
        message = "the concurrent execution bound must be positive";
        return false;
    }

    if (operationTimeout.count() <= 0)
    {
        message = "the execution timeout must be positive";
        return false;
    }

    return true;
}

FileReadWorker::FileReadWorker(const StateMachineList& machines,
                               FileReadSettings settings,
                               NativeFileReadCapability* owner,
                               std::string path,
                               protocol::Value arguments,
                               std::string correlationId,
                               protocol::InvocationEmitter* emitter,
                               std::string sessionId)
    : machines_(machines),
      settings_(std::move(settings)),
      owner_(owner),
      path_(std::move(path)),
      arguments_(std::move(arguments)),
      correlationId_(std::move(correlationId)),
      emitter_(emitter),
      sessionId_(std::move(sessionId))
{
    state = fileRead::VALIDATE;
}

FileReadWorker::~FileReadWorker()
{
    // Owned runtime resources are released here as well, so an execution that
    // never reached settlement cannot leave a descriptor open.
    closeFile(file_);
}

std::string FileReadWorker::implementationName() const
{
    return "file-read-execution";
}

std::string FileReadWorker::describeState(StateValue value) const
{
    switch (value)
    {
        case fileRead::VALIDATE:
            return "file:VALIDATE";

        case fileRead::EXECUTE:
            return "file:EXECUTE";

        case fileRead::PROGRESS:
            return "file:PROGRESS";

        case fileRead::SETTLE:
            return "file:SETTLE";

        case alice::engine::system::SHUTDOWN:
            return "system:SHUTDOWN";

        case alice::engine::system::ERROR:
            return "system:ERROR";

        case alice::engine::system::FINISHED:
            return "system:FINISHED";

        default:
            return "file:unknown";
    }
}

std::string FileReadWorker::path() const
{
    return path_;
}

void FileReadWorker::requestCancellation()
{
    // A request, not an assertion. The execution reports what actually happened.
    cancellationRequested_.store(true);
}

bool FileReadWorker::cancellationRequested() const
{
    return cancellationRequested_.load();
}

bool FileReadWorker::settled() const
{
    return settled_;
}

protocol::InvocationOutcome FileReadWorker::outcome() const
{
    return outcome_;
}

bool FileReadWorker::timedOut() const
{
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - stateEnteredAt());

    return elapsed >= settings_.operationTimeout;
}

void FileReadWorker::validate()
{
    if (path_.empty())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "a file read requires a path", false, true);
        return;
    }

    // A relative path resolves against the resolved project workspace or the
    // configured base directory. An absolute path is used exactly as supplied.
    if (!std::filesystem::path(path_).is_absolute() && !settings_.baseDirectory.empty())
        path_ = (std::filesystem::path(settings_.baseDirectory) / std::filesystem::path(path_))
                    .lexically_normal().string();
}

void FileReadWorker::executeOperation()
{
    // The inclusive line range is resolved before any file work. Omitted bounds
    // mean the whole file; a supplied bound must be a positive integer.
    long long startLine = 1;
    long long endLine = -1;

    const protocol::Value* startMember = arguments_.member("start_line");

    if (startMember != nullptr && !startMember->isNull())
    {
        std::int64_t integer = 0;

        if (!startMember->isInteger() || !startMember->asInteger(integer))
        {
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                     "start_line must be an integer", false, true);
            return;
        }

        startLine = integer;
    }

    const protocol::Value* endMember = arguments_.member("end_line");

    if (endMember != nullptr && !endMember->isNull())
    {
        std::int64_t integer = 0;

        if (!endMember->isInteger() || !endMember->asInteger(integer))
        {
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                     "end_line must be an integer", false, true);
            return;
        }

        endLine = integer;
    }

    if (startLine < 1 || (endLine != -1 && endLine < startLine))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "start_line and end_line must name a valid inclusive range "
                                 "starting at 1 with end_line at or after start_line",
                                 false, true);
        return;
    }

    // The read accumulates at most the configured bound in bounded increments. A
    // file beyond the bound is read up to the bound and reported as truncated, so a
    // small line range remains readable from a large file and an oversized
    // whole-file read still returns a useful result rather than a blunt refusal.
    // A nonexistent file and an unreadable file are each reported as they are.
    bound_ = settings_.maximumReadBytes;

    file_ = std::fopen(path_.c_str(), "rb");

    if (file_ == nullptr)
    {
        const int code = errno;

        outcome_.succeeded = false;
        outcome_.error = failure(code == ENOENT ? protocol::ProtocolFailure::NotFound
                                                : protocol::ProtocolFailure::Internal,
                                 code == ENOENT ? "no such file: " + path_ +
                                                 "; use file.stat or file.list to confirm the path"
                                                : "the file could not be opened: " + path_ +
                                                  " (" + posixError(code) + ")",
                                 false, code == ENOENT ? false : true);
        return;
    }

    // The blocking read is progressed in bounded increments; this first
    // opportunity reads one chunk and the execution returns promptly.
    progress();
}

void FileReadWorker::progress()
{
    if (cancellationRequested_.load())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Cancelled,
                                 "the file read was cancelled",
                                 transferred_ > 0,
                                 false);
        return;
    }

    if (timedOut())
    {
        // The execution owns its own timeout. It reports the elapsed fact
        // rather than inventing an outcome.
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the file read exceeded its own timeout of " +
                                 std::to_string(settings_.operationTimeout.count()) + " ms",
                                 transferred_ > 0,
                                 true);
        return;
    }

    const std::size_t chunk = settings_.transferChunkBytes;

    std::vector<char> buffer(chunk);
    const std::size_t read = std::fread(buffer.data(), 1, chunk, file_);

    accumulated_.append(buffer.data(), read);
    transferred_ += read;

    if (ferror(file_) != 0)
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the file could not be read completely: " + path_,
                                 transferred_ > 0,
                                 true);
        return;
    }

    // The bounded increment stops at the configured bound: the read accumulates
    // at most the bound and is then assembled, so an oversized read reports a
    // useful truncated result and a small range stays readable from a large file.
    if (read < chunk || accumulated_.size() >= bound_)
    {
        assembleResult();
        return;
    }
}

void FileReadWorker::assembleResult()
{
    // Mission 21: a byte bound never splits a UTF-8 character. The reported
    // text ends at a complete character boundary, and truncation is reported
    // truthfully rather than concealed.
    const std::size_t boundedSize = text::truncateAtCharacterBoundary(
        accumulated_, bound_);
    const bool truncatedByBound = accumulated_.size() > boundedSize;

    const std::string text = accumulated_.substr(0, boundedSize);
    const SourceDocument document = splitSourceDocument(text);
    const std::size_t totalLines = document.lines.size();

    long long startLine = 1;
    long long endLine = static_cast<long long>(totalLines);

    const protocol::Value* startMember = arguments_.member("start_line");

    if (startMember != nullptr && !startMember->isNull())
    {
        std::int64_t integer = 0;

        if (startMember->isInteger() && startMember->asInteger(integer) && integer >= 1)
            startLine = integer;
    }

    const protocol::Value* endMember = arguments_.member("end_line");

    if (endMember != nullptr && !endMember->isNull())
    {
        std::int64_t integer = 0;

        if (endMember->isInteger() && endMember->asInteger(integer))
            endLine = integer;
    }

    if (endLine <= 0 || endLine > static_cast<long long>(totalLines))
        endLine = static_cast<long long>(totalLines);

    // Human-readable, line-numbered plain text. The content is never presented
    // to the model as a JSON-escaped string: each line is its own numbered line.
    std::string rendered;
    rendered.reserve(document.lines.size() * 8 + text.size() + 1);

    for (long long line = startLine; line <= endLine; ++line)
    {
        const std::size_t index = static_cast<std::size_t>(line) - 1;

        rendered += std::to_string(line);
        rendered += ": ";
        rendered += document.lines[index];
        rendered += "\n";
    }

    // The concise model-facing presentation supplied through the universal
    // capability contract: the actionable facts the model needs — the canonical
    // path, the returned range, the whole-document fingerprint and the truthful
    // completeness state — then the source content as line-numbered plain text
    // exactly once. The authoritative structured result below retains the exact
    // source bytes, the fingerprint, the ranges and the completeness members for
    // capability composition; composition binds those members, never this
    // presentation, and never consumes incomplete content as though it were
    // complete.
    std::string presentation = path_;
    presentation += "\n";
    presentation += "lines " + std::to_string(startLine) + "-" + std::to_string(endLine);
    presentation += " of " + std::to_string(static_cast<std::int64_t>(totalLines));
    presentation += "; fingerprint " + contentFingerprint(text);

    if (truncatedByBound)
        presentation += "; truncated at " +
                          std::to_string(static_cast<std::int64_t>(boundedSize)) +
                          " bytes; the content is incomplete";
    else
        presentation += "; complete";

    presentation += "\n";
    presentation += rendered;

    protocol::Value result = protocol::Value::object();
    result.setMember("path", protocol::Value::text(path_));
    result.setMember("content_hash", protocol::Value::text(contentFingerprint(text)));
    result.setMember("bytes", protocol::Value::integer(static_cast<std::int64_t>(text.size())));
    result.setMember("total_lines", protocol::Value::integer(static_cast<std::int64_t>(totalLines)));
    result.setMember("start_line", protocol::Value::integer(startLine));
    result.setMember("end_line", protocol::Value::integer(endLine));
    result.setMember("text", protocol::Value::text(std::move(rendered)));
    // Mission 9: the authoritative content member — the exact source bytes of the
    // returned range, preserving whitespace, indentation, line endings and the final
    // newline state. A composed source transfer binds this member, never the
    // line-numbered presentation, and authoritative content is never reconstructed
    // by stripping presentation prefixes from model-facing text.
    std::string rangeBytes;

    if (startLine >= 1 && endLine >= startLine && startLine <= static_cast<long long>(totalLines))
    {
        const long long lastLine = std::min<long long>(endLine, static_cast<long long>(totalLines));
        const std::size_t first = static_cast<std::size_t>(startLine) - 1;
        const std::size_t last = static_cast<std::size_t>(lastLine) - 1;

        rangeBytes = text.substr(document.starts[first], document.ends[last] - document.starts[first]);
    }

    result.setMember("content", protocol::Value::text(std::move(rangeBytes)));
    result.setMember("truncated", protocol::Value::boolean(truncatedByBound));
    result.setMember("complete", protocol::Value::boolean(!truncatedByBound));

    outcome_.succeeded = true;
    outcome_.resultType = "file_read";
    outcome_.result = std::move(result);
    outcome_.presentation = std::move(presentation);
}

void FileReadWorker::settle(const protocol::InvocationOutcome& settledOutcome)
{
    if (settled_)
        return;

    settled_ = true;
    outcome_ = settledOutcome;

    // Owned runtime resources are released before the outcome is reported, so a
    // settled execution accounts for what it owns.
    closeFile(file_);

    if (emitter_ != nullptr && !correlationId_.empty())
        emitter_->settle(correlationId_, outcome_);

    if (owner_ != nullptr)
        owner_->recordExecutionSettled();
}

void FileReadWorker::execute()
{
    switch (state)
    {
        case fileRead::VALIDATE:
        {
            validate();

            if (!outcome_.error.isNone())
                state = fileRead::SETTLE;
            else
            {
                enteredAt_ = std::chrono::steady_clock::now();
                state = fileRead::EXECUTE;
            }
        }

        break;

        case fileRead::EXECUTE:
        {
            executeOperation();

            if (!outcome_.error.isNone() || !outcome_.resultType.empty())
                state = fileRead::SETTLE;
            else
                state = fileRead::PROGRESS;
        }

        break;

        case fileRead::PROGRESS:
        {
            progress();

            if (!outcome_.error.isNone() || !outcome_.resultType.empty())
                state = fileRead::SETTLE;
        }

        break;

        case fileRead::SETTLE:
        {
            settle(outcome_);

            state = alice::engine::system::FINISHED;
        }

        break;

        case alice::engine::system::SHUTDOWN:
        {
            // Shutdown does not relieve an execution of settling its
            // responsibilities.
            if (!settled_)
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file read was shut down before it settled",
                                         transferred_ > 0,
                                         false);
            }

            state = fileRead::SETTLE;
        }

        break;

        case alice::engine::system::ERROR:
        {
            if (!settled_)
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file read entered error handling",
                                         transferred_ > 0,
                                         false);
            }

            state = fileRead::SETTLE;
        }

        break;

        default:
        {
            state = alice::engine::system::ERROR;
        }

        break;
    }
}

// ---------------------------------------------------------------------------
// The native file-reading capability
// ---------------------------------------------------------------------------

NativeFileReadCapability::NativeFileReadCapability(StateMachineList& machines,
                                                   FileReadSettings settings)
    : machines_(machines), settings_(std::move(settings))
{
}

const protocol::CapabilityDeclaration& NativeFileReadCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;

        declaration.namespaceName = fileNamespace;
        declaration.description =
            "The one authoritative native file-reading capability, performed by the C++ engine "
            "against the filesystem of the machine hosting the engine. Its model-facing "
            "presentation carries the canonical path, the returned line range, the "
            "whole-document content fingerprint and the truthful completeness state, "
            "then the source content as human-readable line-numbered plain text exactly "
            "once — never a JSON-escaped string. Reading an entire file or a specific "
            "inclusive line range is straightforward. Relative paths resolve against the "
            "workspace. The content fingerprint is the same whole-document fingerprint the source "
            "editing capability verifies and recovers stale fingerprints through the committed WAS "
            "records, so read-to-edit interoperability is preserved.";
        declaration.origin = nativeHostingOrigin;

        declaration.operations.push_back(operation(
            "read",
            "Read a file and return its content as line-numbered plain text with its canonical "
            "path, whole-document content fingerprint, total line count and the actual returned "
             "line range, plus the authoritative exact content of the returned range for direct transfer between capabilities. Omit start_line and end_line to read the whole file; supply them for an "
            "inclusive range. Truncation, invalid ranges, missing files and other read failures "
            "are reported truthfully with actionable guidance. Native file reading is the "
            "preferred mechanism for source inspection. Example: "
            "{\"path\":\"src/app.py\",\"start_line\":10,\"end_line\":30}.",
            "file_read",
            {
                parameter("path", "string", "The file to read. Absolute, or relative to the"
                          " session's project workspace.", true),
                parameter("start_line", "integer", "The first line to return, from 1. Omit to start"
                          " at the top of the file.", false),
                parameter("end_line", "integer", "The last line to return, inclusive. Omit to read"
                          " to the end of the file.", false)
            },
            false));

        return declaration;
    }();

    return declared;
}

std::size_t NativeFileReadCapability::invocationCount() const
{
    return invocationCount_;
}

std::size_t NativeFileReadCapability::spawnedExecutionCount() const
{
    return spawnedExecutionCount_;
}

std::size_t NativeFileReadCapability::settledExecutionCount() const
{
    return settledExecutionCount_;
}

std::size_t NativeFileReadCapability::refusedExecutionCount() const
{
    return refusedExecutionCount_;
}

std::size_t NativeFileReadCapability::deferredRefusalCount() const
{
    return deferredRefusalCount_;
}

std::size_t NativeFileReadCapability::maximumConcurrentExecutions() const
{
    return settings_.maximumConcurrentWorkers;
}

void NativeFileReadCapability::recordExecutionSettled()
{
    if (inFlight_ > 0)
        --inFlight_;

    ++settledExecutionCount_;
}

protocol::InvocationOutcome NativeFileReadCapability::invoke(const protocol::InvocationRequest& request,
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

    // The operation is dispatched on its own name within the namespace, so one
    // registration serves the single read operation and no separate protocol
    // path exists.
    const std::string suffix = request.operation.size() > std::string(fileNamespace).size() + 1
                                ? request.operation.substr(std::string(fileNamespace).size() + 1)
                                : std::string();

    if (suffix != "read")
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::UnknownOperation,
                        "the file capability does not provide " + request.operation, false, false);
    }

    // The explicit concurrency boundary. An execution beyond it is refused
    // explicitly rather than accommodated, and nothing is invented about it.
    if (inFlight_ >= settings_.maximumConcurrentWorkers)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                        "the concurrent file-read execution bound of " +
                        std::to_string(settings_.maximumConcurrentWorkers) + " is exhausted",
                        false, true);
    }

    if (request.emitter == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                        "this invocation provides no emitter to settle its outcome", false, false);
    }

    if (request.correlationId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidMessage,
                        "this invocation carries no correlation identity to settle", false, false);
    }

    // The identity is claimed before any execution is admitted, so an execution
    // can never exist whose outcome has no correlated destination.
    auto workerReference = std::make_shared<std::weak_ptr<FileReadWorker>>();

    if (!request.emitter->defer(request.correlationId, [workerReference] {
            const std::shared_ptr<FileReadWorker> execution = workerReference->lock();

            if (execution != nullptr)
                execution->requestCancellation();
        }))
    {
        ++deferredRefusalCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                        "the deferred settlement capacity is exhausted", false, true);
    }

    // Workspace-relative paths resolve against the originating session's project
    // workspace when the association resolves. An absolute path is used exactly
    // as supplied; baseDirectory remains the fallback for an invocation without
    // a resolved association.
    FileReadSettings workerSettings = settings_;

    if (settings_.workspaceResolver != nullptr && !request.sessionId.empty())
    {
        const projects::WorkspaceResolution resolution =
            settings_.workspaceResolver->resolve(request.sessionId);

        if (resolution.resolved)
            workerSettings.baseDirectory = resolution.workspaceRoot;
    }

    // One independent execution per invocation. It owns its own progression,
    // timing, result and cleanup, and it settles this identity when it finishes.
    const std::shared_ptr<FileReadWorker> worker = machines_.create<FileReadWorker>(
        machines_, workerSettings, this,
        stringArgument(request.arguments, "path", std::string()),
        request.arguments, request.correlationId, request.emitter, request.sessionId);

    *workerReference = worker;

    ++spawnedExecutionCount_;
    ++inFlight_;

    protocol::InvocationOutcome outcome;

    outcome.deferred = true;

    return outcome;
}

// The engine-owned fresh acquisition for the replace-fresh mode: one synchronous
// whole-file read through this capability's own bounded read path, so no
// secondary filesystem reader exists beside it. A refusal is reported with its
// real reason; nothing is invented about it. The content, its whole-document
// fingerprint and its truthful completeness are reported exactly as the read
// produces them.
bool NativeFileReadCapability::acquire(const std::string& path,
                                       context::FreshSourceAcquirer::Result& result,
                                       std::string& message)
{
    message.clear();

    // A relative path resolves against the configured base directory; an
    // absolute path is used exactly as supplied.
    std::string resolved = path;

    if (!path.empty() && path[0] != '/' && !settings_.baseDirectory.empty())
        resolved = settings_.baseDirectory + "/" + path;

    std::FILE* file = std::fopen(resolved.c_str(), "rb");

    if (file == nullptr)
    {
        const int code = errno;

        message = code == ENOENT ? "no such file: " + path
                                 : "the file could not be opened: " + path;
        return false;
    }

    std::string text;
    char buffer[8192];
    std::size_t read;
    bool truncated = false;

    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        if (text.size() >= settings_.maximumReadBytes)
        {
            truncated = true;
            break;
        }

        text.append(buffer, read);
    }

    std::fclose(file);

    result.content = text;
    result.fingerprint = contentFingerprint(text);
    result.totalLines =
        static_cast<std::int64_t>(splitSourceDocument(text).lines.size());
    result.complete = !truncated;

    return true;
}

// Minimal read-only Git status.
namespace
{
// The bound on one Git capture: a Git process that does not answer within it
// is killed and the non-answer is reported truthfully; it is never waited on
// indefinitely. Read-only status probes answer in milliseconds on any real
// repository, so the bound is generous headroom, not a tight limit.
constexpr std::int64_t gitCaptureBoundMs = 10000;

// One read-only Git capture over fork/pipe/exec, bounded by gitCaptureBoundMs.
// timedOut reports whether the bound expired before the child was exhausted.
bool runGitCapture(const std::string& workspace, const std::vector<std::string>& arguments,
                   std::string& stdoutText, std::string& stderrText, int& exitCode, bool& timedOut)
{
    timedOut = false;
    int outputPipe[2]; int errorPipe[2];
    if (::pipe(outputPipe) != 0 || ::pipe(errorPipe) != 0) { exitCode = -1; return false; }
    const pid_t child = ::fork();
    if (child < 0)
    {
        exitCode = -1; ::close(outputPipe[0]); ::close(outputPipe[1]);
        ::close(errorPipe[0]); ::close(errorPipe[1]); return false;
    }
    if (child == 0)
    {
        ::dup2(outputPipe[1], STDOUT_FILENO); ::dup2(errorPipe[1], STDERR_FILENO);
        ::close(outputPipe[0]); ::close(outputPipe[1]); ::close(errorPipe[0]); ::close(errorPipe[1]);
        // The child inherits only its explicitly required descriptors: every
        // descriptor it inherited from the engine beyond the standard streams
        // is closed before exec, so no engine resource can be held by the
        // Git process or its descendants.
        execution::closeInheritedDescriptors();
        // The child never inherits the engine's standard input: a Git process
        // that waits on input would hang the capture indefinitely.
        ::close(STDIN_FILENO);
        if (::chdir(workspace.c_str()) != 0) _exit(127);
        std::vector<char*> argv; argv.push_back(const_cast<char*>("git"));
        for (const std::string& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr); ::execvp("git", argv.data()); _exit(127);
    }
    ::close(outputPipe[1]); ::close(errorPipe[1]);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(gitCaptureBoundMs);
    char buffer[4096];
    bool outputExhausted = false;
    bool errorExhausted = false;

    while (!outputExhausted || !errorExhausted)
    {
        const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();

        if (remainingMs <= 0)
        {
            timedOut = true;
            break;
        }

        pollfd descriptors[2];
        descriptors[0] = { outputPipe[0], POLLIN, 0 };
        descriptors[1] = { errorPipe[0], POLLIN, 0 };

        const int ready = ::poll(descriptors, 2, static_cast<int>(remainingMs));

        if (ready <= 0)
        {
            // The bound expired, or the wait failed: the capture stays bounded
            // and the non-answer is reported, never accommodated.
            timedOut = true;
            break;
        }

        for (int index = 0; index < 2; ++index)
        {
            if ((descriptors[index].revents & (POLLIN | POLLHUP | POLLERR)) == 0)
                continue;

            std::string& sink = index == 0 ? stdoutText : stderrText;
            ssize_t bytes = 0;

            while ((bytes = ::read(descriptors[index].fd, buffer, sizeof(buffer))) > 0)
                sink.append(buffer, static_cast<std::size_t>(bytes));

            if (bytes == 0 || (descriptors[index].revents & (POLLHUP | POLLERR)) != 0)
            {
                if (index == 0) outputExhausted = true;
                else errorExhausted = true;
            }
        }
    }

    if (timedOut)
        ::kill(child, SIGKILL);

    // Drain whatever arrived, then retire the child.
    char drainBuffer[4096];
    ssize_t drained = 0;
    while ((drained = ::read(outputPipe[0], drainBuffer, sizeof(drainBuffer))) > 0)
        stdoutText.append(drainBuffer, static_cast<std::size_t>(drained));
    while ((drained = ::read(errorPipe[0], drainBuffer, sizeof(drainBuffer))) > 0)
        stderrText.append(drainBuffer, static_cast<std::size_t>(drained));
    ::close(outputPipe[0]); ::close(errorPipe[0]);

    int status = 0;
    ::waitpid(child, &status, 0);
    exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    return !timedOut && exitCode == 0;
}

std::string gitStatusIndicator(char x, char y)
{
    if (x == 'U' || y == 'U' || (x == 'D' && y == 'D')) return "conflicted";
    if (x == 'R' || y == 'R') return "renamed";
    if (x == 'A' || y == 'A') return "added";
    if (x == 'D' || y == 'D') return "deleted";
    if (x == '?' || y == '?') return "untracked";
    return "modified";
}
}

NativeGitStatusCapability::NativeGitStatusCapability(GitStatusSettings settings)
    : settings_(std::move(settings)) {}

const protocol::CapabilityDeclaration& NativeGitStatusCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;
        declaration.namespaceName = "git";
        declaration.description = "Read-only Git status for the originating session project workspace.";
        declaration.origin = nativeHostingOrigin;
        declaration.operations.push_back(operation("status",
            "Return branch, HEAD, repository and worktree roots, and staged and unstaged changed files.",
            "git_status",
            { parameter("sessionId", "string",
                "The originating session whose project workspace the status reads. The"
                "serving tool worker provides it for a model-facing invocation; a browser"
                "invocation carries the selected session's identity here.", false) },
            false));
        return declaration;
    }();
    return declared;
}

std::size_t NativeGitStatusCapability::invocationCount() const { return invocationCount_; }

protocol::InvocationOutcome NativeGitStatusCapability::invoke(const protocol::InvocationRequest& request,
                                                                protocol::ProtocolError& error)
{
    ++invocationCount_;
    protocol::InvocationOutcome outcome;

    // The originating session identity: the serving tool worker provides it for a
    // model-facing invocation; a browser invocation carries the selected session's
    // identity in its arguments. It is never inferred from anything else.
    std::string sessionId = request.sessionId;

    if (sessionId.empty())
        sessionId = stringArgument(request.arguments, "sessionId", std::string());

    if (settings_.workspaceResolver == nullptr || sessionId.empty())
    {
        outcome.succeeded = false;
        outcome.error = failure(protocol::ProtocolFailure::InvalidMessage, "git.status requires an originating session with a resolved project workspace", false, false);
        error = protocol::ProtocolError(protocol::ProtocolFailure::InvalidMessage, outcome.error.message, false);
        return outcome;
    }
    const projects::WorkspaceResolution resolution = settings_.workspaceResolver->resolve(sessionId);
    if (!resolution.resolved)
    {
        outcome.succeeded = false;
        outcome.error = failure(protocol::ProtocolFailure::NotFound, "the session has no authoritative project workspace", false, false);
        error = protocol::ProtocolError(protocol::ProtocolFailure::NotFound, outcome.error.message, false);
        return outcome;
    }

    std::string root, statusOutput, head, stderrText; int exitCode = 0; bool timedOut = false;
    if (!runGitCapture(resolution.workspaceRoot, {"rev-parse", "--show-toplevel"}, root, stderrText, exitCode, timedOut))
    {
        outcome.succeeded = false;
        outcome.error = failure(timedOut ? protocol::ProtocolFailure::Internal : protocol::ProtocolFailure::NotFound,
                                timedOut ? "Git did not answer the workspace probe within the bounded capture window"
                                         : "the project workspace is not a Git worktree: " + stderrText,
                                false, timedOut);
        error = protocol::ProtocolError(timedOut ? protocol::ProtocolFailure::Internal : protocol::ProtocolFailure::NotFound,
                                        outcome.error.message, timedOut);
        return outcome;
    }
    root.erase(root.find_last_not_of("\r\n") + 1);
    stderrText.clear();
    if (!runGitCapture(resolution.workspaceRoot, {"status", "--porcelain=v1", "-z", "--branch"}, statusOutput, stderrText, exitCode, timedOut))
    {
        outcome.succeeded = false;
        outcome.error = failure(protocol::ProtocolFailure::Internal,
                                timedOut ? "Git did not answer the status capture within the bounded capture window"
                                         : "Git status failed: " + stderrText,
                                true, timedOut);
        error = protocol::ProtocolError(protocol::ProtocolFailure::Internal, outcome.error.message, timedOut);
        return outcome;
    }
    stderrText.clear();
    runGitCapture(resolution.workspaceRoot, {"rev-parse", "--short=7", "HEAD"}, head, stderrText, exitCode, timedOut);
    head.erase(head.find_last_not_of("\r\n") + 1);

    std::string branch; bool detached = false;
    std::size_t headerEnd = statusOutput.find('\0');
    if (headerEnd == std::string::npos) headerEnd = statusOutput.size();
    std::string header = statusOutput.substr(0, headerEnd);
    if (header.rfind("## ", 0) == 0)
    {
        std::string value = header.substr(3);
        if (value.find("HEAD (no branch)") == 0 || value.find("(detached") == 0) detached = true;
        else
        {
            const std::size_t separator = value.find("...");
            branch = separator == std::string::npos ? value : value.substr(0, separator);
        }
    }

    protocol::Value staged = protocol::Value::array(std::vector<protocol::Value>());
    protocol::Value unstaged = protocol::Value::array(std::vector<protocol::Value>());
    protocol::Value changed = protocol::Value::array(std::vector<protocol::Value>());
    std::size_t position = headerEnd == statusOutput.size() ? statusOutput.size() : headerEnd + 1;
    while (position < statusOutput.size())
    {
        const std::size_t end = statusOutput.find('\0', position);
        std::string record = statusOutput.substr(position, end == std::string::npos ? std::string::npos : end - position);
        if (record.size() < 4) break;
        const char x = record[0]; const char y = record[1];
        const std::string path = record.substr(3);
        const std::string directory = path.find('/') == std::string::npos ? "" : path.substr(0, path.rfind('/'));
        const std::string filename = path.find('/') == std::string::npos ? path : path.substr(path.rfind('/') + 1);
        protocol::Value item = protocol::Value::object();
        item.setMember("path", protocol::Value::text(path));
        item.setMember("filename", protocol::Value::text(filename));
        item.setMember("directory", protocol::Value::text(directory));
        item.setMember("status", protocol::Value::text(gitStatusIndicator(x, y)));
        item.setMember("stagedStatus", protocol::Value::text(x == ' ' || x == '?' ? "" : std::string(1, x)));
        item.setMember("unstagedStatus", protocol::Value::text(y == ' ' || y == '?' ? "" : std::string(1, y)));
        changed.push(std::move(item));
        if (x != ' ' && x != '?')
        {
            protocol::Value stagedItem = protocol::Value::object();
            stagedItem.setMember("path", protocol::Value::text(path));
            stagedItem.setMember("filename", protocol::Value::text(filename));
            stagedItem.setMember("directory", protocol::Value::text(directory));
            stagedItem.setMember("status", protocol::Value::text(gitStatusIndicator(x, ' ')));
            staged.push(std::move(stagedItem));
        }
        if (y != ' ' && y != '?')
        {
            protocol::Value unstagedItem = protocol::Value::object();
            unstagedItem.setMember("path", protocol::Value::text(path));
            unstagedItem.setMember("filename", protocol::Value::text(filename));
            unstagedItem.setMember("directory", protocol::Value::text(directory));
            unstagedItem.setMember("status", protocol::Value::text(gitStatusIndicator(' ', y)));
            unstaged.push(std::move(unstagedItem));
        }
        if (end == std::string::npos) break;
        position = end + 1;
    }

    protocol::Value result = protocol::Value::object();
    result.setMember("projectName", protocol::Value::text(resolution.projectName));
    result.setMember("repositoryRoot", protocol::Value::text(root));
    result.setMember("worktreeRoot", protocol::Value::text(resolution.workspaceRoot));
    result.setMember("branch", protocol::Value::text(branch));
    result.setMember("detachedHead", protocol::Value::boolean(detached));
    result.setMember("head", protocol::Value::text(head));
    result.setMember("changedCount", protocol::Value::integer(static_cast<std::int64_t>(changed.size())));
    result.setMember("changed", std::move(changed));
    result.setMember("staged", std::move(staged));
    result.setMember("unstaged", std::move(unstaged));
    outcome.succeeded = true; outcome.resultType = "git_status"; outcome.result = std::move(result);
    return outcome;
}

std::string gitProjectSnapshot(const std::string& root)
{
    std::string snapshot;
    std::vector<std::filesystem::path> pending{ std::filesystem::path(root) };
    const std::filesystem::path gitDirectory = std::filesystem::path(root) / ".git";
    if (std::filesystem::is_directory(gitDirectory)) pending.push_back(gitDirectory);
    std::size_t visited = 0;
    for (std::size_t index = 0; index < pending.size() && visited < 5000; ++index)
    {
        const std::filesystem::path& directory = pending[index];
        std::error_code error;
        for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(directory, error))
        {
            if (error) break;
            const std::string name = entry.path().filename().string();
            if (name == ".alice") continue;
            const bool gitMetadata = name == ".git" || entry.path().string().find("/.git/") != std::string::npos;
            if (name == ".git" && entry.is_regular_file())
            {
                std::ifstream gitFile(entry.path());
                std::string gitDirLine; std::getline(gitFile, gitDirLine);
                if (gitDirLine.rfind("gitdir:", 0) == 0)
                {
                    std::string gitDir = gitDirLine.substr(8);
                    while (!gitDir.empty() && (gitDir.front() == ' ' || gitDir.front() == '\t')) gitDir.erase(gitDir.begin());
                    pending.push_back(std::filesystem::path(gitDir));
                }
            }
            if (name == ".git" || (entry.path().parent_path().filename() == ".git" && name != "HEAD" && name != "index"))
                continue;
            if (!gitMetadata && name == ".git") continue;
            std::error_code statError;
            const auto written = std::filesystem::last_write_time(entry.path(), statError);
            if (!statError)
            {
                snapshot += entry.path().lexically_relative(root).string();
                snapshot += ":" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(written.time_since_epoch()).count()) + ":";
                if (entry.is_regular_file())
                    snapshot += std::to_string(std::filesystem::file_size(entry.path(), statError));
                snapshot += ";";
            }
            if (entry.is_directory() && !gitMetadata) pending.push_back(entry.path());
            if (++visited >= 5000) break;
        }
    }
    return snapshot;
}

GitChangeWatcher::GitChangeWatcher(projects::ProjectRegistry& registry, GitChangeSink sink,
                                   std::chrono::milliseconds cadence)
    : StateMachine(system::INITIALIZING), registry_(registry), sink_(std::move(sink)),
      cadence_(cadence), lastObserveAt_(std::chrono::steady_clock::time_point()) {}

std::string GitChangeWatcher::implementationName() const { return "git-change-watcher"; }

std::string GitChangeWatcher::describeState(StateValue value) const
{
    if (static_cast<StateValue>(value) == GitChangeWatcher::OBSERVE) return "git-change-watcher:OBSERVE";
    return StateMachine::describeState(value);
}

void GitChangeWatcher::execute()
{
    if (state == system::INITIALIZING) { state = GitChangeWatcher::OBSERVE; return; }
    if (state != GitChangeWatcher::OBSERVE) return;
    const auto now = std::chrono::steady_clock::now();
    if (lastObserveAt_.time_since_epoch().count() != 0 &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - lastObserveAt_) < cadence_) return;
    lastObserveAt_ = now;
    for (const projects::ProjectInfo& project : registry_.list())
    {
        const std::string snapshot = gitProjectSnapshot(project.workspaceRoot);
        const auto existing = snapshots_.find(project.id);
        if (existing == snapshots_.end()) { snapshots_[project.id] = snapshot; continue; }
        if (existing->second != snapshot)
        {
            existing->second = snapshot;
            if (sink_) sink_(project);
        }
    }
}


// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// The native file-search capability (Mission 4)
//
// Routine source discovery through grep, find, sed and shell pipelines is
// replaced by this native capability. It performs real filesystem work only:
// no search database or indexing subsystem exists, and no external shell
// command is ever invoked. One independent execution state machine per
// invocation, progressed in bounded increments across ordinary scheduling
// opportunities, following the architecture established by FileReadWorker.
// ---------------------------------------------------------------------------

namespace
{

// Explicit resource boundaries of one file-search execution, reported rather
// than accommodated. The legacy engine's own search bounds are the reference:
// a bounded scan, a bounded result count and a bounded presented payload.
constexpr std::size_t fileSearchDefaultMaximumMatches = 2000;
constexpr std::size_t fileSearchDefaultMaximumScanBytes = 8u * 1024u * 1024u;
constexpr std::size_t fileSearchDefaultMaximumDirectoryEntries = 4096;

// Whether a directory or entry name is skipped during traversal regardless of
// the project's .gitignore: VCS metadata and engine-internal storage are not
// project source.
bool isSkippedTraversalName(const std::string& name)
{
    return name == ".git" || name == ".alice" || name == ".moriarty" || name == "node_modules";
}

// The compiled .gitignore rule type is declared in the header so the
// execution's own traversal state and the helper functions agree on one type.

// Compile the rules of one .gitignore file. Comment lines, blank lines and
// unparseable shapes are reported by their absence rather than accommodated.
std::vector<GitignoreRule> compileGitignoreRules(const std::string& text)
{
    std::vector<GitignoreRule> rules;

    const SourceDocument document = splitSourceDocument(text);

    for (const std::string& rawLine : document.lines)
    {
        std::string line = rawLine;

        // Trim surrounding whitespace.
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.erase(line.begin());

        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r'))
            line.pop_back();

        if (line.empty() || line.front() == '#')
            continue;

        GitignoreRule rule;
        rule.directoryOnly = line.back() == '/';

        if (rule.directoryOnly)
            line.pop_back();

        if (line.empty())
            continue;

        rule.pattern = line;
        rules.push_back(std::move(rule));
    }

    return rules;
}

// Whether a directory-relative path (relative to the search root) is ignored.
// A rule matches when its basename or its leading directory component matches
// the path or any of its ancestors, following the common .gitignore reading.
bool isGitignoreIgnored(const std::string& relativePath, const std::vector<GitignoreRule>& rules,
                        bool isDirectory)
{
    for (const GitignoreRule& rule : rules)
    {
        if (rule.directoryOnly && !isDirectory)
            continue;

        // A rule containing a slash must match the whole relative path prefix;
        // a rule without a slash matches any path component.
        if (rule.pattern.find('/') != std::string::npos)
        {
            if (relativePath == rule.pattern ||
                relativePath.compare(0, rule.pattern.size() + 1, rule.pattern + "/") == 0)
                return true;

            continue;
        }

        std::size_t position = 0;

        while (position < relativePath.size())
        {
            const std::size_t separator = relativePath.find('/', position);
            const std::string component = separator == std::string::npos
                    ? relativePath.substr(position)
                    : relativePath.substr(position, separator - position);

            if (component == rule.pattern)
                return true;

            if (separator == std::string::npos)
                break;

            position = separator + 1;
        }
    }

    return false;
}

// Read the whole text of one .gitignore file. The established traversal read
// consumed only its first line; every compiled line is a rule.
std::string readWholeTextFile(const std::filesystem::path& path)
{
    std::ifstream file(path);
    std::string content;
    std::string line;

    while (std::getline(file, line))
    {
        content.append(line);
        content.push_back('\n');
    }

    return content;
}

// Whether the sampled beginning of a file marks it binary: a NUL byte within
// the sample. This is the established text-search heuristic; binary files are
// excluded from text searches unless the operator explicitly opts in.
constexpr std::size_t binarySampleBytes = 8192;

bool sampleIsBinary(const std::string& content)
{
    const std::size_t sample = content.size() < binarySampleBytes ? content.size() : binarySampleBytes;

    for (std::size_t index = 0; index < sample; ++index)
        if (content[index] == '\0')
            return true;

    return false;
}

// The exact serialized byte cost one presented match adds to the result: its
// rendered plain-text line, JSON-escaped with the newline pair becoming a
// two-character escape, and its structured metadata entry. JSON serialization
// overhead is accounted exactly, not estimated.
std::size_t matchSerializedCost(const std::string& path, long long line,
                                const std::string& content)
{
    const std::string rendered = path + ":" + std::to_string(line) + ": " + content + "\n";

    protocol::Value match = protocol::Value::object();
    match.setMember("path", protocol::Value::text(path));
    match.setMember("line", protocol::Value::integer(line));

    return escapeJsonString(rendered).size() + match.serialize().size() + 1;
}

// Whether an absolute path is ignored by any compiled .gitignore scope. Each
// scope's rules are evaluated against the path relative to the scope's own
// base directory, so an ancestor rule applies to the whole subtree below it
// and a descended directory's own rules apply to its contents and descendants.
bool isIgnoredByScopes(const std::filesystem::path& absolutePath,
                       const std::vector<GitignoreScope>& scopes, bool isDirectory)
{
    for (const GitignoreScope& scope : scopes)
    {
        const std::string relativeText = absolutePath.lexically_relative(scope.base).string();

        if (relativeText.empty() || relativeText.compare(0, 2, "..") == 0)
            continue;

        if (isGitignoreIgnored(relativeText, scope.rules, isDirectory))
            return true;
    }

    return false;
}

// Compile the .gitignore scopes that apply to a search root: the root's own
// .gitignore, plus the .gitignore of every directory from the root's parent
// up to and including the nearest ancestor holding VCS metadata. Without such
// an ancestor the directory is not inside a repository and only the search
// root's own .gitignore applies. An ancestor rule is exactly why an ignored
// build directory below a searched subdirectory is not traversed.
std::vector<GitignoreScope> collectAncestorIgnoreScopes(const std::filesystem::path& root)
{
    std::vector<GitignoreScope> scopes;
    std::error_code existenceError;

    const std::filesystem::path ownIgnore = root / ".gitignore";

    if (std::filesystem::exists(ownIgnore, existenceError) &&
        std::filesystem::is_regular_file(ownIgnore, existenceError))
        scopes.push_back(GitignoreScope{ root, compileGitignoreRules(readWholeTextFile(ownIgnore)) });

    // The repository boundary: the nearest ancestor directory holding .git.
    std::filesystem::path boundary;
    std::filesystem::path current = root;

    while (!current.empty())
    {
        if (std::filesystem::exists(current / ".git", existenceError))
        {
            boundary = current;
            break;
        }

        const std::filesystem::path parent = current.parent_path();

        if (parent == current)
            break;

        current = parent;
    }

    if (boundary.empty() || boundary == root)
        return scopes;

    // Every directory between the search root and the repository boundary
    // contributes its own .gitignore.
    current = root.parent_path();

    while (true)
    {
        if (current.empty())
            break;

        const std::filesystem::path ignore = current / ".gitignore";

        if (std::filesystem::exists(ignore, existenceError) &&
            std::filesystem::is_regular_file(ignore, existenceError))
            scopes.push_back(GitignoreScope{ current, compileGitignoreRules(readWholeTextFile(ignore)) });

        if (current == boundary)
            break;

        const std::filesystem::path parent = current.parent_path();

        if (parent == current)
            break;

        current = parent;
    }

    return scopes;
}

// Whether a filename matches the glob filter. The glob supports '*', '?' and
// character classes through std::regex wildcards, matched against the whole
// filename. An empty filter matches every filename.
bool matchesGlob(const std::string& filename, const std::string& glob)
{
    if (glob.empty())
        return true;

    // Translate the glob to an anchored regex: escape regex metacharacters,
    // then map '*' to [^/]* and '?' to a single character.
    std::string translated;
    translated.reserve(glob.size() + 8);

    for (const char character : glob)
    {
        switch (character)
        {
            case '*':
                translated += "[^/]*";
                break;

            case '?':
                translated += "[^/]";
                break;

            case '.': case '^': case '$': case '|': case '+': case '(':
            case ')': case '{': case '}': case '[': case ']': case '\\':
                translated += '\\';
                translated += character;
                break;

            default:
                translated += character;
                break;
        }
    }

    std::regex expression(translated);

    return std::regex_match(filename, expression);
}

// Case-insensitive comparison of two lines through byte-level folding of the
// ASCII range only. Non-ASCII bytes are compared byte-exactly: no locale
// dependency is introduced.
bool equalsIgnoringCase(const std::string& left, const std::string& right)
{
    if (left.size() != right.size())
        return false;

    for (std::size_t index = 0; index < left.size(); ++index)
    {
        const unsigned char a = static_cast<unsigned char>(left[index]);
        const unsigned char b = static_cast<unsigned char>(right[index]);

        const unsigned char fa = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a + 32) : a;
        const unsigned char fb = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b + 32) : b;

        if (fa != fb)
            return false;
    }

    return true;
}

}

bool FileSearchSettings::validate(std::string& message) const
{
    message.clear();

    if (transferChunkBytes == 0)
    {
        message = "the transfer increment must be positive";
        return false;
    }

    if (maximumConcurrentWorkers == 0)
    {
        message = "the concurrent execution bound must be positive";
        return false;
    }

    if (operationTimeout.count() <= 0)
    {
        message = "the execution timeout must be positive";
        return false;
    }

    if (maximumLineBytes == 0)
    {
        message = "the presented line bound must be positive";
        return false;
    }

    if (maximumResultBytes == 0)
    {
        message = "the serialized result bound must be positive";
        return false;
    }

    return true;
}

FileSearchWorker::FileSearchWorker(const StateMachineList& machines,
                                   FileSearchSettings settings,
                                   NativeFileSearchCapability* owner,
                                   protocol::Value arguments,
                                   std::string correlationId,
                                   protocol::InvocationEmitter* emitter,
                                   std::string sessionId)
    : machines_(machines),
      settings_(std::move(settings)),
      owner_(owner),
      arguments_(std::move(arguments)),
      correlationId_(std::move(correlationId)),
      emitter_(emitter),
      sessionId_(std::move(sessionId))
{
    state = fileSearch::VALIDATE;
}

FileSearchWorker::~FileSearchWorker()
{
    // Owned runtime resources are released here as well, so an execution that
    // never reached settlement cannot leave a descriptor open.
    closeFile(file_);
}

std::string FileSearchWorker::implementationName() const
{
    return "file-search-execution";
}

std::string FileSearchWorker::describeState(StateValue value) const
{
    switch (value)
    {
        case fileSearch::VALIDATE:
            return "file:VALIDATE";

        case fileSearch::ENUMERATE:
            return "file:ENUMERATE";

        case fileSearch::PROGRESS:
            return "file:PROGRESS";

        case fileSearch::ASSEMBLE:
            return "file:ASSEMBLE";

        case fileSearch::SETTLE:
            return "file:SETTLE";

        case alice::engine::system::SHUTDOWN:
            return "system:SHUTDOWN";

        case alice::engine::system::ERROR:
            return "system:ERROR";

        case alice::engine::system::FINISHED:
            return "system:FINISHED";

        default:
            return "file:unknown";
    }
}

void FileSearchWorker::requestCancellation()
{
    // A request, not an assertion. The execution reports what actually happened.
    cancellationRequested_.store(true);
}

bool FileSearchWorker::cancellationRequested() const
{
    return cancellationRequested_.load();
}

bool FileSearchWorker::settled() const
{
    return settled_;
}

protocol::InvocationOutcome FileSearchWorker::outcome() const
{
    return outcome_;
}

bool FileSearchWorker::timedOut() const
{
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - stateEnteredAt());

    return elapsed >= settings_.operationTimeout;
}

void FileSearchWorker::validate()
{
    const std::string path = stringArgument(arguments_, "path", std::string());

    if (path.empty())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "a file search requires a path", false, true);
        return;
    }

    pattern_ = stringArgument(arguments_, "pattern", std::string());

    if (pattern_.empty())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "a file search requires a non-empty pattern", false, true);
        return;
    }

    regex_ = booleanArgument(arguments_, "regex", false);
    caseSensitive_ = booleanArgument(arguments_, "case_sensitive", true);
    glob_ = stringArgument(arguments_, "glob", std::string());
    contextLines_ = integerArgument(arguments_, "context_lines", 0);
    limit_ = integerArgument(arguments_, "limit", 0);

    // The continuation cursor: matches after this line number in the previous
    // result. It allows continuation without repeating the whole search.
    afterLine_ = integerArgument(arguments_, "after_line", 0);

    // Explicit operator control over legitimate searches: binary files are
    // excluded from text searches by default and ignored files are excluded
    // by default; both can be opted into explicitly.
    includeBinary_ = booleanArgument(arguments_, "include_binary", false);
    includeIgnored_ = booleanArgument(arguments_, "include_ignored", false);
    afterFile_ = stringArgument(arguments_, "after_file", std::string());

    if (contextLines_ < 0 || (limit_ < 0) || (afterLine_ < 0))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "context_lines, limit and after_line must not be negative",
                                 false, true);
        return;
    }

    // The result bound is capped at the configured maximum rather than silently
    // accommodated beyond it.
    if (limit_ > 0 && static_cast<std::size_t>(limit_) > fileSearchDefaultMaximumMatches)
        limit_ = static_cast<long long>(fileSearchDefaultMaximumMatches);

    if (regex_)
    {
        std::regex_constants::syntax_option_type flags = std::regex_constants::ECMAScript;

        if (!caseSensitive_)
            flags |= std::regex_constants::icase;

        std::string compileMessage;

        try
        {
            expression_ = std::regex(pattern_, flags);
        }
        catch (const std::regex_error& error)
        {
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                     "the pattern is not a valid regular expression: " + pattern_ +
                                     " (" + error.what() + ")", false, true);
            return;
        }

        (void)compileMessage;
    }

    // A relative path resolves against the resolved project workspace or the
    // configured base directory. An absolute path is used exactly as supplied.
    target_ = path;

    if (!std::filesystem::path(target_).is_absolute() && !settings_.baseDirectory.empty())
        target_ = (std::filesystem::path(settings_.baseDirectory) / std::filesystem::path(target_))
                      .lexically_normal().string();

    std::error_code resolveError;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(
        std::filesystem::path(target_), resolveError);

    if (!resolveError)
        target_ = canonical.string();

    // The serialized byte cost of the fixed result members, so the aggregate
    // bound accounts for the whole serialized result and not only its matches.
    // The placeholders stand in for the final values; the slack covers the
    // growth of their integers and the continuation cursor path.
    protocol::Value envelope = protocol::Value::object();
    envelope.setMember("path", protocol::Value::text(target_));
    envelope.setMember("pattern", protocol::Value::text(pattern_));
    envelope.setMember("regex", protocol::Value::boolean(regex_));
    envelope.setMember("case_sensitive", protocol::Value::boolean(caseSensitive_));
    envelope.setMember("match_count", protocol::Value::integer(0));
    envelope.setMember("matches", protocol::Value::array(std::vector<protocol::Value>()));
    envelope.setMember("text", protocol::Value::text(std::string()));
    envelope.setMember("complete", protocol::Value::boolean(true));
    envelope.setMember("truncated", protocol::Value::boolean(false));
    envelope.setMember("after_file", protocol::Value::text(target_));
    envelope.setMember("after_line", protocol::Value::integer(0));

    envelopeBaseBytes_ = envelope.serialize().size() + 256;
}

void FileSearchWorker::enumerate()
{
    std::error_code existenceError;

    if (!std::filesystem::exists(target_, existenceError))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::NotFound,
                                 "no such file or directory: " + target_ +
                                 "; use file.stat or file.list to confirm the path",
                                 false, false);
        return;
    }

    if (std::filesystem::is_regular_file(target_, existenceError))
    {
        candidates_.push_back(std::filesystem::path(target_));
        resumeIndex_ = 0;
        resumeAfterLine_ = afterLine_;
        return;
    }

    if (!std::filesystem::is_directory(target_, existenceError))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "the path is neither a file nor a directory: " + target_,
                                 false, true);
        return;
    }

    directory_ = true;

    // The compiled .gitignore scopes that apply to the search: the search
    // root's own rules and the rules of every ancestor directory up to the
    // repository boundary. An ignored directory is not traversed at all, so
    // an ignored build or generated-output directory below the search root
    // contributes nothing to the result. Explicit operator control opts in.
    std::vector<GitignoreScope> scopes = collectAncestorIgnoreScopes(std::filesystem::path(target_));

    // The recursive walk is itself bounded: an excessive candidate set is a
    // real capacity condition, reported rather than accommodated.
    struct PendingDirectory
    {
        std::filesystem::path directory;
        std::vector<GitignoreScope> scopes;
    };

    std::vector<PendingDirectory> pending;
    pending.push_back(PendingDirectory{ std::filesystem::path(target_), scopes });
    std::size_t visited = 0;

    while (!pending.empty() && visited < fileSearchDefaultMaximumDirectoryEntries)
    {
        const PendingDirectory directory = pending.back();
        pending.pop_back();

        std::error_code iterationError;
        std::vector<std::filesystem::directory_entry> entries;

        for (const std::filesystem::directory_entry& entry :
             std::filesystem::directory_iterator(directory.directory, iterationError))
            entries.push_back(entry);

        if (iterationError)
            continue;

        for (const std::filesystem::directory_entry& entry : entries)
        {
            const std::string name = entry.path().filename().string();

            if (isSkippedTraversalName(name))
                continue;

            std::error_code entryError;

            if (entry.is_directory(entryError))
            {
                // An ignored directory is not recursively traversed: its
                // contents are build or generated output, never project
                // source. Each descended directory carries its own compiled
                // rules, bound to that directory, so sibling subtrees never
                // inherit unrelated rules.
                if (!includeIgnored_ &&
                    isIgnoredByScopes(entry.path(), directory.scopes, true))
                    continue;

                std::vector<GitignoreScope> childScopes = directory.scopes;

                std::filesystem::path childIgnore = entry.path() / ".gitignore";

                if (std::filesystem::exists(childIgnore, entryError) &&
                    std::filesystem::is_regular_file(childIgnore, entryError))
                {
                    childScopes.push_back(GitignoreScope{
                        entry.path(),
                        compileGitignoreRules(readWholeTextFile(childIgnore)) });
                }

                pending.push_back(PendingDirectory{ entry.path(), std::move(childScopes) });
                continue;
            }

            if (!entry.is_regular_file(entryError))
                continue;

            if (!includeIgnored_ &&
                isIgnoredByScopes(entry.path(), directory.scopes, false))
                continue;

            if (!matchesGlob(entry.path().filename().string(), glob_))
                continue;

            candidates_.push_back(entry.path());
            ++visited;
        }
    }

    // Deterministic order: the candidate set is sorted so results and
    // continuation are stable across repeated invocations.
    std::sort(candidates_.begin(), candidates_.end());

    // The continuation resume position: the cursor file is located among the
    // sorted candidates. Every candidate before it was already searched in
    // the previous result, the cursor file resumes after its own line, and
    // the candidates after it have never been searched and resume from their
    // top. A cursor file that no longer exists searches from the top.
    resumeIndex_ = 0;
    resumeAfterLine_ = 0;

    if (!afterFile_.empty())
    {
        std::string cursorFile = afterFile_;

        if (!std::filesystem::path(cursorFile).is_absolute() && !settings_.baseDirectory.empty())
            cursorFile = (std::filesystem::path(settings_.baseDirectory) / std::filesystem::path(cursorFile))
                          .lexically_normal().string();

        std::error_code resolveError;
        const std::filesystem::path canonical = std::filesystem::weakly_canonical(
            std::filesystem::path(cursorFile), resolveError);

        if (!resolveError)
            cursorFile = canonical.string();

        for (std::size_t index = 0; index < candidates_.size(); ++index)
        {
            if (candidates_[index].string() == cursorFile)
            {
                resumeIndex_ = index;
                resumeAfterLine_ = afterLine_;
                break;
            }
        }
    }
    // The search resumes at the continuation position: every candidate before
    // it was already searched in the previous result.
    candidateIndex_ = resumeIndex_;
}

void FileSearchWorker::searchFile(const std::string& canonicalPath, long long afterLine)
{
    // The file's lines are matched against the pattern. Matching is progressed
    // line by line; each match is presented under the byte bounds and advances
    // the continuation cursor.
    file_ = std::fopen(canonicalPath.c_str(), "rb");

    if (file_ == nullptr)
    {
        // An unreadable file is reported as it is, and the walk continues with
        // the remaining candidates rather than failing the whole search.
        return;
    }

    currentPath_ = canonicalPath;
    transferred_ = 0;

    // The bounded read of this file accumulates up to the scan bound. A file
    // beyond it is searched up to the bound and the truncation is reported.
    std::size_t chunk = settings_.transferChunkBytes;
    std::vector<char> buffer(chunk);

    std::string content;

    for (;;)
    {
        const std::size_t read = std::fread(buffer.data(), 1, chunk, file_);
        content.append(buffer.data(), read);
        transferred_ += read;

        if (read < chunk)
            break;

        if (content.size() >= fileSearchDefaultMaximumScanBytes)
        {
            // The scan bound cut this file: the cut is reported, not
            // accommodated.
            truncated_ = true;
            break;
        }
    }

    // A read error is checked before the descriptor is released: after
    // closeFile the pointer is null and ferror would dereference it.
    const bool readFailed = ferror(file_) != 0;

    closeFile(file_);

    if (readFailed && transferred_ == 0)
        return;

    // Binary files are excluded from text searches by default: a NUL byte in
    // the sample marks the file binary. Explicit operator control searches
    // them anyway.
    if (!includeBinary_ && sampleIsBinary(content))
        return;

    const SourceDocument document = splitSourceDocument(content);

    for (std::size_t index = 0; index < document.lines.size(); ++index)
    {
        const long long lineNumber = static_cast<long long>(index) + 1;

        if (lineNumber <= afterLine)
            continue;

        bool matched = false;

        if (regex_)
        {
            matched = std::regex_search(document.lines[index], expression_);
        }
        else if (caseSensitive_)
        {
            matched = document.lines[index].find(pattern_) != std::string::npos;
        }
        else
        {
            // Case-insensitive literal matching through byte-level folding.
            std::string needle = pattern_;

            if (needle.size() == document.lines[index].size())
            {
                matched = equalsIgnoringCase(document.lines[index], needle);
            }
            else if (needle.size() <= document.lines[index].size())
            {
                for (std::size_t start = 0; start + needle.size() <= document.lines[index].size(); ++start)
                    if (equalsIgnoringCase(document.lines[index].substr(start, needle.size()), needle))
                    {
                        matched = true;
                        break;
                    }
            }
        }

        if (!matched)
            continue;

        if (!presentMatch(canonicalPath, lineNumber, document.lines[index]))
        {
            resultBounded_ = true;
            return;
        }

        // Surrounding context lines are captured as evidence too, so a model
        // reading one match sees its surroundings without a second read.
        if (contextLines_ > 0)
            appendContext(canonicalPath, document.lines, lineNumber, lineNumber);

        if (limit_ > 0 && static_cast<long long>(matchLines_.size()) >= limit_)
        {
            limitReached_ = true;
            truncated_ = true;
            return;
        }
    }
}

bool FileSearchWorker::presentMatch(const std::string& canonicalPath, long long lineNumber,
                                    const std::string& content)
{
    // The continuation cursor advances to this position whether or not the
    // match is presented: an oversized line can never stall continuation.
    cursorPath_ = canonicalPath;
    cursorLine_ = lineNumber;

    if (resultBounded_)
        return false;

    // The per-line byte bound cuts at a UTF-8 character boundary, never
    // through a multibyte character, and the cut is reported.
    std::string presented = content;

    if (presented.size() > settings_.maximumLineBytes)
    {
        presented = presented.substr(0, text::truncateAtCharacterBoundary(
            presented, settings_.maximumLineBytes));
        truncated_ = true;
    }

    // The aggregate serialized bound accounts for the whole serialized result:
    // the fixed result members plus every presented match, with its exact
    // JSON serialization overhead. It stops the search independently of the
    // match-count limit and reports truncation truthfully.
    const std::size_t cost = matchSerializedCost(canonicalPath, lineNumber, presented);

    if (envelopeBaseBytes_ + serializedEstimate_ + cost > settings_.maximumResultBytes)
    {
        // The remaining budget may still present this match with its content
        // cut to fit, so no match is lost at the bound and the cut is
        // reported.
        const std::size_t remaining =
                settings_.maximumResultBytes > envelopeBaseBytes_ + serializedEstimate_
                ? settings_.maximumResultBytes - envelopeBaseBytes_ - serializedEstimate_
                : 0;

        const std::size_t minimalCost = matchSerializedCost(canonicalPath, lineNumber, std::string());

        if (remaining >= minimalCost)
        {
            std::size_t budget = remaining - minimalCost;

            for (;;)
            {
                presented = presented.substr(0, text::truncateAtCharacterBoundary(presented, budget));

                const std::size_t attemptCost = matchSerializedCost(canonicalPath, lineNumber, presented);

                if (envelopeBaseBytes_ + serializedEstimate_ + attemptCost <= settings_.maximumResultBytes)
                {
                    truncated_ = true;
                    serializedEstimate_ += attemptCost;
                    matchLines_.push_back({ canonicalPath, lineNumber });
                    matchContents_.push_back(std::move(presented));
                    resultBounded_ = true;
                    return false;
                }

                if (budget == 0 || presented.empty())
                    break;

                budget /= 2;
            }
        }

        resultBounded_ = true;
        truncated_ = true;
        return false;
    }

    serializedEstimate_ += cost;

    matchLines_.push_back({ canonicalPath, lineNumber });
    matchContents_.push_back(std::move(presented));

    return true;
}

void FileSearchWorker::appendContext(const std::string& canonicalPath,
                                     const std::vector<std::string>& lines,
                                     long long firstLine, long long lastLine)
{
    // Context lines around the match are appended as additional evidence rows
    // with their own line numbers, under the same byte bounds, so the
    // structured result stays directly queryable and the readable text stays
    // line-numbered.
    const long long from = firstLine - contextLines_ < 1 ? 1 : firstLine - contextLines_;
    const long long to = lastLine + contextLines_;

    for (long long line = from; line <= to; ++line)
    {
        if (line < 1 || line > static_cast<long long>(lines.size()))
            continue;

        // Skip lines already captured to avoid duplication.
        bool alreadyCaptured = false;

        for (std::size_t index = 0; index < matchLines_.size(); ++index)
            if (matchLines_[index].first == canonicalPath && matchLines_[index].second == line)
            {
                alreadyCaptured = true;
                break;
            }

        if (alreadyCaptured)
            continue;

        if (!presentMatch(canonicalPath, line, lines[static_cast<std::size_t>(line) - 1]))
            return;
    }
}

void FileSearchWorker::progress()
{
    if (cancellationRequested_.load())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Cancelled,
                                 "the file search was cancelled", transferred_ > 0, false);
        return;
    }

    if (timedOut())
    {
        // The execution owns its own timeout. It reports the elapsed fact
        // rather than inventing an outcome.
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the file search exceeded its own timeout of " +
                                 std::to_string(settings_.operationTimeout.count()) + " ms",
                                 transferred_ > 0, true);
        return;
    }

    // One bounded increment: one candidate file per opportunity. Several files
    // remain in flight across opportunities, so blocking file work never
    // obstructs unrelated state machines.
    while (candidateIndex_ < candidates_.size())
    {
        const std::size_t index = candidateIndex_;
        const std::string canonicalPath = candidates_[index].string();

        // The cursor file resumes after its own line; every later candidate
        // has never been searched and resumes from its top, and every earlier
        // candidate was already searched in the previous result.
        const long long fileAfterLine = index == resumeIndex_ ? resumeAfterLine_ : 0;

        ++candidateIndex_;

        searchFile(canonicalPath, fileAfterLine);

        if (cancellationRequested_.load())
        {
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::Cancelled,
                                    "the file search was cancelled", transferred_ > 0, false);
            return;
        }

        if (timedOut())
        {
            // The execution owns its own timeout. It reports the elapsed fact
            // rather than inventing an outcome.
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                    "the file search exceeded its own timeout of " +
                                    std::to_string(settings_.operationTimeout.count()) + " ms",
                                    transferred_ > 0, true);
            return;
        }

        // The bounded result count and the aggregate serialized bound stop the
        // search early: the result reports that it was bounded rather than
        // concealing it.
        if (resultBounded_ || limitReached_)
            break;
    }

    outcome_.resultType = "file_search";
}

void FileSearchWorker::assemble()
{
    // Human-readable plain text presentation for the model: every match is a
    // "<path>:<line>: <content>" line. The matching content is presented
    // exactly once, here, and never duplicated into the structured evidence.
    std::string rendered;
    rendered.reserve(matchLines_.size() * 24 + 1);

    for (std::size_t index = 0; index < matchLines_.size(); ++index)
    {
        rendered += matchLines_[index].first;
        rendered += ":";
        rendered += std::to_string(matchLines_[index].second);
        rendered += ": ";
        rendered += matchContents_[index];
        rendered += "\n";
    }

    // Structured, directly queryable WAS metadata: each row carries its
    // canonical path and line number, never a second copy of the content.
    protocol::Value matches = protocol::Value::array(std::vector<protocol::Value>());

    for (std::size_t index = 0; index < matchLines_.size(); ++index)
    {
        protocol::Value match = protocol::Value::object();
        match.setMember("path", protocol::Value::text(matchLines_[index].first));
        match.setMember("line", protocol::Value::integer(matchLines_[index].second));
        matches.push(std::move(match));
    }

    // Truthful continuation state: the cursor a follow-up search supplies as
    // after_file and after_line to continue without repeating the whole
    // search. It is the last match position considered, so an oversized line
    // advances it and continuation never stalls.
    protocol::Value result = protocol::Value::object();
    result.setMember("path", protocol::Value::text(target_));
    result.setMember("pattern", protocol::Value::text(pattern_));
    result.setMember("regex", protocol::Value::boolean(regex_));
    result.setMember("case_sensitive", protocol::Value::boolean(caseSensitive_));
    result.setMember("match_count", protocol::Value::integer(static_cast<std::int64_t>(matchLines_.size())));
    result.setMember("matches", std::move(matches));
    result.setMember("text", protocol::Value::text(std::move(rendered)));
    result.setMember("complete", protocol::Value::boolean(!truncated_));
    result.setMember("truncated", protocol::Value::boolean(truncated_));
    result.setMember("after_file", protocol::Value::text(cursorPath_));
    result.setMember("after_line", protocol::Value::integer(cursorLine_));

    // The concise model-facing presentation supplied through the universal
    // capability contract: each file's path once, then its matching lines as
    // "<line>: <content>", grouped by filename; then the truthful summary and
    // the actionable continuation. The structured result above retains the
    // complete queryable evidence; the provider-facing delivery carries only
    // this presentation, never the structured matches array alongside it.
    std::string presentation;

    std::size_t index = 0;

    while (index < matchLines_.size())
    {
        const std::string& path = matchLines_[index].first;

        presentation += path;
        presentation += "\n";

        while (index < matchLines_.size() && matchLines_[index].first == path)
        {
            presentation += std::to_string(matchLines_[index].second);
            presentation += ": ";
            presentation += matchContents_[index];
            presentation += "\n";
            ++index;
        }
    }

    presentation += std::to_string(static_cast<std::int64_t>(matchLines_.size()));
    presentation += matchLines_.size() == 1 ? " match returned." : " matches returned.";

    if (limitReached_ || resultBounded_)
    {
        presentation += " More matches available.";

        if (!cursorPath_.empty())
        {
            presentation += "\nContinuation: after_file=" + cursorPath_;
            presentation += " after_line=" + std::to_string(cursorLine_);
        }
    }
    else if (truncated_)
        presentation += " Some presented lines or files were cut at their configured bounds.";

    outcome_.succeeded = true;
    outcome_.resultType = "file_search";
    outcome_.result = std::move(result);
    outcome_.presentation = std::move(presentation);
}

void FileSearchWorker::settle(const protocol::InvocationOutcome& settledOutcome)
{
    if (settled_)
        return;

    settled_ = true;
    outcome_ = settledOutcome;

    // Owned runtime resources are released before the outcome is reported, so a
    // settled execution accounts for what it owns.
    closeFile(file_);

    if (emitter_ != nullptr && !correlationId_.empty())
        emitter_->settle(correlationId_, outcome_);

    if (owner_ != nullptr)
        owner_->recordExecutionSettled();
}

void FileSearchWorker::execute()
{
    switch (state)
    {
        case fileSearch::VALIDATE:
        {
            validate();

            if (!outcome_.error.isNone())
                state = fileSearch::SETTLE;
            else
            {
                enteredAt_ = std::chrono::steady_clock::now();
                state = fileSearch::ENUMERATE;
            }
        }

        break;

        case fileSearch::ENUMERATE:
        {
            enumerate();

            if (!outcome_.error.isNone())
                state = fileSearch::SETTLE;
            else
                state = fileSearch::PROGRESS;
        }

        break;

        case fileSearch::PROGRESS:
        {
            progress();

            if (!outcome_.error.isNone())
                state = fileSearch::SETTLE;
            else
                state = fileSearch::ASSEMBLE;
        }

        break;

        case fileSearch::ASSEMBLE:
        {
            assemble();

            if (!outcome_.error.isNone())
                state = fileSearch::SETTLE;
            else
                state = fileSearch::SETTLE;
        }

        break;

        case fileSearch::SETTLE:
        {
            settle(outcome_);

            state = alice::engine::system::FINISHED;
        }

        break;

        case alice::engine::system::SHUTDOWN:
        {
            // Shutdown does not relieve an execution of settling its
            // responsibilities.
            if (!settled_)
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file search was shut down before it settled",
                                         transferred_ > 0, false);
            }

            state = fileSearch::SETTLE;
        }

        break;

        case alice::engine::system::ERROR:
        {
            if (!settled_)
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file search entered error handling",
                                         transferred_ > 0, false);
            }

            state = fileSearch::SETTLE;
        }

        break;

        default:
        {
            state = alice::engine::system::ERROR;
        }

        break;
    }
}

// ---------------------------------------------------------------------------
// The native file-search capability
// ---------------------------------------------------------------------------

NativeFileSearchCapability::NativeFileSearchCapability(StateMachineList& machines,
                                                        FileSearchSettings settings)
    : machines_(machines), settings_(std::move(settings))
{
}

const protocol::CapabilityDeclaration& NativeFileSearchCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;

        declaration.namespaceName = fileNamespace;
        declaration.description =
            "Bounded native source discovery. Searches one file or a directory "
            "recursively for literal text or a regular expression, respecting "
            ".gitignore rules and excluding binary files by default. The model-facing "
            "presentation groups matching lines under each file's path once, followed "
            "by \"<line>: <content>\" lines, with a truthful match summary and an "
            "actionable continuation cursor. Path-and-line metadata is retained as "
            "structured WAS evidence, with truthful truncation reporting. No indexing "
            "subsystem exists and no external shell command is ever invoked.";
        declaration.origin = nativeHostingOrigin;

        declaration.operations.push_back(operation(
            "search",
            "Search a file or a directory recursively for the pattern. regex "
            "selects regular-expression matching, case_sensitive selects "
            "case-sensitive literal matching (default true), glob filters "
            "filenames, context_lines captures surrounding lines, limit bounds "
            "the result count, after_file and after_line continue a previous "
            "bounded result without repeating it, include_binary and "
            "include_ignored opt into binary and ignored files. The presented "
            "result is bounded in serialized bytes and reports truncation "
            "truthfully. Example: {\"path\":\"engine/src\",\"pattern\":\"TODO\","
            "\"glob\":\"*.cpp\"}.",
            "file_search",
            {
                parameter("path", "string", "The file to search, or the directory to search"
                          " recursively. Absolute, or relative to the session's project"
                          " workspace.", true),
                parameter("pattern", "string", "The text to find, or the regular expression"
                          " when regex is true. Unicode is preserved exactly.", true),
                parameter("regex", "boolean", "Match the pattern as a regular expression"
                          " instead of literal text.", false),
                parameter("case_sensitive", "boolean", "Match case-sensitively (default true)."
                          " When false, ASCII letters match case-insensitively.", false),
                parameter("glob", "string", "Filename filter for directory traversal, e.g."
                          " \"*.cpp\". Empty matches every filename.", false),
                parameter("context_lines", "integer", "Surrounding context lines captured with"
                          " each match. 0 captures none (default).", false),
                parameter("limit", "integer", "Maximum number of matches to return. 0 or"
                          " omitted returns every match within the scan and serialized"
                          " bounds.", false),
                parameter("after_file", "string", "Continue a previous bounded result: resume"
                          " at this file, after after_line. Empty searches from the top.", false),
                parameter("after_line", "integer", "Continue a previous result: only matches"
                          " after this line number are returned. 0 searches from the top.", false),
                parameter("include_binary", "boolean", "Search binary files too (default false:"
                          " binary files are excluded from text searches).", false),
                parameter("include_ignored", "boolean", "Search .gitignore-ignored files too"
                          " (default false: ignored files and directories are excluded).", false)
            },
            false));

        return declaration;
    }();

    return declared;
}

std::size_t NativeFileSearchCapability::invocationCount() const
{
    return invocationCount_;
}

std::size_t NativeFileSearchCapability::spawnedExecutionCount() const
{
    return spawnedExecutionCount_;
}

std::size_t NativeFileSearchCapability::settledExecutionCount() const
{
    return settledExecutionCount_;
}

std::size_t NativeFileSearchCapability::refusedExecutionCount() const
{
    return refusedExecutionCount_;
}

std::size_t NativeFileSearchCapability::deferredRefusalCount() const
{
    return deferredRefusalCount_;
}

std::size_t NativeFileSearchCapability::maximumConcurrentExecutions() const
{
    return settings_.maximumConcurrentWorkers;
}

void NativeFileSearchCapability::recordExecutionSettled()
{
    if (inFlight_ > 0)
        --inFlight_;

    ++settledExecutionCount_;
}

protocol::InvocationOutcome NativeFileSearchCapability::invoke(const protocol::InvocationRequest& request,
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

    // The operation is dispatched on its own name within the namespace, so one
    // registration serves the single search operation and no separate protocol
    // path exists.
    const std::string suffix = request.operation.size() > std::string(fileNamespace).size() + 1
                                ? request.operation.substr(std::string(fileNamespace).size() + 1)
                                : std::string();

    if (suffix != "search")
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::UnknownOperation,
                        "the file capability does not provide " + request.operation, false, false);
    }

    // The explicit concurrency boundary. An execution beyond it is refused
    // explicitly rather than accommodated, and nothing is invented about it.
    if (inFlight_ >= settings_.maximumConcurrentWorkers)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                        "the concurrent file-search execution bound of " +
                        std::to_string(settings_.maximumConcurrentWorkers) + " is exhausted",
                        false, true);
    }

    if (request.emitter == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                        "this invocation provides no emitter to settle its outcome", false, false);
    }

    if (request.correlationId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidMessage,
                        "this invocation carries no correlation identity to settle", false, false);
    }

    // The identity is claimed before any execution is admitted, so an execution
    // can never exist whose outcome has no correlated destination.
    auto workerReference = std::make_shared<std::weak_ptr<FileSearchWorker>>();

    if (!request.emitter->defer(request.correlationId, [workerReference] {
            const std::shared_ptr<FileSearchWorker> execution = workerReference->lock();

            if (execution != nullptr)
                execution->requestCancellation();
        }))
    {
        ++deferredRefusalCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                        "the deferred settlement capacity is exhausted", false, true);
    }

    // Workspace-relative paths resolve against the originating session's project
    // workspace when the association resolves. An absolute path is used exactly
    // as supplied; baseDirectory remains the fallback for an invocation without
    // a resolved association.
    FileSearchSettings workerSettings = settings_;

    if (settings_.workspaceResolver != nullptr && !request.sessionId.empty())
    {
        const projects::WorkspaceResolution resolution =
            settings_.workspaceResolver->resolve(request.sessionId);

        if (resolution.resolved)
            workerSettings.baseDirectory = resolution.workspaceRoot;
    }

    // One independent execution per invocation. It owns its own progression,
    // timing, result and cleanup, and it settles this identity when it finishes.
    const std::shared_ptr<FileSearchWorker> worker = machines_.create<FileSearchWorker>(
        machines_, workerSettings, this,
        request.arguments, request.correlationId, request.emitter, request.sessionId);

    *workerReference = worker;

    ++spawnedExecutionCount_;
    ++inFlight_;

    protocol::InvocationOutcome outcome;

    outcome.deferred = true;

    return outcome;
}
}
