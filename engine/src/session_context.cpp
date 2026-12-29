//
// Inference context management implementation.
//
// Context construction reads authoritative session records through the
// existing scope boundary and assembles a disposable working projection.
// Reconstruction never deletes or overwrites authoritative records; excluded
// information remains accessible through the database and its provenance is
// tracked in the projection. Selection is deterministic: essential information
// is preserved, category-flagged redundancy is filtered, and ordinary historic
// information is included newest-first while the effective ceiling is respected.
//

#include "alice/engine/session_context.h"
#include "alice/engine/json.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <sstream>

#include "alice/engine/json.h"
#include "alice/engine/configuration_loader.h"
#include "alice/engine/model_tool_adapter.h"
#include "alice/engine/engine_instance.h"

namespace alice::engine::context
{

namespace
{

std::atomic<std::int64_t> constructionCounter{ 0 };

std::int64_t systemMillis()
{
    return static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

// A stable, conservative content fingerprint for redundancy comparison. It
// compares recorded content; it never invents equivalence between different
// information.
std::string contentFingerprint(const std::string& text)
{
    std::uint64_t hash = 1469598103934665607ULL;

    for (const char character : text)
    {
        hash ^= static_cast<std::uint8_t>(character);
        hash *= 1099511628211ULL;
    }

    std::ostringstream rendered;

    rendered << std::hex << hash;

    return rendered.str();
}

std::string excludedCategoriesJson(const std::vector<std::string>& categories)
{
    std::ostringstream json;

    json << '[';

    bool first = true;

    for (const std::string& category : categories)
    {
        if (!first)
            json << ',';

        first = false;

                json << '"' << alice::engine::escapeJsonString(category) << '"';
    }

    json << ']';

    return json.str();
}

// Parse a payload into its root node. An unparsable payload yields an empty
// node; the information it carried is reported through its absence, never
// coerced.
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

// The concise model-facing presentation committed with one tool result record
// through the universal capability contract. Empty when the capability supplied
// none: the projection then retains its compatible fallback, the authoritative
// serialized content. This is a generic committed fact, never operation-name
// dependent filtering: the authoritative record itself is never altered and the
// complete structured result remains queryable through WAS.
std::string committedPresentation(const std::string& payload)
{
    const alice::engine::json::Node root = parsePayload(payload);
    const alice::engine::json::Node* data = root.member("data");

    if (data == nullptr)
        return std::string();

    return payloadMember(*data, "presentation");
}

}

// ---------------------------------------------------------------------------
// ContextBudget
// ---------------------------------------------------------------------------

std::int64_t ContextBudget::effectiveInputCeiling() const
{
    std::int64_t basis = configuredBudgetTokens;

    if (basis <= 0)
        basis = capacityTokens.value_or(0);
    else if (capacityTokens.has_value() && *capacityTokens > 0 && *capacityTokens < basis)
        basis = *capacityTokens;

    if (basis <= 0)
        return 0;

    return basis - generationReserveTokens - estimateMarginTokens;
}

// ---------------------------------------------------------------------------
// TokenEstimator
// ---------------------------------------------------------------------------

std::int64_t TokenEstimator::estimate(const std::string& text)
{
    if (text.empty())
        return 0;

    return static_cast<std::int64_t>(std::ceil(static_cast<double>(text.size()) / charactersPerToken));
}

// ---------------------------------------------------------------------------
// ContextSelectionPolicy
// ---------------------------------------------------------------------------

bool ContextSelectionPolicy::validate(std::string& message) const
{
    message.clear();

    if (recentInteractionRecords < 1)
    {
        message = "the recent interaction window must retain at least one record";
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// InferenceContext
// ---------------------------------------------------------------------------

// The provider-facing rendering of one context item. canonicalMessages() and
// the token estimator share it, so an item is estimated from exactly what the
// provider receives rather than from its stored record payload. A tool
// result's tool-call identity is resolved by canonicalMessages() from its
// invocation; it is absent here.
std::optional<inference::CanonicalMessage> canonicalMessageFor(const ContextItem& item)
{
    if (item.kind == session::recordMissionInstruction || item.kind == "handoff_report")
        return inference::CanonicalMessage{ inference::MessageRole::System, item.content, "", "", "" };

    if (item.kind == "todo" || item.kind == session::recordUserMessage)
        return inference::CanonicalMessage{ inference::MessageRole::User, item.content, "", "", "" };

    if (item.kind == session::recordAssistantResponse)
        return inference::CanonicalMessage{ inference::MessageRole::Assistant, item.content, "", "", "" };

    if (item.kind == session::recordToolInvocation)
    {
        std::string callId;
        std::string functionName;
        std::string arguments = "{}";
        json::Document payload;
        std::string parseMessage;
        if (json::Document::parse(item.payload, payload, parseMessage))
        {
            if (const json::Node* node = payload.root().member("callId"); node != nullptr)
                node->asString(callId, parseMessage);
            if (const json::Node* node = payload.root().member("functionName"); node != nullptr)
                node->asString(functionName, parseMessage);
            if (const json::Node* node = payload.root().member("arguments"); node != nullptr)
                arguments = node->serialize();
        }
        if (callId.empty())
            callId = item.recordId;
        inference::CanonicalMessage message;
        message.role = inference::MessageRole::Assistant;
        message.content = "";
        message.toolCallId = callId;
        message.toolName = functionName.empty() ? item.content : functionName;
        message.toolArguments = arguments;
        return message;
    }

    if (item.kind == session::recordToolResult)
    {
        inference::CanonicalMessage message;
        message.role = inference::MessageRole::Tool;
        message.content = item.content;
        return message;
    }

    if (item.kind == session::recordRejectedToolInvocation)
    {
        // Mission 21: a provider-rejected tool invocation is committed
        // evidence, never an executable invocation, and it never carries a
        // tool_call_id. The provider refused the call and it was never
        // announced as an assistant tool call, so a tool-role message here
        // would reference an invocation identity no provider can resolve and
        // would be refused as an invalid request — the very failure this
        // mission repairs. The rejection is presented as supervisor
        // information carrying the provider's own reported facts. Nothing
        // here executes or translates the rejected call.
        std::string functionName;
        std::string callId;
        std::string reason;
        std::string arguments;
        json::Document payload;
        std::string parseMessage;

        if (json::Document::parse(item.payload, payload, parseMessage))
        {
            if (const json::Node* node = payload.root().member("functionName"); node != nullptr)
                node->asString(functionName, parseMessage);

            if (const json::Node* node = payload.root().member("callId"); node != nullptr)
                node->asString(callId, parseMessage);

            if (const json::Node* node = payload.root().member("reason"); node != nullptr)
                node->asString(reason, parseMessage);

            if (const json::Node* node = payload.root().member("arguments"); node != nullptr)
                node->asString(arguments, parseMessage);
        }

        // The reported facts are stated exactly; absence stays absence and
        // is never invented.
        std::string content = "The provider rejected one of the model's tool "
                              "invocations and reported that rejection. It was "
                              "not executed and is not retried automatically.";

        if (!functionName.empty())
            content += " Rejected tool: " + functionName;

        if (!callId.empty())
            content += " Provider call id: " + callId;

        if (!reason.empty())
            content += " Reported reason: " + reason;

        if (!arguments.empty())
            content += " Available arguments: " + arguments;

        inference::CanonicalMessage message;
        message.role = inference::MessageRole::System;
        message.content = content;
        return message;
    }

    return std::nullopt;
}

std::int64_t estimateProviderFacingTokens(const ContextItem& item)
{
    const std::optional<inference::CanonicalMessage> message = canonicalMessageFor(item);

    if (!message.has_value())
        return 0;

    return TokenEstimator::estimate(message->content) +
           TokenEstimator::estimate(message->toolName) +
           TokenEstimator::estimate(message->toolArguments) +
           TokenEstimator::estimate(message->toolCallId);
}

std::vector<inference::CanonicalMessage> InferenceContext::canonicalMessages() const
{
    std::vector<inference::CanonicalMessage> messages;
    std::unordered_map<std::string, std::string> toolCallIds;

    for (const ContextItem& item : items_)
    {
        std::optional<inference::CanonicalMessage> message = canonicalMessageFor(item);

        if (!message.has_value())
            continue;

        if (item.kind == session::recordToolInvocation)
            toolCallIds[item.recordId] = message->toolCallId;
        else if (item.kind == session::recordToolResult)
        {
            const auto found = toolCallIds.find(item.parentId);
            if (found != toolCallIds.end())
                message->toolCallId = found->second;
        }

        messages.push_back(std::move(*message));
    }
    return messages;
}

std::int64_t InferenceContext::remainingHeadroom() const
{
    const std::int64_t ceiling = budget_.effectiveInputCeiling();

    if (ceiling <= 0)
        return 0;

    return ceiling - consumedEstimatedTokens_;
}

// ---------------------------------------------------------------------------
// ContextBuilder
// ---------------------------------------------------------------------------

ContextBuildResult ContextBuilder::build(const std::string& sessionId,
                                         const std::vector<session::SessionRecord>& records,
                                         const std::vector<session::TodoRecord>& todos,
                                         const std::vector<session::HandoffRecord>& handoffs,
                                         const ContextSelectionPolicy& policy,
                                         const ContextBudget& budget,
                                         bool handoffRooted, const std::string& handoffId,
                                         const std::unordered_set<std::string>&
                                             requiredDeliveryIds)
{
    ContextBuildResult result;

    std::string policyMessage;

    if (!policy.validate(policyMessage))
    {
        result.message = policyMessage;
        return result;
    }

    InferenceContext context;

    context.sessionId_ = sessionId;
    context.kind_ = handoffRooted ? "handoff" : "active";
    context.handoffId_ = handoffId;
    context.budget_ = budget;
    context.builtAt_ = std::chrono::system_clock::now();
    {
        static std::atomic<std::uint64_t> lineageCounter{ 0 };
        context.lineage_ = "lineage-" + sessionId + "-" + std::to_string(lineageCounter.fetch_add(1) + 1) +
                           "-" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     context.builtAt_.time_since_epoch()).count());
    }

    // Convert every authoritative record into a tracked item with its own
    // estimate. Nothing is dropped silently.
    std::vector<ContextItem> items;

    items.reserve(records.size());
    std::int64_t sourceCoveredSeq = 0;

    for (const session::SessionRecord& record : records)
    {
        if (record.seq > sourceCoveredSeq)
            sourceCoveredSeq = record.seq;

        // These records are authoritative operational evidence, but
        // canonicalMessages() does not transmit them to the provider. Charging
        // their payloads against context admission is both false accounting and
        // a source of artificial starvation for real model input.
        if (record.kind == session::recordThinking ||
            record.kind == session::recordEvent ||
            record.kind == session::recordEvidence)
            continue;

        ContextItem item;

        item.recordId = record.id;
        item.seq = record.seq;
        item.kind = record.kind;
        item.role = record.role;
        item.requestId = record.requestId;
        item.parentId = record.parentId;
        item.content = record.content;
        item.payload = record.payload;

        // The model-facing content of a committed tool result is its committed
        // presentation when the capability supplied one through the universal
        // contract; otherwise the projection retains its compatible fallback,
        // the authoritative serialized content. The authoritative record itself
        // is never altered, and the complete structured result remains queryable
        // through WAS.
        if (record.kind == session::recordToolResult)
        {
            const std::string presentation = committedPresentation(record.payload);

            if (!presentation.empty())
                item.content = presentation;
        }

        // Estimated from the provider-facing rendering: the stored payload
        // (structured data, metadata) is not what the provider receives.
        item.estimatedTokens = estimateProviderFacingTokens(item);
        // The intended operation the model stated is available to context
        // management as committed information. A record that states none carries
        // none: it is never fabricated and never affects selection.
        if (record.kind == session::recordToolInvocation)
            item.purpose = payloadMember(parsePayload(record.payload), "purpose");
        item.origin = ItemOrigin::Excluded;

        items.push_back(std::move(item));
    }

    // Synthetic essential working information: the handoff report and the
    // outstanding TODOs. These are current direction and unresolved work, not
    // historical records, and they precede history in sequence.
    if (handoffRooted && !handoffs.empty())
    {
        ContextItem handoffItem;

        handoffItem.recordId = handoffs.front().id;
        handoffItem.seq = -1;
        handoffItem.kind = "handoff_report";
        handoffItem.role = "system";
        handoffItem.content = handoffs.front().report;
        handoffItem.estimatedTokens = TokenEstimator::estimate(handoffs.front().report);
        handoffItem.origin = ItemOrigin::Included;

        items.push_back(std::move(handoffItem));
    }

    for (const session::TodoRecord& todo : todos)
    {
        if (todo.status == "completed" || todo.status == "cancelled")
            continue;

        ContextItem todoItem;

        todoItem.recordId = todo.id;
        todoItem.seq = -2;
        todoItem.kind = "todo";
        todoItem.role = "user";
        todoItem.content = "[session todo " + todo.status + "] " + todo.title +
                          (todo.details.empty() ? "" : " — " + todo.details);
        todoItem.estimatedTokens = TokenEstimator::estimate(todoItem.content);
        todoItem.origin = ItemOrigin::Included;

        items.push_back(std::move(todoItem));
    }

    // Tool-call relationships: a result is found by its parent invocation
    // identity. An unresolved invocation stays explicitly unresolved; its
    // missing result is never fabricated.
    std::unordered_map<std::string, std::string> resultForInvocation;

    for (const ContextItem& item : items)
        if (item.kind == session::recordToolResult && !item.parentId.empty())
            resultForInvocation[item.parentId] = item.recordId;

    // Payload-derived facts for deterministic filtering.
    std::unordered_map<std::string, std::int64_t> latestReadSeqByPath;
    std::unordered_map<std::string, std::int64_t> latestListingSeqByArguments;
    std::unordered_map<std::string, std::string> payloadByInvocationId;
    std::unordered_map<std::string, std::string> resultContentFingerprint;
    std::int64_t latestDiagnosticResultSeq = -1;

    for (const ContextItem& item : items)
    {
        if (item.kind == session::recordToolInvocation)
        {
            payloadByInvocationId[item.recordId] = item.payload;

            const alice::engine::json::Node root = parsePayload(item.payload);
            const std::string operation = payloadMember(root, "operation");
            const std::string arguments = payloadMember(root, "arguments");

            if (operation == "file.read")
            {
                const std::string path = payloadMember(parsePayload(arguments), "path");

                if (!path.empty())
                    latestReadSeqByPath[path] = item.seq;
            }
            else if (operation == "file.list")
                latestListingSeqByArguments[arguments] = item.seq;
        }
        else if (item.kind == session::recordToolResult)
        {
            resultContentFingerprint[item.recordId] = contentFingerprint(item.content);

            const auto payload = payloadByInvocationId.find(item.parentId);

            if (payload != payloadByInvocationId.end())
            {
                const std::string operation = payloadMember(parsePayload(payload->second), "operation");

                if (operation.find("diagnostic") != std::string::npos && item.seq > latestDiagnosticResultSeq)
                    latestDiagnosticResultSeq = item.seq;
            }
        }
    }

    // The recent interaction window and the current direction.
    const std::int64_t windowSize = policy.recentInteractionRecords;

    std::int64_t newestRecordSeq = -1;

    for (const ContextItem& item : items)
        if (item.seq > newestRecordSeq)
            newestRecordSeq = item.seq;

    // The projection's covered sequence is the greatest authoritative record
    // sequence it incorporates; incremental maintenance appends beyond it.
    context.setCoveredSeq(sourceCoveredSeq);

    const std::int64_t windowStartSeq = newestRecordSeq - windowSize + 1;

    std::int64_t lastUserMessageSeq = -1;

    for (const ContextItem& item : items)
        if (item.kind == session::recordUserMessage)
            lastUserMessageSeq = item.seq;

    // Classification. Essential information is never excluded. Category-flagged
    // redundancy stays excluded. Ordinary historic information is provisional
    // and decided by the fit pass newest-first.
    std::vector<bool> essential(items.size(), false);
    std::vector<bool> provisional(items.size(), false);
    std::vector<std::string> seenResultFingerprints;

    for (size_t position = 0; position < items.size(); ++position)
    {
        ContextItem& item = items[position];

        const bool synthetic = item.kind == "handoff_report" || item.kind == "todo";
        const bool inWindow = !synthetic && item.seq >= windowStartSeq;
        const bool isLastUser = item.kind == session::recordUserMessage && item.seq == lastUserMessageSeq;
        const bool unresolvedInvocation =
            item.kind == session::recordToolInvocation &&
            resultForInvocation.find(item.recordId) == resultForInvocation.end();

        // Mission 21: a committed provider-rejection record carries the
        // recovery direction; it is essential information the model must see,
        // never silently excluded by the fit pass.
        const bool requiredDelivery =
            (item.kind == session::recordToolInvocation &&
             requiredDeliveryIds.count(item.recordId) != 0) ||
            (item.kind == session::recordToolResult &&
             requiredDeliveryIds.count(item.parentId) != 0);

        essential[position] = synthetic || inWindow || isLastUser || unresolvedInvocation ||
                             requiredDelivery ||
                             item.kind == session::recordMissionInstruction ||
                             item.kind == session::recordRejectedToolInvocation;

        if (essential[position])
        {
            item.origin = ItemOrigin::Included;

            // Essential results also seed redundancy comparison.
            if (item.kind == session::recordToolResult)
            {
                const auto fingerprint = resultContentFingerprint.find(item.recordId);

                if (fingerprint != resultContentFingerprint.end())
                    seenResultFingerprints.push_back(fingerprint->second);
            }

            continue;
        }

        std::string category;
        std::string reason;

        if (item.kind == session::recordThinking && policy.excludeSettledHistoricalReasoning)
        {
            category = "settled_reasoning";
            reason = "historical reasoning settled outside the recent interaction window";
        }
        else if (item.kind == session::recordToolInvocation && policy.excludeSupersededFileReads)
        {
            const alice::engine::json::Node root = parsePayload(item.payload);

            if (payloadMember(root, "operation") == "file.read")
            {
                const std::string path = payloadMember(parsePayload(payloadMember(root, "arguments")), "path");

                const auto latest = latestReadSeqByPath.find(path);

                if (!path.empty() && latest != latestReadSeqByPath.end() && latest->second > item.seq)
                {
                    category = "superseded_file_read";
                    reason = "a later read of the same path supersedes this read";
                }
            }
        }
        else if (item.kind == session::recordToolResult && policy.excludeRedundantToolResults)
        {
            const auto fingerprint = resultContentFingerprint.find(item.recordId);

            if (fingerprint != resultContentFingerprint.end())
            {
                const auto existing = std::find(seenResultFingerprints.begin(),
                                               seenResultFingerprints.end(), fingerprint->second);

                if (existing != seenResultFingerprints.end())
                {
                    category = "redundant_tool_result";
                    reason = "this result repeats content already retained";
                }
                else
                    seenResultFingerprints.push_back(fingerprint->second);
            }
        }
        else if (item.kind == session::recordToolInvocation && policy.excludeRepeatedDirectoryListings)
        {
            const std::string arguments = payloadMember(parsePayload(item.payload), "arguments");

            const auto latest = latestListingSeqByArguments.find(arguments);

            if (latest != latestListingSeqByArguments.end() && latest->second > item.seq)
            {
                category = "repeated_directory_listing";
                reason = "a later listing with identical arguments repeats this listing";
            }
        }
        else if (item.kind == session::recordToolResult && policy.excludeObsoleteDiagnostics)
        {
            const auto payload = payloadByInvocationId.find(item.parentId);

            if (payload != payloadByInvocationId.end())
            {
                const std::string operation = payloadMember(parsePayload(payload->second), "operation");

                if (operation.find("diagnostic") != std::string::npos &&
                    item.seq < latestDiagnosticResultSeq)
                {
                    category = "obsolete_diagnostic";
                    reason = "a later diagnostic supersedes this diagnostic result";
                }
            }
        }

        if (!category.empty())
        {
            item.origin = ItemOrigin::Excluded;
            item.exclusionCategory = category;
            item.exclusionReason = reason;
            continue;
        }

        // Ordinary historic interaction: provisional, decided by the fit pass.
        provisional[position] = true;
        item.origin = ItemOrigin::Included;
    }

    // Fit enforcement: routine budget enforcement, normal operation.
    const std::int64_t ceiling = budget.effectiveInputCeiling();

    std::int64_t essentialTotal = 0;

    for (size_t position = 0; position < items.size(); ++position)
        if (essential[position])
            essentialTotal += items[position].estimatedTokens;

    if (ceiling > 0 && essentialTotal > ceiling)
    {
        result.failure.essentialInformationCannotFit = true;
        result.failure.message =
            "essential information alone (" + std::to_string(essentialTotal) + " estimated tokens) "
            "exceeds the effective input ceiling (" + std::to_string(ceiling) + " tokens). Raise the "
            "configured budget or reduce the essential information; the context is never silently "
            "exceeded";
        return result;
    }

    // Include ordinary historic information newest-first while it fits.
    std::vector<size_t> provisionalPositions;

    for (size_t position = 0; position < items.size(); ++position)
        if (provisional[position])
            provisionalPositions.push_back(position);

    std::sort(provisionalPositions.begin(), provisionalPositions.end(),
              [&items](size_t left, size_t right) { return items[left].seq > items[right].seq; });

    std::int64_t consumed = essentialTotal;

    for (const size_t position : provisionalPositions)
    {
        ContextItem& item = items[position];

        if (ceiling > 0 && consumed + item.estimatedTokens > ceiling)
        {
            item.origin = ItemOrigin::Excluded;
            item.exclusionCategory = "budget_ceiling";
            item.exclusionReason = "the effective input ceiling is reached; excluded information "
                                   "remains accessible through the database";
            continue;
        }

        consumed += item.estimatedTokens;
    }

    // Collect the projection with provenance.
    std::vector<std::string> categories;

    for (const ContextItem& item : items)
    {
        if (item.origin == ItemOrigin::Included)
            context.items_.push_back(item);
        else
        {
            context.excluded_.push_back(item);

            if (std::find(categories.begin(), categories.end(), item.exclusionCategory) == categories.end())
                categories.push_back(item.exclusionCategory);
        }
    }

    // Stable: synthetic items share a sequence position (every TODO is -2), so
    // their established relative order must survive every re-sort, or the
    // provider-facing prefix changes and prompt caches are invalidated.
    std::stable_sort(context.items_.begin(), context.items_.end(),
              [](const ContextItem& left, const ContextItem& right) { return left.seq < right.seq; });

    context.consumedEstimatedTokens_ = consumed;
    context.tokenEstimated_ = TokenEstimator::countingIsEstimate;
    context.setExcludedCategories(std::move(categories));

    result.succeeded = true;
    result.context = std::move(context);

    return result;
}

ContextBuildResult ContextBuilder::extend(const std::string& sessionId,
                                          const InferenceContext& active,
                                          const std::vector<session::SessionRecord>& newRecords,
                                          const ContextBudget& budget,
                                          const std::unordered_set<std::string>&
                                              requiredDeliveryIds)
{
    ContextBuildResult result;

    InferenceContext context = active;

    context.sessionId_ = sessionId;
    context.budget_ = budget;
    context.builtAt_ = std::chrono::system_clock::now();

    std::unordered_set<std::string> knownIds;

    for (const ContextItem& item : context.items_)
        knownIds.insert(item.recordId);

    for (const ContextItem& item : context.excluded_)
        knownIds.insert(item.recordId);

    // Convert the committed records beyond the covered sequence. Thinking and
    // outcome events are not model input; they are never appended.
    std::vector<ContextItem> appended;
    std::int64_t greatestSeq = context.coveredSeq_;

    for (const session::SessionRecord& record : newRecords)
    {
        // The covered sequence advances to the observed authoritative position
        // even when the record is already known or excluded: reconciliation
        // never livelocks on records the projection already carries.
        if (record.seq > greatestSeq)
            greatestSeq = record.seq;

        if (record.seq <= context.coveredSeq_ || knownIds.count(record.id) != 0)
            continue;

        if (record.kind == session::recordThinking ||
            record.kind == session::recordEvent ||
            record.kind == session::recordEvidence)
            continue;

        ContextItem item;

        item.recordId = record.id;
        item.seq = record.seq;
        item.kind = record.kind;
        item.role = record.role;
        item.requestId = record.requestId;
        item.parentId = record.parentId;
        item.content = record.content;
        item.payload = record.payload;

        // The model-facing content of a committed tool result is its committed
        // presentation when the capability supplied one through the universal
        // contract; otherwise the projection retains its compatible fallback.
        if (record.kind == session::recordToolResult)
        {
            const std::string presentation = committedPresentation(record.payload);

            if (!presentation.empty())
                item.content = presentation;
        }

        // Estimated from the provider-facing rendering: the stored payload
        // (structured data, metadata) is not what the provider receives.
        item.estimatedTokens = estimateProviderFacingTokens(item);

        if (record.kind == session::recordToolInvocation)
            item.purpose = payloadMember(parsePayload(record.payload), "purpose");

        item.origin = ItemOrigin::Included;

        appended.push_back(std::move(item));

    }

    // The covered sequence advances to the observed authoritative position even
    // when ordinary overflow is excluded: excluded information remains
    // accessible through the database and is never silently re-attempted.
    context.setCoveredSeq(greatestSeq);

    const std::int64_t ceiling = budget.effectiveInputCeiling();

    // The essential latest direction must fit; it is never silently exceeded.
    std::int64_t lastUserSeq = -1;

    for (const ContextItem& item : appended)
        if (item.kind == session::recordUserMessage && item.seq > lastUserSeq)
            lastUserSeq = item.seq;

    std::int64_t essentialTotal = context.consumedEstimatedTokens_;

    // Mission 21: a committed provider-rejection record carries the recovery
    // direction; it is essential appended information and must fit.
    for (const ContextItem& item : appended)
        if ((item.kind == session::recordUserMessage && item.seq == lastUserSeq) ||
            item.kind == session::recordMissionInstruction ||
            item.kind == session::recordRejectedToolInvocation ||
            (item.kind == session::recordToolInvocation &&
             requiredDeliveryIds.count(item.recordId) != 0) ||
            (item.kind == session::recordToolResult &&
             requiredDeliveryIds.count(item.parentId) != 0))
            essentialTotal += item.estimatedTokens;

    if (ceiling > 0 && essentialTotal > ceiling)
    {
        result.failure.essentialInformationCannotFit = true;
        result.failure.message =
            "the essential latest direction (" + std::to_string(essentialTotal) +
            " estimated tokens) exceeds the effective input ceiling (" +
            std::to_string(ceiling) + " tokens). Reconstruct or promote a candidate; "
            "the context is never silently exceeded";
        return result;
    }

    // Include appended information newest-first while it fits, preserving the
    // existing prefix and stable ordering for provider cache retention.
    std::vector<size_t> positions;

    for (size_t position = 0; position < appended.size(); ++position)
        positions.push_back(position);

    std::sort(positions.begin(), positions.end(),
              [&appended, &requiredDeliveryIds](size_t left, size_t right)
              {
                  const auto essential = [&requiredDeliveryIds](const ContextItem& item)
                  {
                      return item.kind == session::recordMissionInstruction ||
                             item.kind == session::recordUserMessage ||
                             item.kind == session::recordRejectedToolInvocation ||
                             (item.kind == session::recordToolInvocation &&
                              requiredDeliveryIds.count(item.recordId) != 0) ||
                             (item.kind == session::recordToolResult &&
                              requiredDeliveryIds.count(item.parentId) != 0);
                  };

                  const bool leftEssential = essential(appended[left]);
                  const bool rightEssential = essential(appended[right]);
                  if (leftEssential != rightEssential)
                      return leftEssential;
                  return appended[left].seq > appended[right].seq;
              });

    std::int64_t consumed = context.consumedEstimatedTokens_;

    std::vector<std::string> categories = context.excludedCategories();

    for (const size_t position : positions)
    {
        ContextItem item = appended[position];

        if (ceiling > 0 && consumed + item.estimatedTokens > ceiling)
        {
            item.origin = ItemOrigin::Excluded;
            item.exclusionCategory = "budget_ceiling";
            item.exclusionReason = "the effective input ceiling is reached; excluded information "
                                   "remains accessible through the database";
            context.excluded_.push_back(std::move(item));

            if (std::find(categories.begin(), categories.end(), "budget_ceiling") == categories.end())
                categories.push_back("budget_ceiling");

            continue;
        }

        consumed += item.estimatedTokens;
        context.items_.push_back(std::move(item));
    }

    // Stable: synthetic items share a sequence position (every TODO is -2), so
    // their established relative order must survive every re-sort, or the
    // provider-facing prefix changes and prompt caches are invalidated.
    std::stable_sort(context.items_.begin(), context.items_.end(),
              [](const ContextItem& left, const ContextItem& right) { return left.seq < right.seq; });

    context.consumedEstimatedTokens_ = consumed;
    context.tokenEstimated_ = TokenEstimator::countingIsEstimate;
    context.setExcludedCategories(std::move(categories));

    result.succeeded = true;
    result.context = std::move(context);

    return result;
}

// ---------------------------------------------------------------------------
// CompactionEvaluator
// ---------------------------------------------------------------------------

CompactionDecision CompactionEvaluator::evaluate(const CompactionInputs& inputs)
{
    CompactionDecision decision;

    auto addFactor = [&](const std::string& name, const std::string& value, bool measured)
    {
        CompactionFactor factor;

        factor.name = name;
        factor.value = value;
        factor.measured = measured;

        decision.factors.push_back(std::move(factor));
    };

    const std::int64_t headroom = inputs.effectiveCeiling - inputs.generationReserve -
                                  inputs.activeConsumedTokens;

    addFactor("activeConsumedTokens", std::to_string(inputs.activeConsumedTokens), inputs.activeMeasured);
    addFactor("candidateConsumedTokens", std::to_string(inputs.candidateConsumedTokens), inputs.candidateMeasured);
    addFactor("headroomTokens", std::to_string(headroom), false);
    addFactor("effectiveCeilingTokens", std::to_string(inputs.effectiveCeiling), false);

    std::optional<std::int64_t> projected;

    if (inputs.growthPerInteractionTokens.has_value() && inputs.expectedRemainingInteractions.has_value())
    {
        projected = inputs.activeConsumedTokens +
                    *inputs.growthPerInteractionTokens * *inputs.expectedRemainingInteractions;

        addFactor("projectedConsumptionTokens", std::to_string(*projected), false);
    }
    else
        addFactor("projectedConsumptionTokens", "not estimable from available information", false);

    // Budget pressure: projected consumption approaching the ceiling, or the
    // active context already consuming most of it when projection is unknown.
    bool budgetPressure = false;

    if (projected.has_value())
        budgetPressure = *projected > inputs.effectiveCeiling - inputs.generationReserve;
    else if (inputs.effectiveCeiling > 0 &&
             inputs.activeConsumedTokens * 10 >= inputs.effectiveCeiling * 9)
        budgetPressure = true;

    addFactor("budgetPressure", budgetPressure ? "yes" : "no", false);

    const bool candidateSmaller =
        inputs.candidateConsumedTokens > 0 && inputs.candidateConsumedTokens < inputs.activeConsumedTokens;

    addFactor("candidateSmaller", candidateSmaller ? "yes" : "no", false);

    // Cache behaviour: only what the provider actually reported. Absent cache
    // information is reported as absent, never claimed.
    const bool cacheReuseMeasured =
        inputs.measuredCacheReuseTokens.has_value() && *inputs.measuredCacheReuseTokens > 0;

    addFactor("measuredCacheReuseTokens",
              inputs.measuredCacheReuseTokens.has_value() ? std::to_string(*inputs.measuredCacheReuseTokens)
                                                          : "not reported by the provider",
              cacheReuseMeasured);

    if (inputs.prefillMeasured && inputs.prefillTokensPerSecond.has_value())
        addFactor("prefillTokensPerSecond", std::to_string(*inputs.prefillTokensPerSecond), true);
    else
        addFactor("prefillTokensPerSecond", "not reported by the provider", false);

    addFactor("recentPromotionCount", std::to_string(inputs.recentPromotionCount), false);

    if (!candidateSmaller)
    {
        decision.promote = false;
        decision.reasoning =
            "the candidate is not smaller than the active context; promoting it has no projected benefit";
        return decision;
    }

    if (inputs.recentPromotionCount >= promotionChurnBound && !budgetPressure)
    {
        decision.promote = false;
        decision.reasoning =
            "recent promotions already reach the churn bound and no budget pressure is projected; "
            "promoting again would invalidate useful inference caches without meaningful benefit";
        return decision;
    }

    if (cacheReuseMeasured && !budgetPressure)
    {
        decision.promote = false;
        decision.reasoning =
            "measured prefix-cache reuse exists and no budget pressure is projected; retaining the "
            "active context preserves cache value";
        return decision;
    }

    if (budgetPressure || headroom <= 0)
    {
        decision.promote = true;
        decision.reasoning =
            "the active context approaches its effective ceiling; replacing it with the smaller "
            "candidate is economically advantageous before starvation";
        return decision;
    }

    decision.promote = false;
    decision.reasoning =
        "no budget pressure and no measured cache loss; retaining the active context is advantageous";

    return decision;
}

// ---------------------------------------------------------------------------
// ContextManager
// ---------------------------------------------------------------------------

ContextManager::ContextManager(StateMachineList& machines,
                               notifications::ChangeDispatcher* changeNotifications,
                               std::string scopeName,
                               session::SessionReadinessStore& storeReadiness,
                               session::NowTracker* nowTracker,
                               InferenceBoundaryProbe* boundaryProbe,
                               ContextSelectionPolicy policy,
                               protocol::CapabilityRegistry* capabilityRegistry,
                               configuration::ConfigurationStore* configurationStore)
    : StateMachine(contextMgr::OBSERVE),
      machines_(machines),
      changeDispatcher_(changeNotifications),
      scopeName_(std::move(scopeName)),
      storeReadiness_(storeReadiness),
      nowTracker_(nowTracker),
      boundaryProbe_(boundaryProbe),
      policy_(std::move(policy)),
      capabilityRegistry_(capabilityRegistry),
      configurationStore_(configurationStore)
{
}


ContextManager::~ContextManager()
{
    if (changeDispatcher_ != nullptr && subscriptionId_ != notifications::subscriptionIdNone)
        changeDispatcher_->unsubscribe(subscriptionId_);
}

std::string ContextManager::implementationName() const
{
    return "context-manager";
}

std::string ContextManager::describeState(StateValue value) const
{
    switch (static_cast<StateValue>(value))
    {
        case contextMgr::OBSERVE:
            return "context:OBSERVE";

        case contextMgr::SHUTDOWN:
            return "context:SHUTDOWN";

        default:
            return StateMachine::describeState(value);
    }
}

std::shared_ptr<session::SessionStore> ContextManager::store() const
{
    return storeReadiness_.tryAcquire(scopeName_);
}

ContextSelectionPolicy ContextManager::policyForConstruction() const
{
    return policy_;
}

void ContextManager::observeNotifications()
{
    if (changeDispatcher_ == nullptr)
        return;

    if (subscriptionId_ == notifications::subscriptionIdNone)
    {
        notifications::SubscriptionInterest interest;

        interest.scopeName = scopeName_;
    // The manager's own projection descriptions are not authoritative
    // information changes: committing a projection description never
    // invalidates a candidate. Authoritative committed information does.
    interest.categories = { "session_records", "session_executions", "handoffs" };

        std::string message;

        subscriptionId_ = changeDispatcher_->subscribe("context-manager", interest,
                                                       notifications::ChangeDispatcher::defaultSubscriptionCapacity,
                                                       message);

        // A refused subscription is reported by its absence; correctness never
        // depends on it because the manager rebuilds from authoritative records.
        return;
    }

    std::vector<notifications::ChangeNotification> notifications;

    const bool drained = changeDispatcher_->takeNotifications(subscriptionId_, notifications,
                                                              defaultNotificationBatch);

    if (!drained && !changeDispatcher_->refreshRequired(subscriptionId_))
        return;

    if (changeDispatcher_->refreshRequired(subscriptionId_))
    {
        changeDispatcher_->clearRefreshRequired(subscriptionId_);

        // The buffered indications were lost, so the manager's view of candidate
        // freshness requires refreshing from the authoritative database: every
        // candidate is conservatively marked stale.
        std::lock_guard<std::mutex> lock(mutex_);

        for (auto& entry : sessions_)
            if (entry.second.candidate != nullptr)
                entry.second.candidateStale = true;

        return;
    }

    observedNotificationCount_ += notifications.size();

    // A notification says information changed. The manager does not interpret
    // it as authoritative content; candidates that may no longer incorporate
    // the committed information are marked stale, and the authoritative records
    // are retrieved by the manager's own construction.
    std::lock_guard<std::mutex> lock(mutex_);

    for (auto& entry : sessions_)
        if (entry.second.candidate != nullptr)
            entry.second.candidateStale = true;
}

void ContextManager::execute()
{
    switch (state)
    {
        case contextMgr::OBSERVE:
        {
            observeNotifications();
        }

        break;

        case system::SHUTDOWN:
        {
            if (changeDispatcher_ != nullptr && subscriptionId_ != notifications::subscriptionIdNone)
            {
                changeDispatcher_->unsubscribe(subscriptionId_);
                subscriptionId_ = notifications::subscriptionIdNone;
            }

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

bool ContextManager::requestConstruction(const std::string& sessionId,
                                         const ContextBudget& budget, bool promote,
                                         protocol::InvocationEmitter* emitter,
                                         std::string correlationId,
                                         std::string handoffId)
{
    if (storeReadiness_.tryAcquire(scopeName_) == nullptr)
        return false;

    std::uint64_t pendingToken = 0;

    // A construction for this session already in progress: committed changes
    // never cause indiscriminate continuous reconstruction.
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (pendingConstructions_.count(sessionId) != 0)
            return false;

        pendingToken = ++nextPendingToken_;
        pendingConstructions_[sessionId] = pendingToken;
    }

    std::unordered_set<std::string> requiredDeliveryIds;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto required = requiredDeliveryIds_.find(sessionId);
        if (required != requiredDeliveryIds_.end())
            requiredDeliveryIds = required->second;
    }

    machines_.create<ContextConstructionExecution>(
        machines_, *this, sessionId, budget, promote, emitter,
        std::move(correlationId), std::move(handoffId),
        std::move(requiredDeliveryIds), pendingToken);

    ++constructionCount_;

    return true;
}

void ContextManager::establishCapacity(const std::string& sessionId, std::int64_t capacityTokens)
{
    if (capacityTokens <= 0)
        return;

    std::lock_guard<std::mutex> lock(mutex_);

    establishedCapacity_[sessionId] = capacityTokens;
}

std::optional<std::int64_t> ContextManager::establishedCapacity(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    const auto found = establishedCapacity_.find(sessionId);

    return found == establishedCapacity_.end() ? std::nullopt
                                               : std::optional<std::int64_t>(found->second);
}

void ContextManager::establishModelCapacity(const std::string& modelId, std::int64_t capacityTokens)
{
    if (modelId.empty() || capacityTokens <= 0)
        return;

    std::lock_guard<std::mutex> lock(mutex_);

    modelCapacities_[modelId] = capacityTokens;
}

void ContextManager::establishModelCapacity(const std::string& providerId,
                                            const std::string& modelId,
                                            std::int64_t capacityTokens)
{
    if (providerId.empty() || modelId.empty() || capacityTokens <= 0)
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    providerModelCapacities_[providerId + "\n" + modelId] = capacityTokens;
}

ContextBudget ContextManager::budgetFor(const std::string& sessionId, const std::string& model) const
{
    return budgetFor(sessionId, std::string(), model);
}

ContextBudget ContextManager::budgetFor(const std::string& sessionId,
                                        const std::string& provider,
                                        const std::string& model) const
{
    ContextBudget budget;

    const std::optional<std::int64_t> established = establishedCapacity(sessionId);

    if (established.has_value())
        budget.capacityTokens = established;
    else if (!model.empty())
    {
        std::lock_guard<std::mutex> lock(mutex_);

        const auto providerModel =
            providerModelCapacities_.find(provider + "\n" + model);
        if (providerModel != providerModelCapacities_.end())
        {
            budget.capacityTokens = providerModel->second;
            return budget;
        }

        const auto found = modelCapacities_.find(model);
        if (found != modelCapacities_.end())
            budget.capacityTokens = found->second;
    }

    return budget;
}

bool ContextManager::constructionPending(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    return pendingConstructions_.count(sessionId) != 0;
}

bool ContextManager::requestReconciliation(const std::string& sessionId,
                                           const ContextBudget& budget,
                                           protocol::InvocationEmitter* emitter,
                                           std::string correlationId)
{
    const std::shared_ptr<InferenceContext> active = activeContext(sessionId);

    if (active == nullptr)
        return false;

    if (storeReadiness_.tryAcquire(scopeName_) == nullptr)
        return false;

    std::uint64_t pendingToken = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (pendingConstructions_.count(sessionId) != 0)
            return false;

        pendingToken = ++nextPendingToken_;
        pendingConstructions_[sessionId] = pendingToken;
    }

    std::unordered_set<std::string> requiredDeliveryIds;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto required = requiredDeliveryIds_.find(sessionId);
        if (required != requiredDeliveryIds_.end())
            requiredDeliveryIds = required->second;
    }

