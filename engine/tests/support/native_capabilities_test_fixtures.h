//
// Shared verification fixtures for the native capability test translation
// units (Mission 11 source decomposition). Extracted unchanged from the
// consolidated native capabilities verification file: the collecting emitter,
// the counter state machine, the diagnostic sink, the argument builder, the
// file-read helpers, the invocation-and-settle drivers and the isolated-root
// helpers. Every native capability check translation unit shares these
// definitions instead of duplicating them. The fixtures exercise the production
// interfaces; nothing is simulated with in-memory queues.
//
#ifndef ALICE_ENGINE_NATIVE_CAPABILITIES_TEST_FIXTURES_H
#define ALICE_ENGINE_NATIVE_CAPABILITIES_TEST_FIXTURES_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "alice/engine/diagnostic.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"

using namespace alice::engine;
using namespace alice::engine::protocol;
using namespace alice::engine::capabilities;
using namespace alice::engine::inference;

namespace
{

inline int& failures()
{
    static int counter = 0;
    return counter;
}
void require(bool condition, const std::string& description)
{
    if (condition)
    {
        std::cout << "  OK: " << description << '\n';
        return;
    }

    ++failures();
    std::cout << "  FAIL: " << description << '\n';
}

void onePass(StateMachineList& machines)
{
    machines.processOnce();
    std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

bool progressUntil(StateMachineList& machines, const std::function<bool()>& condition, std::size_t passLimit)
{
    for (std::size_t index = 0; index < passLimit; ++index)
    {
        if (condition())
            return true;

        onePass(machines);
    }

    return condition();
}

// An isolated storage root created by this test. Nothing outside it is touched.
std::string isolatedRoot()
{
    const std::string pattern =
        (std::filesystem::temp_directory_path() / "alice-native-capability-XXXXXX").string();

    std::string buffer = pattern;
    char* created = ::mkdtemp(&buffer[0]);

    return created == nullptr ? std::string() : std::string(created);
}

// Write one file directly into an isolated root. The search fixtures need
// byte-exact content, including NUL bytes that the text capabilities do not
// carry.
void writeFile(const std::string& path, const std::string& content)
{
    std::ofstream file(path, std::ios::binary);
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
}

// ---------------------------------------------------------------------------
// An emitter that collects what one invocation actually published.
// ---------------------------------------------------------------------------

struct StreamRecord
{
    std::string streamId;
    std::string topic;
    StreamPhase phase = StreamPhase::Unknown;
    Value content;
};

struct SettledRecord
{
    std::string correlationId;
    InvocationOutcome outcome;
};

// A local emitter fixture. It implements the same contract the serving session implements,
// so a capability cannot tell the difference, and it never blocks.
class CollectingEmitter final : public InvocationEmitter
{
public:
    void emit(std::string_view streamId, std::string_view topic, StreamPhase phase,
              const Value& content) override
    {
        StreamRecord record;
        record.streamId = std::string(streamId);
        record.topic = std::string(topic);
        record.phase = phase;
        record.content = content;

        streams_.push_back(record);
    }

    bool defer(std::string_view correlationId, const InvocationCancellation& cancellation) override
    {
        const std::string id(correlationId);

        if (id.empty() || claimed_.count(id) != 0 || claimed_.size() >= capacity_)
        {
            ++refusals_;
            return false;
        }

        claimed_[id] = cancellation;

        return true;
    }

    void settle(std::string_view correlationId, const InvocationOutcome& outcome) override
    {
        const std::string id(correlationId);

        const auto found = claimed_.find(id);

        if (found == claimed_.end())
        {
            ++unmatched_;
            return;
        }

        claimed_.erase(found);

        SettledRecord record;
        record.correlationId = id;
        record.outcome = outcome;

        settled_.push_back(record);
    }

    // Request cancellation of one claimed identity through the request it was invoked by.
    bool cancel(std::string_view correlationId)
    {
        const auto found = claimed_.find(std::string(correlationId));

        if (found == claimed_.end() || !found->second)
            return false;

        found->second();

        return true;
    }

    const std::vector<StreamRecord>& streams() const { return streams_; }
    const std::vector<SettledRecord>& settled() const { return settled_; }

    std::size_t unmatchedCount() const { return unmatched_; }
    std::size_t refusalCount() const { return refusals_; }

    std::size_t chunks(const std::string& streamId) const
    {
        std::size_t count = 0;

        for (const StreamRecord& record : streams_)
            if (record.streamId == streamId && record.phase == StreamPhase::Chunk)
                ++count;

        return count;
    }

    bool terminal(const std::string& streamId) const
    {
        for (const StreamRecord& record : streams_)
            if (record.streamId == streamId && isTerminalPhase(record.phase))
                return true;

        return false;
    }

    void setCapacity(std::size_t capacity) { capacity_ = capacity; }

private:
    std::vector<StreamRecord> streams_;
    std::vector<SettledRecord> settled_;
    std::unordered_map<std::string, InvocationCancellation> claimed_;
    std::size_t capacity_ = 256;
    std::size_t unmatched_ = 0;
    std::size_t refusals_ = 0;
};

// An unrelated state machine, used to observe that file work never obstructs it.
class Counter final : public StateMachine
{
public:
    explicit Counter(StateValue initial = system::INITIALIZING) : StateMachine(initial) {}

    std::string implementationName() const override { return "counter"; }

    std::size_t advances() const { return advances_; }

protected:
    void execute() override
    {
        ++advances_;
        state = system::FINISHED;
    }

private:
    std::size_t advances_ = 0;
};

// A diagnostic sink fixture.
class CollectingSink final : public DiagnosticSink
{
public:
    void publish(const std::string& framedRecord) override
    {
        ++count_;
        last_ = framedRecord;
    }

    std::size_t count() const { return count_; }
    const std::string& last() const { return last_; }

private:
    std::size_t count_ = 0;
    std::string last_;
};

Value argumentsWith(const std::vector<std::pair<std::string, Value>>& members)
{
    Value arguments = Value::object();

    for (const auto& member : members)
        arguments.setMember(member.first, member.second);

    return arguments;
}

// The complete content of one file, read plainly for verification.
std::string readFileText(const std::string& path)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");

    if (file == nullptr)
        return std::string();

    std::string text;
    char buffer[4096];
    std::size_t read = 0;

    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
        text.append(buffer, read);

    std::fclose(file);

    return text;
}
// Correlation identities allocated by this verifier, prefixed so they cannot collide.
inline std::atomic<std::uint64_t>& sequence()
{
    static std::atomic<std::uint64_t> value{ 0 };
    return value;
}

// How many settlements one correlation identity actually received, so an assertion about
// one execution never reads another execution's settlement.
std::size_t settledFor(const std::string& correlationId, const CollectingEmitter& emitter)
{
    std::size_t count = 0;

    for (const SettledRecord& record : emitter.settled())
        if (record.correlationId == correlationId)
            ++count;

    return count;
}

InvocationOutcome settledOutcomeFor(const std::string& correlationId, const CollectingEmitter& emitter)
{
        if (record.correlationId == correlationId)
            return record.outcome;

    return InvocationOutcome();
}
// Invoke one operation and drive the registered collection until it settles.
bool invokeAndSettle(StateMachineList& machines,
                     NativeFileManipulationCapability& capability,
                     CollectingEmitter& emitter,
                     const std::string& operation,
                     Value arguments,
                     std::string& correlationId,
                     InvocationOutcome& outcome,
                     ProtocolError& error,
                     std::size_t passLimit = 2000)
{
    InvocationRequest request;
    request.operation = operation;
    request.receiver = std::string();
    request.arguments = std::move(arguments);
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.emitter = &emitter;

    correlationId = request.correlationId;

    outcome = capability.invoke(request, error);

    // A refused invocation produced no execution to wait for.
    if (!outcome.deferred)
        return false;

    return progressUntil(machines, [&emitter, &correlationId] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == correlationId)
                return true;

        return false;
    }, passLimit);
}

// Invoke the authoritative native file-read capability and drive the registered
// collection until it settles.
bool invokeFileRead(StateMachineList& machines,
                    NativeFileReadCapability& capability,
                    CollectingEmitter& emitter,
                    Value arguments,
                    std::string& correlationId,
                    InvocationOutcome& outcome,
                    ProtocolError& error,
                    std::size_t passLimit = 2000)
{
    InvocationRequest request;
    request.operation = "file.read";
    request.receiver = std::string();
    request.arguments = std::move(arguments);
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.emitter = &emitter;

    correlationId = request.correlationId;

    outcome = capability.invoke(request, error);

    if (!outcome.deferred)
        return false;

    return progressUntil(machines, [&emitter, &correlationId] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == correlationId)
                return true;

        return false;
    }, passLimit);
}

}

#endif // ALICE_ENGINE_NATIVE_CAPABILITIES_TEST_FIXTURES_H