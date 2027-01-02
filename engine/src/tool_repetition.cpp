//
// Tool repetition intervention implementation.
//
// One bounded retrieval over the existing session database and one
// deterministic admission decision. The guard owns no history of its own: the
// repetition evidence is the authoritative committed records, and the refusal
// is committed truthfully through the workers' existing persistence path.
//

#include "alice/engine/tool_repetition.h"
#include "alice/engine/json.h"
#include "alice/engine/command_policy.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <sstream>

namespace alice::engine::workers
{

namespace
{

std::uint64_t currentMillis()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

// One numeric value in canonical form: an integral value prints as an integer,
// so 3 and 3.0 are the same identity; otherwise full-precision text.
std::string canonicalNumber(double value)
{
    constexpr double integralBound = 9.2e18;

    if (value >= -integralBound && value <= integralBound &&
        value == static_cast<double>(static_cast<std::int64_t>(value)))
        return std::to_string(static_cast<std::int64_t>(value));

    std::ostringstream out;
    out << std::setprecision(17) << value;
    return out.str();
}

// The canonical identity of one protocol value: compact JSON with object keys
// in lexicographic order. Incidental order and spacing never differ here.
std::string canonicalValue(const protocol::Value& value)
{
    switch (value.kind())
    {
        case protocol::Value::Kind::Null:
            return "null";

        case protocol::Value::Kind::Boolean:
        {
            bool boolean = false;
            value.asBoolean(boolean);
            return boolean ? "true" : "false";
        }

        case protocol::Value::Kind::Integer:
        {
            std::int64_t integer = 0;
            value.asInteger(integer);
            return std::to_string(integer);
        }

        case protocol::Value::Kind::Double:
        {
            double number = 0.0;
            value.asNumber(number);
            return canonicalNumber(number);
        }

        case protocol::Value::Kind::String:
        {
            std::string text;
            value.asString(text);
            return "\"" + escapeJsonString(text) + "\"";
        }

        case protocol::Value::Kind::Array:
        {
            std::ostringstream out;
            out << '[';

            const std::vector<protocol::Value>& elements = value.elements();

            for (std::size_t index = 0; index < elements.size(); ++index)
            {
                if (index != 0)
                    out << ',';

                out << canonicalValue(elements[index]);
            }

            out << ']';
            return out.str();
        }

        case protocol::Value::Kind::Object:
        {
            std::vector<std::string> keys = value.keys();
            std::sort(keys.begin(), keys.end());

            std::ostringstream out;
            out << '{';

            for (std::size_t index = 0; index < keys.size(); ++index)
            {
                if (index != 0)
                    out << ',';

                const protocol::Value* member = value.member(keys[index]);

                out << '"' << escapeJsonString(keys[index]) << "\":"
                    << (member != nullptr ? canonicalValue(*member) : std::string("null"));
            }

            out << '}';
            return out.str();
        }

        default:
            return "null";
    }
}

// The canonical identity of one committed JSON text, through the existing JSON
// boundary. Unparseable text stays absence and is never repaired.
std::string canonicalNode(const json::Node& node, std::string& message)
{
    switch (node.type())
    {
        case json::Type::Null:
            return "null";

        case json::Type::Boolean:
        {
            bool boolean = false;

            if (!node.asBoolean(boolean, message))
                return "null";

            return boolean ? "true" : "false";
        }

        case json::Type::Number:
        {
            double number = 0.0;

            if (!node.asNumber(number, message))
                return "null";

            return canonicalNumber(number);
        }

        case json::Type::String:
        {
            std::string text;

            if (!node.asString(text, message))
                return "\"\"";

            return "\"" + escapeJsonString(text) + "\"";
        }

        case json::Type::Array:
        {
            std::ostringstream out;
            out << '[';

            for (std::size_t index = 0; index < node.size(); ++index)
            {
                if (index != 0)
                    out << ',';

                const json::Node* element = node.element(index);

                out << (element != nullptr ? canonicalNode(*element, message) : std::string("null"));
            }

            out << ']';
            return out.str();
        }

        case json::Type::Object:
        {
            std::vector<std::string> keys = node.keys();
            std::sort(keys.begin(), keys.end());

            std::ostringstream out;
            out << '{';

            for (std::size_t index = 0; index < keys.size(); ++index)
            {
                if (index != 0)
                    out << ',';

                const json::Node* member = node.member(keys[index]);

                out << '"' << escapeJsonString(keys[index]) << "\":"
                    << (member != nullptr ? canonicalNode(*member, message) : std::string("null"));
            }

            out << '}';
            return out.str();
        }

        default:
            return "";
    }
}
// The canonical identity of the file path one committed argument object
// targets: its "path" member, lexically normalized, so incidental path
// spelling never creates a false difference. Empty when the object names no
// path or the path is not a string.
std::string canonicalPathFromNode(const json::Node& node)
{
    if (node.type() != json::Type::Object)
        return std::string();

    const json::Node* path = node.member("path");

    if (path == nullptr || !path->isString())
        return std::string();

    std::string text;
    std::string message;

    if (!path->asString(text, message))
        return std::string();

    return std::filesystem::path(text).lexically_normal().string();
}

// The inclusive line range one committed argument object requests: the lowest
// requested start line and the highest requested end line. A read that names no
// end line reads to the end of the file and is reported as unbounded (the end
// is negative), so it never contributes a bounded span.
bool requestedRangeFromNode(const json::Node& node, std::int64_t& startLine, std::int64_t& endLine)
{
    if (node.type() != json::Type::Object)
        return false;

    startLine = 1;
    endLine = -1;

    const json::Node* start = node.member("start_line");

    if (start != nullptr && start->isNumber())
    {
        double number = 0.0;
        std::string message;

        if (start->asNumber(number, message) && number >= 1.0)
            startLine = static_cast<std::int64_t>(number);
    }

    const json::Node* end = node.member("end_line");

    if (end != nullptr && end->isNumber())
    {
        double number = 0.0;
        std::string message;

        if (end->asNumber(number, message) && number >= 1.0)
            endLine = static_cast<std::int64_t>(number);
    }

    return true;
}

// The source acquisition one committed invocation establishes, whichever tool
// performed it: a native file read carries its own path and range arguments; a
// managed Bash command that is an unambiguous single-source read establishes the
// acquisition its own command names, recognized through the one authoritative
// command classifier. The canonical source identity and the actually requested
// range are the same quantities either way, so the fragmented-source-read detection
// recognises the activity regardless of the tool used to perform it. Absence stays
// absence: an invocation that establishes no source acquisition reports none.
bool sourceAcquisitionOf(const std::string& operation, const std::string& argumentsJson,
                         std::string& path, std::int64_t& startLine, std::int64_t& endLine)
{
    json::Document document;
    std::string message;

    if (!json::Document::parse(argumentsJson, document, message))
        return false;

    if (operation == "file.read")
    {
        path = canonicalPathFromNode(document.root());

        if (path.empty())
            return false;

        return requestedRangeFromNode(document.root(), startLine, endLine);
    }

    if (operation.rfind("bash.", 0) == 0)
    {
        if (document.root().type() != json::Type::Object)
            return false;

        const json::Node* command = document.root().member("command");

        if (command == nullptr || !command->isString())
            return false;

        std::string text;

        if (!command->asString(text, message))
            return false;

        const policy::SourceAcquisition acquisition = policy::recognizeSourceAcquisition(text);

        if (!acquisition.established || acquisition.path.empty())
            return false;

        path = std::filesystem::path(acquisition.path).lexically_normal().string();
        startLine = acquisition.startLine;
        endLine = acquisition.endLine;

        return true;
    }

    return false;
}

// Whether one argument key is an incidental retrieval or presentation
// parameter. These parameters do not identify the acquisition being performed:
// "limit" bounds the number of returned results, "after_line" resumes a
// previous result, "offset" positions a window and "context_lines" widths the
// presentation of matched text. Their actual semantic effect appears in the
// committed result: a variation that genuinely retrieves previously unseen
// information changes the committed result, and the admission decision's
// result-equivalence check accounts for it. Incidental parameters are therefore
// excluded from the meaningful argument identity — never discarded from the
// acquisition itself, and never able to conceal a genuinely changed result.
bool isIncidentalArgument(const std::string& key)
{
    return key == "limit" || key == "after_line" ||
           key == "offset" || key == "context_lines";
}

// The canonical identity of one protocol value, excluding incidental retrieval
// and presentation parameters from every object level. Incidental order and
// spacing never differ here; meaningful members are canonicalized exactly as
// the full identity canonicalizes them.
std::string canonicalValueExcludingIncidental(const protocol::Value& value)
{
    switch (value.kind())
    {
        case protocol::Value::Kind::Null:
            return "null";

        case protocol::Value::Kind::Boolean:
        {
            bool boolean = false;
            value.asBoolean(boolean);
            return boolean ? "true" : "false";
        }

        case protocol::Value::Kind::Integer:
        {
            std::int64_t integer = 0;
            value.asInteger(integer);
            return std::to_string(integer);
        }

        case protocol::Value::Kind::Double:
        {
            double number = 0.0;
            value.asNumber(number);
            return canonicalNumber(number);
        }

        case protocol::Value::Kind::String:
        {
            std::string text;
            value.asString(text);
            return "\"" + escapeJsonString(text) + "\"";
        }

        case protocol::Value::Kind::Array:
        {
            std::ostringstream out;
            out << '[';

            const std::vector<protocol::Value>& elements = value.elements();

            for (std::size_t index = 0; index < elements.size(); ++index)
            {
                if (index != 0)
                    out << ',';

                out << canonicalValueExcludingIncidental(elements[index]);
            }

            out << ']';
            return out.str();
        }

        case protocol::Value::Kind::Object:
        {
            std::vector<std::string> keys = value.keys();
            std::sort(keys.begin(), keys.end());

            std::ostringstream out;
            out << '{';

            bool first = true;

            for (const std::string& key : keys)
            {
                if (isIncidentalArgument(key))
                    continue;

                const protocol::Value* member = value.member(key);

                if (!first)
                    out << ',';

                first = false;

                out << '"' << escapeJsonString(key) << "\":"
                    << (member != nullptr ? canonicalValueExcludingIncidental(*member)
                                          : std::string("null"));
            }

            out << '}';
            return out.str();
        }

        default:
            return "null";
    }
}

// The canonical identity of one committed JSON node, excluding incidental
// retrieval and presentation parameters from every object level. Unparseable
// text stays absence and is never repaired.
std::string canonicalNodeExcludingIncidental(const json::Node& node, std::string& message)
{
    switch (node.type())
    {
        case json::Type::Null:
            return "null";

        case json::Type::Boolean:
        {
            bool boolean = false;
            if (!node.asBoolean(boolean, message))
                return "null";
            return boolean ? "true" : "false";
        }

        case json::Type::Number:
        {
            double number = 0.0;
            std::string numberMessage;
            if (!node.asNumber(number, numberMessage))
                return "null";
            return canonicalNumber(number);
        }

        case json::Type::String:
        {
            std::string text;
            std::string textMessage;
            if (!node.asString(text, textMessage))
                return "\"\"";
            return "\"" + escapeJsonString(text) + "\"";
        }

        case json::Type::Array:
        {
            std::ostringstream out;
            out << '[';

            for (std::size_t index = 0; index < node.size(); ++index)
            {
                if (index != 0)
                    out << ',';

                const json::Node* element = node.element(index);
                out << canonicalNodeExcludingIncidental(*element, message);
            }

            out << ']';
            return out.str();
        }

        case json::Type::Object:
        {
            std::vector<std::string> keys = node.keys();
            std::sort(keys.begin(), keys.end());

            std::ostringstream out;
            out << '{';

            bool first = true;

            for (const std::string& key : keys)
            {
                if (isIncidentalArgument(key))
                    continue;

                const json::Node* member = node.member(key);

                if (!first)
                    out << ',';

                first = false;

                out << '"' << escapeJsonString(key) << "\":"
                    << (member != nullptr ? canonicalNodeExcludingIncidental(*member, message)
                                          : std::string("null"));
            }

            out << '}';
            return out.str();
        }

        default:
            return "";
    }
}
}

ToolRepetitionGuard::ToolRepetitionGuard(commander::MissionCommanderRegistry* commanders)
    : commanders_(commanders)
{
}

commander::MissionCommanderRegistry* ToolRepetitionGuard::commanders() const
{
    return commanders_;
}

std::int64_t ToolRepetitionGuard::lookback(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(lookbackMutex_);

    const auto found = lookbackBySession_.find(sessionId);

    return found != lookbackBySession_.end() ? found->second.value
                                             : session::defaultRepetitionLookback;
}

bool ToolRepetitionGuard::lookbackPersisted(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(lookbackMutex_);

    const auto found = lookbackBySession_.find(sessionId);

    return found != lookbackBySession_.end() && found->second.persisted;
}

void ToolRepetitionGuard::rememberLookback(const std::string& sessionId, std::int64_t value, bool persisted)
{
    std::lock_guard<std::mutex> lock(lookbackMutex_);

    LookbackSetting& setting = lookbackBySession_[sessionId];
    setting.value = value < session::minimumRepetitionLookback
                        ? session::minimumRepetitionLookback : value;
    setting.persisted = persisted;
}

bool ToolRepetitionGuard::holdsLookback(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(lookbackMutex_);

    return lookbackBySession_.find(sessionId) != lookbackBySession_.end();
}

session::Submitted<session::RecentExecutionsOutcome> ToolRepetitionGuard::observe(
    session::SessionStore& store, const std::string& sessionId, const std::string& owner)
{
    return store.fetchRepetitionWindow(sessionId, owner);
}

std::string ToolRepetitionGuard::canonicalArguments(const protocol::Value& arguments)
{
    return canonicalValue(arguments);
}

std::string ToolRepetitionGuard::canonicalArgumentsJson(const std::string& committedJson)
{
    json::Document document;
    std::string message;

    if (!json::Document::parse(committedJson, document, message) ||
        document.root().type() == json::Type::Invalid)
        return std::string();

    return canonicalNode(document.root(), message);
}

std::string ToolRepetitionGuard::canonicalMeaningfulArguments(const protocol::Value& arguments)
{
    return canonicalValueExcludingIncidental(arguments);
}

std::string ToolRepetitionGuard::canonicalMeaningfulArgumentsJson(const std::string& committedJson)
{
    json::Document document;
    std::string message;

    if (!json::Document::parse(committedJson, document, message) ||
        document.root().type() == json::Type::Invalid)
        return std::string();

    return canonicalNodeExcludingIncidental(document.root(), message);
}

RepetitionDecision ToolRepetitionGuard::decide(const std::string& operation,
                                              const protocol::Value& arguments,
                                              const std::vector<session::RecentExecution>& recent)
{
    RepetitionDecision decision;

    // The proposal's meaningful acquisition identity: incidental retrieval and
    // presentation parameters are excluded, because their actual semantic effect
    // appears in the committed result and the equivalence check below accounts
    // for it. A retrieval-parameter variation that genuinely acquired previously
    // unseen information changes the committed result and is never intercepted.
    const std::string proposed = canonicalMeaningfulArguments(arguments);

    // Within the retrieved window the three most recent executions whose
    // effective operation and meaningful argument identity match the proposal
    // are selected, newest first. They need not be consecutive: unrelated
    // executions between matches do not break the matching sequence, and a
    // drifted incidental parameter does not exclude a match.
    std::vector<const session::RecentExecution*> matching;

    for (std::size_t index = recent.size();
         index > 0 && matching.size() < static_cast<std::size_t>(repetitionThreshold);)
    {
        --index;

        const session::RecentExecution& execution = recent[index];

        if (execution.operation == operation &&
            canonicalMeaningfulArgumentsJson(execution.arguments) == proposed)
            matching.push_back(&execution);
    }

    // Fewer than three matching executions within the window never intercept.
    if (matching.size() != static_cast<std::size_t>(repetitionThreshold))
        return decision;

    // The three correlated results must be equivalent, excluding incidental
    // execution metadata: the truthful status and the result content only. A
    // genuinely changed result among them prevents interception — that is how
    // legitimate pagination, expanding retrieval, source modification and
    // genuinely different searches acquire their new information without ever
    // being intercepted, while a repeated acquisition that produced the same
    // committed result is intercepted even when its incidental parameters
    // drifted between the executions.
    const session::RecentExecution& first = *matching.front();

    for (std::size_t index = 1; index < matching.size(); ++index)
    {
        if (matching[index]->status != first.status ||
            matching[index]->content != first.content)
            return decision;
    }

    decision.intercepted = true;
    decision.repetitionCount = repetitionThreshold;

    // The three matching executions are referenced oldest first.
    for (auto it = matching.rbegin(); it != matching.rend(); ++it)
    {
        decision.precedingInvocationIds.push_back((*it)->invocationId);
        decision.precedingSeqs.push_back((*it)->seq);
    }

    decision.reason = "the same tool call was performed three times within the "
                      "repetition lookback window and the output has not changed";

    return decision;
}
void ToolRepetitionGuard::setReadFragmentationPolicy(ReadFragmentationPolicy policy)
{
    std::lock_guard<std::mutex> lock(fragmentationMutex_);
    fragmentationPolicy_ = policy;
}

ReadFragmentationPolicy ToolRepetitionGuard::readFragmentationPolicy() const
{
    std::lock_guard<std::mutex> lock(fragmentationMutex_);
    return fragmentationPolicy_;
}

std::string ToolRepetitionGuard::canonicalReadPath(const protocol::Value& arguments)
{
    if (arguments.kind() != protocol::Value::Kind::Object)
        return std::string();

    const protocol::Value* path = arguments.member("path");

    if (path == nullptr || path->kind() != protocol::Value::Kind::String)
        return std::string();

    std::string text;
    path->asString(text);

    return std::filesystem::path(text).lexically_normal().string();
}

std::string ToolRepetitionGuard::canonicalReadPathJson(const std::string& committedJson)
{
    json::Document document;
    std::string message;

    if (!json::Document::parse(committedJson, document, message) ||
        document.root().type() == json::Type::Invalid)
        return std::string();

    return canonicalPathFromNode(document.root());
}

ReadFragmentationDecision ToolRepetitionGuard::decideReadFragmentation(
    const std::string& operation, const protocol::Value& arguments,
    const std::vector<session::RecentExecution>& recent, const ReadFragmentationPolicy& policy)
{
    ReadFragmentationDecision decision;

    // A disabled policy suppresses detection entirely.
    if (!policy.enabled)
        return decision;

    // The acquisition is recognized whichever tool performed it: a native file read,
    // or a managed Bash command that is an unambiguous single-source read. A proposal
    // that establishes no source acquisition never triggers detection.
    std::string proposedPath;
    std::int64_t proposalStart = 1;
    std::int64_t proposalEnd = -1;

    if (!sourceAcquisitionOf(operation, arguments.serialize(), proposedPath,
                            proposalStart, proposalEnd))
        return decision;

    if (proposedPath.empty())
        return decision;

    // The proposal's own requested range. An acquisition that requests no end line
    // reaches the end of the file and makes the combined span unbounded, so it never
    // triggers; absence stays absence and is never invented.
    if (proposalEnd < 1)
        return decision;

    // The run is the proposal plus the preceding consecutive source acquisitions
    // against the same canonical file, examined newest first within the retrieved
    // window. The tool that performed an acquisition does not matter: a native
    // file.read and a recognized Bash source read participate in the same detection.
    // An execution that establishes no source acquisition, a different file, or an
    // unbounded range interrupts the run: consecutive means no interruption.
    std::int64_t lowestStart = proposalStart;
    std::int64_t highestEnd = proposalEnd;

    std::vector<const session::RecentExecution*> run;

    for (std::size_t index = recent.size(); index > 0; --index)
    {
        const session::RecentExecution& execution = recent[index - 1];

        std::string executionPath;
        std::int64_t start = 1;
        std::int64_t end = -1;

        if (!sourceAcquisitionOf(execution.operation, execution.arguments,
                                executionPath, start, end))
            break;

        if (executionPath != proposedPath)
            break;

        if (end < 1)
            break;

        run.push_back(&execution);
        lowestStart = std::min(lowestStart, start);
        highestEnd = std::max(highestEnd, end);
    }

    // The run is the proposal plus the consecutive preceding executions. It
    // triggers when it holds at least the configured call count and its combined
    // inclusive line span — from the lowest requested start line to the highest
    // requested end line — is at or below the configured maximum. Different
    // arguments do not exempt a call: only the canonical file and the combined
    // span decide.
    const std::int64_t totalCalls = static_cast<std::int64_t>(run.size()) + 1;

    if (totalCalls < policy.minimumCalls)
        return decision;

    const std::int64_t span = highestEnd - lowestStart + 1;

    if (span > policy.maximumLineSpan)
        return decision;

    decision.detected = true;
    decision.callCount = totalCalls;
    decision.lineSpan = span;
    decision.path = proposedPath;

    // The preceding matching executions are referenced oldest first. The
    // proposal itself is not a preceding execution and is not referenced.
    for (auto it = run.rbegin(); it != run.rend(); ++it)
    {
        decision.precedingInvocationIds.push_back((*it)->invocationId);
        decision.precedingSeqs.push_back((*it)->seq);
    }

    decision.reason = "consecutive source acquisitions against the same file span"
                      " only a few lines; acquire a coherent source region in one"
                      " invocation rather than repeatedly reading small ranges";

    return decision;
}

void ToolRepetitionGuard::publishReadFragmentation(const std::string& sessionId,
                                                   const std::string& invocationRecordId,
                                                   const std::string& operation,
                                                   const ReadFragmentationDecision& decision) const
{
    protocol::Value occurrence = protocol::Value::object();

    occurrence.setMember("sessionId", protocol::Value::text(sessionId));
    occurrence.setMember("invocationId", protocol::Value::text(invocationRecordId));
    occurrence.setMember("operation", protocol::Value::text(operation));

    std::string capability = operation;
    const std::size_t separator = operation.find('.');

    if (separator != std::string::npos)
        capability = operation.substr(0, separator);

    occurrence.setMember("capability", protocol::Value::text(capability));
    occurrence.setMember("readFragmentation", protocol::Value::boolean(true));
    occurrence.setMember("path", protocol::Value::text(decision.path));
    occurrence.setMember("callCount", protocol::Value::integer(decision.callCount));
    occurrence.setMember("lineSpan", protocol::Value::integer(decision.lineSpan));

    protocol::Value invocationIds = protocol::Value::array(std::vector<protocol::Value>());

    for (const std::string& invocationId : decision.precedingInvocationIds)
        invocationIds.push(protocol::Value::text(invocationId));

    occurrence.setMember("precedingInvocationIds", std::move(invocationIds));

    protocol::Value seqs = protocol::Value::array(std::vector<protocol::Value>());

    for (std::int64_t seq : decision.precedingSeqs)
        seqs.push(protocol::Value::integer(seq));

    occurrence.setMember("precedingSeqs", std::move(seqs));
    occurrence.setMember("reason", protocol::Value::text(decision.reason));
    occurrence.setMember("occurredAtMs",
                         protocol::Value::integer(static_cast<std::int64_t>(currentMillis())));

    // Absence stays absence: with no registry or no commander for this session
    // the occurrence is not published anywhere. The detection itself proceeds
    // regardless and never gates on the commander's availability.
    if (commanders_ == nullptr)
        return;

    std::shared_ptr<commander::MissionCommander> commander = commanders_->tryAcquire(sessionId);

    if (commander == nullptr)
        return;

    commander->observeReadFragmentation(occurrence);
}

commander::InterventionLevel ToolRepetitionGuard::publishIntervention(const std::string& sessionId,
                                              const std::string& invocationRecordId,
                                              const std::string& operation,
                                              const RepetitionDecision& decision) const
{
    protocol::Value occurrence = protocol::Value::object();

    occurrence.setMember("sessionId", protocol::Value::text(sessionId));
    occurrence.setMember("invocationId", protocol::Value::text(invocationRecordId));
    occurrence.setMember("operation", protocol::Value::text(operation));

    // The capability namespace the operation address belongs to.
    std::string capability = operation;
    const std::size_t separator = operation.find('.');

    if (separator != std::string::npos)
        capability = operation.substr(0, separator);

    occurrence.setMember("capability", protocol::Value::text(capability));
    occurrence.setMember("repetitionCount", protocol::Value::integer(decision.repetitionCount));

    protocol::Value invocationIds = protocol::Value::array(std::vector<protocol::Value>());

    for (const std::string& invocationId : decision.precedingInvocationIds)
        invocationIds.push(protocol::Value::text(invocationId));

    occurrence.setMember("precedingInvocationIds", std::move(invocationIds));

    protocol::Value seqs = protocol::Value::array(std::vector<protocol::Value>());

    for (std::int64_t seq : decision.precedingSeqs)
        seqs.push(protocol::Value::integer(seq));

    occurrence.setMember("precedingSeqs", std::move(seqs));
    occurrence.setMember("reason", protocol::Value::text(decision.reason));
    occurrence.setMember("occurredAtMs",
                         protocol::Value::integer(static_cast<std::int64_t>(currentMillis())));

    // Absence stays absence: with no registry or no commander for this session
    // the occurrence is not published anywhere, and the intervention itself
    // still proceeds.
    if (commanders_ == nullptr)
        return commander::InterventionLevel::None;

    std::shared_ptr<commander::MissionCommander> commander = commanders_->tryAcquire(sessionId);

    if (commander == nullptr)
        return commander::InterventionLevel::None;

    return commander->observeRepetitionIntervention(occurrence);
}

}