    machines_.create<ContextConstructionExecution>(
        machines_, *this, sessionId, budget, false, emitter,
        std::move(correlationId), std::string(),
        std::move(requiredDeliveryIds), pendingToken, active->coveredSeq());

    ++constructionCount_;

    return true;
}

void ContextManager::requireDeliveryResults(
    const std::string& sessionId,
    const std::vector<std::string>& invocationIds)
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto& required = requiredDeliveryIds_[sessionId];
    const bool changed =
        required.size() != invocationIds.size() ||
        std::any_of(invocationIds.begin(), invocationIds.end(),
                    [&required](const std::string& id) { return required.count(id) == 0; });

    if (changed && sessions_[sessionId].candidate != nullptr)
        sessions_[sessionId].candidateStale = true;

    required.clear();
    required.insert(invocationIds.begin(), invocationIds.end());
}

void ContextManager::releasePending(const std::string& sessionId, std::uint64_t pendingToken)
{
    const auto found = pendingConstructions_.find(sessionId);

    if (found != pendingConstructions_.end() && found->second == pendingToken)
        pendingConstructions_.erase(found);
}

void ContextManager::reportConstructionSettled(const std::string& sessionId,
                                               std::uint64_t pendingToken)
{
    std::lock_guard<std::mutex> lock(mutex_);

    releasePending(sessionId, pendingToken);
}

