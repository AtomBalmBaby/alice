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
#include <map>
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
// Elapsed milliseconds between two observed instants. It measures what actually
// elapsed; it never estimates a phase that did not occur.

std::int64_t elapsedMillis(const std::chrono::steady_clock::time_point& from,
                           const std::chrono::steady_clock::time_point& to)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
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
// One fact as the committed presentation states it, in its "<key><value>; " form.
// This engine's committed read presentation carries the source path, the retained
// line range and the observed original fingerprint textually rather than as
// structured members, and that is the shape the live authoritative history
// actually holds. An absent fact is reported as absence, never invented; a fact
// that was never stated never implies anything about the source.
std::string textualFact(const std::string& presentation, const std::string& key)
{
    const std::size_t position = presentation.find(key);

    if (position == std::string::npos)
        return std::string();

    const std::size_t start = position + key.size();
    std::size_t end = presentation.find(';', start);

    if (end == std::string::npos)
        end = presentation.size();

    std::string value = presentation.substr(start, end - start);

    // Leading and trailing whitespace are presentation formatting, not content.
    std::size_t first = value.find_first_not_of(" \t");

    if (first == std::string::npos)
        return std::string();

    std::size_t last = value.find_last_not_of(" \t");

    return value.substr(first, last - first + 1);
}


// The committed arguments of one tool invocation, read exactly as they were
// committed. Every invocation in the authoritative history carries arguments as a
// nested JSON object; a reader that accepts only string members yields an empty
// value for every invocation and every argument-derived policy becomes dead code.
// A string member holding JSON is parsed once; anything else is reported as
// absence and never coerced into a value it does not have.
alice::engine::json::Node committedArguments(const alice::engine::json::Node& payloadRoot)
{
    const alice::engine::json::Node* arguments = payloadRoot.member("arguments");
    if (arguments == nullptr)
        return alice::engine::json::Node();
    if (arguments->isObject())
        return *arguments;
    if (arguments->isString())
    {
        std::string text;
        std::string message;
        if (arguments->asString(text, message))
        {
            alice::engine::json::Document document;
            if (alice::engine::json::Document::parse(text, document, message))
                return document.root();
        }
    }
    return alice::engine::json::Node();
}

// One committed argument member as text. A boolean is reported as its own
// representation; a value of another kind is reported as absence.
std::string argumentMember(const alice::engine::json::Node& arguments, const std::string& key)
{
    const alice::engine::json::Node* member = arguments.member(key);
    if (member == nullptr)
        return std::string();
    if (member->isString())
    {
        std::string text;
        std::string message;
        if (member->asString(text, message))
            return text;
        return std::string();
    }
    if (member->isBoolean())
    {
        bool value = false;
        std::string message;
        if (member->asBoolean(value, message))
            return value ? "true" : "false";
        return std::string();
    }
    if (member->isNumber())
        return member->serialize();
    return std::string();
}

// One committed argument member as an integer. Absence and a non-integer value
// are both reported as zero, which means "states no range": never invented.
std::int64_t argumentInteger(const alice::engine::json::Node& arguments, const std::string& key)
{
    const alice::engine::json::Node* member = arguments.member(key);
    if (member == nullptr || !member->isNumber())
        return 0;
    std::int64_t value = 0;
    std::string message;
    if (!member->asInteger(value, message))
        return 0;
    return value;
}

// The structured data member of one committed tool result. Absence is absence.
alice::engine::json::Node resultData(const std::string& payload)
{
    const alice::engine::json::Node root = parsePayload(payload);
    const alice::engine::json::Node* data = root.member("data");
    return data != nullptr ? *data : alice::engine::json::Node();
}

