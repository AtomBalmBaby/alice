//
// context_fresh_sources.cpp — the engine-owned fresh source acquisition
// subsystem for the replace-fresh retention mode.
//
// replace-fresh is genuinely distinct from every historical exclusion strategy:
// it does not re-select among committed acquisitions — it acquires each eligible
// source file fresh through the existing file.read capability, commits that fresh
// acquisition to WAS with its current fingerprint, and replaces the historical
// source acquisitions in the candidate with that fresh evidence.
//
// The acquisition boundary is engine-owned: production binds it to the existing
// file.read capability's own bounded read path, so no secondary filesystem reader
// exists beside it. An acquisition that cannot be made is reported truthfully by
// its absence; nothing is invented about it and no history is altered.
//
// An established fresh acquisition is reused while its source has not been
// committed-written since; only reacquisition when necessary replaces it, so a
// control change never causes Alice to reread every source file unnecessarily.
// The active projection is untouched; no history is deleted.
//

#include "alice/engine/session_context.h"
#include "alice/engine/json.h"
#include "alice/engine/database.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace alice::engine::context
{

namespace
{

// Parse a payload into its root node. An unparsable payload yields an empty node;
// the information it carried is reported through its absence, never coerced.
alice::engine::json::Node parsePayload(const std::string& payload)
{
    alice::engine::json::Document document;
    std::string parseMessage;

    if (payload.empty() || !alice::engine::json::Document::parse(payload, document, parseMessage))
        return alice::engine::json::Node();

    return document.root();
}

std::string payloadMember(const alice::engine::json::Node& payload, const std::string& key)
{
    const alice::engine::json::Node* member = payload.member(key);

    if (member == nullptr || !member->isString())
        return std::string();

    std::string text;
    std::string message;

    if (!member->asString(text, message))
        return std::string();

    return text;
}

// The committed arguments of one tool invocation, read exactly as committed.
alice::engine::json::Node committedArguments(const alice::engine::json::Node& payloadRoot)
{
    const alice::engine::json::Node* arguments = payloadRoot.member("arguments");

    if (arguments == nullptr)
        return alice::engine::json::Node();

    if (arguments->isObject())
        return *arguments;

    return alice::engine::json::Node();
}

// One committed argument member as text. Absence is reported as absence.
std::string argumentMember(const alice::engine::json::Node& arguments, const std::string& key)
{
    const alice::engine::json::Node* member = arguments.member(key);

    if (member == nullptr || !member->isString())
        return std::string();

    std::string text;
    std::string message;

    if (!member->asString(text, message))
        return std::string();

    return text;
}

// The engine-owned canonical source identity of one path: redundant separators
// collapse, a leading "./" and a trailing separator are dropped. An empty path
// stays empty, and two different files never collapse into one identity.
std::string canonicalSourcePath(const std::string& path)
{
    if (path.empty())
        return std::string();

    std::string normalized;
    normalized.reserve(path.size());
    bool previousSeparator = true;

    for (char character : path)
    {
        if (character == '/')
        {
            if (previousSeparator)
                continue;
            previousSeparator = true;
        }
        else
            previousSeparator = false;

        normalized.push_back(character);
    }

    while (normalized.size() > 1 && normalized.back() == '/')
        normalized.pop_back();

    if (normalized.size() > 2 && normalized.compare(0, 2, "./") == 0)
        normalized.erase(0, 2);

    return normalized;
}

// The canonical source paths represented in the retrieved records, in the order
// they are first committed: each unique file.read acquisition's canonical path.
std::vector<std::string> sourcePathsIn(const std::vector<session::SessionRecord>& records)
{
    std::vector<std::string> paths;
    std::unordered_set<std::string> seen;

    for (const session::SessionRecord& record : records)
    {
        if (record.kind != session::recordToolInvocation)
            continue;

        const alice::engine::json::Node root = parsePayload(record.payload);

        if (payloadMember(root, "operation") != "file.read")
            continue;

        const std::string path = canonicalSourcePath(
            argumentMember(committedArguments(root), "path"));

        if (path.empty() || seen.count(path) != 0)
            continue;

        seen.insert(path);
        paths.push_back(path);
    }

    return paths;
}

// Whether a committed file write to the canonical path is observed in the
// retrieved records: engine-owned evidence the established acquisition may no
// longer describe the current source. Absence of write evidence means the
// established acquisition remains current and is reused.
bool sourceWrittenSince(const std::vector<session::SessionRecord>& records,
                        const std::string& path)
{
    for (const session::SessionRecord& record : records)
    {
        if (record.kind != session::recordToolInvocation)
            continue;

        const alice::engine::json::Node root = parsePayload(record.payload);
        const std::string operation = payloadMember(root, "operation");

        if (operation != "file.write" && operation != "file_replace")
            continue;

        const std::string written = canonicalSourcePath(
            argumentMember(committedArguments(root), "path"));

        if (written == path)
            return true;
    }

    return false;
}

// Observe one submitted completion addressed to its owner within a bounded wait.
// The commit is local and fast; a completion that does not arrive within the
// bound is reported by its absence, never accommodated. Observation never blocks
// beyond this bound and never calls back into the submitter.
bool observeCompletion(session::SessionStore& store, const std::string& owner,
                       std::string& messageOut)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);

    while (std::chrono::steady_clock::now() < deadline)
    {
        database::CompletedOperation record;

        if (store.scope()->takeCompletedFor(owner, record))
        {
            if (record.status != database::OperationStatus::Succeeded)
            {
                messageOut = record.message;
                return false;
            }

            return true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    messageOut = "the fresh acquisition commit did not complete within this bound";
    return false;
}

} // namespace

// Binds the engine-owned fresh acquisition boundary. Production binds it to the
// existing file.read capability; absence stands as absence and no secondary
// filesystem reader is accommodated.
void ContextManager::setFreshSourceAcquirer(FreshSourceAcquirer* acquirer)
{
    std::lock_guard<std::mutex> lock(mutex_);
    freshAcquirer_ = acquirer;
}

std::vector<FreshSourceAcquisition> ContextManager::freshSources(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    const auto found = freshAcquisitions_.find(sessionId);

    return found == freshAcquisitions_.end() ? std::vector<FreshSourceAcquisition>()
                                             : found->second;
}

// Establishes the fresh acquisitions the replace-fresh candidate uses. Each
// unique canonical source represented in the records is acquired through the
// engine-owned acquisition boundary — production binds it to the existing
// file.read capability — and the fresh acquisition is committed to WAS with its
// current fingerprint. An established acquisition is reused while its source has
// not been committed-written since; only reacquisition when necessary replaces
// it. The active projection is untouched; no history is deleted; the committed
// fresh records are returned so the candidate construction builds over them.
std::vector<session::SessionRecord> ContextManager::establishFreshSources(
    const std::string& sessionId,
    const std::vector<session::SessionRecord>& records)
{
    std::vector<session::SessionRecord> committed;

    FreshSourceAcquirer* acquirer = nullptr;
    std::vector<FreshSourceAcquisition> established;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        acquirer = freshAcquirer_;

        const auto found = freshAcquisitions_.find(sessionId);
        if (found != freshAcquisitions_.end())
            established = found->second;
    }

    // Without an established acquisition boundary there is nothing to acquire:
    // absence is reported, never accommodated with a secondary reader.
    if (acquirer == nullptr)
        return committed;

    const std::shared_ptr<session::SessionStore> store = storeReadiness_.tryAcquire(scopeName_);

    if (store == nullptr)
        return committed;

    const std::vector<std::string> paths = sourcePathsIn(records);

    for (const std::string& path : paths)
    {
        const auto existing = std::find_if(established.begin(), established.end(),
            [&path](const FreshSourceAcquisition& acquisition)
            { return acquisition.path == path; });

        // Reuse the established acquisition while its source has not been
        // committed-written since: no reacquisition is necessary.
        if (existing != established.end() && !sourceWrittenSince(records, path))
            continue;

        FreshSourceAcquirer::Result result;
        std::string message;

        if (!acquirer->acquire(path, result, message))
        {
            // An acquisition that cannot be made is reported truthfully by its
            // absence: the source simply carries no fresh acquisition. Nothing is
            // invented about it and no history is altered.
            continue;
        }

        const std::int64_t totalLines = result.totalLines > 0 ? result.totalLines : 1;

        const std::string presentation = path + "\n"
            + "lines 1-" + std::to_string(totalLines) + " of " + std::to_string(totalLines)
            + "; fingerprint " + result.fingerprint
            + (result.complete ? "; complete" : "; the content is incomplete")
            + "\n" + result.content;

        const std::string invocationId = "fresh-acquisition-" + sessionId + "-"
            + std::to_string(std::hash<std::string>{}(path));

        const std::string invocationPayload =
            "{\"index\":0,\"callId\":\"" + invocationId + "\""
            + ",\"functionName\":\"file_read\",\"operation\":\"file.read\""
            + ",\"operationResolved\":true,\"receiver\":\"native-engine\""
            + ",\"arguments\":{\"path\":\"" + alice::engine::escapeJsonString(path) + "\"}"
            + ",\"argumentsParsed\":true,\"complete\":true,\"problem\":\"\"}";

        const std::string resultData =
            "{\"path\":\"" + alice::engine::escapeJsonString(path) + "\""
            + ",\"content_hash\":\"" + alice::engine::escapeJsonString(result.fingerprint) + "\""
            + ",\"total_lines\":" + std::to_string(totalLines)
            + ",\"start_line\":1,\"end_line\":" + std::to_string(totalLines)
            + ",\"fresh_acquisition\":true"
            + ",\"presentation\":\"" + alice::engine::escapeJsonString(presentation) + "\"}";

        const std::string invocationOwner = "fresh-invocation-" + sessionId + "-"
            + std::to_string(std::hash<std::string>{}(path));
        const std::string resultOwner = "fresh-result-" + sessionId + "-"
            + std::to_string(std::hash<std::string>{}(path));

        const auto invocationSubmission = store->appendRecord(
            sessionId, invocationId, session::recordToolInvocation, "assistant",
            "", "", "", invocationPayload, invocationOwner);

        if (!invocationSubmission.submitted())
            continue;

        const auto resultSubmission = store->recordToolResult(
            sessionId, invocationId, "succeeded", result.content, resultData, resultOwner);

        if (!resultSubmission.submitted())
            continue;

        std::string failureMessage;

        if (!observeCompletion(*store, invocationOwner, failureMessage)
            || !observeCompletion(*store, resultOwner, failureMessage))
            continue;

        session::SessionRecord invocation;
        invocation.id = invocationId;
        invocation.sessionId = sessionId;
        invocation.kind = session::recordToolInvocation;
        invocation.role = "assistant";
        invocation.payload = invocationPayload;
        invocation.seq = invocationSubmission.outcome != nullptr
            ? invocationSubmission.outcome->seq : 0;

        session::SessionRecord resultRecord;
        resultRecord.id = invocationId + ":result";
        resultRecord.sessionId = sessionId;
        resultRecord.kind = session::recordToolResult;
        resultRecord.role = "tool";
        resultRecord.parentId = invocationId;
        resultRecord.content = result.content;
        resultRecord.payload = "{\"status\":\"succeeded\",\"data\":" + resultData + "}";
        resultRecord.seq = resultSubmission.outcome != nullptr
            ? resultSubmission.outcome->seq : 0;

        committed.push_back(invocation);
        committed.push_back(resultRecord);

        FreshSourceAcquisition acquisition;
        acquisition.path = path;
        acquisition.fingerprint = result.fingerprint;
        acquisition.invocationId = invocationId;
        acquisition.resultId = resultRecord.id;
        acquisition.seq = invocation.seq;

        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<FreshSourceAcquisition>& establishedList = freshAcquisitions_[sessionId];

        const auto found = std::find_if(establishedList.begin(), establishedList.end(),
            [&path](const FreshSourceAcquisition& entry)
            { return entry.path == path; });

        if (found != establishedList.end())
            *found = acquisition;
        else
            establishedList.push_back(acquisition);
    }

    return committed;
}

} // namespace alice::engine::context