void ContextManager::reportProjectionFailure(const std::string& sessionId,
                                             const std::string& message)
{
    std::lock_guard<std::mutex> lock(mutex_);

    sessions_[sessionId].lastProjectionFailure = message;
}

namespace
{

// The accounting category of one committed record kind. Thinking and outcome
// events are not model input; they never appear in a projection's included
// items, so they are never accounted here.
std::string accountingCategory(const std::string& kind)
{
    if (kind == session::recordUserMessage)
        return "user_messages";
    if (kind == session::recordAssistantResponse)
        return "assistant_responses";
    if (kind == session::recordToolInvocation)
        return "tool_invocations";
    if (kind == session::recordToolResult)
        return "tool_results";
    if (kind == session::recordMissionInstruction)
        return "instructions";
    if (kind == "handoff_report")
        return "handoff";
    if (kind == "todo")
        return "todos";

    return kind.empty() ? std::string("other") : kind;
}

// Proportional normalization of estimated category counts onto a displayed
// total. Each category is scaled by the provider calibration scale and rounded;
// the residual is distributed so the displayed categories sum exactly to the
// displayed total. The counts remain estimates of the distribution and are
// never individually measured token counts.
std::vector<ContextCategoryAccounting> normalizeCalibratedCategories(
    const std::vector<ContextCategoryAccounting>& estimated,
    std::int64_t displayTotal, double scale)
{
    std::vector<ContextCategoryAccounting> normalized;
    normalized.reserve(estimated.size());

    std::int64_t sum = 0;

    for (const ContextCategoryAccounting& category : estimated)
    {
        ContextCategoryAccounting entry = category;
        entry.tokens = static_cast<std::int64_t>(
            std::llround(static_cast<double>(category.tokens) * scale));
        if (entry.tokens < 0)
            entry.tokens = 0;
        sum += entry.tokens;
        normalized.push_back(std::move(entry));
    }

    std::int64_t residual = displayTotal - sum;

    while (residual != 0 && !normalized.empty())
    {
        bool progressed = false;

        for (ContextCategoryAccounting& entry : normalized)
        {
            if (residual > 0)
            {
                ++entry.tokens;
                --residual;
                progressed = true;
            }
            else if (entry.tokens > 0)
            {
                --entry.tokens;
                ++residual;
                progressed = true;
            }

            if (residual == 0)
                break;
        }

        if (!progressed)
            break;
    }

    for (ContextCategoryAccounting& entry : normalized)
        entry.percentage = displayTotal > 0
            ? static_cast<double>(entry.tokens) * 100.0 / static_cast<double>(displayTotal)
            : 0.0;

    return normalized;
}

}

