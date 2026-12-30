//
// Native file-reading capability implementation (Mission 3).
// Mission 11 decomposition of native_capabilities.cpp: the one authoritative
// file-reading capability lives here. The shared primitives live in
// native_capability_support; no duplicate definition exists in this file.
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
} // namespace alice::engine::capabilities