// The engine-owned canonical source identity of one path. It normalizes the
// representation of the same source without inventing identity: redundant
// separators collapse, a leading "./" and a trailing separator are dropped. An
// empty path stays empty, and two different files never collapse into one
// identity. This is a canonical identity, not global file uniqueness.
std::string canonicalSourcePath(const std::string& path)
{
    if (path.empty())
        return std::string();
    std::string normalized;
    normalized.reserve(path.size());
    bool previousSeparator = true;
    for (const char character : path)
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

// One source acquisition of one canonical source identity, with its actually
// retained range and its observed original fingerprint.
struct SourceReadObservation
{
    std::string invocationId;
    std::int64_t seq = 0;
    std::string path;
    bool rangeEstablished = false;
    std::int64_t startLine = 0;
    std::int64_t endLine = 0;
    std::string fingerprint;
    // True when this acquisition is a fresh acquisition committed to WAS by the
    // replace-fresh process: the current source observation the candidate retains.
    bool fresh = false;
};

// The retained line range as the committed presentation states it, in its
// "lines <start>-<end> of <total>" form. A presentation that states no range
// reports no range: absence is absence and is never inferred from the request.
SourceReadObservation presentedRange(const std::string& presentation)
{
    SourceReadObservation observation;

    const std::string stated = textualFact(presentation, "lines ");

    if (stated.empty())
        return observation;

    const std::size_t separator = stated.find('-');

    if (separator == std::string::npos)
        return observation;

    const std::size_t ofSeparator = stated.find(" of ");

    if (ofSeparator == std::string::npos || ofSeparator <= separator)
        return observation;

    const std::int64_t start = std::atoll(stated.substr(0, separator).c_str());
    const std::int64_t end =
        std::atoll(stated.substr(separator + 1, ofSeparator - separator - 1).c_str());

    // A range that cannot be read is reported as absent, never accommodated.
    if (start <= 0 || end < start)
        return observation;

    observation.rangeEstablished = true;
    observation.startLine = start;
    observation.endLine = end;

    return observation;
}


// Whether a later acquisition covers an earlier one's retained range. When one
// states a range and the other does not, coverage is undetermined and is never
// asserted: supersession must be range-aware, not path-only, so a later disjoint
// read never supersedes an earlier one.
bool coversRetainedRange(const SourceReadObservation& later, const SourceReadObservation& earlier)
{
    if (!later.rangeEstablished || !earlier.rangeEstablished)
        return !later.rangeEstablished && !earlier.rangeEstablished;
    return later.startLine <= earlier.startLine && later.endLine >= earlier.endLine;
}

// Whether a later acquisition observed a different source version, making the
// earlier acquisition a historical snapshot rather than a superseded one. Only
// observed fingerprints decide it; an unobserved fingerprint never implies a
// version change, and the replacement fingerprint is never disclosed here.
bool observedDifferentSourceVersion(const std::vector<SourceReadObservation>& observations,
                                   const SourceReadObservation& earlier)
{
    if (earlier.fingerprint.empty())
        return false;
    for (const SourceReadObservation& later : observations)
        if (later.seq > earlier.seq && !later.fingerprint.empty() &&
            later.fingerprint != earlier.fingerprint)
            return true;
    return false;
}

// Whether a later acquisition of the same canonical identity supersedes an
// earlier one: a later read covering this retained range supersedes it.
bool isSupersededRead(const std::vector<SourceReadObservation>& observations,
                      const SourceReadObservation& earlier)
{
    for (const SourceReadObservation& later : observations)
        if (later.seq > earlier.seq && coversRetainedRange(later, earlier))
            return true;
    return false;
}

// Whether an EARLIER retained acquisition of the same identity overlaps this one.
// Under the retain-oldest mode the oldest acquisition of a source region is the
// retained observation, so a later acquisition overlapping it is the excluded one.
// Excluding the older instead would invert the documented mode.
bool overlappedByEarlierRange(const std::vector<SourceReadObservation>& observations,
                              const SourceReadObservation& acquisition)
{
    for (const SourceReadObservation& earlier : observations)
    {
        if (earlier.seq >= acquisition.seq || !earlier.rangeEstablished
            || !acquisition.rangeEstablished)
            continue;
        if (earlier.startLine <= acquisition.endLine && earlier.endLine >= acquisition.startLine)
            return true;
    }
    return false;
}

// Whether another retained acquisition of the same identity already covers this
// one, so consolidation excludes it without duplicate bytes.
bool coveredByRetainedRange(const std::vector<SourceReadObservation>& observations,
                           const SourceReadObservation& earlier)
{
    for (const SourceReadObservation& later : observations)
        if (later.seq != earlier.seq && coversRetainedRange(later, earlier))
            return true;
    return false;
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

std::int64_t ContextBudget::effectiveContentCeiling() const
{
    const std::int64_t ceiling = effectiveInputCeiling();

    if (ceiling <= 0)
        return 0;

    // Projected consumption is (content + overhead) × scale. Keeping it within
    // the admission ceiling bounds the selected content accordingly: the
    // content may reach ceiling / scale − overhead. When no calibration stands
    // the scale is 1 and the overhead is what the request encodes beside the
    // selected content.
    const double scale = admissionCalibrationScale > 0.0 ? admissionCalibrationScale : 1.0;

    const std::int64_t projectedCeiling = static_cast<std::int64_t>(
        std::floor(static_cast<double>(ceiling) / scale));

    return projectedCeiling - requestOverheadTokens;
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
    if (recentInteractionRecords < 1)
    {
        message = "the recent interaction window must retain at least one record";
        return false;
    }
    if (!knownRetentionMode(sourceRetentionMode))
    {
        message = "the source retention mode must be one of retain-historical, "
            "retain-oldest, consolidate-overlapping, replace-superseded or replace-fresh";
        return false;
    }
    if (promotionPressurePercent < 0 || promotionPressurePercent > 100)
    {
        message = "the promotion pressure percent must be within 0..100";
        return false;
    }
    if (promotionChurnBound < 0)
    {
        message = "the promotion churn bound must not be negative";
        return false;
    }
    return true;
}

bool ContextSelectionPolicy::knownRetentionMode(const std::string& mode)
{
    return mode == "retain-historical" || mode == "retain-oldest" ||
        mode == "consolidate-overlapping" || mode == "replace-superseded" ||
        mode == "replace-fresh";
}

// A stable identity of this policy. It states the configured policy exactly, so
// an operator can see which policy a projection was actually constructed under
// and compare two candidates constructed under different policies.
std::string ContextSelectionPolicy::identity() const
{
    std::ostringstream rendered;
    rendered << "retention=" << sourceRetentionMode
             << " window=" << recentInteractionRecords
             << " redundant=" << (excludeRedundantToolResults ? "on" : "off")
             << " listings=" << (excludeRepeatedDirectoryListings ? "on" : "off")
             << " diagnostics=" << (excludeObsoleteDiagnostics ? "on" : "off")
             << " reasoning=" << (excludeSettledHistoricalReasoning ? "on" : "off")
             << " historicalSource=" << (excludeHistoricalSourceSnapshots ? "on" : "off")
             << " consolidation=" << (excludeConsolidatedSourceRanges ? "on" : "off")
             << " supersession=" << (excludeSupersededFileReads ? "on" : "off")
             << " pressure=" << promotionPressurePercent
             << " churn=" << promotionChurnBound;
    return rendered.str();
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

    // Payload-derived facts for deterministic filtering. The committed arguments
    // are read exactly as committed — a JSON object member — so argument-derived
    // selection is not dead code. Canonical source identity, the actually
    // retained range and the observed original fingerprint come from the
    // invocation's own arguments and the correlated result's own reported facts.
    // Nothing authoritative is modified by any of this.
    std::unordered_map<std::string, SourceReadObservation> readRequestByInvocationId;
    std::unordered_map<std::string, SourceReadObservation> readResultByInvocationId;
    std::unordered_map<std::string, std::int64_t> latestListingSeqByArguments;
    std::unordered_map<std::string, std::string> payloadByInvocationId;
    std::unordered_map<std::string, std::string> resultContentFingerprint;
    std::unordered_map<std::string, std::string> listingIdentityByInvocationId;
    std::int64_t latestDiagnosticResultSeq = -1;

    for (const ContextItem& item : items)
    {
        if (item.kind != session::recordToolInvocation)
            continue;

        payloadByInvocationId[item.recordId] = item.payload;

        const alice::engine::json::Node root = parsePayload(item.payload);
        const std::string operation = payloadMember(root, "operation");
        const alice::engine::json::Node arguments = committedArguments(root);

        if (operation == "file.read")
        {
            SourceReadObservation observation;
            observation.invocationId = item.recordId;
            observation.seq = item.seq;
            observation.path = canonicalSourcePath(argumentMember(arguments, "path"));

            const std::int64_t start = argumentInteger(arguments, "start_line");
            const std::int64_t end = argumentInteger(arguments, "end_line");

            if (start > 0 && end >= start)
            {
                observation.rangeEstablished = true;
                observation.startLine = start;
                observation.endLine = end;
            }

            // A read that states no canonical path states none: it is never given
            // an invented identity, so it can never be superseded for a wrong reason.
            if (!observation.path.empty())
                readRequestByInvocationId[item.recordId] = observation;
        }
        else if (operation == "file.list")
        {
            // The listing's identity is its canonical directory together with its
            // committed arguments, so a listing is never superseded by an unrelated
            // one for the wrong reason.
            const std::string path = canonicalSourcePath(argumentMember(arguments, "path"));
            listingIdentityByInvocationId[item.recordId] =
                path.empty() ? arguments.serialize() : path + "\n" + arguments.serialize();
            latestListingSeqByArguments[listingIdentityByInvocationId[item.recordId]] = item.seq;
        }
    }

    for (const ContextItem& item : items)
    {
        if (item.kind != session::recordToolResult)
            continue;

        resultContentFingerprint[item.recordId] = contentFingerprint(item.content);

        const auto payload = payloadByInvocationId.find(item.parentId);

        if (payload == payloadByInvocationId.end())
            continue;

        const std::string operation = payloadMember(parsePayload(payload->second), "operation");

        if (operation.find("diagnostic") != std::string::npos &&
            item.seq > latestDiagnosticResultSeq)
            latestDiagnosticResultSeq = item.seq;

        if (readRequestByInvocationId.count(item.parentId) == 0)
            continue;

        // The correlated result's own reported facts. These are read from the
        // result, never inferred from the request: the actually retained range may
        // be narrower than the requested one, and the observed original fingerprint
        // is the source version this acquisition actually saw.
        //
        // The structured members are read first. This engine's committed presentation
        // carries the same facts textually — "lines 1-119 of 119; fingerprint
        // sha256:…" — which is the shape the live authoritative history actually
        // holds, so those are read from the presentation when the structured members
        // are absent. Absence stays absence: nothing is invented, and a fingerprint
        // that was never reported never implies a source-version change.
        SourceReadObservation observation = readRequestByInvocationId[item.parentId];
        const alice::engine::json::Node data = resultData(item.payload);

        const std::string path = canonicalSourcePath(argumentMember(data, "path"));

        if (!path.empty())
            observation.path = path;

        const std::int64_t start = argumentInteger(data, "start_line");
        const std::int64_t end = argumentInteger(data, "end_line");

        if (start > 0 && end >= start)
        {
            observation.rangeEstablished = true;
            observation.startLine = start;
            observation.endLine = end;
        }

        observation.fingerprint = argumentMember(data, "content_hash");
        observation.fresh = argumentMember(data, "fresh_acquisition") == "true";
        const std::string presentation = committedPresentation(item.payload);

        if (observation.fingerprint.empty())
            observation.fingerprint = textualFact(presentation, "fingerprint ");

        if (!observation.rangeEstablished)
        {
            SourceReadObservation presented = presentedRange(presentation);

            if (presented.rangeEstablished)
            {
                observation.rangeEstablished = true;
                observation.startLine = presented.startLine;
                observation.endLine = presented.endLine;
            }
        }
        readResultByInvocationId[item.parentId] = observation;
    }

    // The read observations per canonical source identity, oldest first.
    std::unordered_map<std::string, std::vector<SourceReadObservation>> readsByPath;

    for (const auto& pair : readResultByInvocationId)
        readsByPath[pair.second.path].push_back(pair.second);

    for (const auto& pair : readRequestByInvocationId)
        if (readResultByInvocationId.count(pair.first) == 0)
            readsByPath[pair.second.path].push_back(pair.second);

    for (auto& pair : readsByPath)
        std::sort(pair.second.begin(), pair.second.end(),
                  [](const SourceReadObservation& left, const SourceReadObservation& right)
                  { return left.seq < right.seq; });

    // The greatest committed sequence of a fresh acquisition per canonical
    // source: the fresh evidence the replace-fresh candidate retains.
    std::unordered_map<std::string, std::int64_t> freshSeqByPath;

    for (const auto& pair : readResultByInvocationId)
        if (pair.second.fresh && !pair.second.path.empty())
        {
            const auto fresh = freshSeqByPath.find(pair.second.path);
            if (fresh == freshSeqByPath.end() || fresh->second < pair.second.seq)
                freshSeqByPath[pair.second.path] = pair.second.seq;
        }

    // The recent interaction window and the current direction.
    const std::int64_t windowSize = policy.recentInteractionRecords;

    std::int64_t newestRecordSeq = -1;

    for (const ContextItem& item : items)
    {
        if (item.seq > newestRecordSeq)
            newestRecordSeq = item.seq;
    }

    // The canonical source identity, actually retained range and observed
    // original fingerprint are carried on the items themselves, so selection and
    // presentation both read established facts rather than re-deriving them.
    for (ContextItem& item : items)
    {
        if (item.kind != session::recordToolInvocation)
            continue;

        const auto result = readResultByInvocationId.find(item.recordId);
        const auto request = readRequestByInvocationId.find(item.recordId);

        const SourceReadObservation* observation =
            result != readResultByInvocationId.end() ? &result->second
                : (request != readRequestByInvocationId.end() ? &request->second : nullptr);

        if (observation == nullptr)
            continue;

        item.sourcePath = observation->path;
        item.sourceRangeEstablished = observation->rangeEstablished;
        item.sourceRangeStartLine = observation->startLine;
        item.sourceRangeEndLine = observation->endLine;
        item.sourceFingerprint = observation->fingerprint;
    }

    // The projection's covered sequence is the greatest authoritative record
    // sequence it incorporates; incremental maintenance appends beyond it.
    context.setCoveredSeq(sourceCoveredSeq);
    // The projection states the policy it was actually constructed under.
    context.setPolicyIdentity(policy.identity());

    const std::int64_t windowStartSeq = newestRecordSeq - windowSize + 1;

    std::int64_t lastUserMessageSeq = -1;

    for (const ContextItem& item : items)
        if (item.kind == session::recordUserMessage)
            lastUserMessageSeq = item.seq;

    // Classification. Essential information is never excluded. Category-flagged
    // redundancy stays excluded. Ordinary historic information is provisional
    // and decided by the fit pass newest-first.
    std::vector<bool> essential(items.size(), false);
    std::vector<bool> indispensable(items.size(), false);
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

        // Delivery liveness, the operator's latest direction and the committed
        // provider-recovery direction are indispensable: dropping any of them
        // violates a delivery or recovery rule. Synthetic projections are always
        // rendered. Ordinary recent interaction inside the window is essential for
        // exclusion classification, but it is not indispensable: it yields its room
        // to a required delivery instead of blocking a reconstruction outright.
        indispensable[position] = synthetic || isLastUser || unresolvedInvocation ||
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
        // The source-acquisition strategies are one decision, not a chain of
        // independent branches: an else-if chain would let the first source branch
        // swallow every tool invocation and leave the remaining strategies
        // unreachable. Each strategy is evaluated in its documented order and the
        // first that actually applies decides the exclusion.
        else if (item.kind == session::recordToolInvocation)
        {
            const auto request = readRequestByInvocationId.find(item.recordId);

            if (request != readRequestByInvocationId.end())
            {
                const SourceReadObservation observation =
                    readResultByInvocationId.count(item.recordId) != 0
                        ? readResultByInvocationId[item.recordId] : request->second;

                // replace-fresh is genuinely distinct from every historical
                // exclusion strategy: it does not re-select among committed
                // acquisitions — a fresh acquisition committed to WAS replaces the
                // historical acquisitions of this source. Every earlier acquisition
                // is excluded as replaced by the fresh evidence; the fresh
                // acquisition itself is retained. The modes are mutually exclusive,
                // so this branch decides instead of the historical chain.
                if (policy.sourceRetentionMode == "replace-fresh" && !observation.fresh)
                {
                    const auto fresh = freshSeqByPath.find(observation.path);

                    if (fresh != freshSeqByPath.end() && fresh->second > observation.seq)
                    {
                        category = "replaced_by_fresh_acquisition";
                        reason = "a fresh acquisition of this source was committed to"
                            " WAS and replaces this historical acquisition; the fresh"
                            " evidence is the current source observation";
                    }
                }

                if (category.empty())
                {
                    const auto found = readsByPath.find(observation.path);

                    if (found != readsByPath.end())
                    {
                        const std::vector<SourceReadObservation>& observations = found->second;

                        // A different observed source version makes the earlier
                        // acquisition a historical snapshot. It is excluded as
                        // historical information and is never presented as current
                        // source; the replacement fingerprint is never disclosed here.
                        if (policy.excludeHistoricalSourceSnapshots &&
                            observedDifferentSourceVersion(observations, observation))
                        {
                            category = "historical_source_snapshot";
                            reason = "a later acquisition observed a different source"
                                " version; this snapshot is historical information and is"
                                " not current source";
                        }
                        // Overlapping-range consolidation: the smallest set of retained
                        // ranges whose union covers the same source lines. An
                        // acquisition fully covered by another retained acquisition of
                        // the same identity is excluded without duplicate bytes; the
                        // original records remain unchanged.
                        else if (policy.excludeConsolidatedSourceRanges &&
                                 policy.sourceRetentionMode == "consolidate-overlapping" &&
                                 coveredByRetainedRange(observations, observation))
                        {
                            category = "consolidated_source_range";
                            reason = "another retained acquisition of the same source"
                                " covers this retained range; it is excluded without"
                                " duplicate bytes and the original records remain"
                                " unchanged";
                        }
                        // Range-aware supersession, decided by the retention mode.
                        else if (policy.excludeSupersededFileReads
                                 && policy.sourceRetentionMode == "retain-oldest"
                                 && overlappedByEarlierRange(observations, observation))
                        {
                            category = "later_overlapping_source_read";
                            reason = "an earlier retained acquisition of the same source"
                                " overlaps this range and is retained instead; the"
                                " retained snapshot may describe an older source version"
                                " and is never presented as current";
                        }
                        else if (policy.excludeSupersededFileReads
                                 && policy.sourceRetentionMode == "replace-superseded"
                                 && observedDifferentSourceVersion(observations, observation))
                        {
                            category = "superseded_source_version";
                            reason = "a later acquisition observed a later source version"
                                " of this source; this acquisition is superseded and its"
                                " replacement fingerprint is never disclosed here";
                        }
                        // Range coverage supersession. It applies only under the default
                        // consolidation mode: the modes are mutually exclusive, so a mode
                        // that has already decided retains its own acquisition instead.
                        else if (policy.excludeSupersededFileReads
                                 && policy.sourceRetentionMode == "consolidate-overlapping"
                                 && isSupersededRead(observations, observation))
                        {
                            category = "superseded_file_read";
                            reason = "a later acquisition covering this retained range"
                                " supersedes it";
                        }
                    }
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
        // The directory-listing strategy is evaluated independently of the source
        // chain: it is a different kind of repetition, and an else-if chain would
        // leave it unreachable for every tool invocation.
        if (category.empty() && item.kind == session::recordToolInvocation
            && policy.excludeRepeatedDirectoryListings)
        {
            const auto identity = listingIdentityByInvocationId.find(item.recordId);
            const std::string listingKey =
                identity != listingIdentityByInvocationId.end() ? identity->second
                    : std::string();
            const auto latest = latestListingSeqByArguments.find(listingKey);
            if (!listingKey.empty() &&
                latest != latestListingSeqByArguments.end() && latest->second > item.seq)
            {
                category = "repeated_directory_listing";
                reason = "a later listing of the same directory with identical"
                    " arguments repeats this listing";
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
    // Correlation integrity: a tool invocation and its correlated result are
    // excluded together. canonicalMessages() resolves a tool message's call id
    // only from included invocations, so an excluded invocation with an included
    // result would render a tool-role message with an empty call id, and an
    // included invocation with an excluded result would leave a tool call with no
    // response. Both are invalid provider requests. Essential information is
    // never excluded, so an essential partner is retained and its flagged partner
    // is retained with it: correlation integrity outranks the exclusion.
    std::unordered_map<std::string, std::size_t> positionById;

    for (std::size_t position = 0; position < items.size(); ++position)
        positionById[items[position].recordId] = position;

    for (std::size_t position = 0; position < items.size(); ++position)
    {
        ContextItem& item = items[position];

        if (item.origin != ItemOrigin::Excluded)
            continue;

        if (item.kind != session::recordToolInvocation && item.kind != session::recordToolResult)
            continue;

        std::string partnerId;

        if (item.kind == session::recordToolInvocation)
        {
            const auto found = resultForInvocation.find(item.recordId);
            if (found == resultForInvocation.end())
                continue;
            partnerId = found->second;
        }
        else if (item.parentId.empty())
            continue;
        else
            partnerId = item.parentId;

        const auto located = positionById.find(partnerId);

        if (located == positionById.end())
            continue;

        const std::size_t partner = located->second;

        if (essential[partner])
            continue;

        ContextItem& partnerItem = items[partner];

        if (partnerItem.origin == ItemOrigin::Excluded)
            continue;

        partnerItem.origin = ItemOrigin::Excluded;
        partnerItem.exclusionCategory = item.exclusionCategory;
        partnerItem.exclusionReason =
            item.kind == session::recordToolInvocation
                ? "its correlated tool invocation was excluded; the pair is excluded"
                  " together so tool-call/result correlation stays intact"
                : "its correlated tool invocation was excluded; the pair is excluded"
                  " together so tool-call/result correlation stays intact";
        provisional[partner] = false;
    }

    // Fit enforcement: routine budget enforcement, normal operation. The
    // admission ceiling is enforced against the projected consumption quantity:
    // selected content plus the request overhead, calibration-scaled — so the
    // projected request stays within the ceiling instead of only the selected
    // content. When no overhead or calibration stands, the content ceiling is
    // the admission ceiling exactly.
    const std::int64_t admissionCeiling = budget.effectiveInputCeiling();
    const bool enforced = admissionCeiling > 0;
    const std::int64_t ceiling = enforced ? budget.effectiveContentCeiling() : 0;

    // The fit gate applies to indispensable information only. Ordinary recent
    // interaction inside the window is not indispensable, so it never blocks a
    // reconstruction that must carry a required delivery obligation; it is
    // included newest-first while it fits and yields its room when it does not.

    std::int64_t indispensableTotal = 0;
    std::vector<std::size_t> yieldingPositions;

    for (std::size_t position = 0; position < items.size(); ++position)
    {
        if (!essential[position])
            continue;

        if (indispensable[position])
            indispensableTotal += items[position].estimatedTokens;
        else
            yieldingPositions.push_back(position);
    }

    if (enforced && indispensableTotal > ceiling)
    {
        result.failure.essentialInformationCannotFit = true;
        result.failure.message = "essential information alone (" + std::to_string(indispensableTotal) + " estimated tokens) exceeds the effective content ceiling (" + std::to_string(ceiling) + " tokens) once the request overhead and provider calibration are accounted for. Raise the configured budget or reduce the essential information; the context is never silently exceeded";
        return result;
    }

    // Essential information that is not indispensable — ordinary recent interaction
    // inside the window — is included newest-first while it fits and yields its
    // room when the ceiling is reached. A yielded exclusion never orphans a tool
    // pair: its correlated partner yields with it unless that partner is itself
    // indispensable.
    std::unordered_map<std::string, std::size_t> yieldedPositionById;
    std::unordered_map<std::string, std::size_t> resultPositionByInvocationId;

    for (std::size_t position = 0; position < items.size(); ++position)
    {
        yieldedPositionById[items[position].recordId] = position;

        if (items[position].kind == session::recordToolResult &&
            !items[position].parentId.empty())
            resultPositionByInvocationId[items[position].parentId] = position;
    }

    std::sort(yieldingPositions.begin(), yieldingPositions.end(),
              [&items](std::size_t left, std::size_t right) { return items[left].seq > items[right].seq; });

    std::int64_t consumed = indispensableTotal;

    for (const std::size_t position : yieldingPositions)
    {
        ContextItem& item = items[position];

        if (item.origin != ItemOrigin::Included)
            continue;

        if (enforced && consumed + item.estimatedTokens > ceiling)
        {
            item.origin = ItemOrigin::Excluded;
            item.exclusionCategory = "budget_ceiling";
            item.exclusionReason = "the effective content ceiling is reached; ordinary recent "
                                   "interaction yields its room to the required delivery "
                                   "obligations, and excluded information remains accessible "
                                   "through the database";

            std::size_t partner = 0;
            bool located = false;

            if (item.kind == session::recordToolInvocation)
            {
                const auto found = resultPositionByInvocationId.find(item.recordId);
                located = found != resultPositionByInvocationId.end();

                if (located)
                    partner = found->second;
            }
            else if (!item.parentId.empty())
            {
                const auto found = yieldedPositionById.find(item.parentId);
                located = found != yieldedPositionById.end();

                if (located)
                    partner = found->second;
            }

            if (located && !indispensable[partner] &&
                items[partner].origin == ItemOrigin::Included)
            {
                items[partner].origin = ItemOrigin::Excluded;
                items[partner].exclusionCategory = "budget_ceiling";
                items[partner].exclusionReason = item.exclusionReason;
                provisional[partner] = false;
            }

            continue;
        }

        consumed += item.estimatedTokens;
    }

    // Include ordinary historic information newest-first while it fits.
    std::vector<std::size_t> provisionalPositions;

    for (std::size_t position = 0; position < items.size(); ++position)
        if (provisional[position])
            provisionalPositions.push_back(position);

    std::sort(provisionalPositions.begin(), provisionalPositions.end(),
              [&items](std::size_t left, std::size_t right) { return items[left].seq > items[right].seq; });

    for (const size_t position : provisionalPositions)
    {
        ContextItem& item = items[position];

        if (enforced && consumed + item.estimatedTokens > ceiling)
        {
            item.origin = ItemOrigin::Excluded;
            item.exclusionCategory = "budget_ceiling";
            item.exclusionReason = "the effective content ceiling is reached (selected content plus request overhead, calibrated); excluded information "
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

    // Per-strategy exclusion accounting. Each strategy's excluded records and
    // estimated tokens are counted separately, so a combination of strategies is
    // never double-counted: an item belongs to exactly one exclusion category.
    //
    // This is computed over the collected projection, so it accounts for every
    // exclusion the construction actually made — including the routine budget
    // ceiling, which is an exclusion like any other and is never left unaccounted.
    std::vector<ExclusionStatistics> exclusionStatistics;
    std::map<std::string, ExclusionStatistics> byStrategy;

    for (const ContextItem& item : context.excluded_)
    {
        if (item.exclusionCategory.empty())
            continue;

        ExclusionStatistics& statistics = byStrategy[item.exclusionCategory];
        statistics.strategy = item.exclusionCategory;
        statistics.applied = true;
        ++statistics.excludedRecords;
        statistics.excludedEstimatedTokens += item.estimatedTokens;
    }

    for (const auto& pair : byStrategy)
        exclusionStatistics.push_back(pair.second);

    std::sort(exclusionStatistics.begin(), exclusionStatistics.end(),
              [](const ExclusionStatistics& left, const ExclusionStatistics& right)
              { return left.strategy < right.strategy; });

    result.exclusionStatistics = std::move(exclusionStatistics);

    // Stable: synthetic items share a sequence position (every TODO is -2), so
    // their established relative order must survive every re-sort, or the
    // provider-facing prefix changes and prompt caches are invalidated.
    std::stable_sort(context.items_.begin(), context.items_.end(),
              [](const ContextItem& left, const ContextItem& right) { return left.seq < right.seq; });

    context.consumedEstimatedTokens_ = consumed;
    context.tokenEstimated_ = TokenEstimator::countingIsEstimate;
    context.setExcludedCategories(std::move(categories));
    // The projection carries its own per-strategy exclusion accounting, so the
    // operator-facing report describes what this construction actually excluded.
    // The accounting is copied rather than moved: the build result reports it too.
    context.setExclusionStatistics(result.exclusionStatistics);

    result.succeeded = true;
    result.context = std::move(context);

    return result;
}

ContextBuildResult ContextBuilder::extend(const std::string& sessionId,
                                          const InferenceContext& active,
                                          const std::vector<session::SessionRecord>& newRecords,
                                          const ContextBudget& budget,
                                          const std::unordered_set<std::string>&
                                              requiredDeliveryIds,
                                          const ContextSelectionPolicy& policy)
{
    ContextBuildResult result;

    InferenceContext context = active;

    context.sessionId_ = sessionId;
    context.budget_ = budget;
    // The projection states the policy it was actually maintained under.
    context.setPolicyIdentity(active.policyIdentity());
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
    // Incremental maintenance applies the same exclusion policies a full
    // construction applies, so the active context does not accumulate
    // known-redundant records that a rebuild would exclude. Excluding an appended
    // record never alters the existing provider-facing prefix, so provider cache
    // retention is preserved: the prefix is already emitted and is never rewritten.
    std::unordered_set<std::string> retainedResultInvocations;
    std::unordered_set<std::string> retainedFingerprints;

    for (const ContextItem& item : context.items_)
    {
        if (item.kind != session::recordToolResult)
            continue;
        if (!item.parentId.empty())
            retainedResultInvocations.insert(item.parentId);
        retainedFingerprints.insert(contentFingerprint(item.content));
    }

    std::unordered_map<std::string, std::size_t> appendedPositionByInvocationId;
    std::unordered_map<std::string, std::size_t> resultForAppended;

    for (std::size_t position = 0; position < appended.size(); ++position)
    {
        if (appended[position].kind == session::recordToolInvocation)
            appendedPositionByInvocationId[appended[position].recordId] = position;
        else if (appended[position].kind == session::recordToolResult &&
                 !appended[position].parentId.empty())
            resultForAppended[appended[position].parentId] = position;
    }

    std::vector<bool> dropped(appended.size(), false);
    std::vector<std::string> droppedCategory(appended.size());
    std::vector<std::string> droppedReason(appended.size());

    for (std::size_t position = 0; position < appended.size(); ++position)
    {
        const ContextItem& item = appended[position];

        if (item.kind != session::recordToolResult || !policy.excludeRedundantToolResults)
            continue;

        // A result whose invocation is already retained in the emitted prefix
        // cannot be withdrawn without changing that prefix, so it is retained with
        // it: correlation integrity outranks the exclusion.
        if (!item.parentId.empty() &&
            retainedResultInvocations.count(item.parentId) != 0)
            continue;

        // Mission 11 delivery continuity: a result that is an eligible undelivered
        // delivery obligation is never excluded because its content repeats another
        // result. ContextBuilder::build() applies the same essential protection to a
        // required delivery pair, so incremental maintenance must apply it too:
        // excluding it here would orphan the pair, turn the result into a missing
        // required delivery and force a wholesale reconstruction whose rendering
        // diverges from the transmitted prefix. Ordinary incremental extension
        // delivers it instead, and the previously transmitted prefix is preserved.
        if (!item.parentId.empty() && requiredDeliveryIds.count(item.parentId) != 0)
            continue;

        const std::string fingerprint = contentFingerprint(item.content);

        if (retainedFingerprints.count(fingerprint) != 0)
        {
            dropped[position] = true;
            droppedCategory[position] = "redundant_tool_result";
            droppedReason[position] =
                "this result repeats content already retained in the active context";
            continue;
        }

        retainedFingerprints.insert(fingerprint);
    }

    // An appended invocation whose correlated result is excluded is excluded with
    // it, so the pair is never orphaned. Essential appended information is never
    // excluded.
    for (std::size_t position = 0; position < appended.size(); ++position)
    {
        const ContextItem& item = appended[position];

        if (dropped[position] || item.kind != session::recordToolInvocation)
            continue;

        const auto found = resultForAppended.find(item.recordId);

        // An invocation whose correlated result was excluded is excluded with it:
        // the pair is never orphaned. An invocation with no correlated result in
        // this batch stays unresolved, which is explicitly unresolved rather than
        // fabricated, and is never excluded for a missing result.
        if (found == resultForAppended.end() || !dropped[found->second])
            continue;

        // Essential information is never excluded: an outstanding delivery pair
        // stays essential, and an essential invocation keeps its result with it.
        if (requiredDeliveryIds.count(item.recordId) != 0 ||
            requiredDeliveryIds.count(appended[found->second].recordId) != 0)
            continue;

        dropped[position] = true;
        droppedCategory[position] = "redundant_tool_result";
        droppedReason[position] =
            "its correlated result was excluded; the pair is excluded together so"
            " tool-call/result correlation stays intact";
    }

    std::vector<std::string> categoriesForExtension;
    std::vector<ContextItem> retainedAppended;
    std::map<std::string, ExclusionStatistics> exclusionByCategory;

    for (std::size_t position = 0; position < appended.size(); ++position)
    {
        if (dropped[position])
        {
            ExclusionStatistics& statistics = exclusionByCategory[droppedCategory[position]];
            statistics.strategy = droppedCategory[position];
            statistics.applied = true;
            ++statistics.excludedRecords;
            statistics.excludedEstimatedTokens += appended[position].estimatedTokens;
            // Excluded information keeps its category and reason provenance and
            // remains accessible through the database; it is never silently dropped.
            ContextItem excluded = appended[position];
            excluded.origin = ItemOrigin::Excluded;
            excluded.exclusionCategory = droppedCategory[position];
            excluded.exclusionReason = droppedReason[position];
            context.excluded_.push_back(std::move(excluded));
            categoriesForExtension.push_back(droppedCategory[position]);
            continue;
        }

        retainedAppended.push_back(appended[position]);
    }

    appended = std::move(retainedAppended);

    std::vector<ExclusionStatistics> exclusionStatistics;

    for (const auto& pair : exclusionByCategory)
        exclusionStatistics.push_back(pair.second);

    std::sort(exclusionStatistics.begin(), exclusionStatistics.end(),
              [](const ExclusionStatistics& left, const ExclusionStatistics& right)
              { return left.strategy < right.strategy; });

    result.exclusionStatistics = std::move(exclusionStatistics);

    // The covered sequence advances to the observed authoritative position even
    // when ordinary overflow is excluded: excluded information remains
    // accessible through the database and is never silently re-attempted.
    context.setCoveredSeq(greatestSeq);

    const std::int64_t admissionCeiling = budget.effectiveInputCeiling();
    const bool enforced = admissionCeiling > 0;
    const std::int64_t ceiling = enforced ? budget.effectiveContentCeiling() : 0;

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

    if (enforced && essentialTotal > ceiling)
    {
        result.failure.essentialInformationCannotFit = true;
        result.failure.message =
            "the essential latest direction (" + std::to_string(essentialTotal) +
            " estimated tokens) exceeds the effective content ceiling (" +
            std::to_string(ceiling) + " tokens) once the request overhead and provider"
            " calibration are accounted for. Reconstruct or promote a candidate; "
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
    for (const std::string& category : categoriesForExtension)
        if (std::find(categories.begin(), categories.end(), category) == categories.end())
            categories.push_back(category);

    for (const size_t position : positions)
    {
        ContextItem item = appended[position];

        if (enforced && consumed + item.estimatedTokens > ceiling)
        {
            item.origin = ItemOrigin::Excluded;
            item.exclusionCategory = "budget_ceiling";
            item.exclusionReason = "the effective content ceiling is reached (selected content plus request overhead, calibrated); excluded information "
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
    // The exclusion statistics of this maintenance replace the inherited ones: they
    // report what this maintenance actually excluded, never a cumulative claim.
    // Copied, not moved: the maintenance result reports the same accounting too.
    context.setExclusionStatistics(result.exclusionStatistics);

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
    else if (inputs.effectiveCeiling > 0 && inputs.promotionPressurePercent > 0 &&
             inputs.activeConsumedTokens * 100 >=
             inputs.effectiveCeiling * inputs.promotionPressurePercent)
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

    // The configured churn bound, exposed through alice.json rather than fixed.
    const std::int64_t churnBound =
        inputs.promotionChurnBound >= 0 ? inputs.promotionChurnBound
            : promotionChurnBound;
    addFactor("promotionPressurePercent", std::to_string(inputs.promotionPressurePercent), false);
    addFactor("promotionChurnBound", std::to_string(churnBound), false);
    if (inputs.recentPromotionCount >= churnBound && !budgetPressure)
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

// Sets the selection policy every later construction applies. It is engine-owned
// configuration; the browser is a control and presentation surface only.
void ContextManager::setSelectionPolicy(const ContextSelectionPolicy& policy)
{
    std::lock_guard<std::mutex> lock(mutex_);
    policy_ = policy;
}

void ContextManager::setCandidateSelectionPolicy(const std::string& sessionId,
                                                const ContextSelectionPolicy& policy)
{
    if (sessionId.empty())
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    candidateSelectionPolicies_[sessionId] = policy;
}

ContextSelectionPolicy ContextManager::candidateSelectionPolicy(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = candidateSelectionPolicies_.find(sessionId);
    return found != candidateSelectionPolicies_.end() ? found->second : policy_;
}

bool ContextManager::candidateSelectionPolicyEstablished(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return candidateSelectionPolicies_.find(sessionId) != candidateSelectionPolicies_.end();
}

// The policy a candidate construction of one session applies. Absence of an
// experimental policy leaves the configured policy standing, and that is stated
// rather than invented.
ContextSelectionPolicy ContextManager::policyForCandidateConstruction(const std::string& sessionId) const
{
    return candidateSelectionPolicy(sessionId);
}

// Whether a committed record kind is model-facing information. Thinking, evidence
// records and outcome events are never transmitted to the provider (the builder
// skips them and extend() never appends them), so their commits cannot make a
// candidate wrong and must not invalidate it. An unreported kind is treated as
// model input: absence is absence, and the conservative reading is the safe one.
bool isModelInputKind(const std::string& recordKind)
{
    return recordKind != session::recordThinking && recordKind != session::recordEvidence
        && recordKind != session::recordEvent;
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
        //
        // Task records are subscribed because outstanding-task state is model input:
        // a constructed projection carries synthetic outstanding-task items, so a
        // task transition genuinely affects model input and must invalidate.
        interest.categories = { "session_records", "session_executions", "handoffs",
                              "session_todos" };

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
                markCandidateStale(entry.second);

        return;
    }

    observedNotificationCount_ += notifications.size();

    // A notification says information changed; the manager does not interpret it as
    // authoritative content. Invalidating is now decided from the indication's
    // declared committed-change identity, which the submitting producer reports:
    //
    //  - an indication whose record kind is one that is never transmitted to the
    //    provider (thinking, evidence, outcome event) cannot make a candidate wrong,
    //    so it does not invalidate at all. This is the blanket invalidation removed:
    //    the live session committed 37 thinking, 272 evidence and 1,674 outcome-event
    //    records, every one of which used to invalidate candidates.
    //  - an indication attributed to one session invalidates only that session's
    //    candidate, so a commit in an unrelated session never invalidates it.
    //  - an indication whose kind is unestablished, or whose session identity is
    //    genuinely unavailable, is reported as such and invalidates conservatively.
    //    Nothing is attributed by guessing.
    std::lock_guard<std::mutex> lock(mutex_);

    for (const notifications::ChangeNotification& notification : notifications)
    {
        // A record kind that is never model input cannot affect the projection.
        if (notification.hasRecordKind() && !isModelInputKind(notification.recordKind))
            continue;

        // Task state is model input: a constructed projection carries synthetic
        // outstanding-task items. The session_todos indication is declared with the
        // "todo" kind, which is model input, so this is the production path for
        // TODO-driven invalidation and no separate API stands in for it.
        if (!notification.hasSessionIdentity())
        {
            // Attribution is genuinely unavailable, so every candidate that may no
            // longer incorporate the information is conservatively marked stale.
            for (auto& entry : sessions_)
                if (entry.second.candidate != nullptr)
                    markCandidateStale(entry.second);
            continue;
        }

        const auto found = sessions_.find(notification.sessionId);

        if (found == sessions_.end())
            continue;

        if (found->second.candidate == nullptr)
            continue;

        markCandidateStale(found->second);
    }
}

// Records that model input was committed for one session up to a sequence.
// Session-specific and model-input-aware: only a candidate that does not
// incorporate this sequence becomes stale.
void ContextManager::noteModelInputCommitted(const std::string& sessionId, std::int64_t seq)
{
    if (sessionId.empty() || seq <= 0)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = sessions_.find(sessionId);
    if (found == sessions_.end())
        return;
    SessionContextState& state = found->second;
    if (state.candidate == nullptr)
        return;
    if (state.candidate->coveredSeq() < seq)
        markCandidateStale(state);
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

// Requests candidate recalculation under the session's current policy: a
// candidate construction only, never promotion. When a construction for this
// session is already in progress the newest requested policy is retained and
// evaluated when that construction settles, so an operator change is never
// silently discarded.
ContextManager::PolicyRecalculation ContextManager::requestPolicyRecalculation(
    const std::string& sessionId, const ContextBudget& budget)
{
    if (storeReadiness_.tryAcquire(scopeName_) == nullptr)
        return PolicyRecalculation::Refused;

    // A construction for this session already in progress: committed changes
    // never cause indiscriminate continuous reconstruction, and the requested
    // policy is retained rather than discarded.
    if (!requestConstruction(sessionId, budget, false, nullptr,
                             "context-policy-recalculation"))
    {
        std::lock_guard<std::mutex> lock(mutex_);
        retainedPolicyRecalculations_.insert(sessionId);
        return PolicyRecalculation::Retained;
    }

    return PolicyRecalculation::Requested;
}

bool ContextManager::policyRecalculationRetained(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return retainedPolicyRecalculations_.find(sessionId) != retainedPolicyRecalculations_.end();
}

std::uint64_t ContextManager::pendingConstructionToken(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = pendingConstructions_.find(sessionId);
    return found != pendingConstructions_.end() ? found->second : 0;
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
        markCandidateStale(sessions_[sessionId]);

    required.clear();
    required.insert(invocationIds.begin(), invocationIds.end());
}

void ContextManager::releasePending(const std::string& sessionId, std::uint64_t pendingToken)
{
    const auto found = pendingConstructions_.find(sessionId);

    if (found != pendingConstructions_.end() && found->second == pendingToken)
        pendingConstructions_.erase(found);
}

// Marks one session's candidate stale and counts the transition. Each transition
// into staleness is one re-arm of automatic evaluation, so a construction cycle
// does not oscillate into repeated evaluation. Requires mutex_ held.
void ContextManager::markCandidateStale(SessionContextState& state)
{
    if (!state.candidateStale)
    {
        state.candidateStale = true;
        ++state.candidateStalenessEpoch;
    }
}

void ContextManager::reportConstructionSettled(const std::string& sessionId,
                                               std::uint64_t pendingToken)
{
    bool retained = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        releasePending(sessionId, pendingToken);

        // The newest requested policy recalculation, when one was retained while
        // this construction was in progress, is evaluated now it settles.
        const auto found = retainedPolicyRecalculations_.find(sessionId);

        if (found != retainedPolicyRecalculations_.end())
        {
            retainedPolicyRecalculations_.erase(found);
            retained = true;
        }
    }

    if (!retained)
        return;

    // If another construction is meanwhile in progress or the store is
    // momentarily unavailable, the request is retained again rather than
    // discarded: an operator change is never silently dropped.
    if (!requestConstruction(sessionId, budgetFor(sessionId, std::string()), false,
                             nullptr, "context-policy-recalculation"))
    {
        std::lock_guard<std::mutex> lock(mutex_);
        retainedPolicyRecalculations_.insert(sessionId);
    }
}

void ContextManager::reportProjectionFailure(const std::string& sessionId,
                                             const std::string& message)
{
    std::lock_guard<std::mutex> lock(mutex_);

    sessions_[sessionId].lastProjectionFailure = message;
}

// Records the measured projection-persistence cost of one construction. It is
// recorded on the projection that placement landed, so persistence time is never
// folded into the construction cost measured during the build.
void ContextManager::noteConstructionPersistenceCost(const std::string& sessionId,
                                                     bool becameActive,
                                                     std::int64_t persistenceMs)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = sessions_.find(sessionId);
    if (found == sessions_.end())
        return;
    std::shared_ptr<InferenceContext> target =
        becameActive ? found->second.active : found->second.candidate;
    if (target == nullptr)
        return;
    ConstructionCost cost = target->constructionCost();
    cost.persistenceMeasured = true;
    cost.persistenceMs = persistenceMs;
    cost.totalMeasured = true;
    cost.totalMs = cost.compactionMs();
    const_cast<InferenceContext*>(target.get())->setConstructionCost(cost);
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

// The provider calibration scale the admission enforcement applies: the
// measured prompt tokens over the estimated prompt tokens when a calibration
// of the same provider and model stands; zero when none stands.
double ContextManager::admissionCalibrationScale(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    const auto found = sessions_.find(sessionId);

    if (found == sessions_.end() || !found->second.hasMeasurement)
        return 0.0;

    const MeasuredRequestUsage& measured = found->second.lastMeasurement;
    const SessionContextState& state = found->second;

    const bool identityRecorded = !measured.provider.empty() || !measured.model.empty();
    const bool identityMatches =
        identityRecorded && measured.provider == state.selectedProvider &&
        measured.model == state.selectedModel;

    if (!identityMatches || measured.estimatedPromptTokens <= 0)
        return 0.0;

    return static_cast<double>(measured.promptTokens) /
           static_cast<double>(measured.estimatedPromptTokens);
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

// Re-evaluates the candidate decision against the newly constructed candidate:
// a rebuilt candidate never leaves a stale promotion decision standing. Each
// accessor locks independently, so no lock nests. The evaluation is recorded
// engine-side; promotion remains a separate decision at the safe boundary.
void ContextManager::reevaluateCandidateAfterConstruction(const std::string& sessionId)
{
    const CandidateEvaluationPolicy policy = candidateEvaluationPolicy();
    CandidateEvaluationState evaluation = candidateEvaluation(sessionId);

    const std::shared_ptr<InferenceContext> active = activeContext(sessionId);
    const std::shared_ptr<InferenceContext> candidate = candidateContext(sessionId);

    evaluation.thresholdPercent = policy.evaluationThresholdPercent;
    evaluation.activeRevision = active != nullptr ? active->revision() : 0;
    evaluation.evaluatedCandidateRevision = 0;

    if (!policy.enabled)
    {
        evaluation.state = "disabled";
        evaluation.reason = "automatic candidate evaluation is disabled "
                            "(context.candidateEvaluation.enabled)";
        recordCandidateEvaluation(sessionId, evaluation);
        return;
    }

    const ContextAccounting projectionAccounting = accounting(sessionId, false);

    if (!projectionAccounting.capacityEstablished || projectionAccounting.capacityTokens <= 0)
    {
        evaluation.state = "awaiting-capacity";
        evaluation.reason = "the provider/model capacity is not established";
        recordCandidateEvaluation(sessionId, evaluation);
        return;
    }

    evaluation.utilizationPercent = static_cast<double>(projectionAccounting.projectedTokens) * 100.0 /
                                    static_cast<double>(projectionAccounting.capacityTokens);

    if (candidate == nullptr || active == nullptr)
    {
        evaluation.state = "failed";
        evaluation.reason = candidate == nullptr
            ? "the candidate construction settled without a candidate"
            : "no active context exists to evaluate against";
        recordCandidateEvaluation(sessionId, evaluation);
        return;
    }

    if (evaluation.utilizationPercent < static_cast<double>(policy.evaluationThresholdPercent))
    {
        evaluation.state = "below-threshold";
        evaluation.reason = "utilization is below the evaluation threshold; the candidate "
                            "mirrors the active context";
        recordCandidateEvaluation(sessionId, evaluation);
        return;
    }

    const CompactionDecision decision = evaluateCompaction(sessionId);

    evaluation.state = "evaluated";
    ++evaluation.evaluationCount;
    evaluation.evaluatedCandidateRevision = candidate->revision();
    evaluation.reason = "candidate revision " + std::to_string(candidate->revision())
        + " evaluated; promotion is a distinct decision and is not automatic";

    if (!decision.reasoning.empty())
        evaluation.reason += " — promotion: " + decision.reasoning;

    recordCandidateEvaluation(sessionId, evaluation);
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
        accounting.policyIdentity = context->policyIdentity();
        accounting.exclusions = context->exclusionStatistics();
        std::sort(accounting.categories.begin(), accounting.categories.end(),
                  [](const ContextCategoryAccounting& left,
                    const ContextCategoryAccounting& right)
                  { return left.category < right.category; });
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

    const std::int64_t admissionCeiling = state.candidate->budget().effectiveInputCeiling();

    if (admissionCeiling > 0 &&
        state.candidate->consumedEstimatedTokens() >
            state.candidate->budget().effectiveContentCeiling())
    {
        message = "the candidate does not fit the effective input ceiling once the "
                  "request overhead and provider calibration are accounted for";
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
                state.candidate != nullptr ? state.candidate->constructionCost().compactionMs() : 0;
            inputs.constructionCostMeasured =
                state.candidate != nullptr && state.candidate->constructionCost().totalMeasured;
            inputs.promotionPressurePercent = policy_.promotionPressurePercent;
            inputs.promotionChurnBound = policy_.promotionChurnBound;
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
                                             std::uint64_t pendingToken,
                                             const ConstructionCost& cost)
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
    // The measured construction cost with its phases kept separate, and the
    // persisted construction figure is the cost compaction economics charges for.
    // A phase that did not occur stays unmeasured; nothing is estimated in place.
    context.setConstructionCost(cost);
    context.setConstructionMs(cost.compactionMs());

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
    ++state.exclusionActivityCount;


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
            // The admission instant of the authoritative-source retrieval: the
            // scheduling delay is measured from the construction request to this
            // admission and is reported separately from retrieval and construction.
            if (!admittedAt_.time_since_epoch().count())
                admittedAt_ = std::chrono::steady_clock::now();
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

            sourceCompletedAt_ = std::chrono::steady_clock::now();
            state = contextExecution::BUILD;
        }

        break;
        case contextExecution::BUILD:
        {
            // Deterministic construction over authoritative records. Excluded
            // information remains accessible through the database; nothing here
            // deletes or overwrites authoritative history.
            if (!buildStartedAt_.time_since_epoch().count())
                buildStartedAt_ = std::chrono::steady_clock::now();


            // The fit enforcement accounts for the request overhead and the
            // established provider calibration, so the projected consumption —
            // content plus overhead, calibrated — stays within the admission
            // ceiling instead of only the selected content.
            ContextBudget buildBudget = budget_;
            buildBudget.requestOverheadTokens = manager_.estimatedRequestOverheadTokens(sessionId_);
            buildBudget.admissionCalibrationScale = manager_.admissionCalibrationScale(sessionId_);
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
                                              history_.outcome->records, buildBudget,
                                              requiredDeliveryIds_,
                                              manager_.policyForConstruction());
            }
            else
            {
                // replace-fresh: establish the fresh acquisitions through the
                // engine-owned acquisition boundary — production binds it to the
                // existing file.read capability — and build over them. The active
                // projection is untouched; no history is deleted; the fresh
                // acquisitions are committed to WAS and replace the historical
                // source acquisitions in this candidate.
                std::vector<session::SessionRecord> buildRecords = source_.outcome->records;

                if (manager_.policyForCandidateConstruction(sessionId_)
                        .sourceRetentionMode == "replace-fresh")
                {
                    const auto fresh = manager_.establishFreshSources(sessionId_, buildRecords);
                    buildRecords.insert(buildRecords.end(), fresh.begin(), fresh.end());
                }

                built = ContextBuilder::build(
                    sessionId_, buildRecords, source_.outcome->todos,
                    source_.outcome->handoffs,
                    promote_ ? manager_.policyForConstruction()
                             : manager_.policyForCandidateConstruction(sessionId_),
                    buildBudget, !handoffId_.empty(), handoffId_, requiredDeliveryIds_);
            }

            const ConstructionPlacement placement =
                reconcileAfterSeq_ >= 0 ? ConstructionPlacement::Active
                    : (promote_ ? ConstructionPlacement::Promote
                                : ConstructionPlacement::Candidate);

            // The measured construction cost, with its phases kept separate.
            // Scheduling delay, retrieval, deterministic construction and
            // persistence are each measured or reported as unmeasured; no phase is
            // conflated with another and none is estimated in place.
            ConstructionCost cost;
            cost.scheduleMeasured = admittedAt_.time_since_epoch().count() != 0;
            cost.scheduleMs = admittedAt_.time_since_epoch().count() != 0
                ? elapsedMillis(startedAt_, admittedAt_) : 0;
            cost.retrievalMeasured =
                admittedAt_.time_since_epoch().count() != 0 &&
                sourceCompletedAt_.time_since_epoch().count() != 0;
            cost.retrievalMs = cost.retrievalMeasured
                ? elapsedMillis(admittedAt_, sourceCompletedAt_) : 0;
            cost.buildMeasured = buildStartedAt_.time_since_epoch().count() != 0;
            cost.buildMs = cost.buildMeasured
                ? elapsedMillis(buildStartedAt_, std::chrono::steady_clock::now()) : 0;
            cost.totalMeasured = cost.buildMeasured || cost.retrievalMeasured;
            cost.totalMs = cost.compactionMs();

            becameActive_ = manager_.incorporateConstruction(sessionId_, built, placement,
                                                              builtRevision_,
                                                              projectionOwner_, pendingToken_,
                                                              cost);

            // A newly landed candidate is re-evaluated against immediately: a
            // rebuilt candidate never leaves a stale promotion decision
            // standing.
            if (built.succeeded &&
                (placement == ConstructionPlacement::Candidate ||
                 (placement == ConstructionPlacement::Promote && !becameActive_)))
                manager_.reevaluateCandidateAfterConstruction(sessionId_);

            if (!built.succeeded)
                failureMessage_ = built.failure.message.empty() ? built.message : built.failure.message;

            if (built.succeeded && !projectionOwner_.empty())
            {
                projectionSubmittedAt_ = std::chrono::steady_clock::now();
                state = contextExecution::AWAIT_PROJECTION;
            }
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
                // The persistence cost is measured separately from the
                // construction cost: it is observed only after this completion.
                if (projectionSubmittedAt_.time_since_epoch().count())
                    manager_.noteConstructionPersistenceCost(
                        sessionId_, becameActive_,
                        elapsedMillis(projectionSubmittedAt_,
                                      std::chrono::steady_clock::now()));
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