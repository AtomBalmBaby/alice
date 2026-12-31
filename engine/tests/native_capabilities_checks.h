//
// Shared fixture infrastructure and check declarations for the focused native
// capability verification (Assignment 8 and its follow-on missions).
//
// This header holds the reusable fixtures every native-capability check
// translation unit needs, so a harness is written once and shared rather than
// duplicated into each oversized test file. It contains the requirement
// accounting, the isolated storage-root helpers, the local emitter fixture,
// the diagnostic sink fixture, the unrelated-state-machine fixture, the
// invocation helpers and the byte helpers for the session-integration check.
//
// No production network service, provider configuration, credential or live
// inference is involved. Every filesystem fixture lives in an isolated
// storage root created by the test itself.
//
#ifndef ALICE_ENGINE_NATIVE_CAPABILITY_CHECKS_H
#define ALICE_ENGINE_NATIVE_CAPABILITY_CHECKS_H

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "alice/engine/diagnostic.h"
#include "alice/engine/command_policy.h"
#include "alice/engine/model_tool_adapter.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/protocol_session.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/tcp_transport.h"
#include "alice/engine/transport.h"

using namespace alice::engine;
using namespace alice::engine::protocol;
using namespace alice::engine::transport;
using namespace alice::engine::capabilities;
using namespace alice::engine::inference;