ContextManager::RequestOverheadEstimate
ContextManager::estimateRequestOverhead(const std::string& sessionId) const
{
    RequestOverheadEstimate overhead;

    if (capabilityRegistry_ == nullptr)
        return overhead;

    inference::ModelToolSettings toolSettings;
    std::string settingsMessage;

    const auto engineConfiguration = configurationStore_ != nullptr
        ? configurationStore_->tryAcquireEngine()
        : nullptr;

    if (engineConfiguration != nullptr)
        inference::ModelToolSettings::loadFromConfiguration(*engineConfiguration,
                                                              toolSettings, settingsMessage);

    inference::ModelToolAdapter adapter;
    std::vector<protocol::Value> tools;
    std::string encodeMessage;

    // Mission 11.8: token accounting encodes the same project-aware catalog
    // the inference request carries, so selection, translation and accounting
    // agree.
    adapter.encodeCatalog(capabilityRegistry_->catalogFor(sessionId), tools, encodeMessage,
                          toolSettings.offeredParameters());

    if (encodeMessage.empty())
    {
        overhead.toolDefinitionsReported = true;
        overhead.toolCount = static_cast<std::int64_t>(tools.size());

        for (const protocol::Value& tool : tools)
            overhead.toolDefinitionTokens += TokenEstimator::estimate(tool.serialize());
    }

    const std::string instruction = adapter.commonParameterSection();

    if (!instruction.empty())
    {
        overhead.commonInstructionReported = true;
        overhead.commonInstructionTokens = TokenEstimator::estimate(instruction);
    }

    return overhead;
}

