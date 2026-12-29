//
// The consolidated native file-manipulation capability (Mission 8; Mission 11
// source decomposition). Extracted unchanged from the consolidated native
// capability implementation: one registration serves the write, edit, append,
// delete, move, copy, list and stat operations of the file namespace. Reading is
// deliberately absent: the one authoritative file-reading implementation is the
// file capability's read operation, so no second file reader exists here.
// Fingerprint-guarded operations verify the whole-document fingerprint
// established by file.read against the canonical path; a stale fingerprint is
// recovered through one SQL EXISTS query on the committed WAS records when it
// was previously issued for the same session and canonical path, with an
// explicit warning, and is otherwise refused. Every committed change is atomic:
// the complete content is written to a temporary file in the target's own
// directory, synchronised and renamed over the target, so a failure before the
// rename leaves the target untouched and nothing is partially modified.
//

#include "alice/engine/native_capabilities.h"
#include "alice/engine/native_capability_primitives.h"
#include "alice/engine/native_source_edit_primitives.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace alice::engine::capabilities
{

using namespace alice::engine::capabilities::internal;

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

}