namespace nativeCapabilityChecks
{

// One requirement counter shared across every native-capability check
// translation unit, so the pass/fail accounting reported by main is identical
// to the single-file form. An inline variable is one object across translation
// units.
inline int failures = 0;

inline void require(bool condition, const std::string& description)
{
    if (condition)
    {
        std::cout << "  OK: " << description << '\n';
        return;
    }

    ++failures;
    std::cout << "  FAIL: " << description << '\n';
}

inline void onePass(StateMachineList& machines)
{
    machines.processOnce();
    std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

inline bool progressUntil(StateMachineList& machines, const std::function<bool()>& condition, std::size_t passLimit)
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
inline std::string isolatedRoot()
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
inline void writeFile(const std::string& path, const std::string& content)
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

inline Value argumentsWith(const std::vector<std::pair<std::string, Value>>& members)
{
    Value arguments = Value::object();

    for (const auto& member : members)
        arguments.setMember(member.first, member.second);

    return arguments;
}

// The complete content of one file, read plainly for verification.
inline std::string readFileText(const std::string& path)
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
inline std::atomic<std::uint64_t> sequence{ 0 };

// How many settlements one correlation identity actually received, so an assertion about
// one execution never reads another execution's settlement.
inline std::size_t settledFor(const std::string& correlationId, const CollectingEmitter& emitter)
{
    std::size_t count = 0;

    for (const SettledRecord& record : emitter.settled())
        if (record.correlationId == correlationId)
            ++count;

    return count;
}

inline InvocationOutcome settledOutcomeFor(const std::string& correlationId, const CollectingEmitter& emitter)
{
    for (const SettledRecord& record : emitter.settled())
        if (record.correlationId == correlationId)
            return record.outcome;

    return InvocationOutcome();
}
// Invoke one operation and drive the registered collection until it settles.
inline bool invokeAndSettle(StateMachineList& machines,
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
inline bool invokeFileRead(StateMachineList& machines,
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
// Invoke the native file-search capability and drive the registered
// collection until it settles.
inline bool invokeFileSearch(StateMachineList& machines,
                      NativeFileSearchCapability& capability,
                      CollectingEmitter& emitter,
                      Value arguments,
                      std::string& correlationId,
                      InvocationOutcome& outcome,
                      ProtocolError& error,
                      std::size_t passLimit = 2000)
{
    InvocationRequest request;
    request.operation = "file.search";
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
// ---------------------------------------------------------------------------
// Byte helpers for the session integration check
// ---------------------------------------------------------------------------

inline bool writeFrame(int descriptor, const std::string& payload)
{
    FrameEncoder encoder;
    std::string frame;
    ProtocolError error;

    if (!encoder.encode(payload, frame, error))
        return false;

    std::size_t written = 0;

    while (written < frame.size())
    {
        const ssize_t sent = ::send(descriptor, frame.data() + written, frame.size() - written, 0);
        if (sent <= 0)
            return false;

        written += static_cast<std::size_t>(sent);
    }

    return true;
}

inline int openLoopbackPeer(const Endpoint& endpoint)
{
    int descriptor = ::socket(AF_INET, SOCK_STREAM, 0);

    if (descriptor < 0)
        return -1;

    struct sockaddr_in address
    {
    };

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<std::uint16_t>(endpoint.port));

    if (::connect(descriptor, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) != 0)
    {
        ::close(descriptor);
        return -1;
    }

    return descriptor;
}

// A peer that reads frames, draining buffered frames before polling so coalesced answers
// are never silently discarded.
class FramePeer
{
public:
    explicit FramePeer(int descriptor) : descriptor_(descriptor) {}

    bool next(StateMachineList& machines, Message& output, std::size_t passLimit = 2000)
    {
        for (std::size_t attempt = 0; attempt < passLimit; ++attempt)
        {
            Frame buffered;
            ProtocolError bufferedError;

            const FrameDecodeStatus bufferedStatus = decoder_.takeFrame(buffered, bufferedError);

            if (bufferedStatus == FrameDecodeStatus::Complete)
            {
                const auto decoded = decodeMessage(buffered.payload, output, bufferedError);

                if (decoded)
                    return true;

                // A frame that arrived but could not be read is reported rather than
                // silently discarded, so an unusable answer names its own cause.
                ++unreadableCount_;

                std::cout << "    unreadable frame: " << bufferedError.describe()
                          << " payload=" << buffered.payload << '\n';
            }

            if (bufferedStatus == FrameDecodeStatus::Rejected || decoder_.framingLost())
                return false;

            struct pollfd watch
            {
            };

            watch.fd = descriptor_;
            watch.events = POLLIN;

            if (::poll(&watch, 1, 20) > 0)
            {
                std::vector<char> received;
                received.resize(8192);

                const ssize_t count = ::recv(descriptor_, received.data(), received.size(), 0);

                if (count <= 0)
                    return false;

                decoder_.feed(received.data(), static_cast<std::size_t>(count));
            }

            onePass(machines);
        }
        return false;
    }

    // Answers already observed. Responses need not arrive in request order, so an answer
    // observed while waiting for another request is retained and correlated later rather
    // than discarded. Bounded, so nothing accumulates without bound.
    void remember(const Message& message) { answered_.push_back(message); while (answered_.size() > 64) answered_.erase(answered_.begin()); }

    const std::vector<Message>& answered() const { return answered_; }

private:
    int descriptor_;
    FrameDecoder decoder_{ 1u * 1024u * 1024u };
    std::size_t unreadableCount_ = 0;
    std::vector<Message> answered_;
};

// A compact rendering of what was observed, for reporting rather than interpretation.
inline std::string joined(const std::vector<std::string>& observed)
{
    std::string result;

    for (const std::string& entry : observed)
    {
        if (!result.empty())
            result += ", ";

        result += entry;
    }

    return result;
}
// The correlated terminal answer for one request, read by identity rather than by arrival
// order. Other messages on the connection — an announcement, a registration or a stream
// increment — are not the answer to this request, and nothing is invented about them.
inline bool nextResultFor(StateMachineList& machines, FramePeer& peer, const std::string& correlationId, Message& output)
{
    // An answer observed while waiting for another request is retained, because responses
    // need not arrive in request order.
    for (const Message& retained : peer.answered())
        if (retained.id == correlationId)
        {
            output = retained;
            return true;
        }

    // What was actually observed, so a failure names what arrived instead of collapsing
    // into one message. Nothing is inferred about anything that did not arrive.
    std::vector<std::string> observed;

    for (std::size_t attempt = 0; attempt < 6; ++attempt)
    {
        Message candidate;

        if (!peer.next(machines, candidate))
        {
            std::cout << "    observed: " << (observed.empty() ? "nothing" : joined(observed)) << '\n';
            return false;
        }

        if (candidate.kind == MessageKind::Result)
        {
            peer.remember(candidate);

            if (candidate.id == correlationId)
            {
                output = std::move(candidate);
                return true;
            }
        }

        observed.push_back(describeKind(candidate.kind) + " id=" + candidate.id
                          + (candidate.hasError ? " error=" + candidate.error.code() : std::string()));
    }

    std::cout << "    observed: " << (observed.empty() ? "nothing" : joined(observed)) << '\n';

    return false;
}

inline std::shared_ptr<ProtocolSession> acquireSession(const std::shared_ptr<ConnectionDirectory>& directory,
                                                        ConnectionId id)
{
    const std::shared_ptr<TcpConnection> acquired = directory->tryAcquire(id);

    if (!acquired)
        return std::shared_ptr<ProtocolSession>();

    return std::dynamic_pointer_cast<ProtocolSession>(acquired);
}

inline std::shared_ptr<ProtocolSession> firstReadySession(const std::shared_ptr<ConnectionDirectory>& directory)
{
    for (const ConnectionStatus& status : directory->statuses())
    {
        const std::shared_ptr<ProtocolSession> acquired = acquireSession(directory, status.id);

        if (acquired && acquired->isReady())
            return acquired;
    }

    return std::shared_ptr<ProtocolSession>();
}

} // namespace nativeCapabilityChecks

#endif // ALICE_ENGINE_NATIVE_CAPABILITY_CHECKS_H