std::int64_t ContextManager::estimatedRequestOverheadTokens(const std::string& sessionId) const
{
    const RequestOverheadEstimate overhead = estimateRequestOverhead(sessionId);

    return overhead.toolDefinitionTokens + overhead.commonInstructionTokens;
}

void ContextManager::recordMeasuredUsage(const std::string& sessionId,
                                         const MeasuredRequestUsage& usage)
{
    if (sessionId.empty() || usage.promptTokens <= 0)
        return;

    std::lock_guard<std::mutex> lock(mutex_);

    SessionContextState& state = sessions_[sessionId];
    state.hasMeasurement = true;
    state.lastMeasurement = usage;
}

void ContextManager::noteProviderSelection(const std::string& sessionId,
                                           const std::string& provider,
                                           const std::string& model)
{
    if (sessionId.empty())
        return;

    std::lock_guard<std::mutex> lock(mutex_);

    sessions_[sessionId].selectedProvider = provider;
    sessions_[sessionId].selectedModel = model;
}

void ContextManager::setCandidateEvaluationPolicy(const CandidateEvaluationPolicy& policy)
{
    std::lock_guard<std::mutex> lock(mutex_);
    candidateEvaluationPolicy_ = policy;
}

CandidateEvaluationPolicy ContextManager::candidateEvaluationPolicy() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return candidateEvaluationPolicy_;
}

