#ifndef ALICE_ENGINE_PREFIX_CONTINUITY_H
#define ALICE_ENGINE_PREFIX_CONTINUITY_H

//
// Provider-facing prefix continuity measurement.
//
// A provider can reuse its prompt cache only for the longest unchanged prefix
// of consecutive requests. The connection describes each provider-facing
// request by stable hashes of what it actually transmits — the tool
// definitions, the inference settings that shape the chat template, and every
// message in order — and compares it with the previous request of the same
// session, provider and model. The comparison reports the first divergence, so
// a changed historical prefix is distinguished from a provider that failed to
// reuse an otherwise compatible cache.
//

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "alice/engine/inference_provider.h"

namespace alice::engine::inference
{

struct RequestShape
{
    std::uint64_t toolsHash = 0;
    std::uint64_t settingsHash = 0;
    std::vector<std::uint64_t> messageHashes;
    std::vector<std::string> messageRoles;
};

struct PrefixComparison
{
    // A previous request of the same session, provider and model was seen.
    bool previousAvailable = false;

    std::int64_t previousMessages = 0;
    std::int64_t currentMessages = 0;

    // Messages identical, in order, at the start of both requests.
    std::int64_t commonPrefixMessages = 0;

    bool toolsChanged = false;
    bool settingsChanged = false;

    // The previous request is an exact prefix of this one: ordinary append-only
    // extension, so every previously transmitted token is reusable.
    bool prefixPreserved = false;

    // The earliest changed boundary: "none", "tools", "settings",
    // "message <index> (<role>)" or "truncated".
    std::string firstDivergence;
};

std::uint64_t stableHash(const std::string& text, std::uint64_t seed = 1469598103934665603ULL);

RequestShape describeRequest(const std::vector<CanonicalMessage>& messages,
                             const std::vector<protocol::Value>& tools,
                             const SamplingParameters& sampling,
                             const std::string& model);

PrefixComparison comparePrefix(const RequestShape& previous, const RequestShape& current);

// The last request shape per session, provider and model, process-wide.
class PrefixContinuityTracker
{
public:
    static PrefixContinuityTracker& instance();

    PrefixComparison observe(const std::string& key, RequestShape shape);

private:
    std::mutex mutex_;
    std::map<std::string, RequestShape> last_;
};

}

#endif // ALICE_ENGINE_PREFIX_CONTINUITY_H
