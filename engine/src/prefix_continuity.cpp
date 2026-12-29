#include "alice/engine/prefix_continuity.h"

#include <algorithm>

namespace alice::engine::inference
{

namespace
{

const char* roleName(MessageRole role)
{
    switch (role)
    {
        case MessageRole::System:
            return "system";
        case MessageRole::User:
            return "user";
        case MessageRole::Assistant:
            return "assistant";
        case MessageRole::Tool:
            return "tool";
    }

    return "unknown";
}

std::string optionalText(const std::optional<double>& value)
{
    return value.has_value() ? std::to_string(*value) : std::string("-");
}

std::string optionalText(const std::optional<std::int64_t>& value)
{
    return value.has_value() ? std::to_string(*value) : std::string("-");
}

}

std::uint64_t stableHash(const std::string& text, std::uint64_t seed)
{
    // FNV-1a: stable across processes, unlike std::hash.
    std::uint64_t hash = seed;

    for (const unsigned char character : text)
    {
        hash ^= character;
        hash *= 1099511628211ULL;
    }

    return hash;
}

RequestShape describeRequest(const std::vector<CanonicalMessage>& messages,
                             const std::vector<protocol::Value>& tools,
                             const SamplingParameters& sampling,
                             const std::string& model)
{
    RequestShape shape;

    std::uint64_t toolsHash = stableHash("tools");
    for (const protocol::Value& tool : tools)
        toolsHash = stableHash(tool.serialize(), toolsHash);
    shape.toolsHash = toolsHash;

    const std::string settings =
        model + "|" + optionalText(sampling.temperature) + "|" + optionalText(sampling.maxTokens) +
        "|" + optionalText(sampling.topP) + "|" + sampling.reasoningEffort.value_or("-") + "|" +
        optionalText(sampling.reasoningBudgetTokens) + "|" +
        (sampling.reasoningBudgetSupported ? "1" : "0");
    shape.settingsHash = stableHash(settings);

    for (const CanonicalMessage& message : messages)
    {
        std::uint64_t hash = stableHash(roleName(message.role));
        hash = stableHash(message.content, hash);
        hash = stableHash("\x1f" + message.toolName, hash);
        hash = stableHash("\x1f" + message.toolArguments, hash);
        hash = stableHash("\x1f" + message.toolCallId, hash);

        shape.messageHashes.push_back(hash);
        shape.messageRoles.emplace_back(roleName(message.role));
    }

    return shape;
}

PrefixComparison comparePrefix(const RequestShape& previous, const RequestShape& current)
{
    PrefixComparison comparison;

    comparison.previousAvailable = true;
    comparison.previousMessages = static_cast<std::int64_t>(previous.messageHashes.size());
    comparison.currentMessages = static_cast<std::int64_t>(current.messageHashes.size());
    comparison.toolsChanged = previous.toolsHash != current.toolsHash;
    comparison.settingsChanged = previous.settingsHash != current.settingsHash;

    const std::size_t limit =
        std::min(previous.messageHashes.size(), current.messageHashes.size());

    std::size_t common = 0;
    while (common < limit && previous.messageHashes[common] == current.messageHashes[common])
        ++common;

    comparison.commonPrefixMessages = static_cast<std::int64_t>(common);

    const bool messagesPreserved = common == previous.messageHashes.size();

    comparison.prefixPreserved =
        messagesPreserved && !comparison.toolsChanged && !comparison.settingsChanged;

    // Tool definitions and settings precede the messages in the rendered
    // prompt, so either change is the earliest divergence.
    if (comparison.toolsChanged)
        comparison.firstDivergence = "tools";
    else if (comparison.settingsChanged)
        comparison.firstDivergence = "settings";
    else if (!messagesPreserved && common < current.messageHashes.size())
        comparison.firstDivergence = "message " + std::to_string(common) + " (" +
                                     current.messageRoles[common] + ")";
    else if (!messagesPreserved)
        comparison.firstDivergence = "truncated";
    else
        comparison.firstDivergence = "none";

    return comparison;
}

PrefixContinuityTracker& PrefixContinuityTracker::instance()
{
    static PrefixContinuityTracker tracker;
    return tracker;
}

PrefixComparison PrefixContinuityTracker::observe(const std::string& key, RequestShape shape)
{
    std::lock_guard<std::mutex> lock(mutex_);

    PrefixComparison comparison;

    const auto found = last_.find(key);

    if (found != last_.end())
        comparison = comparePrefix(found->second, shape);
    else
    {
        comparison.currentMessages = static_cast<std::int64_t>(shape.messageHashes.size());
        comparison.firstDivergence = "no previous request";
    }

    last_[key] = std::move(shape);

    return comparison;
}

}