void ContextManager::recordCandidateEvaluation(const std::string& sessionId,
                                               const CandidateEvaluationState& evaluation)
{
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_[sessionId].candidateEvaluation = evaluation;
}

CandidateEvaluationState ContextManager::candidateEvaluation(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    const auto found = sessions_.find(sessionId);

    return found == sessions_.end() ? CandidateEvaluationState() : found->second.candidateEvaluation;
}

ContextAccounting ContextManager::accounting(const std::string& sessionId, bool candidate) const
{
    ContextAccounting accounting;

    const std::shared_ptr<InferenceContext> context =
        candidate ? candidateContext(sessionId) : activeContext(sessionId);

    ContextBudget budget;

    if (context != nullptr)
    {
        budget = context->budget();
        accounting.contextTokens = context->consumedEstimatedTokens();
        accounting.countingIsEstimate = context->tokenEstimated();
    }

    std::optional<std::int64_t> capacity = budget.capacityTokens;

    if (!capacity.has_value())
        capacity = establishedCapacity(sessionId);

    if (context != nullptr)
    {
        std::unordered_map<std::string, ContextCategoryAccounting> byCategory;

        for (const ContextItem& item : context->items())
        {
            const std::string category = accountingCategory(item.kind);
            ContextCategoryAccounting& entry = byCategory[category];

            entry.category = category;
            entry.tokens += item.estimatedTokens;
            ++entry.records;
        }

        // Model-facing tool definitions and the common instruction are
        // accounted when the catalog is available. Unavailability is reported
        // as absence, never fabricated.
        const RequestOverheadEstimate overhead = estimateRequestOverhead(sessionId);

        if (overhead.toolDefinitionsReported)
        {
            accounting.toolDefinitionsReported = true;
            accounting.toolDefinitionTokens = overhead.toolDefinitionTokens;

            ContextCategoryAccounting entry;
            entry.category = "tool_definitions";
            entry.tokens = overhead.toolDefinitionTokens;
            entry.records = overhead.toolCount;
            byCategory[entry.category] = entry;
        }

        if (overhead.commonInstructionReported)
        {
            accounting.commonInstructionsReported = true;
            accounting.commonInstructionTokens = overhead.commonInstructionTokens;

            ContextCategoryAccounting entry;
            entry.category = "common_instructions";
            entry.tokens = accounting.commonInstructionTokens;
            entry.records = 1;
            byCategory[entry.category] = entry;
        }

        accounting.occupiedTokens = accounting.contextTokens +
                                    accounting.toolDefinitionTokens +
                                    accounting.commonInstructionTokens;

        for (auto& pair : byCategory)
            if (accounting.occupiedTokens > 0)
                pair.second.percentage =
                    static_cast<double>(pair.second.tokens) * 100.0 /
                    static_cast<double>(accounting.occupiedTokens);

        for (const auto& pair : byCategory)
            accounting.categories.push_back(pair.second);

        std::sort(accounting.categories.begin(), accounting.categories.end(),
                  [](const ContextCategoryAccounting& left, const ContextCategoryAccounting& right) {
                      return left.category < right.category;
                  });
    }

    // Provider-measured anchoring and provider calibration: the last completed
    // request's reported prompt tokens are authoritative for the projection it
    // carried. They anchor this projection only when it extends that one
    // append-only (same lineage) and the measurement was reported by the same
    // provider and model the session currently uses. A recorded but different
    // provider or model invalidates the anchoring and the calibration; a
    // measurement whose selection identity is unknown cannot confirm the same
    // tokenization regime and never calibrates. The raw estimates above are
    // preserved; calibrated counts are estimates of the distribution and are
    // never claimed as provider measurements.
    accounting.projectedTokens = accounting.occupiedTokens;

    if (context != nullptr)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = sessions_.find(sessionId);

        if (found != sessions_.end() && found->second.hasMeasurement)
        {
            const MeasuredRequestUsage& measured = found->second.lastMeasurement;
            const SessionContextState& state = found->second;

            accounting.measurementAvailable = true;
            accounting.measuredPromptTokens = measured.promptTokens;
            accounting.measuredCachedTokens = measured.cachedTokens;
            accounting.measuredContextRevision = measured.contextRevision;
            accounting.measuredRequestId = measured.requestId;
            accounting.estimatedAtMeasurementTokens = measured.estimatedPromptTokens;
            accounting.measuredProvider = measured.provider;
            accounting.measuredModel = measured.model;

            const bool identityRecorded = !measured.provider.empty() || !measured.model.empty();
            const bool identityMatches =
                identityRecorded && measured.provider == state.selectedProvider &&
                measured.model == state.selectedModel;
            const bool invalidated = identityRecorded && !identityMatches;
            const bool calibrationPossible =
                identityMatches && measured.estimatedPromptTokens > 0;

            const double scale = calibrationPossible
                ? static_cast<double>(measured.promptTokens) /
                      static_cast<double>(measured.estimatedPromptTokens)
                : 0.0;

            if (!candidate)
            {
                if (!invalidated && !measured.lineage.empty() &&
                    measured.lineage == context->lineage() &&
                    context->revision() >= measured.contextRevision)
                {
                    accounting.measurementApplies = true;
                    accounting.estimatedDeltaTokens =
                        context->consumedEstimatedTokens() - measured.estimatedContextTokens;

                    std::int64_t delta = accounting.estimatedDeltaTokens;

                    if (calibrationPossible)
                    {
                        accounting.calibrationEstablished = true;
                        accounting.calibrationScale = scale;
                        accounting.calibrationProvider = measured.provider;
                        accounting.calibrationModel = measured.model;
                        accounting.calibratedDeltaTokens = static_cast<std::int64_t>(
                            std::llround(static_cast<double>(delta) * scale));
                        delta = accounting.calibratedDeltaTokens;
                    }

                    accounting.projectedTokens = measured.promptTokens + delta;
                    accounting.basis = delta == 0 ? "measured" : "measured+estimated";
                }
            }
            else if (calibrationPossible)
            {
                // The candidate carries no lineage anchoring; the same
                // calibration regime is applied to its estimate, so a candidate
                // mirroring the active context displays identically.
                accounting.calibrationEstablished = true;
                accounting.calibrationScale = scale;
                accounting.calibrationProvider = measured.provider;
                accounting.calibrationModel = measured.model;
                accounting.projectedTokens = static_cast<std::int64_t>(
                    std::llround(static_cast<double>(accounting.occupiedTokens) * scale));
            }

            // The normalized breakdown: the estimated distribution
            // proportionally normalized onto the displayed total, summing
            // exactly to it.
            if (accounting.calibrationEstablished && accounting.projectedTokens > 0)
                accounting.calibratedCategories =
                    normalizeCalibratedCategories(accounting.categories,
                                                 accounting.projectedTokens,
                                                 accounting.calibrationScale);
        }
    }

    accounting.generationReserveTokens = budget.generationReserveTokens;
    accounting.estimateMarginTokens = budget.estimateMarginTokens;
    // The effective admission budget is the ceiling information may actually
    // reach. It is reported as its own quantity, distinct from the occupied
    // tokens and from the physical capacity; zero reports that nothing was
    // established rather than implying an enforcement that cannot occur.
    accounting.effectiveAdmissionTokens = budget.effectiveInputCeiling();

    if (capacity.has_value() && *capacity > 0)
    {
        accounting.capacityEstablished = true;
        accounting.capacityTokens = *capacity;
        accounting.remainingCapacityTokens = *capacity - accounting.projectedTokens -
                                            accounting.generationReserveTokens -
                                            accounting.estimateMarginTokens;
    }

    return accounting;
}


std::shared_ptr<InferenceContext> ContextManager::activeContext(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    const auto found = sessions_.find(sessionId);

    if (found == sessions_.end())
        return std::shared_ptr<InferenceContext>();

    return found->second.active;
}

std::shared_ptr<InferenceContext> ContextManager::candidateContext(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    const auto found = sessions_.find(sessionId);

    if (found == sessions_.end())
        return std::shared_ptr<InferenceContext>();

    return found->second.candidate;
}

bool ContextManager::promoteCandidate(const std::string& sessionId, std::string& message)
{
    message.clear();

    std::lock_guard<std::mutex> lock(mutex_);

    SessionContextState& state = sessions_[sessionId];

    if (state.candidate == nullptr)
    {
        message = "no candidate context exists for this session";
        return false;
    }

    if (state.candidateStale)
    {
        message = "the candidate does not incorporate information committed since its construction; "
                  "rebuild it before promotion";
        return false;
    }

    if (boundaryProbe_ != nullptr && !boundaryProbe_->requestBoundarySafe(sessionId))
    {
        message = "an inference request for this session is in flight; promotion occurs only at a "
                  "safe inference request boundary";
        return false;
    }

    const std::int64_t ceiling = state.candidate->budget().effectiveInputCeiling();

    if (ceiling > 0 && state.candidate->consumedEstimatedTokens() > ceiling)
    {
        message = "the candidate does not fit the effective input ceiling";
        return false;
    }

    // Promotion at a safe boundary: the active context is replaced by the
    // reconciled candidate. The authoritative history is untouched.
    state.active = state.candidate;
    state.candidate.reset();
    state.candidateStale = false;
    ++state.promotionCount;
    ++promotionCount_;

    return true;
}

CompactionDecision ContextManager::evaluateCompaction(const std::string& sessionId)
{
    // The authoritative engine accounting: every context-dependent decision
    // uses the same occupancies. The active context's displayed occupancy is
    // the provider-measured/calibrated projection when a measurement of the
    // same provider and model applies; the untransmitted candidate is the
    // provider-calibrated estimate. Raw estimates remain available for
    // diagnostics; no decision derives its own correction factor.
    const ContextAccounting activeAccounting = accounting(sessionId, false);
    const ContextAccounting candidateAccounting = accounting(sessionId, true);

    CompactionInputs inputs;

    inputs.activeConsumedTokens = activeAccounting.projectedTokens;
    inputs.activeMeasured = activeAccounting.measurementApplies;
    inputs.candidateConsumedTokens = candidateAccounting.projectedTokens;
    inputs.candidateMeasured = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        const auto found = sessions_.find(sessionId);

        if (found != sessions_.end())
        {
            const SessionContextState& state = found->second;

            if (state.active != nullptr)
            {
                inputs.effectiveCeiling = state.active->budget().effectiveInputCeiling();
                inputs.generationReserve = state.active->budget().generationReserveTokens;
            }

            inputs.recentPromotionCount = state.promotionCount;
            inputs.candidateConstructionCostMs =
                state.candidate != nullptr ? state.candidate->constructionMs() : 0;
        }
    }

    // Prefill performance and cache reuse are measurable only when the provider
    // actually reported them. Nothing unavailable is claimed.
    if (nowTracker_ != nullptr)
    {
        const std::optional<session::SessionNow> now = nowTracker_->snapshot(sessionId);

        if (now.has_value())
        {
            for (const session::NowRequest& request : now->requests)
            {
                if (!request.prefillReported || request.prefillTimeMs <= 0)
                    continue;

                inputs.prefillMeasured = true;
                inputs.prefillTokensPerSecond =
                    request.prefillProcessed * 1000 / request.prefillTimeMs;
                inputs.measuredCacheReuseTokens = request.prefillCache;
            }
        }
    }

    // Growth is an estimate; it is identified as such, never presented as
    // measured. Expected remaining activity is not known here.
    inputs.growthEstimated = true;
    inputs.growthPerInteractionTokens = 512;

    CompactionDecision decision = CompactionEvaluator::evaluate(inputs);

    {
        std::lock_guard<std::mutex> lock(mutex_);

        SessionContextState& state = sessions_[sessionId];

        state.lastDecision = decision;
        state.hasLastDecision = true;
    }

    return decision;
}

const SessionContextState* ContextManager::sessionState(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    const auto found = sessions_.find(sessionId);

    return (found != sessions_.end()) ? &found->second : nullptr;
}

std::size_t ContextManager::observedNotificationCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    return observedNotificationCount_;
}

std::size_t ContextManager::staleCandidateCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::size_t count = 0;

    for (const auto& entry : sessions_)
        if (entry.second.candidate != nullptr && entry.second.candidateStale)
            ++count;

    return count;
}

std::size_t ContextManager::promotionCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    return promotionCount_;
}

std::size_t ContextManager::constructionCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    return constructionCount_;
}

bool ContextManager::incorporateConstruction(const std::string& sessionId,
                                             const ContextBuildResult& result,
                                             ConstructionPlacement placement,
                                             std::int64_t& revisionOut,
                                             std::string& projectionOwnerOut,
                                             std::uint64_t pendingToken)
{
    projectionOwnerOut.clear();

    std::lock_guard<std::mutex> lock(mutex_);

    SessionContextState& state = sessions_[sessionId];

    // The construction opportunity is consumed once its result is incorporated,
    // so committed changes never cause indiscriminate continuous reconstruction
    // while a later construction remains legitimately requestable.
    releasePending(sessionId, pendingToken);

    if (!result.succeeded)
    {
        // The explicit, actionable failure is recorded truthfully; no context
        // is silently exceeded or fabricated.
        state.lastConstructionFailure = result.failure.message.empty() ? result.message
                                                                      : result.failure.message;
        ++state.rebuildCount;
        revisionOut = 0;
        return false;
    }

    InferenceContext context = result.context;

    std::int64_t previousRevision = state.lastIssuedRevision;

    if (state.active != nullptr)
        previousRevision = std::max(previousRevision, state.active->revision());
    if (state.candidate != nullptr)
        previousRevision = std::max(previousRevision, state.candidate->revision());

    context.setRevision(previousRevision + 1);
    state.lastIssuedRevision = context.revision();
    revisionOut = context.revision();

    // Persist the projection description through the existing scope boundary.
    // It describes the projection with its truthful placement; it is never
    // authoritative history and never a complete projection.
    const std::shared_ptr<session::SessionStore> store = storeReadiness_.tryAcquire(scopeName_);

    if (store != nullptr)
    {
        // Revisions restart with each engine instance; the instance identity
        // keeps the summary row distinct from an earlier instance's, which
        // would otherwise be silently ignored and never published.
        const std::string projectionId =
            "projection-" + sessionId + "-" + engineInstanceIdentity() + "-" +
            std::to_string(context.revision());

        projectionOwnerOut = "context-projection-" + projectionId;

        const std::string placementKind =
            placement == ConstructionPlacement::Candidate
                ? std::string("candidate")
                : (context.kind() == "handoff" ? context.kind() : std::string("active"));

        store->recordContextProjection(
            sessionId, projectionId, placementKind, context.handoffId(),
            context.budget().configuredBudgetTokens,
            context.budget().capacityTokens.value_or(0),
            context.budget().generationReserveTokens,
            context.consumedEstimatedTokens(),
            context.tokenEstimated(),
            static_cast<std::int64_t>(context.items().size()),
            excludedCategoriesJson(context.excludedCategories()),
            context.constructionMs(),
            projectionOwnerOut);
    }

    ++state.rebuildCount;

    if (placement == ConstructionPlacement::Promote)
    {
        if (boundaryProbe_ != nullptr && !boundaryProbe_->requestBoundarySafe(sessionId))
        {
            // Promotion waits for a safe boundary: the construction becomes the
            // candidate instead of replacing an in-flight request's context.
            state.candidate = std::make_shared<InferenceContext>(context);
            state.candidateStale = false;
            state.candidateBuiltAtMs = systemMillis();
            return false;
        }

        state.active = std::make_shared<InferenceContext>(context);
        state.candidate.reset();
        state.candidateStale = false;
        state.lastConstructionFailure.clear();
        ++state.promotionCount;
        ++promotionCount_;
        return true;
    }

    if (placement == ConstructionPlacement::Active)
    {
        // Incremental maintenance replaces the active context with the appended
        // revision. Every outgoing request carries its own immutable revision,
        // so an in-flight request is never mutated underneath.
        state.active = std::make_shared<InferenceContext>(context);
        state.lastConstructionFailure.clear();
        return true;
    }

    state.candidate = std::make_shared<InferenceContext>(context);
    state.candidateStale = false;
    state.candidateBuiltAtMs = systemMillis();
    state.lastConstructionFailure.clear();
    return false;
}

// ---------------------------------------------------------------------------
// ContextConstructionExecution
// ---------------------------------------------------------------------------

ContextConstructionExecution::ContextConstructionExecution(StateMachineList& machines,
                                                            ContextManager& manager,
                                                            std::string sessionId,
                                                            ContextBudget budget,
                                                            bool promote,
                                                            protocol::InvocationEmitter* emitter,
                                                            std::string correlationId,
                                                            std::string handoffId,
                                                            std::unordered_set<std::string>
                                                                requiredDeliveryIds,
                                                            std::uint64_t pendingToken,
                                                            std::int64_t reconcileAfterSeq)
    : machines_(machines),
      manager_(manager),
      sessionId_(std::move(sessionId)),
      budget_(budget),
      promote_(promote),
      emitter_(emitter),
      correlationId_(std::move(correlationId)),
      handoffId_(std::move(handoffId)),
      startedAt_(std::chrono::steady_clock::now()),
      reconcileAfterSeq_(reconcileAfterSeq),
      pendingToken_(pendingToken),
      requiredDeliveryIds_(std::move(requiredDeliveryIds))
{
    state = contextExecution::SUBMIT;
}

ContextConstructionExecution::~ContextConstructionExecution() = default;

std::string ContextConstructionExecution::implementationName() const
{
    return "context-construction";
}

std::string ContextConstructionExecution::describeState(StateValue value) const
{
    switch (static_cast<StateValue>(value))
    {
        case contextExecution::SUBMIT:
            return "context:SUBMIT";

        case contextExecution::AWAIT_SOURCE:
            return "context:AWAIT_SOURCE";

        case contextExecution::BUILD:
            return "context:BUILD";

        case contextExecution::SETTLE:
            return "context:SETTLE";

        case contextExecution::RECOVER:
            return "context:RECOVER";

        case contextExecution::AWAIT_RECOVERY:
            return "context:AWAIT_RECOVERY";

        case contextExecution::AWAIT_PROJECTION:
            return "context:AWAIT_PROJECTION";

        default:
            return StateMachine::describeState(value);
    }
}

bool ContextConstructionExecution::settled() const
{
    return settled_;
}

const std::string& ContextConstructionExecution::failureMessage() const
{
    return failureMessage_;
}

void ContextConstructionExecution::execute()
{
    switch (state)
    {
        case contextExecution::SUBMIT:
        {
            // Retrieve the authoritative source through the existing scope
            // boundary. Submission never blocks.
            owner_ = "context-source-" + sessionId_ + "-" +
                     std::to_string(constructionCounter.fetch_add(1) + 1);

            store_ = manager_.store();

            if (store_ == nullptr)
            {
                failureMessage_ = "the session store is not available";
                state = contextExecution::SETTLE;
                return;
            }

            if (reconcileAfterSeq_ >= 0)
            {
                // Incremental reconciliation: retrieve the authoritative records
                // committed after the active context's covered sequence.
                history_ = store_->fetchHistory(sessionId_, reconcileAfterSeq_,
                                                std::string(), 0, owner_);

                if (!history_.submitted())
                {
                    failureMessage_ = history_.failureMessage;
                    state = contextExecution::SETTLE;
                }
                else
                    state = contextExecution::AWAIT_SOURCE;

                return;
            }

            // Capacity recovery: when nothing established the provider/model
            // capacity, the latest persisted projection summary is retrieved
            // through the existing persistence architecture. The summary row is
            // a description of a projection; it is never treated as a complete
            // context projection and never as authoritative history.
            if (!budget_.capacityTokens.has_value() &&
                !manager_.establishedCapacity(sessionId_).has_value())
            {
                recoveryOwner_ = "context-recovery-" + sessionId_ + "-" +
                                 std::to_string(constructionCounter.fetch_add(1) + 1);

                recovery_ = store_->fetchLatestProjection(sessionId_, std::string(),
                                                           recoveryOwner_);

                if (recovery_.submitted())
                {
                    state = contextExecution::AWAIT_RECOVERY;
                    return;
                }

                // The recovery could not be submitted; its absence is reported by
                // its absence and the construction proceeds with no established
                // capacity, truthfully.
            }

            source_ = store_->fetchContextSource(sessionId_, 0, owner_);

            if (!source_.submitted())
            {
                failureMessage_ = source_.failureMessage;
                state = contextExecution::SETTLE;
            }
            else
                state = contextExecution::AWAIT_SOURCE;
        }

        break;

        case contextExecution::AWAIT_RECOVERY:
        {
            // Own waiting and own timeout. The completion is observed, never
            // called back.
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startedAt_);

            if (elapsed >= ownTimeout_)
            {
                failureMessage_ = "the projection summary recovery did not complete within this "
                                  "execution's own bound";
                state = contextExecution::SETTLE;
                return;
            }

            database::CompletedOperation record;

            if (!store_->scope()->takeCompletedFor(recoveryOwner_, record))
                return;

            if (record.status == database::OperationStatus::Succeeded &&
                recovery_.outcome != nullptr && recovery_.outcome->succeeded &&
                recovery_.outcome->found && recovery_.outcome->projection.capacityTokens > 0)
            {
                // The capacity is recovered from the latest persisted projection
                // summary. The summary describes a projection; it is never a
                // complete projection and never authoritative history.
                budget_.capacityTokens = recovery_.outcome->projection.capacityTokens;
                manager_.establishCapacity(sessionId_, *budget_.capacityTokens);
            }

            recovery_.outcome.reset();

            source_ = store_->fetchContextSource(sessionId_, 0, owner_);

            if (!source_.submitted())
            {
                failureMessage_ = source_.failureMessage;
                state = contextExecution::SETTLE;
            }
            else
                state = contextExecution::AWAIT_SOURCE;
        }

        break;

        case contextExecution::AWAIT_SOURCE:
        {
            // Own waiting and own timeout. The completion is observed, never
            // called back, and unrelated state machines are never obstructed.
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startedAt_);

            if (elapsed >= ownTimeout_)
            {
                failureMessage_ = "the context source retrieval did not complete within this "
                                  "execution's own bound";
                state = contextExecution::SETTLE;
                return;
            }

            database::CompletedOperation record;

            if (!store_->scope()->takeCompletedFor(owner_, record))
                return;

            if (reconcileAfterSeq_ >= 0)
            {
                if (record.status != database::OperationStatus::Succeeded ||
                    history_.outcome == nullptr || !history_.outcome->succeeded)
                {
                    failureMessage_ = history_.outcome != nullptr && !history_.outcome->message.empty()
                                          ? history_.outcome->message : record.message;
                    state = contextExecution::SETTLE;
                    return;
                }
            }
            else
            {
                if (record.status != database::OperationStatus::Succeeded ||
                    source_.outcome == nullptr || !source_.outcome->succeeded)
                {
                    failureMessage_ = source_.outcome != nullptr && !source_.outcome->message.empty()
                                          ? source_.outcome->message : record.message;
                    state = contextExecution::SETTLE;
                    return;
                }
            }

            state = contextExecution::BUILD;
        }

        break;

        case contextExecution::BUILD:
        {
            // Deterministic construction over authoritative records. Excluded
            // information remains accessible through the database; nothing here
            // deletes or overwrites authoritative history.
            ContextBuildResult built;

            if (reconcileAfterSeq_ >= 0)
            {
                const std::shared_ptr<InferenceContext> active = manager_.activeContext(sessionId_);

                if (active == nullptr)
                {
                    failureMessage_ = "the active context no longer exists; reconciliation "
                                      "cannot extend it";
                    state = contextExecution::SETTLE;
                    return;
                }

                built = ContextBuilder::extend(sessionId_, *active,
                                              history_.outcome->records, budget_,
                                              requiredDeliveryIds_);
            }
            else
            {
                built = ContextBuilder::build(
                    sessionId_, source_.outcome->records, source_.outcome->todos,
                    source_.outcome->handoffs, manager_.policyForConstruction(), budget_,
                    !handoffId_.empty(), handoffId_, requiredDeliveryIds_);
            }

            const ConstructionPlacement placement =
                reconcileAfterSeq_ >= 0 ? ConstructionPlacement::Active
                    : (promote_ ? ConstructionPlacement::Promote
                                : ConstructionPlacement::Candidate);

            becameActive_ = manager_.incorporateConstruction(sessionId_, built, placement,
                                                             builtRevision_, projectionOwner_,
                                                             pendingToken_);

            if (!built.succeeded)
                failureMessage_ = built.failure.message.empty() ? built.message : built.failure.message;

            if (built.succeeded && !projectionOwner_.empty())
                state = contextExecution::AWAIT_PROJECTION;
            else
                state = contextExecution::SETTLE;
        }

        break;

        case contextExecution::AWAIT_PROJECTION:
        {
            // Observe the projection persistence completion. The failure is
            // reported truthfully; the constructed context remains in memory and
            // the failure is never accommodated.
            database::CompletedOperation record;

            if (!store_->scope()->takeCompletedFor(projectionOwner_, record))
                return;

            if (record.status != database::OperationStatus::Succeeded)
            {
                projectionConfirmed_ = false;
                projectionMessage_ = record.message;
                manager_.reportProjectionFailure(sessionId_, record.message);
            }
            else
            {
                projectionConfirmed_ = true;
            }

            state = contextExecution::SETTLE;
        }

        break;

        case contextExecution::SETTLE:
        {
            settled_ = true;

            // The pending-construction guard reflects actual progress.
            manager_.reportConstructionSettled(sessionId_, pendingToken_);

            if (emitter_ != nullptr && !correlationId_.empty())
            {
                protocol::InvocationOutcome outcome;

                if (failureMessage_.empty())
                {
                    outcome.succeeded = true;
                    outcome.resultType = "session_context_build";

                    protocol::Value value = protocol::Value::object();

                    value.setMember("sessionId", protocol::Value::text(sessionId_));
                    value.setMember("revision", protocol::Value::integer(builtRevision_));
                    value.setMember("kind", protocol::Value::text(promote_ ? "active" : "candidate"));
                    value.setMember("promoted", protocol::Value::boolean(becameActive_));
                    value.setMember("tokenEstimated", protocol::Value::boolean(true));
                    value.setMember("projectionConfirmed", protocol::Value::boolean(projectionConfirmed_));

                    if (!projectionMessage_.empty())
                        value.setMember("projectionMessage", protocol::Value::text(projectionMessage_));

                    if (!handoffId_.empty())
                        value.setMember("handoffId", protocol::Value::text(handoffId_));

                    outcome.result = std::move(value);
                }
                else
                {
                    outcome.succeeded = false;

                    outcome.error.failure = protocol::ProtocolFailure::InvalidArgument;
                    outcome.error.message = failureMessage_;
                    outcome.error.executed = false;
                    outcome.error.retryable = false;
                }

                emitter_->settle(correlationId_, outcome);
            }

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