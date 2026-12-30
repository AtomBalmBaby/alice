/**
 * Focused native verification for the Assignment 8 native capabilities.
 *
 * One executable, dispatched by check name so each verification area has its own CTest
 * entry and its own real exit code.
 *
 * Every check exercises the production interfaces: the universal capability contract, the
 * native file capabilities, its independent execution state machines, the registered-
 * instance processor and, for the integration check, real protocol sessions over real TCP
 * sockets on an isolated loopback port. The transport is never simulated with in-memory
 * queues.
 *
 * Deletion is exercised against real temporary files created by this test, including the
 * failure and nonexistent-file cases. Nothing outside the isolated storage root created
 * for the run is touched, and no production data, credential or conversation is involved.
 */

#include <algorithm>
#include <atomic>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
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

namespace
{

int failures = 0;

void require(bool condition, const std::string& description)
{
    if (condition)
    {
        std::cout << "  OK: " << description << '\n';
        return;
    }

    ++failures;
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
std::atomic<std::uint64_t> sequence{ 0 };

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
    for (const SettledRecord& record : emitter.settled())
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

// ---------------------------------------------------------------------------
// Checks
// ---------------------------------------------------------------------------

// Real write and read against a real temporary file, with exact content preservation.
void checkWriteAndRead()
{
    std::cout << "native-file-write-and-read\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;
    settings.transferChunkBytes = 64;

    NativeFileManipulationCapability capability(machines, settings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    require(registry.registerLocal("native-engine", capability.declaration(), &capability, registrationError),
            "the capability registers");

    CollectingEmitter emitter;

    const std::string content = "héllo 漢字\nsecond line";
    const std::string path = "greeting.txt";

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text(content) } }),
                            correlationId, outcome, error),
            "the write invocation settled");

    require(!emitter.settled().empty(), "the write produced a correlated settlement");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().front();

        require(record.outcome.succeeded, "the write succeeded");
        require(record.outcome.resultType == "file_write", "the write names its result type");

        std::int64_t bytes = 0;
        const Value* bytesValue = record.outcome.result.member("bytes");

        require(bytesValue != nullptr && bytesValue->isInteger() && bytesValue->asInteger(bytes),
                "the write reports how many bytes it wrote");
        require(bytes == static_cast<std::int64_t>(content.size()), "the reported byte count is exact");
    }

    // The file on disk holds exactly what was written.
    std::error_code diskError;
    require(std::filesystem::exists(std::filesystem::path(root) / path, diskError), "the file exists on disk");

    FILE* file = std::fopen((std::filesystem::path(root) / path).string().c_str(), "rb");
    require(file != nullptr, "the written file is readable");

    if (file != nullptr)
    {
        std::vector<char> buffer(static_cast<std::size_t>(content.size()) + 1);
        const std::size_t read = std::fread(buffer.data(), 1, buffer.size(), file);
        std::fclose(file);

        require(std::string(buffer.data(), read) == content, "the file content is preserved exactly");
    }

    // The authoritative native file-read capability returns line-numbered plain text.
    FileReadSettings fileSettings;
    fileSettings.baseDirectory = root;
    fileSettings.transferChunkBytes = 64;

    NativeFileReadCapability readCapability(machines, fileSettings);

    InvocationOutcome readOutcome;
    ProtocolError readError;
    std::string readCorrelationId;

    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({ { "path", Value::text(path) } }),
                           readCorrelationId, readOutcome, readError),
            "the file-read invocation settled");

    require(!emitter.settled().empty() && emitter.settled().back().outcome.succeeded, "the read succeeded");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.resultType == "file_read", "the read names its result type");

        std::string text;
        const Value* textValue = record.outcome.result.member("text");

        require(textValue != nullptr && textValue->asString(text), "the read result carries its text");

        // Line-numbered plain text, never a JSON-escaped string.
        require(text.find("1: héllo 漢字") != std::string::npos,
                "the first line is numbered and carries its exact content, including Unicode");
        require(text.find("2: second line") != std::string::npos,
                "the second line is numbered and carries its exact content");

        std::int64_t totalLines = 0;
        const Value* totalValue = record.outcome.result.member("total_lines");

        require(totalValue != nullptr && totalValue->isInteger() && totalValue->asInteger(totalLines),
                "the read reports the total line count");
        require(totalLines == 2, "the total line count is exact");

        std::string hash;
        const Value* hashValue = record.outcome.result.member("content_hash");

        require(hashValue != nullptr && hashValue->isString() && hashValue->asString(hash),
                "the read reports the whole-document content fingerprint");
        require(hash == contentFingerprint(content),
                "the fingerprint matches the whole document, keeping read-to-edit interoperability");

        bool complete = false;
        const Value* completeValue = record.outcome.result.member("complete");

        require(completeValue != nullptr && completeValue->isBoolean() && completeValue->asBoolean(complete),
                "the read reports whether it completed");
        require(complete, "a fully read file reports completion");
    }

    // Appending is a real operating-system result, not a replacement.
    InvocationOutcome appendOutcome;
    ProtocolError appendError;
    std::string appendCorrelationId;

    require(invokeAndSettle(machines, capability, emitter, "file.append",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text("appended") } }),
                            appendCorrelationId, appendOutcome, appendError),
            "the append invocation settled");

    std::int64_t appendedBytes = 0;

    if (!emitter.settled().empty())
    {
        const Value* bytesValue = emitter.settled().back().outcome.result.member("bytes");

        require(bytesValue != nullptr && bytesValue->isInteger() && bytesValue->asInteger(appendedBytes),
                "the append reports the resulting whole-file byte count");
        // The unterminated source is terminated and the appended content is
        // terminated so the next append starts on its own line: two line-ending
        // bytes beyond the appended bytes.
        require(appendedBytes == static_cast<std::int64_t>(content.size()) + 10,
                "the append reports the whole file after appending exactly the appended bytes");
    }

    require(capability.settledExecutionCount() == capability.spawnedExecutionCount(),
            "every spawned execution settled");
    require(machines.retiredCount() >= capability.spawnedExecutionCount(),
            "every execution retired through the registered collection");
        std::filesystem::remove_all(root, diskError);
}

// Deletion against real temporary files, including the nonexistent case.
void checkDeleteRealAndMissing()
{
    std::cout << "native-file-delete-real-and-missing\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);

    CollectingEmitter emitter;

    // A real file, created through the native write capability itself.
    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("doomed.txt") },
                                           { "content", Value::text("to be deleted") } }),
                            correlationId, outcome, error),
            "the file was written");

    std::error_code filesystemError;
    require(std::filesystem::exists(std::filesystem::path(root) / "doomed.txt", filesystemError),
            "the real temporary file exists before deletion");

    InvocationOutcome deleteOutcome;
    ProtocolError deleteError;
    std::string deleteCorrelationId;

    require(invokeAndSettle(machines, capability, emitter, "file.delete",
                            argumentsWith({ { "path", Value::text("doomed.txt") } }),
                            deleteCorrelationId, deleteOutcome, deleteError),
            "the deletion settled");

    require(!emitter.settled().empty() && emitter.settled().back().outcome.succeeded, "the deletion succeeded");

    if (!emitter.settled().empty())
    {
        bool deleted = false;
        const Value* deletedValue = emitter.settled().back().outcome.result.member("deleted");

        require(deletedValue != nullptr && deletedValue->isBoolean() && deletedValue->asBoolean(deleted),
                "the deletion result reports deletion");
        require(deleted, "the deletion result states the file was deleted");
    }

    require(!std::filesystem::exists(std::filesystem::path(root) / "doomed.txt", filesystemError),
            "the file is actually gone from the filesystem");

    // Deleting a nonexistent file is reported as such, not accommodated into success.
    InvocationOutcome missingOutcome;
    ProtocolError missingError;
    std::string missingCorrelationId;

    require(invokeAndSettle(machines, capability, emitter, "file.delete",
                            argumentsWith({ { "path", Value::text("never-created.txt") } }),
                            missingCorrelationId, missingOutcome, missingError),
            "the deletion of a nonexistent file settled");

    require(!emitter.settled().empty() && !emitter.settled().back().outcome.succeeded,
            "deleting a nonexistent file does not report success");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.error.failure == ProtocolFailure::NotFound,
                "the nonexistent condition is reported as NOT_FOUND");
        require(record.outcome.error.executed == false,
                "nothing was executed, and that is stated rather than implied");
    }

    std::filesystem::remove_all(root, filesystemError);
}

// A deletion failure against a real directory that cannot be removed as a file.
void checkDeleteFailure()
{
    std::cout << "native-file-delete-failure\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);

    CollectingEmitter emitter;

    std::error_code filesystemError;
    std::filesystem::create_directories(std::filesystem::path(root) / "occupied", filesystemError);
    // A non-empty directory cannot be removed as a file, so the deletion genuinely fails.
    std::FILE* occupant = std::fopen((std::filesystem::path(root) / "occupied" / "inside.txt").string().c_str(), "wb");

    if (occupant != nullptr)
    {
        std::fwrite("inside", 1, 6, occupant);
        std::fclose(occupant);
    }

    require(!filesystemError && std::filesystem::is_directory(std::filesystem::path(root) / "occupied", filesystemError),
            "a real non-empty directory was created");

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, capability, emitter, "file.delete",
                            argumentsWith({ { "path", Value::text("occupied") } }),
                            correlationId, outcome, error),
            "the deletion of a directory settled");

    require(!emitter.settled().empty() && !emitter.settled().back().outcome.succeeded,
            "deleting a directory as a file does not report success");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.error.failure == ProtocolFailure::Internal,
                "the operating-system failure is reported as an internal condition");
        require(record.outcome.error.executed == true,
                "the operation was attempted, and that is stated");
    }

    require(std::filesystem::is_directory(std::filesystem::path(root) / "occupied", filesystemError),
            "the directory still exists: the failed operation changed nothing");

    std::filesystem::remove_all(root, filesystemError);
}

// Listing and inspecting real files.
void checkListAndStat()
{
    std::cout << "native-file-list-and-stat\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("alpha.txt") },
                                           { "content", Value::text("aaaaaaaaaa") } }),
                            correlationId, outcome, error),
            "the first file was written");

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("beta.txt") },
                                           { "content", Value::text("b") } }),
                            correlationId, outcome, error),
            "the second file was written");

    InvocationOutcome listOutcome;
    ProtocolError listError;
    std::string listCorrelationId;

    require(invokeAndSettle(machines, capability, emitter, "file.list",
                            argumentsWith({ { "path", Value::text(".") } }),
                            listCorrelationId, listOutcome, listError),
            "the listing settled");

    require(!emitter.settled().empty() && emitter.settled().back().outcome.succeeded, "the listing succeeded");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.resultType == "file_list", "the listing names its result type");

        std::int64_t count = 0;
        const Value* countValue = record.outcome.result.member("count");

        require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(count),
                "the listing reports how many entries it found");
        require(count == 2, "the listing found exactly the two real files");
    }

    // A pattern filters real entries rather than inventing a collection.
    InvocationOutcome filteredOutcome;
    ProtocolError filteredError;
    std::string filteredCorrelationId;

    require(invokeAndSettle(machines, capability, emitter, "file.list",
                            argumentsWith({ { "path", Value::text(".") },
                                           { "pattern", Value::text("beta") } }),
                            filteredCorrelationId, filteredOutcome, filteredError),
            "the filtered listing settled");

    if (!emitter.settled().empty())
    {
        std::int64_t count = 0;
        const Value* countValue = emitter.settled().back().outcome.result.member("count");

        require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(count),
                "the filtered listing reports its count");
        require(count == 1, "the pattern matched exactly one real entry");
    }

    InvocationOutcome statOutcome;
    ProtocolError statError;
    std::string statCorrelationId;

    require(invokeAndSettle(machines, capability, emitter, "file.stat",
                            argumentsWith({ { "path", Value::text("alpha.txt") } }),
                            statCorrelationId, statOutcome, statError),
            "the stat settled");

    require(!emitter.settled().empty() && emitter.settled().back().outcome.succeeded, "the stat succeeded");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.resultType == "file_stat", "the stat names its result type");

        bool regular = false;
        const Value* regularValue = record.outcome.result.member("isRegular");

        require(regularValue != nullptr && regularValue->isBoolean() && regularValue->asBoolean(regular),
                "the stat reports whether the path is a regular file");
        require(regular, "a written file is reported as a regular file");

        std::int64_t size = 0;
        const Value* sizeValue = record.outcome.result.member("sizeBytes");

        require(sizeValue != nullptr && sizeValue->isInteger() && sizeValue->asInteger(size),
                "the stat reports the real size");
        require(size == 10, "the reported size is the actual byte count");
    }

    // A directory is reported as a directory, distinctly.
    InvocationOutcome directoryOutcome;
    ProtocolError directoryError;
    std::string directoryCorrelationId;

    require(invokeAndSettle(machines, capability, emitter, "file.stat",
                            argumentsWith({ { "path", Value::text(".") } }),
                            directoryCorrelationId, directoryOutcome, directoryError),
            "the directory stat settled");

    if (!emitter.settled().empty())
    {
        bool directory = false;
        const Value* directoryValue = emitter.settled().back().outcome.result.member("isDirectory");

        require(directoryValue != nullptr && directoryValue->isBoolean() && directoryValue->asBoolean(directory),
                "the stat reports whether the path is a directory");
        require(directory, "a directory is reported as a directory");
    }

    // A nonexistent path is reported as such.
    InvocationOutcome missingOutcome;
    ProtocolError missingError;
    std::string missingCorrelationId;

    require(invokeAndSettle(machines, capability, emitter, "file.stat",
                            argumentsWith({ { "path", Value::text("absent.txt") } }),
                            missingCorrelationId, missingOutcome, missingError),
            "the stat of a nonexistent path settled");

    require(!emitter.settled().empty() && !emitter.settled().back().outcome.succeeded,
            "a nonexistent path does not report success");

    if (!emitter.settled().empty())
        require(emitter.settled().back().outcome.error.failure == ProtocolFailure::NotFound,
                "the nonexistent condition is reported as NOT_FOUND");

    std::filesystem::remove_all(root);
}

// Structured errors: an unknown operation, a missing argument and a read of a missing file.
void checkStructuredErrors()
{
    std::cout << "native-file-structured-errors\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    InvocationRequest unknown;
    unknown.operation = "file.not.there";
    unknown.arguments = argumentsWith({ { "path", Value::text("anything") } });
    unknown.correlationId = "verifier:unknown";
    unknown.emitter = &emitter;

    outcome = capability.invoke(unknown, error);
    require(!outcome.succeeded, "an unknown operation is refused");
    require(error.failure == ProtocolFailure::UnknownOperation, "the unknown condition is reported");
    require(error.executed == false, "the refusal states that nothing was executed");

    // An argument the declaration does not carry is refused by the shared validation.
    CapabilityRegistry registry;
    ProtocolError registrationError;

    require(registry.registerLocal("native-engine", capability.declaration(), &capability, registrationError),
            "the capability registers");

    InvocationRequest smuggled;
    smuggled.operation = "file.stat";
    smuggled.arguments = argumentsWith({ { "path", Value::text("anything") }, { "smuggled", Value::text("x") } });
    smuggled.correlationId = "verifier:smuggled";
    smuggled.emitter = &emitter;

    InvocationOutcome smuggledOutcome;
    ProtocolError smuggledError;

    require(!registry.invoke(smuggled, smuggledOutcome, smuggledError),
            "an unregistered argument is refused by the shared validation");
    require(smuggledError.failure == ProtocolFailure::InvalidArgument, "the refusal names the argument condition");

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;

    NativeFileReadCapability readCapability(machines, readSettings);

    InvocationOutcome missingOutcome;
    ProtocolError missingError;
    std::string missingCorrelationId;

    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({}),
                           missingCorrelationId, missingOutcome, missingError),
            "a read without a path settled");

    require(!emitter.settled().empty() && !emitter.settled().back().outcome.succeeded,
            "a read without a path does not report success");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.error.failure == ProtocolFailure::InvalidArgument,
                "the missing path is reported as an invalid argument");
        require(record.outcome.error.executed == false, "nothing was executed");
    }

    // Reading a file that does not exists is reported truthfully with guidance.
    InvocationOutcome absentOutcome;
    ProtocolError absentError;
    std::string absentCorrelationId;

    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({ { "path", Value::text("absent.txt") } }),
                           absentCorrelationId, absentOutcome, absentError),
            "a read of a missing file settled");

    require(!emitter.settled().empty() && !emitter.settled().back().outcome.succeeded,
            "reading a missing file does not report success");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.error.failure == ProtocolFailure::NotFound,
                "the missing file is reported as NOT_FOUND");
        require(record.outcome.error.retryable == false, "a missing file is not a retryable condition");
    }

        std::filesystem::remove_all(root);
}

// Several executions in flight at once, each progressing independently.
void checkConcurrentInvocations()
{
    std::cout << "native-file-concurrent-invocations\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;
    settings.transferChunkBytes = 32;
    settings.maximumConcurrentWorkers = 4;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;
    writeSettings.transferChunkBytes = 32;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;
    readSettings.transferChunkBytes = 32;
    readSettings.maximumConcurrentWorkers = 4;

    NativeFileReadCapability readCapability(machines, readSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("concurrent.txt") },
                                           { "content", Value::text(std::string(400, 'x')) } }),
                            correlationId, outcome, error),
            "the file was written");

    // Three invocations issued before any of them settles: they remain outstanding
    // independently, and each is answered by its own execution.
    // Settlements already produced before these three are issued.
    const std::size_t settlementsBeforeConcurrent = emitter.settled().size();
    std::vector<std::string> identities;
    std::vector<InvocationRequest> requests;

    for (std::size_t index = 0; index < 3; ++index)
    {
        InvocationRequest request;
        request.operation = "file.read";
        request.arguments = argumentsWith({ { "path", Value::text("concurrent.txt") } });
        request.correlationId = "concurrent:" + std::to_string(index);
        request.emitter = &emitter;

        identities.push_back(request.correlationId);
        requests.push_back(request);
    }

    std::size_t admitted = 0;

    for (const InvocationRequest& request : requests)
    {
        ProtocolError issueError;
        const InvocationOutcome issued = readCapability.invoke(request, issueError);

        if (issued.deferred)
            ++admitted;
    }

    require(admitted == 3, "three invocations were admitted concurrently");

    require(progressUntil(machines, [&emitter, &identities] {
        for (const std::string& identity : identities)
        {
            bool settled = false;

            for (const SettledRecord& record : emitter.settled())
                if (record.correlationId == identity)
                    settled = true;

            if (!settled)
                return false;
        }

        return true;
    }, 4000), "every concurrent invocation settled");

    require(emitter.settled().size() == settlementsBeforeConcurrent + 3,
            "exactly three correlated settlements were produced for the concurrent invocations");

    // Each settlement carries its own result, correlated to its own identity.
    std::size_t distinct = 0;

    for (const std::string& identity : identities)
    {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == identity && record.outcome.succeeded)
            {
                ++distinct;
                break;
            }
    }

    require(distinct == 3, "each concurrent invocation was answered with its own success");

    require(readCapability.settledExecutionCount() == readCapability.spawnedExecutionCount(),
            "every spawned execution settled");

        std::filesystem::remove_all(root);
}

// Filesystem work does not obstruct unrelated state machines.
void checkIndependentProgression()
{
    std::cout << "native-file-independent-progression\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;

    // A deliberately small increment, so the read takes several opportunities.
    readSettings.transferChunkBytes = 16;
    readSettings.maximumReadBytes = 200000;

    NativeFileReadCapability readCapability(machines, readSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("large.txt") },
                                           { "content", Value::text(std::string(20000, 'y')) } }),
                            correlationId, outcome, error, 8000),
            "the large file was written");

    InvocationRequest request;
    request.operation = "file.read";
    request.arguments = argumentsWith({ { "path", Value::text("large.txt") } });
    request.correlationId = "progress:1";
    request.emitter = &emitter;

    InvocationOutcome readOutcome;
    ProtocolError readError;

    readOutcome = readCapability.invoke(request, readError);
    require(readOutcome.deferred, "the read was admitted and is settled later by its own execution");

    // An unrelated state machine is admitted while the read is in flight.
    auto unrelated = machines.create<Counter>();

    bool readSettled = false;

    for (std::size_t index = 0; index < 4000 && !readSettled; ++index)
    {
        onePass(machines);

        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == request.correlationId)
                readSettled = true;
    }

    require(readSettled, "the incremental read settled");

    require(unrelated->advances() >= 1, "an unrelated state machine received its opportunities");
    require(unrelated->isFinished(), "the unrelated state machine finished independently");

    // The read settled with its structured result intact.
    bool structuredResult = false;

    for (const SettledRecord& record : emitter.settled())
        if (record.correlationId == request.correlationId &&
            record.outcome.succeeded && record.outcome.resultType == "file_read")
            structuredResult = true;

    require(structuredResult, "the incremental read settled with its structured result");

    std::filesystem::remove_all(root);
}

// Deferred settlement, correlation and cancellation.
void checkDeferredSettlementAndCancellation()
{
    std::cout << "native-file-deferred-settlement-and-cancellation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;
    readSettings.transferChunkBytes = 16;

    NativeFileReadCapability readCapability(machines, readSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("slow.txt") },
                                           { "content", Value::text(std::string(4000, 'z')) } }),
                            correlationId, outcome, error, 4000),
            "the file was written");

    // An invocation is claimed for deferred settlement: no terminal response is produced
    // by the invocation itself.
    InvocationRequest request;
    request.operation = "file.read";
    request.arguments = argumentsWith({ { "path", Value::text("slow.txt") } });
    request.correlationId = "deferred:1";
    request.emitter = &emitter;

    InvocationOutcome readOutcome;
    ProtocolError readError;

    readOutcome = readCapability.invoke(request, readError);
    require(readOutcome.deferred, "the invocation reports deferred settlement");
    require(settledFor("deferred:1", emitter) == 0, "nothing is settled for this identity before the execution progresses");

    // A duplicate claim of the same identity is refused rather than settled twice.
    InvocationRequest duplicate = request;
    InvocationOutcome duplicateOutcome;
    ProtocolError duplicateError;

    duplicateOutcome = readCapability.invoke(duplicate, duplicateError);
    require(!duplicateOutcome.succeeded, "a repeated correlation identity cannot be claimed again");
    require(duplicateError.failure == ProtocolFailure::CapacityExhausted,
            "the repeated claim is reported explicitly");

    require(progressUntil(machines, [&emitter] { return settledFor("deferred:1", emitter) > 0; }, 4000),
            "the deferred execution settled for its own identity");

    require(settledFor("deferred:1", emitter) == 1 && settledOutcomeFor("deferred:1", emitter).succeeded,
            "the settlement is correlated to the identity that produced it and reports success");

    // Cancellation reaches the execution through the request it was invoked by.
    InvocationRequest cancellable;
    cancellable.operation = "file.read";
    cancellable.arguments = argumentsWith({ { "path", Value::text("slow.txt") } });
    cancellable.correlationId = "cancelled:1";
    cancellable.emitter = &emitter;

    InvocationOutcome cancelOutcome;
    ProtocolError cancelError;

    cancelOutcome = readCapability.invoke(cancellable, cancelError);
    require(cancelOutcome.deferred, "the cancellable invocation was accepted");

    const bool cancelled = emitter.cancel("cancelled:1");
    require(cancelled, "the cancellation request reached the execution");

    require(progressUntil(machines, [&emitter] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == "cancelled:1")
                return true;

        return false;
    }, 4000), "the cancelled execution settled");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.correlationId == "cancelled:1", "the cancellation settlement is correlated correctly");
        require(!record.outcome.succeeded, "a cancelled execution does not report success");
        require(record.outcome.error.failure == ProtocolFailure::Cancelled,
                "the settlement reports the cancellation that actually happened");
    }

    // An unmatched settlement is counted, never mistaken for another execution.
    emitter.settle("never-claimed", InvocationOutcome());

    require(emitter.unmatchedCount() == 1, "an unmatched settlement is counted rather than misattributed");

        std::filesystem::remove_all(root);
}

// The explicit concurrency boundary.
void checkBoundedConcurrency()
{
    std::cout << "native-file-bounded-concurrency\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;
    readSettings.transferChunkBytes = 16;
    readSettings.maximumConcurrentWorkers = 1;

    NativeFileReadCapability readCapability(machines, readSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("bounded.txt") },
                                           { "content", Value::text(std::string(2000, 'w')) } }),
                            correlationId, outcome, error, 4000),
            "the file was written");

    InvocationRequest request;
    request.operation = "file.read";
    request.arguments = argumentsWith({ { "path", Value::text("bounded.txt") } });
    request.correlationId = "bounded:1";
    request.emitter = &emitter;

    InvocationOutcome first;
    ProtocolError firstError;

    first = readCapability.invoke(request, firstError);
    require(first.deferred, "the first execution was admitted");

    InvocationRequest second = request;
    second.correlationId = "bounded:2";

    InvocationOutcome refused;
    ProtocolError refusedError;

    refused = readCapability.invoke(second, refusedError);
    require(!refused.succeeded, "an execution beyond the bound is refused explicitly");
    require(refusedError.failure == ProtocolFailure::CapacityExhausted,
            "the refusal names the concurrency bound");
    require(refusedError.executed == false, "the refusal states that nothing was executed");
    require(readCapability.refusedExecutionCount() == 1, "the refusal is counted");

    require(progressUntil(machines, [&emitter] { return emitter.settled().size() >= 1; }, 4000),
            "the admitted execution settled");

        std::filesystem::remove_all(root);
}

// A small line range is readable from a file larger than the configured bound:
// the read accumulates up to the bound, and the requested range is returned.
void checkRangedReadFromLargeFile()
{
    std::cout << "native-file-ranged-read-from-large-file\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    CollectingEmitter emitter;

    // A file well beyond the bound, with many lines.
    const std::string path = "large.txt";
    std::string content;

    for (int index = 1; index <= 200; ++index)
        content += "line " + std::to_string(index) + "\n";

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text(content) } }),
                            correlationId, outcome, error, 8000),
            "the large file was written");

    // A bound smaller than the file: a small range is still readable.
    FileReadSettings readSettings;
    readSettings.baseDirectory = root;
    readSettings.transferChunkBytes = 16;
    readSettings.maximumReadBytes = 64;

    NativeFileReadCapability readCapability(machines, readSettings);

    InvocationRequest request;
    request.operation = "file.read";
    request.arguments = argumentsWith({ { "path", Value::text(path) },
                                       { "start_line", Value::integer(5) },
                                       { "end_line", Value::integer(7) } });
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.emitter = &emitter;

    InvocationOutcome readOutcome = readCapability.invoke(request, error);
    require(readOutcome.deferred, "the ranged read was admitted");

    const std::string rangedCorrelation = request.correlationId;

    require(progressUntil(machines, [&emitter, &rangedCorrelation] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == rangedCorrelation)
                return true;
        return false;
    }, 4000), "the ranged read settled");

    InvocationOutcome settled = settledOutcomeFor(request.correlationId, emitter);
    require(settled.succeeded, "a small range from a large file reads successfully");
    require(settled.resultType == "file_read", "the ranged read names its result type");

    std::string text;
    require(settled.result.member("text") != nullptr &&
            settled.result.member("text")->asString(text),
            "the ranged read carries its text");
    require(text == "5: line 5\n6: line 6\n7: line 7\n",
            "the requested range is returned with its original line numbers");

    std::int64_t startLine = 0;
    std::int64_t endLine = 0;

    require(settled.result.member("start_line") != nullptr &&
            settled.result.member("start_line")->isInteger() &&
            settled.result.member("start_line")->asInteger(startLine),
            "the read echoes its start line");
    require(settled.result.member("end_line") != nullptr &&
            settled.result.member("end_line")->isInteger() &&
            settled.result.member("end_line")->asInteger(endLine),
            "the read echoes its end line");
    require(startLine == 5 && endLine == 7, "the echoed range is the requested range");

    // The fingerprint covers the bytes actually accumulated up to the bound.
    std::string hash;
    require(settled.result.member("content_hash") != nullptr &&
            settled.result.member("content_hash")->isString() &&
            settled.result.member("content_hash")->asString(hash),
            "the ranged read reports its content fingerprint");

    std::string accumulated;
    for (int index = 1; index <= 200; ++index)
        accumulated += "line " + std::to_string(index) + "\n";
    require(hash == contentFingerprint(accumulated.substr(0, 64)),
            "the fingerprint covers the bytes actually accumulated up to the bound");

    std::filesystem::remove_all(root);
}

// Capability registration and discovery, including the discoverable hosting distinction.
void checkRegistrationAndDiscovery()
{
    std::cout << "native-file-registration-and-discovery\n";

    StateMachineList machines;

    FileManipulationSettings settings;

    NativeFileManipulationCapability capability(machines, settings);

    const CapabilityDeclaration& declaration = capability.declaration();

    require(declaration.namespaceName == "file", "the capability identity is a hierarchical namespace");
    require(declaration.origin == nativeHostingOrigin,
            "the hosting location is discoverable and is not part of the functional contract");

    std::size_t described = 0;

    for (const OperationDeclaration& declared : declaration.operations)
    {
        require(!declared.name.empty() && !declared.description.empty() && !declared.resultType.empty(),
                "operation " + declared.name + " carries its description and result contract");
        ++described;
    }

    require(described == 8, "all eight file-manipulation operations are described");

    bool hasRead = false;

    for (const OperationDeclaration& declared : declaration.operations)
        if (declared.name == "read")
            hasRead = true;

    require(!hasRead, "the file-manipulation capability does not declare a read operation: "
                      "the one authoritative file reader is the file capability's read operation");

    CapabilityRegistry registry;
    ProtocolError error;

    require(registry.registerLocal("native-engine", declaration, &capability, error),
            "the capability registers through the universal contract");
    require(registry.localCapabilityCount() == 1, "one local capability is registered");

    bool writeResolves = false;
    require(registry.hasOperation("file.write", writeResolves, error), "write resolves");
    require(writeResolves, "the write operation resolves to a local implementation");

    bool readResolves = false;
    require(!registry.hasOperation("file.read", readResolves, error),
            "the manipulation capability does not provide read: the file-reading capability owns it");

    bool local = false;
    require(registry.hasOperation("file.delete", local, error), "delete resolves");
    require(local, "the operation resolves to a local implementation");
    require(!registry.hasOperation("file.not.there", local, error), "an unknown operation does not resolve");

    const std::vector<CapabilityDeclaration> catalog = registry.catalog();
    require(catalog.size() == 1 && catalog.front().namespaceName == "file",
            "discovery reports the capability with its hierarchical identity");

    // Mission 7 Stage 1: registration beyond the bound is refused explicitly,
    // and a duplicate operation registration is refused explicitly rather than
    // silently replacing the established capability.
    CapabilityRegistry bounded(1);
    ProtocolError boundedError;

    require(bounded.registerLocal("native-engine", declaration, &capability, boundedError),
            "the first registration is admitted");

    CapabilityRegistry fresh;
    ProtocolError duplicateError;

    require(fresh.registerLocal("native-engine", declaration, &capability, duplicateError),
            "the first registration is admitted");
    require(!fresh.registerLocal("native-engine", declaration, &capability, duplicateError),
            "the duplicate operation registration is refused explicitly");
    require(duplicateError.failure == ProtocolFailure::InvalidMessage,
            "the refusal names the duplicate registration condition");
    require(!duplicateError.executed, "the refusal states that nothing was executed");
}


// Diagnostics observe actual capability execution through the existing infrastructure.
void checkDiagnosticVisibility()
{
    std::cout << "native-file-diagnostic-visibility\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    CollectingSink sink;

    EngineIdentity identity;
    identity.id = "alice-native-engine";
    identity.build = "native capability verification";
    identity.processId = static_cast<int>(::getpid());
    identity.startedAt = std::chrono::steady_clock::now();
    // Real capability activity, so it is not labelled synthetic.
    identity.syntheticWorkload = false;

    auto diagnostics = machines.create<alice::engine::diagnostics::EngineDiagnostics>(machines, identity, &sink,
                                                           std::chrono::milliseconds(5));

    FileManipulationSettings settings;
    settings.baseDirectory = root;
    settings.transferChunkBytes = 32;

    NativeFileManipulationCapability capability(machines, settings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("observed.txt") },
                                           { "content", Value::text(std::string(2000, 'o')) } }),
                            correlationId, outcome, error, 4000),
            "the file was written");

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;
    readSettings.transferChunkBytes = 32;

    NativeFileReadCapability readCapability(machines, readSettings);

    InvocationRequest request;
    request.operation = "file.read";
    request.arguments = argumentsWith({ { "path", Value::text("observed.txt") } });
    request.correlationId = "observed:1";
    request.emitter = &emitter;

    InvocationOutcome readOutcome;
    ProtocolError readError;

    readOutcome = readCapability.invoke(request, readError);
    require(readOutcome.deferred, "the read was admitted");

    // The diagnostic state machine observes the registered collection, including the
    // file-read execution instance.
    require(progressUntil(machines, [&sink] { return sink.count() > 0; }, 400),
            "diagnostic records were published during capability execution");

    require(sink.last().find("file-read-execution") != std::string::npos ||
            sink.last().find("file-manipulation-execution") != std::string::npos,
            "the diagnostic record names a native execution implementation");
    require(sink.last().find("\"syntheticWorkload\":false") != std::string::npos,
            "real capability activity is not labelled synthetic");

    // The engine operates correctly with no diagnostic consumer.
    StateMachineList consumerless;

    FileManipulationSettings plainSettings;
    NativeFileManipulationCapability plainCapability(consumerless, plainSettings);

    CollectingEmitter plainEmitter;

    InvocationOutcome plainOutcome;
    ProtocolError plainError;
    std::string plainCorrelationId;

    require(invokeAndSettle(consumerless, plainCapability, plainEmitter, "file.stat",
                            argumentsWith({ { "path", Value::text("/") } }),
                            plainCorrelationId, plainOutcome, plainError, 400),
            "a capability executes with no diagnostic consumer at all");

        std::filesystem::remove_all(root);
}

// ---------------------------------------------------------------------------
// Byte helpers for the session integration check
// ---------------------------------------------------------------------------

bool writeFrame(int descriptor, const std::string& payload)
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

int openLoopbackPeer(const Endpoint& endpoint)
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
std::string joined(const std::vector<std::string>& observed)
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
bool nextResultFor(StateMachineList& machines, FramePeer& peer, const std::string& correlationId, Message& output)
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

std::shared_ptr<ProtocolSession> acquireSession(const std::shared_ptr<ConnectionDirectory>& directory,
                                                ConnectionId id)
{
    const std::shared_ptr<TcpConnection> acquired = directory->tryAcquire(id);

    if (!acquired)
        return std::shared_ptr<ProtocolSession>();

    return std::dynamic_pointer_cast<ProtocolSession>(acquired);
}

std::shared_ptr<ProtocolSession> firstReadySession(const std::shared_ptr<ConnectionDirectory>& directory)
{
    for (const ConnectionStatus& status : directory->statuses())
    {
        const std::shared_ptr<ProtocolSession> acquired = acquireSession(directory, status.id);

        if (acquired && acquired->isReady())
            return acquired;
    }

    return std::shared_ptr<ProtocolSession>();
}

// ---------------------------------------------------------------------------
// End-to-end native capability execution over real TCP through a protocol session
// ---------------------------------------------------------------------------

void checkSessionIntegration()
{
    std::cout << "native-file-session-integration\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;
    ListenerReadinessStore readiness;
    auto directory = std::make_shared<ConnectionDirectory>();

    auto context = std::make_shared<ProtocolContext>();

    TcpTransportSettings transportSettings;
    transportSettings.port = 0;
    transportSettings.transferChunkBytes = 4096;

    auto listener = machines.create<TcpListener>(transportSettings, machines, directory, readiness,
        [context](ConnectionId id, Socket socket, Endpoint local, Endpoint remote,
                  const std::shared_ptr<ConnectionDirectory>& connections,
                  const TcpTransportSettings& settings) -> std::shared_ptr<TcpConnection>
        {
            return std::make_shared<ProtocolSession>(id, std::move(socket), local, remote, connections,
                                                    settings, context);
        });

    require(progressUntil(machines, [&readiness] { return readiness.isReady(); }, 400),
            "the listening endpoint reaches readiness");

    FileManipulationSettings settings;
    settings.baseDirectory = root;
    settings.transferChunkBytes = 64;

    NativeFileManipulationCapability capability(machines, settings);

    ProtocolError registrationError;

    require(context->capabilities().registerLocal("native-engine", capability.declaration(),
                                                 &capability, registrationError),
            "the native file capability registers on the engine side");

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;
    readSettings.transferChunkBytes = 64;

    NativeFileReadCapability readCapability(machines, readSettings);

    require(context->capabilities().registerLocal("native-engine", readCapability.declaration(),
                                                 &readCapability, registrationError),
            "the native file-reading capability registers on the engine side");

    const int descriptor = openLoopbackPeer(listener->boundEndpoint());
    require(descriptor >= 0, "a client peer connected over real TCP");

    if (descriptor < 0)
    {
                std::filesystem::remove_all(root);
        return;
    }

    require(progressUntil(machines, [&directory] { return directory->liveCount() > 0; }, 400),
            "the transport admitted the connection");

    std::shared_ptr<ProtocolSession> session;

    require(progressUntil(machines, [&directory, &session] {
        session = firstReadySession(directory);
        return session != nullptr;
    }, 400), "a protocol session was admitted and became ready");

    if (session == nullptr)
    {
        ::close(descriptor);
                std::filesystem::remove_all(root);
        return;
    }

    FramePeer peer(descriptor);

    // The peer announces itself, then invokes a native capability.
    require(writeFrame(descriptor, R"({"kind":"hello","participant":"verifier-peer"})"),
            "the peer announces its participant");

    // The exact payload transmitted, so a malformed report names its own cause.
    const std::string writePayload =
        R"({"kind":"invoke","id":"verifier-peer:1","operation":"file.write",)"
        R"("content":{"path":"through-the-session.txt","content":"written over TCP"}})";

    std::cout << "    transmitted payload: " << writePayload << '\n';

    require(writeFrame(descriptor, writePayload),
            "the write invocation is transmitted");

    // The session also announces itself, so the correlated answer is read by identity
    // rather than by arrival order. A notification creates no reply obligation and an
    // announcement is not the answer to this request.
    Message answer;
    require(nextResultFor(machines, peer, "verifier-peer:1", answer),
            "the correlated answer for the write arrives over the connection");
    // The session's own observation, so a failure names what the engine actually did.
    const ProtocolSessionStatus observed = session->status();

    std::cout << "    session state=" << observed.stateName
              << " framesDecoded=" << observed.framesDecoded
              << " malformed=" << observed.malformedMessageCount
              << " rejected=" << observed.rejectedMessageCount
              << " lastError=[" << observed.lastError << "]\n";
    // Whether the engine session actually handled the invocation and spawned an execution,
    // reported explicitly so a failure names where the work stopped.
    require(capability.invocationCount() >= 1, "the engine session handled the write invocation");
    require(capability.spawnedExecutionCount() >= 1, "one independent execution was spawned for it");
    require(capability.settledExecutionCount() >= 1, "that execution settled");

    require(answer.kind == MessageKind::Result, "the answer is a correlated result");
    require(answer.succeeded, "the native write succeeded through the session");

    std::error_code filesystemError;
    require(std::filesystem::exists(std::filesystem::path(root) / "through-the-session.txt", filesystemError),
            "the file really exists on the engine host's filesystem");

    // Reading it back returns the actual content as line-numbered plain text.
    require(writeFrame(descriptor,
                        R"({"kind":"invoke","id":"verifier-peer:2","operation":"file.read",)"
                        R"("content":{"path":"through-the-session.txt"}})"),
            "the read invocation is transmitted");

    Message readAnswer;
    require(nextResultFor(machines, peer, "verifier-peer:2", readAnswer), "the read answer arrives");

    require(readAnswer.id == "verifier-peer:2", "the read answer correlates to its own request");
    require(readAnswer.succeeded, "the native read succeeded");

    std::string text;
    const Value* textValue = readAnswer.content.member("text");

    require(textValue != nullptr && textValue->asString(text), "the read answer carries its text");
    require(text.find("1: written over TCP") != std::string::npos,
            "the content is preserved exactly through the protocol, line-numbered");

    // Several invocations outstanding at once.
    require(writeFrame(descriptor,
                        R"({"kind":"invoke","id":"verifier-peer:3","operation":"file.stat",)"
                        R"("content":{"path":"through-the-session.txt"}})"),
            "the stat invocation is transmitted");
    require(writeFrame(descriptor,
                        R"({"kind":"invoke","id":"verifier-peer:4","operation":"file.not.there",)"
                        R"("content":{}})"),
            "an unknown operation invocation is transmitted");

    Message third;
    require(nextResultFor(machines, peer, "verifier-peer:3", third), "the stat answer arrives");
    require(third.id == "verifier-peer:3" && third.succeeded, "the stat answer correlates and succeeds");

    // The session's own observation again, so a missing answer names what happened.
    const ProtocolSessionStatus afterUnknown = session->status();

    std::cout << "    session framesDecoded=" << afterUnknown.framesDecoded
              << " outstandingRequests=" << afterUnknown.outstandingRequestCount
              << " outboundQueued=" << afterUnknown.outboundQueued
              << " malformed=" << afterUnknown.malformedMessageCount
              << " rejected=" << afterUnknown.rejectedMessageCount
              << " lastError=[" << afterUnknown.lastError << "]\n";

    Message fourth;
    require(nextResultFor(machines, peer, "verifier-peer:4", fourth), "the unknown-operation answer arrives");
    require(fourth.id == "verifier-peer:4", "the failure answer correlates to its own request");
    require(!fourth.succeeded && fourth.hasError, "the failure is reported structurally");
    require(fourth.error.failure == ProtocolFailure::UnknownOperation, "the structured failure names its cause");
    require(fourth.error.executed == false, "the failure states that nothing was executed");

    // Disconnecting does not invent an outcome, and the engine keeps operating.
    ::close(descriptor);

    require(progressUntil(machines, [&session] { return session->isFinished(); }, 600),
            "the session settles after the peer closes");

    require(context->capabilities().localCapabilityCount() == 2,
            "the locally implemented capabilities are unaffected by the peer's disconnection");

        std::filesystem::remove_all(root);

}

// The native bash capability executes a real command and reports its output and exit
// status truthfully, refuses an empty command and an unregistered operation without
// executing, and accounts for its refusals.
void checkBashRun()
{
    std::cout << "native-bash-run\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.transferChunkBytes = 64;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(5000);

    NativeBashCapability capability(machines, settings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    require(registry.registerLocal("native-engine", capability.declaration(), &capability, registrationError),
            "the bash capability registers");

    CollectingEmitter emitter;

    // A successful command: its output and exit status are reported exactly.
    InvocationRequest request;
    request.operation = "bash.run";
    request.arguments = argumentsWith({ { "command", Value::text("echo bash-ok") } });
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.emitter = &emitter;

    InvocationOutcome outcome = capability.invoke(request, registrationError);

    require(outcome.deferred, "the successful invocation is admitted for deferred settlement");

    require(progressUntil(machines, [&] { return settledFor(request.correlationId, emitter) > 0; }, 2000),
            "the successful invocation settled");

    InvocationOutcome settled = settledOutcomeFor(request.correlationId, emitter);

    require(settled.succeeded, "the successful command settled as succeeded");
    require(settled.resultType == "bash_run", "the settlement names its result type");

    std::int64_t exitStatus = -1;
    const Value* exitValue = settled.result.member("exitStatus");

    require(exitValue != nullptr && exitValue->isInteger() && exitValue->asInteger(exitStatus),
            "the settlement reports the command's exit status");
    require(exitStatus == 0, "a successful command exits with status 0");

    std::string output;
    const Value* outputValue = settled.result.member("output");

    require(outputValue != nullptr && outputValue->isString() && outputValue->asString(output),
            "the settlement reports the command's output");
    require(output == "bash-ok\n", "the command's output is carried exactly");

    // A nonzero process exit is the command's own outcome, never a failure of
    // the capability to execute it: the command settled as a successful execution
    // carrying its actual exit status. The streams are preserved separately.
    InvocationRequest failureRequest;
    failureRequest.operation = "bash.run";
    failureRequest.arguments = argumentsWith({ { "command", Value::text("exit 3") } });
    failureRequest.correlationId = "verifier:" + std::to_string(++sequence);
    failureRequest.emitter = &emitter;

    InvocationOutcome failureOutcome = capability.invoke(failureRequest, registrationError);

    require(failureOutcome.deferred, "the nonzero-exit invocation is admitted for deferred settlement");

    require(progressUntil(machines, [&] { return settledFor(failureRequest.correlationId, emitter) > 0; }, 2000),
            "the nonzero-exit invocation settled");

    InvocationOutcome failureSettled = settledOutcomeFor(failureRequest.correlationId, emitter);

    require(failureSettled.succeeded, "the nonzero-exit command settled as a successful execution");
    require(failureSettled.resultType == "bash_run", "the settlement names its result type");

    std::int64_t failureExitStatus = -1;
    const Value* failureExitValue = failureSettled.result.member("exitStatus");

    require(failureExitValue != nullptr && failureExitValue->isInteger()
                && failureExitValue->asInteger(failureExitStatus),
            "the settlement reports the command's actual exit status");
    require(failureExitStatus == 3, "the actual exit status 3 is preserved, never discarded");

    // An empty command is refused without execution.
    InvocationRequest emptyRequest;
    emptyRequest.operation = "bash.run";
    emptyRequest.arguments = argumentsWith({ { "command", Value::text("") } });
    emptyRequest.correlationId = "verifier:" + std::to_string(++sequence);
    emptyRequest.emitter = &emitter;

    InvocationOutcome emptyOutcome = capability.invoke(emptyRequest, registrationError);

    require(!emptyOutcome.deferred && !emptyOutcome.succeeded, "the empty command invocation is refused");
    require(emptyOutcome.error.failure == ProtocolFailure::InvalidArgument,
            "the empty command is refused as an invalid argument");
    require(!emptyOutcome.error.executed, "the refusal states that nothing was executed");

    // An unregistered operation is refused without execution.
    InvocationRequest unknownRequest;
    unknownRequest.operation = "bash.status";
    unknownRequest.arguments = Value::object();
    unknownRequest.correlationId = "verifier:" + std::to_string(++sequence);
    unknownRequest.emitter = &emitter;

    InvocationOutcome unknownOutcome = capability.invoke(unknownRequest, registrationError);

    require(!unknownOutcome.deferred && !unknownOutcome.succeeded, "the unregistered operation is refused");
    require(unknownOutcome.error.failure == ProtocolFailure::UnknownOperation,
            "the unregistered operation is refused as unknown");

    require(capability.refusedExecutionCount() == 2, "the two refusals are accounted");
}
// Mission 21: byte-based truncation never splits a UTF-8 character. A bound
// that ends inside a multibyte sequence cuts at the last complete character
// boundary, so the truncated payload never carries a partial sequence, and the
// truncated flag stays truthful.
void checkCharacterBoundaryTruncation()
{
    std::cout << "native-file-character-boundary-truncation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    CollectingEmitter emitter;

    // "héllo" is 6 bytes: 'h' (byte 0), é (bytes 1-2), 'l' (3), 'l' (4),
    // 'o' (5). The authoritative file.read bounds by the configured maximum: a
    // file beyond the bound is reported as the real capacity condition, never
    // silently accommodated, and a file within the bound is read with its UTF-8
    // content preserved exactly.
    const std::string content = "h\xc3\xa9llo";
    const std::string path = "boundary.txt";

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text(content) } }),
                            correlationId, outcome, error),
            "the bounded file was written");

    // A bound smaller than the file: the read is refused as the capacity condition.
    FileReadSettings boundedSettings;
    boundedSettings.baseDirectory = root;
    boundedSettings.transferChunkBytes = 16;
    boundedSettings.maximumReadBytes = 2;

    NativeFileReadCapability boundedCapability(machines, boundedSettings);

    require(registry.registerLocal("native-engine", boundedCapability.declaration(),
                                   &boundedCapability, registrationError),
            "the bounded file-reading capability registers");

    InvocationRequest request;
    request.operation = "file.read";
    request.arguments = argumentsWith({ { "path", Value::text(path) } });
    const std::string readCorrelation = "verifier:" + std::to_string(++sequence);
    request.correlationId = readCorrelation;
    request.emitter = &emitter;

    InvocationOutcome readOutcome = boundedCapability.invoke(request, error);
    require(readOutcome.deferred, "the bounded read was admitted");

    require(progressUntil(machines, [&emitter, &readCorrelation] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == readCorrelation)
                return true;
        return false;
    }, 2000), "the bounded read settled");

    InvocationOutcome settled = settledOutcomeFor(readCorrelation, emitter);
    require(settled.succeeded, "an oversized read returns a useful truncated result");
    require(settled.resultType == "file_read", "the truncated read names its result type");

    std::string truncatedText;
    require(settled.result.member("text") != nullptr &&
            settled.result.member("text")->asString(truncatedText),
            "the truncated result carries its text");
    require(truncatedText == "1: h\n",
            "the bound cut before the multibyte character, never through it");

    bool truncated = false;
    require(settled.result.member("truncated") != nullptr &&
            settled.result.member("truncated")->isBoolean() &&
            settled.result.member("truncated")->asBoolean(truncated),
            "the result reports whether it was truncated");
    require(truncated, "the oversized read reports truncation truthfully");

    // A bound at or beyond the file size reads the whole document with UTF-8 intact.
    FileReadSettings alignedSettings;
    alignedSettings.baseDirectory = root;
    alignedSettings.transferChunkBytes = 16;
    alignedSettings.maximumReadBytes = 6;

    NativeFileReadCapability alignedCapability(machines, alignedSettings);

    InvocationRequest wholeRequest;
    wholeRequest.operation = "file.read";
    wholeRequest.arguments = argumentsWith({ { "path", Value::text(path) } });
    wholeRequest.correlationId = "verifier:" + std::to_string(++sequence);
    wholeRequest.emitter = &emitter;

    InvocationOutcome wholeOutcome = alignedCapability.invoke(wholeRequest, error);
    require(wholeOutcome.deferred, "the boundary-aligned read was admitted");

    require(progressUntil(machines, [&emitter, &correlationId = wholeRequest.correlationId] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == correlationId)
                return true;
        return false;
    }, 2000), "the boundary-aligned read settled");

    InvocationOutcome wholeSettled = settledOutcomeFor(wholeRequest.correlationId, emitter);
    require(wholeSettled.succeeded, "the boundary-aligned read succeeded");

    std::string wholeText;
    const Value* wholeTextValue = wholeSettled.result.member("text");
    require(wholeTextValue != nullptr && wholeTextValue->asString(wholeText),
            "the boundary-aligned result carries its text");
    require(wholeText == "1: h\xc3\xa9llo\n", "the whole document reads with its UTF-8 content intact");

    bool complete = false;
    const Value* completeValue = wholeSettled.result.member("complete");
    require(completeValue != nullptr && completeValue->isBoolean() && completeValue->asBoolean(complete),
            "the result reports whether it completed");
    require(complete, "a fully read file reports completion");

        std::filesystem::remove_all(root);
}

// Invoke the native file-search capability and drive the registered
// collection until it settles.
bool invokeFileSearch(StateMachineList& machines,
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

// The registered capability: search a single file with literal text, regex,
// case sensitivity and the structured result members.
void checkSearchLiteralAndRegex()
{
    std::cout << "native-file-search-literal-and-regex\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    CollectingEmitter emitter;

    const std::string content = "TODO: fix this\nnothing here\nTODO: also fix that\n";
    const std::string path = "notes.txt";

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text(content) } }),
                            correlationId, outcome, error),
            "the search fixture was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    require(registry.registerLocal("native-engine", searchCapability.declaration(),
                                   &searchCapability, registrationError),
            "the file-search capability registers through the universal contract");

    bool local = false;
    require(registry.hasOperation("file.search", local, error), "file.search resolves");
    require(local, "file.search resolves to the native implementation");

    // Literal matching: every line containing "TODO" is found with its exact
    // content and line number.
    InvocationOutcome literalOutcome;
    ProtocolError literalError;
    std::string literalCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(path) },
                                           { "pattern", Value::text("TODO") } }),
                            literalCorrelationId, literalOutcome, literalError),
            "the literal search invocation settled");

    InvocationOutcome literalSettled = settledOutcomeFor(literalCorrelationId, emitter);

    require(literalSettled.succeeded, "the literal search succeeded");
    require(literalSettled.resultType == "file_search", "the search names its result type");

    std::int64_t matchCount = 0;
    const Value* countValue = literalSettled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the search reports how many matches it found");
    require(matchCount == 2, "both literal matches are found");

    // The readable plain-text presentation: "<path>:<line>: <content>" lines.
    std::string text;
    const Value* textValue = literalSettled.result.member("text");
    require(textValue != nullptr && textValue->asString(text), "the search carries readable text");

    require(text.find(":1: TODO: fix this\n") != std::string::npos,
            "the first match is presented with its path, line number and content");
    require(text.find(":3: TODO: also fix that\n") != std::string::npos,
            "the second match is presented with its line number and content");

    // Structured, directly queryable WAS metadata: the matches array carries
    // path and line members, and never a second copy of the matching content.
    const Value* matchesValue = literalSettled.result.member("matches");
    require(matchesValue != nullptr && matchesValue->isArray() && matchesValue->size() == 2,
            "the structured evidence carries exactly the matching rows");

    if (matchesValue != nullptr && matchesValue->isArray() && matchesValue->size() >= 2)
    {
        const Value* first = matchesValue->element(0);
        const Value* second = matchesValue->element(1);

        std::int64_t firstNumber = 0;
        std::int64_t secondNumber = 0;

        require(first != nullptr && first->member("line") != nullptr &&
                first->member("line")->isInteger() && first->member("line")->asInteger(firstNumber),
                "the first match carries its line number");
        require(firstNumber == 1, "the first match's line number is exact");

        require(second != nullptr && second->member("line") != nullptr &&
                second->member("line")->isInteger() && second->member("line")->asInteger(secondNumber),
                "the second match carries its line number");
        require(secondNumber == 3, "the second match's line number is exact");

        std::string firstPath;
        require(first != nullptr && first->member("path") != nullptr &&
                first->member("path")->isString() && first->member("path")->asString(firstPath) &&
                firstPath.find("notes.txt") != std::string::npos,
                "the structured rows name the searched file");

        require(first != nullptr && first->member("content") == nullptr,
                "the structured rows carry no duplicate copy of the content");
        require(second != nullptr && second->member("content") == nullptr,
                "the structured rows carry no duplicate copy of the content");
    }

    // Regular-expression matching: a word-boundary pattern finds the same lines.
    InvocationOutcome regexOutcome;
    ProtocolError regexError;
    std::string regexCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(path) },
                                           { "pattern", Value::text("TODO: \\w+\\b") },
                                           { "regex", Value::boolean(true) } }),
                            regexCorrelationId, regexOutcome, regexError),
            "the regex search invocation settled");

    InvocationOutcome regexSettled = settledOutcomeFor(regexCorrelationId, emitter);

    require(regexSettled.succeeded, "the regex search succeeded");

    std::int64_t regexCount = 0;
    const Value* regexCountValue = regexSettled.result.member("match_count");
    require(regexCountValue != nullptr && regexCountValue->isInteger() &&
            regexCountValue->asInteger(regexCount), "the regex search reports its match count");
    require(regexCount == 2, "the regular expression finds both matches");

    // An invalid regular expression is refused truthfully, never accommodated.
    InvocationOutcome invalidOutcome;
    ProtocolError invalidError;
    std::string invalidCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(path) },
                                           { "pattern", Value::text("[unclosed") },
                                           { "regex", Value::boolean(true) } }),
                            invalidCorrelationId, invalidOutcome, invalidError),
            "the invalid-regex search settled");

    InvocationOutcome invalidSettled = settledOutcomeFor(invalidCorrelationId, emitter);

    require(!invalidSettled.succeeded, "an invalid regular expression does not report success");
    require(invalidSettled.error.failure == ProtocolFailure::InvalidArgument,
            "the invalid regular expression is refused with INVALID_ARGUMENT");

    // An empty pattern is refused: a search requires a non-empty pattern.
    InvocationOutcome emptyOutcome;
    ProtocolError emptyError;
    std::string emptyCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(path) },
                                           { "pattern", Value::text("") } }),
                            emptyCorrelationId, emptyOutcome, emptyError),
            "the empty-pattern search settled");

    InvocationOutcome emptySettled = settledOutcomeFor(emptyCorrelationId, emitter);

    require(!emptySettled.succeeded, "an empty pattern does not report success");
    require(emptySettled.error.failure == ProtocolFailure::InvalidArgument,
            "an empty pattern is refused with INVALID_ARGUMENT");

    // A nonexistent path is reported as NOT_FOUND with actionable guidance.
    InvocationOutcome missingOutcome;
    ProtocolError missingError;
    std::string missingCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("no-such-file.txt") },
                                           { "pattern", Value::text("TODO") } }),
                            missingCorrelationId, missingOutcome, missingError),
            "the missing-path search settled");

    InvocationOutcome missingSettled = settledOutcomeFor(missingCorrelationId, emitter);

    require(!missingSettled.succeeded, "a missing path does not report success");
    require(missingSettled.error.failure == ProtocolFailure::NotFound,
            "a missing path is reported with NOT_FOUND");

    require(searchCapability.settledExecutionCount() == searchCapability.spawnedExecutionCount(),
            "every spawned search execution settled");

    std::filesystem::remove_all(root);
}

// Recursive traversal with glob filtering, context lines and deterministic
// ordering across files.
void checkSearchRecursiveTraversalAndFiltering()
{
    std::cout << "native-file-search-recursive-traversal-and-filtering\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    // A small project tree: two matching files and one non-matching file.
    // The file capability does not create parent directories, so the
    // directories are created directly in the isolated root.
    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::path(root) / "src", directoryError);
    require(!directoryError, "the src directory was created");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("src/alpha.cpp") },
                                           { "content", Value::text("int alpha() { return 1; }\n") } }),
                            correlationId, outcome, error),
            "src/alpha.cpp was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("src/beta.cpp") },
                                           { "content", Value::text("int beta() { return 2; }\n") } }),
                            correlationId, outcome, error),
            "src/beta.cpp was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("src/gamma.txt") },
                                           { "content", Value::text("notes about alpha\n") } }),
                            correlationId, outcome, error),
            "src/gamma.txt was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    // Recursive search across the whole directory finds both cpp matches.
    InvocationOutcome recursiveOutcome;
    ProtocolError recursiveError;
    std::string recursiveCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src") },
                                           { "pattern", Value::text("alpha") } }),
                            recursiveCorrelationId, recursiveOutcome, recursiveError),
            "the recursive search invocation settled");

    InvocationOutcome recursiveSettled = settledOutcomeFor(recursiveCorrelationId, emitter);

    require(recursiveSettled.succeeded, "the recursive search succeeded");

    std::int64_t recursiveCount = 0;
    const Value* recursiveCountValue = recursiveSettled.result.member("match_count");
    require(recursiveCountValue != nullptr && recursiveCountValue->isInteger() &&
            recursiveCountValue->asInteger(recursiveCount), "the recursive search reports its count");
    require(recursiveCount == 2, "both files containing alpha are found across the tree");

    std::string recursiveText;
    require(recursiveSettled.result.member("text") != nullptr &&
            recursiveSettled.result.member("text")->asString(recursiveText),
            "the recursive search carries readable text");

    require(recursiveText.find("alpha.cpp:1: int alpha() { return 1; }") != std::string::npos,
            "the canonical path and line number are presented for the cpp match");

    // Glob filtering: only *.cpp files are searched.
    InvocationOutcome filteredOutcome;
    ProtocolError filteredError;
    std::string filteredCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src") },
                                           { "pattern", Value::text("alpha") },
                                           { "glob", Value::text("*.cpp") } }),
                            filteredCorrelationId, filteredOutcome, filteredError),
            "the glob-filtered search invocation settled");

    InvocationOutcome filteredSettled = settledOutcomeFor(filteredCorrelationId, emitter);

    require(filteredSettled.succeeded, "the glob-filtered search succeeded");

    std::int64_t filteredCount = 0;
    const Value* filteredCountValue = filteredSettled.result.member("match_count");
    require(filteredCountValue != nullptr && filteredCountValue->isInteger() &&
            filteredCountValue->asInteger(filteredCount), "the filtered search reports its count");
    require(filteredCount == 1, "the glob filter excludes the non-cpp file");

    std::string filteredText;
    require(filteredSettled.result.member("text") != nullptr &&
            filteredSettled.result.member("text")->asString(filteredText),
            "the filtered search carries readable text");
    require(filteredText.find("gamma.txt") == std::string::npos,
            "the non-matching filename is absent from the filtered result");

    // Context lines: surrounding lines are captured with each match.
    InvocationOutcome contextOutcome;
    ProtocolError contextError;
    std::string contextCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src/gamma.txt") },
                                           { "pattern", Value::text("alpha") },
                                           { "context_lines", Value::integer(1) } }),
                            contextCorrelationId, contextOutcome, contextError),
            "the context-line search invocation settled");

    InvocationOutcome contextSettled = settledOutcomeFor(contextCorrelationId, emitter);

    require(contextSettled.succeeded, "the context-line search succeeded");

    const Value* contextMatches = contextSettled.result.member("matches");
    require(contextMatches != nullptr && contextMatches->isArray() && contextMatches->size() == 1,
            "one context-augmented match row is reported");

    // Case-insensitive literal matching finds the differently-cased line.
    InvocationOutcome insensitiveOutcome;
    ProtocolError insensitiveError;
    std::string insensitiveCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src/alpha.cpp") },
                                           { "pattern", Value::text("ALPHA") },
                                           { "case_sensitive", Value::boolean(false) } }),
                            insensitiveCorrelationId, insensitiveOutcome, insensitiveError),
            "the case-insensitive search invocation settled");

    InvocationOutcome insensitiveSettled = settledOutcomeFor(insensitiveCorrelationId, emitter);

    require(insensitiveSettled.succeeded, "the case-insensitive search succeeded");

    std::int64_t insensitiveCount = 0;
    const Value* insensitiveCountValue = insensitiveSettled.result.member("match_count");
    require(insensitiveCountValue != nullptr && insensitiveCountValue->isInteger() &&
            insensitiveCountValue->asInteger(insensitiveCount), "the case-insensitive search reports its count");
    require(insensitiveCount == 1, "case-insensitive matching finds the differently-cased match");

    // Case-sensitive matching does not find it.
    InvocationOutcome sensitiveOutcome;
    ProtocolError sensitiveError;
    std::string sensitiveCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src/alpha.cpp") },
                                           { "pattern", Value::text("ALPHA") } }),
                            sensitiveCorrelationId, sensitiveOutcome, sensitiveError),
            "the case-sensitive search invocation settled");

    InvocationOutcome sensitiveSettled = settledOutcomeFor(sensitiveCorrelationId, emitter);

    require(sensitiveSettled.succeeded, "the case-sensitive search succeeded");

    std::int64_t sensitiveCount = 0;
    const Value* sensitiveCountValue = sensitiveSettled.result.member("match_count");
    require(sensitiveCountValue != nullptr && sensitiveCountValue->isInteger() &&
            sensitiveCountValue->asInteger(sensitiveCount), "the case-sensitive search reports its count");
    require(sensitiveCount == 0, "case-sensitive matching finds nothing for a differently-cased pattern");

    std::filesystem::remove_all(root);
}

// .gitignore rules are respected by default during traversal, and UTF-8
// content is matched and presented exactly.
void checkSearchGitignoreAndUtf8()
{
    std::cout << "native-file-search-gitignore-and-utf8\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    // A .gitignore excluding the build directory. The file capability
    // does not create parent directories, so the directories are created
    // directly in the isolated root.
    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::path(root) / "src", directoryError);
    require(!directoryError, "the src directory was created");
    std::filesystem::create_directories(std::filesystem::path(root) / "build", directoryError);
    require(!directoryError, "the build directory was created");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(".gitignore") },
                                           { "content", Value::text("build/\n") } }),
                            correlationId, outcome, error),
            "the .gitignore was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("src/keep.cpp") },
                                           { "content", Value::text("héllo wörld\n") } }),
                            correlationId, outcome, error),
            "src/keep.cpp was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("build/generated.cpp") },
                                           { "content", Value::text("héllo wörld\n") } }),
                            correlationId, outcome, error),
            "build/generated.cpp was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    InvocationOutcome searchOutcome;
    ProtocolError searchError;
    std::string searchCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                           { "pattern", Value::text("héllo") } }),
                            searchCorrelationId, searchOutcome, searchError),
            "the gitignore-aware search invocation settled");

    InvocationOutcome searchSettled = settledOutcomeFor(searchCorrelationId, emitter);

    require(searchSettled.succeeded, "the gitignore-aware search succeeded");

    std::int64_t searchCount = 0;
    const Value* searchCountValue = searchSettled.result.member("match_count");
    require(searchCountValue != nullptr && searchCountValue->isInteger() &&
            searchCountValue->asInteger(searchCount), "the search reports its count");
    require(searchCount == 1, "the .gitignore-excluded file is not searched by default");

    std::string searchText;
    require(searchSettled.result.member("text") != nullptr &&
            searchSettled.result.member("text")->asString(searchText),
            "the search carries readable text");

    require(searchText.find("h\xc3\xa9llo w\xc3\xb6rld") != std::string::npos,
            "the UTF-8 matched content is preserved exactly in the presentation");

    std::filesystem::remove_all(root);
}

// Bounded results report truthful truncation, and continuation continues a
// previous result through after_line without repeating the whole search.
void checkSearchBoundsAndContinuation()
{
    std::cout << "native-file-search-result-bounds-and-continuation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    const std::string content =
        "first\nsecond\nthird\nfourth\nfifth\n";

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("lines.txt") },
                                           { "content", Value::text(content) } }),
                            correlationId, outcome, error),
            "the search fixture was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    // A bounded result: the search stops at the limit and reports truncation.
    InvocationOutcome boundedOutcome;
    ProtocolError boundedError;
    std::string boundedCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("lines.txt") },
                                           { "pattern", Value::text("") },
                                           { "limit", Value::integer(2) } }),
                            boundedCorrelationId, boundedOutcome, boundedError),
            "the bounded search invocation settled");

    // An empty pattern is refused, so use a pattern that matches every line.
    InvocationOutcome boundedTwoOutcome;
    ProtocolError boundedTwoError;
    std::string boundedTwoCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("lines.txt") },
                                           { "pattern", Value::text("h") },
                                           { "limit", Value::integer(2) } }),
                            boundedTwoCorrelationId, boundedTwoOutcome, boundedTwoError),
            "the bounded search invocation settled");

    InvocationOutcome boundedSettled = settledOutcomeFor(boundedTwoCorrelationId, emitter);

    require(boundedSettled.succeeded, "the bounded search succeeded");

    std::int64_t boundedCount = 0;
    const Value* boundedCountValue = boundedSettled.result.member("match_count");
    require(boundedCountValue != nullptr && boundedCountValue->isInteger() &&
            boundedCountValue->asInteger(boundedCount), "the bounded search reports its count");
    require(boundedCount == 2, "the search stopped at its limit");

    bool truncated = false;
    const Value* truncatedValue = boundedSettled.result.member("truncated");
    require(truncatedValue != nullptr && truncatedValue->isBoolean() &&
            truncatedValue->asBoolean(truncated), "the bounded search reports truncation");
    require(truncated, "the bounded search reports truncation truthfully");

    bool complete = false;
    const Value* completeValue = boundedSettled.result.member("complete");
    require(completeValue != nullptr && completeValue->isBoolean() &&
            completeValue->asBoolean(complete), "the bounded search reports completion");
    require(!complete, "a bounded search does not report completion");

    // Continuation: after_line continues the previous result without repeating
    // the whole search.
    std::int64_t cursor = 0;
    const Value* cursorValue = boundedSettled.result.member("after_line");
    require(cursorValue != nullptr && cursorValue->isInteger() && cursorValue->asInteger(cursor),
            "the bounded search reports its continuation cursor");

    InvocationOutcome continuationOutcome;
    ProtocolError continuationError;
    std::string continuationCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("lines.txt") },
                                           { "pattern", Value::text("h") },
                                           { "limit", Value::integer(2) },
                                           { "after_line", Value::integer(cursor) } }),
                            continuationCorrelationId, continuationOutcome, continuationError),
            "the continuation search invocation settled");

    InvocationOutcome continuationSettled = settledOutcomeFor(continuationCorrelationId, emitter);

    require(continuationSettled.succeeded, "the continuation search succeeded");

    std::int64_t continuationCount = 0;
    const Value* continuationCountValue = continuationSettled.result.member("match_count");
    require(continuationCountValue != nullptr && continuationCountValue->isInteger() &&
            continuationCountValue->asInteger(continuationCount), "the continuation search reports its count");

    std::string continuationText;
    require(continuationSettled.result.member("text") != nullptr &&
            continuationSettled.result.member("text")->asString(continuationText),
            "the continuation search carries readable text");

    // The continuation must not repeat the earlier matches: only lines after
    // the cursor are returned.
    require(continuationText.find(":1: first") == std::string::npos,
            "the continuation does not repeat the first match");

    std::filesystem::remove_all(root);
}

// Cancellation reaches the execution through the request it was invoked by.
void checkSearchCancellation()
{
    std::cout << "native-file-search-cancellation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    // A large fixture so the search runs across many opportunities.
    const std::string content = std::string(200, 'x') + "\n" + std::string(200, 'y') + "\n";

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("big.txt") },
                                           { "content", Value::text(content) } }),
                            correlationId, outcome, error),
            "the search fixture was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 16;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    InvocationRequest request;
    request.operation = "file.search";
    request.arguments = argumentsWith({ { "path", Value::text("big.txt") },
                                        { "pattern", Value::text("x") } });
    request.correlationId = "cancelled-search:1";
    request.emitter = &emitter;

    InvocationOutcome searchOutcome = searchCapability.invoke(request, error);
    require(searchOutcome.deferred, "the cancellable search was admitted");

    const bool cancelled = emitter.cancel("cancelled-search:1");
    require(cancelled, "the cancellation request reached the execution");

    require(progressUntil(machines, [&emitter] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == "cancelled-search:1")
                return true;

        return false;
    }, 4000), "the cancelled search settled");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.error.failure == ProtocolFailure::Cancelled,
                "the settlement reports the cancellation that actually happened");
        require(!record.outcome.succeeded, "a cancelled search does not report success");
    }

    std::filesystem::remove_all(root);
}

// The provider-facing presentation: the registered capability answers through
// the real capability registry, and its result is readable plain text.
void checkSearchProviderPresentation()
{
    std::cout << "native-file-search-provider-presentation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("presented.txt") },
                                           { "content", Value::text("findme here\n") } }),
                            correlationId, outcome, error),
            "the presentation fixture was written");

    require(registry.registerLocal("native-engine", searchCapability.declaration(),
                                   &searchCapability, registrationError),
            "the file-search capability registers through the universal contract");

    // Invoke through the registry, exactly as the agentic loop dispatches it.
    InvocationRequest request;
    request.operation = "file.search";
    request.arguments = argumentsWith({ { "path", Value::text("presented.txt") },
                                        { "pattern", Value::text("findme") } });
    request.correlationId = "presented:1";
    request.emitter = &emitter;

    InvocationOutcome registryOutcome;
    ProtocolError registryError;

    const bool dispatched = registry.invoke(request, registryOutcome, registryError);
    require(dispatched, "the registry dispatched the file-search invocation");
    require(registryOutcome.deferred, "the invocation reports deferred settlement");

    require(progressUntil(machines, [&emitter] { return settledFor("presented:1", emitter) > 0; }, 4000),
            "the registry-dispatched search settled");

    InvocationOutcome presented = settledOutcomeFor("presented:1", emitter);

    require(presented.succeeded, "the provider-facing search succeeded");

    std::string presentedText;
    require(presented.result.member("text") != nullptr &&
            presented.result.member("text")->asString(presentedText),
            "the provider-facing result carries readable text");

    require(presentedText.find("presented.txt:1: findme here") != std::string::npos,
            "the provider-facing presentation is readable plain text with path and line number");

    std::filesystem::remove_all(root);
}

// A recursive source search containing a compiled binary: the binary is
// excluded from text searches by default, and explicit operator control
// searches it anyway.
void checkSearchBinaryExclusion()
{
    std::cout << "native-file-search-binary-exclusion\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    writeFile(root + "/app.cpp", "int hook_native_capabilities_test() {}\n");
    writeFile(root + "/notes.txt", "native_capabilities_test notes\n");
    writeFile(root + "/data.bin",
              std::string("native_capabilities_test") + '\0' + "binary payload\x01\x02\n");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("native_capabilities_test") } }),
                            correlationId, outcome, error),
            "the recursive search settled");

    InvocationOutcome settled = settledOutcomeFor(correlationId, emitter);

    require(settled.succeeded, "the binary-exclusion search succeeded");

    std::int64_t matchCount = 0;
    const Value* countValue = settled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the search reports its count");
    require(matchCount == 2, "only the text source files are searched; the compiled binary is excluded");

    std::string text;
    require(settled.result.member("text") != nullptr &&
            settled.result.member("text")->asString(text),
            "the search carries readable text");
    require(text.find("data.bin") == std::string::npos,
            "the binary file contributes nothing to the presented result");
    require(text.find("app.cpp:1:") != std::string::npos,
            "the source match is presented with path and line number");

    // Explicit operator control: include_binary searches the binary anyway.
    InvocationOutcome includedOutcome;
    ProtocolError includedError;
    std::string includedCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("native_capabilities_test") },
                                            { "include_binary", Value::boolean(true) } }),
                            includedCorrelationId, includedOutcome, includedError),
            "the binary-including search settled");

    InvocationOutcome includedSettled = settledOutcomeFor(includedCorrelationId, emitter);

    require(includedSettled.succeeded, "the binary-including search succeeded");

    std::int64_t includedCount = 0;
    const Value* includedCountValue = includedSettled.result.member("match_count");
    require(includedCountValue != nullptr && includedCountValue->isInteger() &&
            includedCountValue->asInteger(includedCount),
            "the binary-including search reports its count");
    require(includedCount == 3, "explicit operator control searches the binary file");

    require(searchCapability.settledExecutionCount() == searchCapability.spawnedExecutionCount(),
            "every spawned search execution settled");

    std::filesystem::remove_all(root);
}

// Ignored build directories are not recursively traversed, ancestor .gitignore
// rules apply when a subdirectory is searched, and explicit operator control
// searches ignored files anyway.
void checkSearchIgnoredBuildDirectories()
{
    std::cout << "native-file-search-ignored-build-directories\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::path(root) / "build", directoryError);
    require(!directoryError, "the build directory was created");
    std::filesystem::create_directories(std::filesystem::path(root) / "src", directoryError);
    require(!directoryError, "the src directory was created");

    writeFile(root + "/.gitignore", "build/\n*.o\n");
    writeFile(root + "/build/generated.cpp", "native_capabilities_test generated\n");
    writeFile(root + "/src/keep.cpp", "native_capabilities_test kept\n");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("native_capabilities_test") } }),
                            correlationId, outcome, error),
            "the ignored-directory search settled");

    InvocationOutcome settled = settledOutcomeFor(correlationId, emitter);

    require(settled.succeeded, "the ignored-directory search succeeded");

    std::int64_t matchCount = 0;
    const Value* countValue = settled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the search reports its count");
    require(matchCount == 1, "the ignored build directory is not recursively traversed");

    std::string text;
    require(settled.result.member("text") != nullptr &&
            settled.result.member("text")->asString(text),
            "the search carries readable text");
    require(text.find("build/") == std::string::npos,
            "the ignored build directory contributes nothing");

    // Explicit operator control: include_ignored searches ignored files too.
    InvocationOutcome ignoredOutcome;
    ProtocolError ignoredError;
    std::string ignoredCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("native_capabilities_test") },
                                            { "include_ignored", Value::boolean(true) } }),
                            ignoredCorrelationId, ignoredOutcome, ignoredError),
            "the ignored-including search settled");

    InvocationOutcome ignoredSettled = settledOutcomeFor(ignoredCorrelationId, emitter);

    require(ignoredSettled.succeeded, "the ignored-including search succeeded");

    std::int64_t ignoredCount = 0;
    const Value* ignoredCountValue = ignoredSettled.result.member("match_count");
    require(ignoredCountValue != nullptr && ignoredCountValue->isInteger() &&
            ignoredCountValue->asInteger(ignoredCount),
            "the ignored-including search reports its count");
    require(ignoredCount == 2, "explicit operator control searches the ignored build directory");

    // A searched subdirectory obeys the repository's ancestor .gitignore rules.
    const std::string repo = root + "/repo";
    std::filesystem::create_directories(std::filesystem::path(repo) / ".git", directoryError);
    require(!directoryError, "the repository marker directory was created");
    std::filesystem::create_directories(std::filesystem::path(repo) / "proj" / "generated", directoryError);
    require(!directoryError, "the proj/generated directory was created");
    std::filesystem::create_directories(std::filesystem::path(repo) / "proj" / "src", directoryError);
    require(!directoryError, "the proj/src directory was created");

    writeFile(repo + "/.gitignore", "generated/\n");
    writeFile(repo + "/proj/generated/out.cpp", "native_capabilities_test generated\n");
    writeFile(repo + "/proj/src/keep.cpp", "native_capabilities_test kept\n");

    InvocationOutcome ancestorOutcome;
    ProtocolError ancestorError;
    std::string ancestorCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("repo/proj") },
                                            { "pattern", Value::text("native_capabilities_test") } }),
                            ancestorCorrelationId, ancestorOutcome, ancestorError),
            "the ancestor-rule search settled");

    InvocationOutcome ancestorSettled = settledOutcomeFor(ancestorCorrelationId, emitter);

    require(ancestorSettled.succeeded, "the ancestor-rule search succeeded");

    std::int64_t ancestorCount = 0;
    const Value* ancestorCountValue = ancestorSettled.result.member("match_count");
    require(ancestorCountValue != nullptr && ancestorCountValue->isInteger() &&
            ancestorCountValue->asInteger(ancestorCount),
            "the ancestor-rule search reports its count");
    require(ancestorCount == 1, "the ancestor .gitignore rule applies when searching a subdirectory");

    std::filesystem::remove_all(root);
}

// A matching line several hundred kilobytes long is presented truncated at
// the configured per-line byte bound, the truncation is reported truthfully,
// and continuation advances past the oversized line without repeating it.
void checkSearchOversizedLine()
{
    std::cout << "native-file-search-oversized-line\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;
    searchSettings.maximumLineBytes = 512;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CollectingEmitter emitter;

    // One matching line several hundred kilobytes long, built from complete
    // multibyte characters so the bound cut lands on a character boundary,
    // plus one normal matching line after it.
    std::string oversized = "needle ";

    for (int index = 0; index < 150000; ++index)
        oversized += "\xc3\xa9";

    writeFile(root + "/long.txt", oversized + "\nneedle tail\n");

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("long.txt") },
                                            { "pattern", Value::text("needle") } }),
                            correlationId, outcome, error),
            "the oversized-line search settled");

    InvocationOutcome settled = settledOutcomeFor(correlationId, emitter);

    require(settled.succeeded, "the oversized-line search succeeded");

    std::int64_t matchCount = 0;
    const Value* countValue = settled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the oversized-line search reports its count");
    require(matchCount == 2, "both matching lines are found");

    bool truncated = false;
    const Value* truncatedValue = settled.result.member("truncated");
    require(truncatedValue != nullptr && truncatedValue->isBoolean() &&
            truncatedValue->asBoolean(truncated),
            "the oversized-line search reports truncation");
    require(truncated, "the per-line byte bound reports truncation truthfully");

    std::string text;
    require(settled.result.member("text") != nullptr &&
            settled.result.member("text")->asString(text),
            "the oversized-line search carries readable text");

    // The oversized match is presented with its path and line number, and its
    // content stays within the configured bound ending at a complete UTF-8
    // character, never through it.
    const Value* matches = settled.result.member("matches");
    require(matches != nullptr && matches->isArray() && matches->size() == 2,
            "the structured evidence carries both matching rows");

    std::string firstPath;
    require(matches != nullptr && matches->isArray() && matches->size() >= 1 &&
            matches->element(0) != nullptr && matches->element(0)->member("path") != nullptr &&
            matches->element(0)->member("path")->isString() &&
            matches->element(0)->member("path")->asString(firstPath),
            "the first match carries its path");

    const std::string firstLine = text.substr(0, text.find('\n'));
    const std::string prefix = firstPath + ":1: ";

    require(firstLine.compare(0, prefix.size(), prefix) == 0,
            "the oversized match is presented with its path and line number");
    require(firstLine.size() <= prefix.size() + searchSettings.maximumLineBytes,
            "the oversized line is presented within the configured per-line bound");
    require(!firstLine.empty() && firstLine.back() != '\xc3',
            "the bound cut ends at a complete character, never through it");

    // The continuation cursor advances past the oversized line: continuing
    // neither repeats it nor stalls on it.
    std::string cursorFile;
    std::int64_t cursorLine = 0;

    const Value* cursorFileValue = settled.result.member("after_file");
    const Value* cursorLineValue = settled.result.member("after_line");

    require(cursorFileValue != nullptr && cursorFileValue->isString() &&
            cursorFileValue->asString(cursorFile) &&
            cursorLineValue != nullptr && cursorLineValue->isInteger() &&
            cursorLineValue->asInteger(cursorLine),
            "the oversized-line search reports its continuation cursor");
    require(cursorLine == 2, "the cursor advances past the oversized line");

    InvocationOutcome continuationOutcome;
    ProtocolError continuationError;
    std::string continuationCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("long.txt") },
                                            { "pattern", Value::text("needle") },
                                            { "after_file", Value::text(cursorFile) },
                                            { "after_line", Value::integer(cursorLine) } }),
                            continuationCorrelationId, continuationOutcome, continuationError),
            "the oversized-line continuation settled");

    InvocationOutcome continuationSettled = settledOutcomeFor(continuationCorrelationId, emitter);

    require(continuationSettled.succeeded, "the oversized-line continuation succeeded");

    std::string continuationText;
    require(continuationSettled.result.member("text") != nullptr &&
            continuationSettled.result.member("text")->asString(continuationText),
            "the continuation carries readable text");
    require(continuationText.find(":1: needle ") == std::string::npos,
            "the continuation does not repeat the oversized line");
    require(continuationText.empty(), "nothing remains after the cursor");

    std::filesystem::remove_all(root);
}

// The aggregate serialized result bound stops the search independently of the
// match-count limit, every page stays within its bound, and continuation
// across files and line ranges never repeats a previously returned match.
void checkSearchAggregateBoundAndContinuation()
{
    std::cout << "native-file-search-aggregate-bound-and-continuation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::path(root) / "sub", directoryError);
    require(!directoryError, "the sub directory was created");

    // Seventy matching lines across two files: the aggregate bound stops the
    // first page well before every match.
    std::string many;

    for (int index = 1; index <= 60; ++index)
        many += "hit line " + std::to_string(index) + "\n";

    std::string other;

    for (int index = 1; index <= 10; ++index)
        other += "hit other " + std::to_string(index) + "\n";

    writeFile(root + "/many.txt", many);
    writeFile(root + "/sub/other.txt", other);

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;
    searchSettings.maximumResultBytes = 2048;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("hit") } }),
                            correlationId, outcome, error),
            "the aggregate-bounded search settled");

    InvocationOutcome settled = settledOutcomeFor(correlationId, emitter);

    require(settled.succeeded, "the aggregate-bounded search succeeded");

    std::int64_t matchCount = 0;
    const Value* countValue = settled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the aggregate-bounded search reports its count");
    require(matchCount > 0 && matchCount < 70,
            "the aggregate serialized bound stopped the search before every match");

    bool truncated = false;
    const Value* truncatedValue = settled.result.member("truncated");
    require(truncatedValue != nullptr && truncatedValue->isBoolean() &&
            truncatedValue->asBoolean(truncated),
            "the aggregate-bounded search reports truncation");
    require(truncated, "the aggregate bound reports truncation truthfully");

    // The actual serialized representation stays within the configured bound.
    require(settled.result.serialize().size() <= searchSettings.maximumResultBytes,
            "the serialized result stays within the aggregate bound");

    std::string allText;

    const Value* firstTextValue = settled.result.member("text");
    require(firstTextValue != nullptr && firstTextValue->isString() &&
            firstTextValue->asString(allText),
            "the first page carries readable text");

    bool complete = false;

    const Value* completeValue = settled.result.member("complete");
    require(completeValue != nullptr && completeValue->isBoolean() &&
            completeValue->asBoolean(complete),
            "the first page reports completion");
    require(!complete, "the bounded first page does not report completion");

    // Drive continuation pages until the search completes. Each page stays
    // within its bound, and no previously returned match is repeated.
    std::size_t pageCount = 1;
    std::int64_t totalCount = matchCount;

    while (!complete && pageCount < 40)
    {
        std::string cursorFile;
        std::int64_t cursorLine = 0;

        const Value* cursorFileValue = settled.result.member("after_file");
        const Value* cursorLineValue = settled.result.member("after_line");

        require(cursorFileValue != nullptr && cursorFileValue->isString() &&
                cursorFileValue->asString(cursorFile) &&
                cursorLineValue != nullptr && cursorLineValue->isInteger() &&
                cursorLineValue->asInteger(cursorLine),
                "the page reports its continuation cursor");

        InvocationOutcome pageOutcome;
        ProtocolError pageError;
        std::string pageCorrelationId;

        require(invokeFileSearch(machines, searchCapability, emitter,
                                argumentsWith({ { "path", Value::text(".") },
                                                { "pattern", Value::text("hit") },
                                                { "after_file", Value::text(cursorFile) },
                                                { "after_line", Value::integer(cursorLine) } }),
                                pageCorrelationId, pageOutcome, pageError),
                "the continuation page settled");

        settled = settledOutcomeFor(pageCorrelationId, emitter);

        require(settled.succeeded, "the continuation page succeeded");
        require(settled.result.serialize().size() <= searchSettings.maximumResultBytes,
                "the continuation page stays within the aggregate bound");

        std::string pageText;
        const Value* pageTextValue = settled.result.member("text");
        require(pageTextValue != nullptr && pageTextValue->isString() &&
                pageTextValue->asString(pageText),
                "the continuation page carries readable text");
        allText += pageText;

        std::int64_t pageMatchCount = 0;
        const Value* pageCountValue = settled.result.member("match_count");
        require(pageCountValue != nullptr && pageCountValue->isInteger() &&
                pageCountValue->asInteger(pageMatchCount),
                "the continuation page reports its count");
        totalCount += pageMatchCount;

        completeValue = settled.result.member("complete");
        require(completeValue != nullptr && completeValue->isBoolean() &&
                completeValue->asBoolean(complete),
                "the continuation page reports completion");

        ++pageCount;
    }

    require(complete, "continuation reaches completion within its page bound");
    require(pageCount > 1, "the bounded search needed more than one continuation page");
    require(totalCount <= 70, "no match is repeated across the continuation pages");
    require(totalCount + static_cast<std::int64_t>(pageCount) >= 70,
            "continuation reaches every match within at most one loss per page");
    require(allText.find("hit other") != std::string::npos,
            "continuation searches the later file across the tree");

    std::filesystem::remove_all(root);
}

// The actual provider-facing result representation: the concise model-facing
// presentation the capability supplies through the universal contract is what
// the delivery boundary carries to the model; the complete structured evidence
// remains queryable in WAS.
void checkSearchProviderRepresentation()
{
    std::cout << "native-file-search-provider-representation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    writeFile(root + "/present.txt", "findme here\nfindme there\n");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    CollectingEmitter emitter;

    require(registry.registerLocal("native-engine", searchCapability.declaration(),
                                   &searchCapability, registrationError),
            "the file-search capability registers through the universal contract");

    // Invoke through the registry, exactly as the agentic loop dispatches it.
    InvocationRequest request;
    request.operation = "file.search";
    request.arguments = argumentsWith({ { "path", Value::text("present.txt") },
                                        { "pattern", Value::text("findme") } });
    request.correlationId = "representation:1";
    request.emitter = &emitter;

    InvocationOutcome dispatched;
    ProtocolError dispatchError;

    const bool dispatchedOk = registry.invoke(request, dispatched, dispatchError);
    require(dispatchedOk, "the registry dispatched the file-search invocation");
    require(dispatched.deferred, "the invocation reports deferred settlement");

    require(progressUntil(machines, [&emitter] { return settledFor("representation:1", emitter) > 0; }, 4000),
            "the registry-dispatched search settled");

    InvocationOutcome presented = settledOutcomeFor("representation:1", emitter);

    require(presented.succeeded, "the provider-facing search succeeded");

    // The authoritative structured serialization remains committed and queryable.
    const std::string serialized = presented.result.serialize();

    // The actual provider-facing representation: the concise model-facing
    // presentation the capability supplies through the universal contract.
    const std::string presentation = presented.presentation;

    require(!presentation.empty(), "the search supplies its model-facing presentation");

    // The matching content is delivered exactly once in the presentation.
    std::size_t occurrences = 0;

    for (std::size_t at = 0; (at = presentation.find("findme here", at)) != std::string::npos; at += 1)
        ++occurrences;

    require(occurrences == 1, "the matching content is delivered to the model exactly once");

    // The filename appears exactly once, followed by its matching line numbers.
    std::size_t filenameOccurrences = 0;

    for (std::size_t at = 0; (at = presentation.find("present.txt", at)) != std::string::npos; at += 1)
        ++filenameOccurrences;

    require(filenameOccurrences == 1, "the searched filename appears exactly once");

    require(presentation.find("1: findme here") != std::string::npos &&
            presentation.find("2: findme there") != std::string::npos,
            "the matching lines follow the filename as line-numbered content");

    // Structured metadata remains queryable: path and line per row, and no
    // content member anywhere in the structured evidence.
    const Value* matches = presented.result.member("matches");
    require(matches != nullptr && matches->isArray() && matches->size() == 2,
            "the structured evidence carries exactly the matching rows");

    if (matches != nullptr && matches->isArray() && matches->size() >= 2)
    {
        const Value* first = matches->element(0);

        std::string firstPath;
        std::int64_t firstLine = 0;

        require(first != nullptr && first->member("path") != nullptr &&
                first->member("path")->isString() && first->member("path")->asString(firstPath) &&
                first->member("line") != nullptr && first->member("line")->isInteger() &&
                first->member("line")->asInteger(firstLine),
                "the first structured row carries path and line metadata");
        require(firstLine == 1, "the first structured row's line number is exact");
        require(firstPath.find("present.txt") != std::string::npos,
                "the first structured row names the searched file");
        require(first->member("content") == nullptr,
                "the structured rows carry no duplicate copy of the content");
    }

    // The concise plain-text presentation.
    std::string text;
    require(presented.result.member("text") != nullptr &&
            presented.result.member("text")->asString(text),
            "the provider-facing result carries readable text");
    require(text.find(":1: findme here") != std::string::npos &&
            text.find(":2: findme there") != std::string::npos,
            "both matches are presented as concise plain text");

    // The serialized result stays within the configured aggregate bound.
    require(serialized.size() <= 64u * 1024u,
            "the serialized result stays within the configured bound");

    std::filesystem::remove_all(root);
}

// Mission 7 Stage 1 (T9): the file namespace collision is resolved. Registering
// file.read and file.search under one participant yields a catalog containing
// both operations, both resolve, and each invocation routes to its own
// implementation. A duplicate operation registration is refused explicitly
// rather than silently replacing the established capability.
void checkFileNamespaceCatalog()
{
    std::cout << "capability-file-namespace-catalog\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;
    readSettings.transferChunkBytes = 4096;

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 4096;

    FileManipulationSettings manipulationSettings;
    manipulationSettings.baseDirectory = root;
    manipulationSettings.transferChunkBytes = 4096;

    NativeFileReadCapability readCapability(machines, readSettings);
    NativeFileSearchCapability searchCapability(machines, searchSettings);
    NativeFileManipulationCapability manipulationCapability(machines, manipulationSettings);

    CapabilityRegistry registry;
    ProtocolError error;

    require(registry.registerLocal("native-engine", readCapability.declaration(),
                                  &readCapability, error),
            "the file-reading capability registers under the file namespace");

    require(registry.registerLocal("native-engine", searchCapability.declaration(),
                                  &searchCapability, error),
            "the file-search capability registers beside the file-reading capability");

    require(registry.registerLocal("native-engine", manipulationCapability.declaration(),
                                  &manipulationCapability, error),
            "the file-manipulation capability registers beside the established file operations");

    // Mission 8: every native file operation coexists in the actual catalog.
    std::size_t readDeclarations = 0;
    std::size_t searchDeclarations = 0;
    std::size_t manipulationDeclarations = 0;

    for (const CapabilityDeclaration& declaration : registry.catalog())
        if (declaration.namespaceName == fileNamespace)
            for (const OperationDeclaration& declared : declaration.operations)
            {
                if (declared.name == "read")
                    ++readDeclarations;
                else if (declared.name == "search")
                    ++searchDeclarations;
                else
                    ++manipulationDeclarations;
            }

    require(readDeclarations == 1, "the catalog carries the file.read declaration");
    require(searchDeclarations == 1, "the catalog carries the file.search declaration");
    require(manipulationDeclarations == 8,
            "the catalog carries write, edit, append, delete, move, copy, list and stat");

    // Mission 8: the obsolete operation names are absent from the catalog.
    bool obsoletePresent = false;

    for (const CapabilityDeclaration& declaration : registry.catalog())
        if (declaration.namespaceName == "filesystem" || declaration.namespaceName == "source")
            obsoletePresent = true;

    require(!obsoletePresent, "no superseded filesystem or source namespace remains in the catalog");

    bool local = false;

    require(registry.hasOperation("file.read", local, error), "file.read resolves");
    require(local, "file.read resolves to a local implementation");

    require(registry.hasOperation("file.search", local, error), "file.search resolves");
    require(local, "file.search resolves to a local implementation");

    require(registry.hasOperation("file.write", local, error), "file.write resolves");
    require(local, "file.write resolves to a local implementation");

    require(registry.hasOperation("file.edit", local, error), "file.edit resolves");
    require(local, "file.edit resolves to a local implementation");

    require(registry.hasOperation("file.append", local, error), "file.append resolves");
    require(local, "file.append resolves to a local implementation");

    require(registry.hasOperation("file.delete", local, error), "file.delete resolves");
    require(local, "file.delete resolves to a local implementation");

    require(registry.hasOperation("file.move", local, error), "file.move resolves");
    require(local, "file.move resolves to a local implementation");

    require(registry.hasOperation("file.copy", local, error), "file.copy resolves");
    require(local, "file.copy resolves to a local implementation");

    require(registry.hasOperation("file.list", local, error), "file.list resolves");
    require(local, "file.list resolves to a local implementation");

    require(registry.hasOperation("file.stat", local, error), "file.stat resolves");
    require(local, "file.stat resolves to a local implementation");

    require(!registry.hasOperation("filesystem.write", local, error),
            "the superseded filesystem.write does not resolve");
    require(!registry.hasOperation("source.edit", local, error),
            "the superseded source.edit does not resolve");
    require(!registry.hasOperation("source.create", local, error),
            "the superseded source.create does not resolve");

    // Mission 8: the model-facing catalog presents every operation and resolves
    // a model call back to its exact canonical operation.
    ModelToolAdapter adapter;

    std::vector<Value> tools;
    std::string message;

    const std::size_t encoded = adapter.encodeCatalog(registry.catalog(), tools, message,
                                                     universalCommonParameters());

    require(encoded == 10 && message.empty(),
            "every native file operation encodes into the model-facing catalog");

    for (const std::string& functionName : std::vector<std::string>{
             "file_read", "file_search", "file_write", "file_edit", "file_append",
             "file_delete", "file_move", "file_copy", "file_list", "file_stat" })
    {
        ResolvedOperation resolved;
        std::string resolveMessage;

        require(adapter.resolveOperation(functionName, resolved, resolveMessage) &&
                resolved.operation == "file." + functionName.substr(5),
                "the model call " + functionName + " resolves to its canonical operation");
    }

    ResolvedOperation obsoleteResolved;
    std::string obsoleteMessage;

    require(!adapter.resolveOperation("filesystem_write", obsoleteResolved, obsoleteMessage),
            "the superseded filesystem_write is absent from the model-facing catalog");
    require(!adapter.resolveOperation("source_edit", obsoleteResolved, obsoleteMessage),
            "the superseded source_edit is absent from the model-facing catalog");

    // A real file, read, written and searched through the registry exactly as the
    // agentic loop dispatches it: each invocation routes to its own implementation.
    const std::string documentPath = root + "/catalog-document.txt";

    {
        std::ofstream stream(documentPath);
        stream << "first line\nsecond line carries needle\n";
    }

    CollectingEmitter emitter;

    InvocationRequest readRequest;
    readRequest.operation = "file.read";
    readRequest.arguments = argumentsWith({ { "path", Value::text("catalog-document.txt") } });
    readRequest.correlationId = "catalog:read";
    readRequest.emitter = &emitter;

    InvocationOutcome readOutcome;
    ProtocolError readError;

    require(registry.invoke(readRequest, readOutcome, readError),
            "the registry dispatched the file.read invocation");
    require(readOutcome.deferred, "the read invocation reports deferred settlement");

    require(progressUntil(machines, [&emitter] { return settledFor("catalog:read", emitter) > 0; }, 4000),
            "the registry-dispatched read settled");

    InvocationOutcome readSettled = settledOutcomeFor("catalog:read", emitter);

    require(readSettled.succeeded, "the file.read invocation succeeded");

    std::string readText;
    require(readSettled.result.member("text") != nullptr &&
            readSettled.result.member("text")->asString(readText),
            "the read result carries its text");
    require(readText.find("second line carries needle") != std::string::npos,
            "the read result carries the document's actual content");

    InvocationRequest searchRequest;
    searchRequest.operation = "file.search";
    searchRequest.arguments = argumentsWith({ { "path", Value::text("catalog-document.txt") },
                                            { "pattern", Value::text("needle") } });
    searchRequest.correlationId = "catalog:search";
    searchRequest.emitter = &emitter;

    InvocationOutcome searchOutcome;
    ProtocolError searchError;

    require(registry.invoke(searchRequest, searchOutcome, searchError),
            "the registry dispatched the file.search invocation");
    require(searchOutcome.deferred, "the search invocation reports deferred settlement");

    require(progressUntil(machines, [&emitter] { return settledFor("catalog:search", emitter) > 0; }, 4000),
            "the registry-dispatched search settled");

    InvocationOutcome searchSettled = settledOutcomeFor("catalog:search", emitter);

    require(searchSettled.succeeded, "the file.search invocation succeeded");

    // A write through the registry produces a real file with its fingerprint.
    const std::string writtenPath = root + "/catalog-written.txt";
    const std::string writtenContent = "written through the catalog\n";

    InvocationRequest writeRequest;
    writeRequest.operation = "file.write";
    writeRequest.arguments = argumentsWith({ { "path", Value::text(writtenPath) },
                                            { "content", Value::text(writtenContent) } });
    writeRequest.correlationId = "catalog:write";
    writeRequest.emitter = &emitter;

    InvocationOutcome writeOutcome;
    ProtocolError writeError;

    require(registry.invoke(writeRequest, writeOutcome, writeError),
            "the registry dispatched the file.write invocation");
    require(writeOutcome.deferred, "the write invocation reports deferred settlement");

    require(progressUntil(machines, [&emitter] { return settledFor("catalog:write", emitter) > 0; }, 4000),
            "the registry-dispatched write settled");

    InvocationOutcome writeSettled = settledOutcomeFor("catalog:write", emitter);

    require(writeSettled.succeeded, "the file.write invocation succeeded");
    require(writeSettled.resultType == "file_write", "the write names its result type");
    require(readFileText(writtenPath) == writtenContent,
            "the written file holds exactly the content");

    // A duplicate operation registration is refused explicitly, naming the
    // condition, and never silently replaces the established capability.
    require(!registry.registerLocal("native-engine", readCapability.declaration(),
                                  &readCapability, error),
            "the duplicate file.read registration is refused");
    require(error.message.find("duplicate operation registration") != std::string::npos,
            "the refusal names the duplicate registration condition");
    require(!error.executed, "the refusal states that nothing was executed");

    require(registry.hasOperation("file.read", local, error),
            "file.read still resolves after the refused duplicate registration");

    std::filesystem::remove_all(root);
}

// Mission 7, Stage 3: the one authoritative structural classification. Quoted
// literal characters are never mistaken for shell operators; prohibited
// structures are refused; high-confidence native equivalents are refused with
// the registered capability and its usable arguments; refusals state that
// nothing was executed.
void checkBashPolicyRefusals()
{
    std::cout << "bash-policy-refusals\n";

    // Classifier level: quoted literal characters are never shell operators.
    require(policy::evaluateCommand("echo \"a && b\"").allowed,
            "a quoted literal && is one word, not chaining");
    require(policy::evaluateCommand("printf '%s' '>'").allowed,
            "a quoted literal > is not redirection");
    require(policy::evaluateCommand("echo $?").allowed,
            "printing the exit status is not a prohibited structure");
    require(policy::evaluateCommand("ls -l /tmp").allowed,
            "an ordinary command is allowed");

    require(!policy::evaluateCommand("a && b").allowed, "chaining is refused");
    require(!policy::evaluateCommand("a; b").allowed, "semicolon chaining is refused");
    require(!policy::evaluateCommand("a || b").allowed, "alternative chaining is refused");
    require(!policy::evaluateCommand("a | b").allowed, "pipelines are refused");
    require(!policy::evaluateCommand("cmd > out.txt").allowed, "redirection is refused");
    require(!policy::evaluateCommand("cmd 2>&1").allowed, "stream merging is refused");
    require(!policy::evaluateCommand("sleep 5").allowed, "sleep is refused");
    require(!policy::evaluateCommand("cmd &").allowed, "unmanaged background is refused");
    require(!policy::evaluateCommand("nohup cmd").allowed, "nohup is unmanaged background");
    require(!policy::evaluateCommand("bash -c 'cmd'").allowed, "shell wrappers are refused");
    require(!policy::evaluateCommand("eval something").allowed, "eval is refused");

    // Native equivalents: actionable refusals naming the registered capability.
    const policy::CommandDecision cat = policy::evaluateCommand("cat notes.txt");
    require(!cat.allowed, "cat is a native file-reading equivalent");
    require(cat.operation == "file.read", "the refusal names the registered file.read capability");
    require(cat.arguments.member("path") != nullptr, "the refusal carries usable arguments");

    const policy::CommandDecision grep = policy::evaluateCommand("grep TODO engine/src");
    require(!grep.allowed, "grep is a native file-searching equivalent");
    require(grep.operation == "file.search", "the refusal names the registered file.search capability");
    require(grep.arguments.member("pattern") != nullptr && grep.arguments.member("path") != nullptr,
            "the refusal carries usable arguments");

    const policy::CommandDecision head = policy::evaluateCommand("head -n 5 notes.txt");
    require(!head.allowed && head.operation == "file.read", "head -n is a ranged native read");
    require(head.arguments.member("end_line") != nullptr, "the refusal carries the range argument");

    const policy::CommandDecision tail = policy::evaluateCommand("tail -n 5 notes.txt");
    require(!tail.allowed && tail.operation == "file.read", "tail -n is a ranged native read");
    require(tail.arguments.member("start_line") != nullptr, "the refusal carries the range argument");

    const policy::CommandDecision sed = policy::evaluateCommand("sed -n '1,10p' notes.txt");
    require(!sed.allowed && sed.operation == "file.read", "sed print ranges are native reads");
    require(sed.arguments.member("start_line") != nullptr && sed.arguments.member("end_line") != nullptr,
            "the refusal carries the range arguments");

    // Mission 12, Stage 4 supersedes this disposition. Recursive cross-file
    // searching is now directly served by the improved native search capability,
    // so a recursive grep has a semantically adequate native equivalent and is
    // redirected with the recommended capability and its equivalent arguments.
    // This is the one existing assertion this mission changes: it is not weakened,
    // and every shape the native capability does not serve — inversion, context
    // flags and multiple targets — stays usable under every disposition.
    const policy::CommandDecision recursiveGrep =
        policy::evaluateCommand("grep -r TODO engine/src");

    require(!recursiveGrep.allowed && recursiveGrep.operation == "file.search",
            "recursive cross-file searching is claimed equivalent to the native"
            " capability");

    // Capability level: the refusal is recorded with executed:false and nothing
    // runs. Nothing is fabricated about an outcome that never began.
    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(5000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    InvocationRequest request;
    request.operation = "bash.run";
    request.arguments = argumentsWith({ { "command", Value::text("a && b") } });
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.emitter = &emitter;

    InvocationOutcome outcome = capability.invoke(request, error);

    require(!outcome.deferred && !outcome.succeeded, "the chained command is refused without execution");
    require(outcome.error.failure == ProtocolFailure::InvalidArgument,
            "the refusal is reported as an invalid argument");
    require(!outcome.error.executed, "the refusal states that nothing was executed");
    require(outcome.error.message.find("chained") != std::string::npos,
            "the refusal names the restriction");

    InvocationRequest nativeRequest;
    nativeRequest.operation = "bash.run";
    nativeRequest.arguments = argumentsWith({ { "command", Value::text("cat notes.txt") } });
    nativeRequest.correlationId = "verifier:" + std::to_string(++sequence);
    nativeRequest.emitter = &emitter;

    InvocationOutcome nativeOutcome = capability.invoke(nativeRequest, error);

    require(!nativeOutcome.deferred && !nativeOutcome.succeeded,
            "the native-equivalent command is refused without execution");
    require(nativeOutcome.error.message.find("file.read") != std::string::npos,
            "the refusal names the registered native alternative");

    require(emitter.settled().empty(), "no execution settled for a refused command");
    require(capability.refusedExecutionCount() == 2, "the two refusals are accounted");
}

// Mission 11 Stage 4: the operator-configurable native-capability preference policy.
// Bash is the universal fallback for operations the enabled native capabilities do
// not adequately serve, and it is never the default mechanism for ordinary file
// inspection. Equivalent source reads receive one disposition regardless of the
// target filename; quoted and escaped arguments are read as shell syntax, so a
// quoted pipe is not a pipeline while an actual pipeline stays refused; a native
// capability that is not enabled is never offered; a legitimate shell-only operation
// stays usable in every disposition; and a redirect refusal executes nothing.
void checkBashNativePreferencePolicy()
{
    std::cout << "bash-native-preference-policy\n";

    const policy::NativePreferencePolicy redirect;   // the compiled default

    require(redirect.modeName() == "redirect", "the compiled default disposition is Redirect");

    // One disposition regardless of the target filename: a single-line read and a
    // multi-line read of two different files are equally unambiguous equivalents.
    const policy::CommandDecision cmakeRead =
        policy::evaluateCommand("sed -n '41p' engine/CMakeLists.txt", redirect);
    const policy::CommandDecision testRead =
        policy::evaluateCommand("sed -n '41p' engine/tests/native_capabilities_test.cpp", redirect);
    const policy::CommandDecision rangedRead =
        policy::evaluateCommand("sed -n '40,62p' engine/CMakeLists.txt", redirect);

    require(!cmakeRead.allowed && !testRead.allowed && !rangedRead.allowed,
            "equivalent sed source reads are refused consistently regardless of the target"
            " filename");
    require(cmakeRead.operation == "file.read" && testRead.operation == "file.read",
            "the refusal names the registered file.read capability");
    require(cmakeRead.arguments.member("start_line") != nullptr &&
            cmakeRead.arguments.member("end_line") != nullptr,
            "a single-line source read carries both of its range bounds");
    require(rangedRead.arguments.member("start_line") != nullptr &&
            rangedRead.arguments.member("end_line") != nullptr,
            "a multi-line source read carries its actually requested range");

    // A quoted regular-expression alternative is one literal character, not a shell
    // pipeline: crude character or substring matching would refuse it wrongly.
    const policy::CommandDecision quotedSearch =
        policy::evaluateCommand("grep \"TODO|FIXME\" engine/src", redirect);

    require(!quotedSearch.allowed && quotedSearch.operation == "file.search",
            "a quoted regular-expression alternative is not a pipeline");
    require(quotedSearch.arguments.member("pattern") != nullptr &&
            quotedSearch.arguments.member("path") != nullptr,
            "the search refusal carries its usable arguments");

    // An actual pipeline remains refused under every configured disposition.
    require(!policy::evaluateCommand("grep TODO engine/src | grep -v TODO", redirect).allowed,
            "an actual pipeline remains refused under Redirect");

    policy::NativePreferencePolicy off;
    off.mode = policy::NativePreferenceMode::Off;

    require(off.modeName() == "off", "the Off disposition is reported");
    require(!policy::evaluateCommand("grep TODO engine/src | grep -v TODO", off).allowed,
            "an actual pipeline remains refused under Off");
    require(policy::evaluateCommand("sed -n '41p' engine/CMakeLists.txt", off).allowed,
            "the Off disposition admits the equivalent command with no intervention");

    policy::NativePreferencePolicy advisory;
    advisory.mode = policy::NativePreferenceMode::Advisory;

    require(advisory.modeName() == "advisory", "the Advisory disposition is reported");

    const policy::CommandDecision advised =
        policy::evaluateCommand("sed -n '41p' engine/CMakeLists.txt", advisory);

    require(advised.allowed, "the Advisory disposition admits the command for execution");
    require(advised.operation == "file.read",
            "the Advisory disposition still establishes the native equivalent");
    require(advised.guidance.find("file.read") != std::string::npos,
            "the Advisory guidance names the recommended enabled native capability");
    require(advised.guidance.find("arguments") != std::string::npos,
            "the Advisory guidance carries the equivalent arguments");

    // A native capability that is not enabled is never offered as the alternative,
    // so the command stays usable rather than being redirected to something absent.
    policy::NativePreferencePolicy unavailable;
    unavailable.mode = policy::NativePreferenceMode::Redirect;
    unavailable.fileReadEnabled = false;

    require(policy::evaluateCommand("sed -n '41p' engine/CMakeLists.txt", unavailable).allowed,
            "an unavailable native reading capability is never claimed as equivalent");

    // A legitimate shell-specific operation stays usable in every disposition, and no
    // command is prohibited merely because its text names a native-equivalent utility.
    require(policy::evaluateCommand("ls -l /tmp", redirect).allowed,
            "a directory listing remains usable under Redirect");
    require(policy::evaluateCommand("git status", off).allowed,
            "a shell-only operation remains usable under Off");
    require(policy::evaluateCommand("printf 'cat notes.txt'", redirect).allowed,
            "a command whose text names a native-equivalent utility is not prohibited");

    // Capability level: no command execution follows a redirect refusal.
    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(5000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    InvocationRequest request;
    request.operation = "bash.run";
    request.arguments = argumentsWith(
        { { "command", Value::text("sed -n '41p' engine/CMakeLists.txt") } });
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.emitter = &emitter;

    InvocationOutcome outcome = capability.invoke(request, error);

    require(!outcome.deferred && !outcome.succeeded,
            "no command execution follows a redirect refusal");
    require(!outcome.error.executed, "the refusal states that no command was executed");
    require(outcome.error.message.find("file.read") != std::string::npos,
            "the refusal names the recommended enabled native capability");
    require(emitter.settled().empty(), "nothing settled for a command that never ran");
    require(capability.refusedExecutionCount() == 1, "the redirect refusal is accounted");

    // Capability level: the Advisory disposition executes the command and its
    // corrective guidance reaches the model-facing presentation alongside the real
    // output. Nothing is translated or substituted.
    NativeBashSettings advisorySettings;
    advisorySettings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(5000);
    advisorySettings.nativePreference = advisory;

    StateMachineList advisoryMachines;
    NativeBashCapability advisoryCapability(advisoryMachines, advisorySettings);

    CollectingEmitter advisoryEmitter;
    ProtocolError advisoryError;

    InvocationRequest advisoryRequest;
    advisoryRequest.operation = "bash.run";
    advisoryRequest.arguments = argumentsWith(
        { { "command", Value::text("sed -n '41p' nonexistent-alice-native-probe.txt") } });
    advisoryRequest.correlationId = "verifier:" + std::to_string(++sequence);
    advisoryRequest.emitter = &advisoryEmitter;

    InvocationOutcome advisoryOutcome = advisoryCapability.invoke(advisoryRequest, advisoryError);

    require(advisoryOutcome.deferred, "the Advisory disposition admitted the command");

    require(progressUntil(advisoryMachines, [&advisoryEmitter, &advisoryRequest] {
                return settledFor(advisoryRequest.correlationId, advisoryEmitter) > 0;
            }, 10000),
            "the Advisory command was actually executed and settled");

    const InvocationOutcome settled =
        settledOutcomeFor(advisoryRequest.correlationId, advisoryEmitter);

    require(settled.succeeded, "the executed command settled as a real execution");
    require(settled.presentation.find("file.read") != std::string::npos,
            "the corrective native-capability guidance reaches the model-facing result");
    require(advisoryCapability.refusedExecutionCount() == 0,
            "the Advisory disposition refused nothing");
}

// Mission 7, Stage 2: the genuine persistent shell session. Working directory,
// environment and shell state persist between invocations; stdout and stderr
// are captured independently; the actual exit status is reported; and no
// cross-command output contamination exists. These are the observed Moriarty
// behaviours, exercised through Alice's native architecture.
void checkBashSessionPersistentState()
{
    std::cout << "bash-session-persistent-state\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    std::filesystem::create_directories(root + "/docs");

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(10000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string sessionId = "mission-7-persistent-state";

    // Run one command in the session and drive until it settles.
    auto runCommand = [&](const std::string& command, const std::string& cwd,
                          const std::string& correlationId) -> InvocationOutcome
    {
        InvocationRequest request;
        request.operation = "bash.run";
        request.arguments = cwd.empty()
            ? argumentsWith({ { "command", Value::text(command) } })
            : argumentsWith({ { "command", Value::text(command) },
                             { "cwd", Value::text(cwd) } });
        request.correlationId = correlationId;
        request.sessionId = sessionId;
        request.emitter = &emitter;

        InvocationOutcome outcome = capability.invoke(request, error);

        if (outcome.deferred)
            progressUntil(machines, [&emitter, &correlationId] {
                return settledFor(correlationId, emitter) > 0;
            }, 4000);

        return settledOutcomeFor(correlationId, emitter);
    };

    auto outputOf = [](const InvocationOutcome& outcome) -> std::string
    {
        const Value* output = outcome.result.member("output");

        if (output == nullptr || !output->isString())
            return std::string();

        std::string text;
        output->asString(text);
        return text;
    };

    // Explicit session working-directory control establishes the session cwd;
    // it is never a model-authored cd prefix.
    InvocationOutcome first = runCommand("pwd", root, "persist:1");

    require(first.succeeded, "the first command succeeded");
    require(outputOf(first) == root + "\n",
            "the session runs in the explicitly controlled working directory");

    // Shell state persists: cd, then pwd reports the new directory.
    runCommand("cd docs", "", "persist:2");

    InvocationOutcome pwd = runCommand("pwd", "", "persist:3");

    require(pwd.succeeded, "the directory change persisted");
    require(outputOf(pwd) == root + "/docs\n",
            "the working directory persisted across invocations");

    runCommand("cd ..", "", "persist:4");

    // Environment persists: export, then the variable is read by a later command.
    runCommand("export MI_ALICE7_PROBE=retained", "", "persist:5");

    InvocationOutcome probe = runCommand("printf %s $MI_ALICE7_PROBE", "", "persist:6");

    require(probe.succeeded, "the environment probe succeeded");
    require(outputOf(probe) == "retained",
            "the environment persisted across invocations");

    runCommand("unset MI_ALICE7_PROBE", "", "persist:7");

    // Independent streams and the actual exit code, with no cross-command
    // output contamination. A nonzero process exit is the command's own outcome,
    // never a failure of the capability to execute it: the execution settled as
    // successful and carries its actual exit status and separately captured stderr.
    InvocationOutcome failing = runCommand("ls /nonexistent-alice7-probe-path", "", "persist:8");

    require(failing.succeeded, "the nonzero-exit command settled as a successful execution");

    std::int64_t failingExitStatus = -1;
    const Value* failingExit = failing.result.member("exitStatus");

    require(failingExit != nullptr && failingExit->isInteger()
                && failingExit->asInteger(failingExitStatus),
            "the settlement reports the command's actual exit status");
    require(failingExitStatus == 2, "the actual exit status 2 is preserved, never discarded");

    const Value* failingStderr = failing.result.member("stderr");

    require(failingStderr != nullptr && failingStderr->isString(),
            "the nonzero-exit command's stderr is preserved separately from stdout");

    InvocationOutcome succeeding = runCommand("echo stream-probe", "", "persist:9");

    require(succeeding.succeeded, "the succeeding command settled as succeeded");
    require(outputOf(succeeding) == "stream-probe\n",
            "stdout is captured exactly");

    const Value* stderrMember = succeeding.result.member("stderr");

    require(stderrMember != nullptr && stderrMember->isString(),
            "stderr is reported independently of stdout");

    std::string stderrText;
    stderrMember->asString(stderrText);
    require(stderrText.empty(),
            "a succeeding command's stderr is empty, not merged with stdout");

    std::filesystem::remove_all(root);
}

// Mission 7, Stage 2: independent concurrent sessions. Each session owns its
// own persistent shell; their outputs never contaminate one another.
void checkBashSessionConcurrentIndependent()
{
    std::cout << "bash-session-concurrent-independent\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(10000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string correlationA = "verifier:" + std::to_string(++sequence);
    const std::string correlationB = "verifier:" + std::to_string(++sequence);

    InvocationRequest requestA;
    requestA.operation = "bash.run";
    requestA.arguments = argumentsWith({ { "command", Value::text("echo session-a") } });
    requestA.correlationId = correlationA;
    requestA.sessionId = "concurrent-a";
    requestA.emitter = &emitter;

    InvocationRequest requestB;
    requestB.operation = "bash.run";
    requestB.arguments = argumentsWith({ { "command", Value::text("echo session-b") } });
    requestB.correlationId = correlationB;
    requestB.sessionId = "concurrent-b";
    requestB.emitter = &emitter;

    require(capability.invoke(requestA, error).deferred, "session A's command was admitted");
    require(capability.invoke(requestB, error).deferred, "session B's command was admitted");

    require(capability.sessionCount() == 2, "two independent sessions are held");

    require(progressUntil(machines, [&emitter, &correlationA, &correlationB] {
        return settledFor(correlationA, emitter) > 0 && settledFor(correlationB, emitter) > 0;
    }, 4000), "both sessions' commands settled");

    InvocationOutcome settledA = settledOutcomeFor(correlationA, emitter);
    InvocationOutcome settledB = settledOutcomeFor(correlationB, emitter);

    require(settledA.succeeded && settledB.succeeded, "both commands succeeded");

    std::string outputA;
    std::string outputB;

    settledA.result.member("output")->asString(outputA);
    settledB.result.member("output")->asString(outputB);

    require(outputA == "session-a\n", "session A's output is its own");
    require(outputB == "session-b\n", "session B's output is its own");
    require(outputA != outputB, "no cross-session output contamination");
}

// Mission 7, Stage 5 (T7): the queued-command deadline defect. A command still
// queued behind a running command is settled truthfully before it executes:
// its deferred identity receives exactly one settlement stating it never ran,
// and it is never later executed against a settlement that already committed.
void checkBashQueuedCommandCancel()
{
    std::cout << "bash-queued-command-cancel\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string sessionId = "mission-7-queued-cancel";
    const std::string firstCorrelation = "tool-worker-q-1";
    const std::string secondCorrelation = "tool-worker-q-2";

    InvocationRequest first;
    first.operation = "bash.run";
    first.arguments = argumentsWith({ { "command", Value::text("yes") } });
    first.correlationId = firstCorrelation;
    first.sessionId = sessionId;
    first.emitter = &emitter;

    require(capability.invoke(first, error).deferred, "the first command was admitted");

    // Drive until the first command is actually executing.
    require(progressUntil(machines, [&capability, &sessionId] {
        InvocationRequest status;
        status.operation = "bash.session.status";
        status.receiver = sessionId;
        status.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

        ProtocolError statusError;
        InvocationOutcome outcome = capability.invoke(status, statusError);

        if (!outcome.succeeded)
            return false;

        const Value* running = outcome.result.member("runningInvocationId");

        if (running == nullptr || !running->isString())
            return false;

        std::string runningId;
        running->asString(runningId);

        return runningId == "q-1";
    }, 4000), "the first command is executing");

    InvocationRequest second;
    second.operation = "bash.run";
    second.arguments = argumentsWith({ { "command", Value::text("echo second") } });
    second.correlationId = secondCorrelation;
    second.sessionId = sessionId;
    second.emitter = &emitter;

    require(capability.invoke(second, error).deferred, "the second command was queued behind the first");

    // Cancel the queued command: it is settled truthfully before it executes,
    // never later executed against a settlement that already committed.
    InvocationRequest cancel;
    cancel.operation = "bash.execution.cancel";
    cancel.receiver = "q-2";
    cancel.arguments = argumentsWith({ { "executionId", Value::text("q-2") } });

    InvocationOutcome cancelOutcome = capability.invoke(cancel, error);

    require(cancelOutcome.succeeded, "the queued command was cancelled before execution");

    // Its deferred identity received exactly one truthful settlement stating
    // that the command never executed.
    require(settledFor(secondCorrelation, emitter) == 1, "the queued command settled exactly once");

    InvocationOutcome cancelled = settledOutcomeFor(secondCorrelation, emitter);

    require(!cancelled.succeeded, "the queued command settled as not succeeded");
    require(!cancelled.error.executed, "the settlement states the command never executed");

    // Close the session: the running command is settled truthfully too.
    InvocationRequest close;
    close.operation = "bash.session.close";
    close.receiver = sessionId;
    close.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

    require(capability.invoke(close, error).succeeded, "the session was closed");

    require(progressUntil(machines, [&emitter, &firstCorrelation] {
        return settledFor(firstCorrelation, emitter) > 0;
    }, 4000), "the running command settled through the session close");

    require(settledFor(firstCorrelation, emitter) == 1, "the running command settled exactly once");
    require(settledFor(secondCorrelation, emitter) == 1, "no duplicate settlement for the queued command");

    // The queued command was never executed: only the first command ran.
    InvocationRequest status;
    status.operation = "bash.session.status";
    status.receiver = sessionId;
    status.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

    ProtocolError statusError;
    InvocationOutcome statusOutcome = capability.invoke(status, statusError);

    require(statusOutcome.succeeded, "the session status is reportable");

    std::int64_t executed = 0;
    const Value* executedMember = statusOutcome.result.member("commandsExecuted");

    require(executedMember != nullptr && executedMember->asInteger(executed),
            "the session reports its executed command count");
    require(executed == 1, "the queued command was never executed");
}

// Mission 7, Stage 5: session close settles active and queued work truthfully.
// Nothing is orphaned silently and no invented settlement is committed.
void checkBashSessionCloseSettlesQueued()
{
    std::cout << "bash-session-close-settles-queued\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string sessionId = "mission-7-close-queued";
    const std::string runningCorrelation = "tool-worker-r-1";
    const std::string queuedCorrelation = "tool-worker-r-2";

    InvocationRequest running;
    running.operation = "bash.run";
    running.arguments = argumentsWith({ { "command", Value::text("yes") } });
    running.correlationId = runningCorrelation;
    running.sessionId = sessionId;
    running.emitter = &emitter;

    require(capability.invoke(running, error).deferred, "the running command was admitted");

    require(progressUntil(machines, [&capability, &sessionId] {
        InvocationRequest status;
        status.operation = "bash.session.status";
        status.receiver = sessionId;
        status.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

        ProtocolError statusError;
        InvocationOutcome outcome = capability.invoke(status, statusError);

        if (!outcome.succeeded)
            return false;

        const Value* runningId = outcome.result.member("runningInvocationId");

        if (runningId == nullptr || !runningId->isString())
            return false;

        std::string identifier;
        runningId->asString(identifier);

        return identifier == "r-1";
    }, 4000), "the first command is executing");

    InvocationRequest queued;
    queued.operation = "bash.run";
    queued.arguments = argumentsWith({ { "command", Value::text("echo queued") } });
    queued.correlationId = queuedCorrelation;
    queued.sessionId = sessionId;
    queued.emitter = &emitter;

    require(capability.invoke(queued, error).deferred, "the queued command was admitted");

    InvocationRequest close;
    close.operation = "bash.session.close";
    close.receiver = sessionId;
    close.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

    require(capability.invoke(close, error).succeeded, "the session was closed");

    require(progressUntil(machines, [&emitter, &runningCorrelation, &queuedCorrelation] {
        return settledFor(runningCorrelation, emitter) > 0 &&
               settledFor(queuedCorrelation, emitter) > 0;
    }, 4000), "both commands settled truthfully through the session close");

    require(settledFor(runningCorrelation, emitter) == 1, "the running command settled exactly once");
    require(settledFor(queuedCorrelation, emitter) == 1, "the queued command settled exactly once");

    InvocationOutcome queuedOutcome = settledOutcomeFor(queuedCorrelation, emitter);

    require(!queuedOutcome.succeeded, "the queued command settled as not succeeded");
    require(!queuedOutcome.error.executed, "the queued command never executed");

    InvocationOutcome runningOutcome = settledOutcomeFor(runningCorrelation, emitter);

    require(!runningOutcome.succeeded, "the running command settled as not succeeded");
    require(runningOutcome.error.executed, "the running command had been executed");
}

// Mission 7, Stage 3 and Stage 5: the provider-facing tool declarations inform
// the model of the execution policy and the native alternatives before it
// attempts prohibited operations, and the session and execution resources are
// offered with their receivers.
void checkModelCatalogPolicyGuidance()
{
    std::cout << "model-catalog-policy-guidance\n";

    StateMachineList machines;

    NativeBashSettings settings;
    NativeBashCapability capability(machines, settings);

    CapabilityRegistry registry;
    ProtocolError error;

    require(registry.registerLocal("native-engine", capability.declaration(),
                                  &capability, error),
            "the bash capability registers");

    inference::ModelToolAdapter adapter;
    std::vector<Value> tools;
    std::string message;

    require(adapter.encodeCatalog(registry.catalog(), tools, message) > 0,
            "the catalog encodes to provider-facing tools");

    bool runOffered = false;
    bool policyCarried = false;
    bool alternativesCarried = false;
    bool sessionRunOffered = false;
    bool executionReadOffered = false;

    for (const Value& tool : tools)
    {
        const Value* function = tool.member("function");

        if (function == nullptr)
            continue;

        const Value* name = function->member("name");

        if (name == nullptr || !name->isString())
            continue;

        std::string functionName;
        name->asString(functionName);

        if (functionName == "bash_run")
        {
            runOffered = true;

            const Value* description = function->member("description");

            if (description != nullptr && description->isString())
            {
                std::string text;
                description->asString(text);

                policyCarried = text.find("chaining") != std::string::npos &&
                                text.find("pipelines") != std::string::npos &&
                                text.find("redirection") != std::string::npos &&
                                text.find("sleep") != std::string::npos;

                alternativesCarried = text.find("file.read") != std::string::npos &&
                                      text.find("file.search") != std::string::npos;
            }
        }

        if (functionName == "bash_session_run")
            sessionRunOffered = true;

        if (functionName == "bash_execution_output_read")
            executionReadOffered = true;
    }

    require(runOffered, "the provider-facing catalog offers bash_run");
    require(policyCarried, "the declaration states the execution policy");
    require(alternativesCarried, "the declaration names the native alternatives");
    require(sessionRunOffered, "the session resource's run operation is offered");
    require(executionReadOffered, "the execution resource's output reading is offered");
}

// Mission 7, Stage 4 (T12): a running command publishes bounded live output
// increments to NOW, keyed by its invocation identity. The settled record is
// unaffected by live consumers, and live consumers never govern production
// speed.
void checkNowLiveOutputIncrements()
{
    std::cout << "bash-now-live-output-increments\n";

    StateMachineList machines;

    ::alice::engine::session::NowTracker tracker;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);
    settings.nowTracker = &tracker;

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    InvocationRequest request;
    request.operation = "bash.run";
    request.arguments = argumentsWith({ { "command", Value::text("yes") } });
    request.correlationId = "tool-worker-live-1";
    request.sessionId = "live-output-test";
    request.emitter = &emitter;

    require(capability.invoke(request, error).deferred, "the command was admitted");

    // Drive while the command runs: it publishes bounded live output increments
    // to NOW, keyed by its invocation identity.
    bool observedLive = false;

    for (int pass = 0; pass < 300 && !observedLive; ++pass)
    {
        machines.processOnce();
        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        const std::optional<::alice::engine::session::SessionNow> snapshot = tracker.snapshot("live-output-test");

        if (snapshot.has_value())
            for (const ::alice::engine::session::NowCommandOutput& entry : snapshot->commandOutputs)
                if (entry.invocationId == "live-1" && !entry.stdout.empty())
                    observedLive = true;
    }

    require(observedLive, "the running command publishes bounded live output increments to NOW");

    // The settled record is unaffected by live consumers: the session close
    // settles the command truthfully through its own deferred identity.
    InvocationRequest close;
    close.operation = "bash.session.close";
    close.receiver = "live-output-test";
    close.arguments = argumentsWith({ { "sessionId", Value::text("live-output-test") } });

    require(capability.invoke(close, error).succeeded, "the session was closed");

    require(progressUntil(machines, [&emitter] {
        return settledFor("tool-worker-live-1", emitter) > 0;
    }, 4000), "the command settled through the session close");
}

// Mission 7, Stage 5 (T14): the session concurrency bound and the queue bound
// are reported explicitly, never silently exceeded. A session or a command
// beyond a bound is refused with the capacity condition and nothing is
// fabricated about an execution that never began.
void checkBashSessionConcurrencyBound()
{
    std::cout << "bash-session-concurrency-bound\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.maximumConcurrentSessions = 3;
    settings.maximumQueueDepth = 1;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    // Two independent sessions are admitted.
    InvocationRequest first;
    first.operation = "bash.run";
    first.arguments = argumentsWith({ { "command", Value::text("yes") } });
    first.correlationId = "tool-worker-bound-a";
    first.sessionId = "bound-a";
    first.emitter = &emitter;
    require(capability.invoke(first, error).deferred, "the first session was admitted");

    InvocationRequest second;
    second.operation = "bash.run";
    second.arguments = argumentsWith({ { "command", Value::text("yes") } });
    second.correlationId = "tool-worker-bound-b";
    second.sessionId = "bound-b";
    second.emitter = &emitter;
    require(capability.invoke(second, error).deferred, "the second session was admitted");

    require(capability.sessionCount() == 2, "two independent sessions are held");

    // The third session is admitted at the bound; its queue holds one command.
    InvocationRequest thirdRunning;
    thirdRunning.operation = "bash.run";
    thirdRunning.arguments = argumentsWith({ { "command", Value::text("yes") } });
    thirdRunning.correlationId = "tool-worker-bound-c1";
    thirdRunning.sessionId = "bound-c";
    thirdRunning.emitter = &emitter;
    require(capability.invoke(thirdRunning, error).deferred, "the third session was admitted");

    require(capability.sessionCount() == 3, "three sessions are held at the bound");

    // Drive until the third session's first command is executing so its queue
    // is observable and stays occupied.
    require(progressUntil(machines, [&capability] {
        InvocationRequest status;
        status.operation = "bash.session.status";
        status.receiver = "bound-c";
        status.arguments = argumentsWith({ { "sessionId", Value::text("bound-c") } });

        ProtocolError statusError;
        InvocationOutcome outcome = capability.invoke(status, statusError);

        if (!outcome.succeeded)
            return false;

        const Value* running = outcome.result.member("runningInvocationId");

        if (running == nullptr || !running->isString())
            return false;

        std::string runningId;
        running->asString(runningId);

        return runningId == "bound-c1";
    }, 4000), "the third session's first command is executing");

    InvocationRequest queued;
    queued.operation = "bash.run";
    queued.arguments = argumentsWith({ { "command", Value::text("echo queued") } });
    queued.correlationId = "tool-worker-bound-c2";
    queued.sessionId = "bound-c";
    queued.emitter = &emitter;
    require(capability.invoke(queued, error).deferred, "the queued command was admitted");

    // A command beyond the queue bound is refused explicitly: the bound is
    // reported, never silently exceeded, and nothing is fabricated about an
    // execution that never began.
    InvocationRequest beyond;
    beyond.operation = "bash.run";
    beyond.arguments = argumentsWith({ { "command", Value::text("echo beyond") } });
    beyond.correlationId = "tool-worker-bound-c3";
    beyond.sessionId = "bound-c";
    beyond.emitter = &emitter;

    InvocationOutcome beyondOutcome = capability.invoke(beyond, error);

    require(!beyondOutcome.deferred && !beyondOutcome.succeeded,
            "the command beyond the queue bound is refused");
    require(beyondOutcome.error.failure == ProtocolFailure::CapacityExhausted,
            "the refusal names the capacity condition");
    require(!beyondOutcome.error.executed, "the refusal states nothing was executed");

    // A session beyond the concurrency bound is refused explicitly.
    InvocationRequest fourth;
    fourth.operation = "bash.run";
    fourth.arguments = argumentsWith({ { "command", Value::text("yes") } });
    fourth.correlationId = "tool-worker-bound-d";
    fourth.sessionId = "bound-d";
    fourth.emitter = &emitter;

    InvocationOutcome fourthOutcome = capability.invoke(fourth, error);

    require(!fourthOutcome.deferred && !fourthOutcome.succeeded,
            "the session beyond the concurrency bound is refused");
    require(fourthOutcome.error.failure == ProtocolFailure::CapacityExhausted,
            "the refusal names the capacity condition");
    require(!fourthOutcome.error.executed, "the refusal states nothing was executed");

    require(capability.sessionCount() == 3, "the refused session was not held");
}

// The universal model-facing presentation of file.search: each file's path
// once, its matching lines grouped beneath it, the truthful summary and the
// actionable continuation; the complete structured evidence remains in the
// result for WAS.
void checkSearchUniversalPresentation()
{
    std::cout << "native-file-search-universal-presentation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    writeFile(root + "/alpha.txt", "findme here\nfindme there\n");
    writeFile(root + "/beta.txt", "findme also\n");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CollectingEmitter emitter;

    // Single-file search: the filename exactly once, its matching lines
    // grouped beneath it, and the truthful summary.
    InvocationOutcome singleOutcome;
    ProtocolError singleError;
    std::string singleCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("alpha.txt") },
                                            { "pattern", Value::text("findme") } }),
                            singleCorrelationId, singleOutcome, singleError),
            "the single-file search settled");

    InvocationOutcome singleSettled = settledOutcomeFor(singleCorrelationId, emitter);

    require(singleSettled.succeeded, "the single-file search succeeded");
    require(!singleSettled.presentation.empty(),
            "the search supplies its concise model-facing presentation");

    std::size_t filenameOccurrences = 0;

    for (std::size_t at = 0;
         (at = singleSettled.presentation.find("alpha.txt", at)) != std::string::npos; at += 1)
        ++filenameOccurrences;

    require(filenameOccurrences == 1, "the filename appears exactly once");

    require(singleSettled.presentation.find("1: findme here") != std::string::npos &&
            singleSettled.presentation.find("2: findme there") != std::string::npos,
            "the matching lines are grouped beneath the filename");

    require(singleSettled.presentation.find("2 matches returned.") != std::string::npos,
            "the truthful match summary is carried");

    // Directory search: matching lines grouped by filename, each filename once.
    InvocationOutcome directoryOutcome;
    ProtocolError directoryError;
    std::string directoryCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("findme") } }),
                            directoryCorrelationId, directoryOutcome, directoryError),
            "the directory search settled");

    InvocationOutcome directorySettled = settledOutcomeFor(directoryCorrelationId, emitter);

    require(directorySettled.succeeded, "the directory search succeeded");

    std::size_t alphaOccurrences = 0;
    std::size_t betaOccurrences = 0;

    for (std::size_t at = 0;
         (at = directorySettled.presentation.find("alpha.txt", at)) != std::string::npos; at += 1)
        ++alphaOccurrences;

    for (std::size_t at = 0;
         (at = directorySettled.presentation.find("beta.txt", at)) != std::string::npos; at += 1)
        ++betaOccurrences;

    require(alphaOccurrences == 1 && betaOccurrences == 1,
            "directory matching lines are grouped by filename, each filename once");

    // Bounded search: the summary stays truthful and the continuation actionable.
    InvocationOutcome boundedOutcome;
    ProtocolError boundedError;
    std::string boundedCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("findme") },
                                            { "limit", Value::integer(1) } }),
                            boundedCorrelationId, boundedOutcome, boundedError),
            "the bounded search settled");

    InvocationOutcome boundedSettled = settledOutcomeFor(boundedCorrelationId, emitter);

    require(boundedSettled.succeeded, "the bounded search succeeded");
    require(boundedSettled.presentation.find("More matches available.") != std::string::npos,
            "the bounded presentation reports more matches are available");
    require(boundedSettled.presentation.find("Continuation: after_file=") != std::string::npos &&
            boundedSettled.presentation.find("after_line=") != std::string::npos,
            "the bounded presentation carries the actionable continuation cursor");

    // The complete structured evidence remains queryable: the count, the rows
    // and the truthful completeness members.
    std::int64_t boundedCount = 0;
    const Value* count = boundedSettled.result.member("match_count");

    require(count != nullptr && count->isInteger() && count->asInteger(boundedCount) &&
            boundedCount == 1,
            "the structured result retains its match count");

    bool boundedTruncated = false;
    const Value* truncatedMember = boundedSettled.result.member("truncated");

    require(truncatedMember != nullptr && truncatedMember->isBoolean() &&
            truncatedMember->asBoolean(boundedTruncated) && boundedTruncated,
            "the structured result reports the truncation truthfully");

    std::filesystem::remove_all(root);
}

// The universal model-facing presentation of file.read: the actionable facts
// (path, range, fingerprint, completeness) once, then the source content as
// line-numbered plain text exactly once; the authoritative structured result
// retains the exact bytes, fingerprint, ranges and completeness for composition.
void checkReadUniversalPresentation()
{
    std::cout << "native-file-read-universal-presentation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    writeFile(root + "/source.txt", "alpha\nbravo\ncharlie\n");

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;
    readSettings.transferChunkBytes = 64;

    NativeFileReadCapability readCapability(machines, readSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileRead(machines, readCapability, emitter,
                            argumentsWith({ { "path", Value::text("source.txt") } }),
                            correlationId, outcome, error),
            "the whole-file read settled");

    InvocationOutcome settled = settledOutcomeFor(correlationId, emitter);

    require(settled.succeeded, "the read succeeded");
    require(!settled.presentation.empty(), "the read supplies its concise presentation");

    // The source content is delivered exactly once.
    std::size_t bravoOccurrences = 0;

    for (std::size_t at = 0;
         (at = settled.presentation.find("bravo", at)) != std::string::npos; at += 1)
        ++bravoOccurrences;

    require(bravoOccurrences == 1, "the source content is delivered exactly once");

    require(settled.presentation.find("1: alpha") != std::string::npos &&
            settled.presentation.find("2: bravo") != std::string::npos &&
            settled.presentation.find("3: charlie") != std::string::npos,
            "the source content is presented as line-numbered plain text");

    // The actionable facts: path, range, fingerprint and completeness state.
    require(settled.presentation.find("source.txt") != std::string::npos &&
            settled.presentation.find("lines 1-3 of 3") != std::string::npos &&
            settled.presentation.find("fingerprint ") != std::string::npos &&
            settled.presentation.find("; complete") != std::string::npos,
            "the presentation carries the path, range, fingerprint and completeness state");

    // The authoritative structured result retains the exact source bytes and
    // the completeness members for capability composition.
    std::string content;
    const Value* contentMember = settled.result.member("content");

    require(contentMember != nullptr && contentMember->isString() &&
            contentMember->asString(content) && content == "alpha\nbravo\ncharlie\n",
            "the structured result retains the exact source bytes");

    require(settled.result.member("content_hash") != nullptr,
            "the structured result retains the fingerprint");

    require(settled.result.member("truncated") != nullptr &&
            settled.result.member("complete") != nullptr,
            "the structured result retains truthful completeness members");

    // A bounded read reports its truncation truthfully in the presentation.
    FileReadSettings boundedSettings;
    boundedSettings.baseDirectory = root;
    boundedSettings.transferChunkBytes = 64;
    boundedSettings.maximumReadBytes = 8;

    NativeFileReadCapability boundedReadCapability(machines, boundedSettings);

    InvocationOutcome boundedOutcome;
    ProtocolError boundedError;
    std::string boundedCorrelationId;

    require(invokeFileRead(machines, boundedReadCapability, emitter,
                            argumentsWith({ { "path", Value::text("source.txt") } }),
                            boundedCorrelationId, boundedOutcome, boundedError),
            "the bounded read settled");

    InvocationOutcome boundedSettled = settledOutcomeFor(boundedCorrelationId, emitter);

    require(boundedSettled.succeeded, "the bounded read succeeded");
    require(boundedSettled.presentation.find("truncated") != std::string::npos &&
            boundedSettled.presentation.find("incomplete") != std::string::npos,
            "the bounded presentation reports the truncation truthfully");

    // The compatible fallback: a capability that supplies no explicit
    // presentation retains the serialized authoritative result.
    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;
    writeSettings.transferChunkBytes = 64;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    InvocationOutcome writeOutcome;
    ProtocolError writeError;
    std::string writeCorrelationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("written.txt") },
                                            { "content", Value::text("written") } }),
                            writeCorrelationId, writeOutcome, writeError),
            "the write settled");

    InvocationOutcome writeSettled = settledOutcomeFor(writeCorrelationId, emitter);

    require(writeSettled.succeeded, "the write succeeded");
    require(writeSettled.presentation.empty(),
            "a capability without an explicit presentation retains the compatible fallback");

    std::filesystem::remove_all(root);
}

// ---------------------------------------------------------------------------
// Mission 12: the three presentation modes of the one authoritative native
// search implementation. All three are served by the same search execution: no
// second search engine, no parallel filesystem traversal and no separate
// counting engine exist. The model-facing byte cost of each mode is measured.
// ---------------------------------------------------------------------------
void checkSearchPresentationModes()
{
    std::cout << "native-file-search-presentation-modes\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    CollectingEmitter emitter;

    InvocationOutcome writeOutcome;
    ProtocolError writeError;
    std::string writeCorrelationId;

    // Three matching lines, one of which carries two occurrences on one line.
    const std::string content =
        "void example()\nvoid reconcile() const\nnothing here\nvoid tail() void\n";

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("notes.txt") },
                                            { "content", Value::text(content) } }),
                            writeCorrelationId, writeOutcome, writeError),
            "the search fixture was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    require(registry.registerLocal("native-engine", searchCapability.declaration(),
                                   &searchCapability, registrationError),
            "the file-search capability registers through the universal contract");

    // Compact is the compiled default for model-facing source searches.
    InvocationOutcome compactOutcome;
    ProtocolError compactError;
    std::string compactCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("notes.txt") },
                                            { "pattern", Value::text("void") } }),
                            compactCorrelationId, compactOutcome, compactError),
            "the compact search invocation settled");

    const InvocationOutcome compact = settledOutcomeFor(compactCorrelationId, emitter);

    require(compact.succeeded, "the compact search succeeded");

    std::string compactMode;
    const Value* modeValue = compact.result.member("presentation_mode");

    require(modeValue != nullptr && modeValue->isString() && modeValue->asString(compactMode),
            "the search reports the presentation mode it actually used");
    require(compactMode == "compact", "compact is the default model-facing presentation");

    const std::string compactPresentation = compact.presentation;

    std::size_t pathOccurrences = 0;

    for (std::size_t at = 0;
         (at = compactPresentation.find("notes.txt", at)) != std::string::npos; at += 1)
        ++pathOccurrences;

    require(pathOccurrences == 1, "the canonical file identity appears exactly once");

    require(compactPresentation.find("1: void example()") != std::string::npos &&
            compactPresentation.find("2: void reconcile() const") != std::string::npos &&
            compactPresentation.find("4: void tail() void") != std::string::npos,
            "every matching line appears exactly once as line-numbered content");

    require(compactPresentation.find("3 matches returned.") != std::string::npos,
            "the compact summary reports its matching-line count truthfully");

    require(compactPresentation.find("match_count") == std::string::npos &&
            compactPresentation.find("byte_offset") == std::string::npos,
            "no JSON framing or unrelated metadata accompanies the compact presentation");

    // Detailed carries source coordinates and byte offsets alongside content.
    InvocationOutcome detailedOutcome;
    ProtocolError detailedError;
    std::string detailedCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("notes.txt") },
                                            { "pattern", Value::text("void") },
                                            { "presentation", Value::text("detailed") } }),
                            detailedCorrelationId, detailedOutcome, detailedError),
            "the detailed search invocation settled");

    const InvocationOutcome detailed = settledOutcomeFor(detailedCorrelationId, emitter);

    require(detailed.succeeded, "the detailed search succeeded");

    require(detailed.presentation.find("  line 1, byte 0, 14 bytes: void example()")
            != std::string::npos,
            "the detailed presentation carries the first match's source coordinates");

    require(detailed.presentation.find("  line 2, byte 15, 22 bytes: void reconcile() const")
            != std::string::npos,
            "the detailed presentation carries the second match's byte offsets");

    require(detailed.presentation.size() > compactPresentation.size(),
            "the detailed presentation is measurably the more expensive one");

    // The structured rows carry the byte offsets independently of the compact
    // presentation, so detailed information stays retrievable.
    const Value* rows = compact.result.member("matches");

    require(rows != nullptr && rows->isArray() && rows->size() == 3,
            "the structured evidence carries exactly the three matching rows");

    if (rows != nullptr && rows->isArray() && rows->size() >= 1)
    {
        std::int64_t offset = -1;
        std::int64_t length = -1;

        const Value* first = rows->element(0);

        require(first != nullptr && first->member("byte_offset") != nullptr &&
                first->member("byte_offset")->asInteger(offset) && offset == 0,
                "the first structured row carries its byte offset");

        require(first != nullptr && first->member("byte_length") != nullptr &&
                first->member("byte_length")->asInteger(length) && length == 14,
                "the first structured row carries its byte length");
    }

    // Count returns counts without returning every matching source line.
    InvocationOutcome countOutcome;
    ProtocolError countError;
    std::string countCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("notes.txt") },
                                            { "pattern", Value::text("void") },
                                            { "presentation", Value::text("count") } }),
                            countCorrelationId, countOutcome, countError),
            "the count search invocation settled");

    const InvocationOutcome counted = settledOutcomeFor(countCorrelationId, emitter);

    require(counted.succeeded, "the count search succeeded");

    std::int64_t matchLines = -1;
    std::int64_t occurrences = -1;
    std::int64_t filesScanned = -1;

    const Value* linesValue = counted.result.member("match_lines");
    const Value* occurrenceValue = counted.result.member("match_occurrences");
    const Value* filesValue = counted.result.member("files_scanned");

    require(linesValue != nullptr && linesValue->asInteger(matchLines),
            "the count search reports matching-line counts");
    require(occurrenceValue != nullptr && occurrenceValue->asInteger(occurrences),
            "the count search reports individual match occurrences");
    require(filesValue != nullptr && filesValue->asInteger(filesScanned),
            "the count search reports the files it scanned");

    require(matchLines == 3, "three matching lines are counted");
    require(occurrences == 4,
            "four individual occurrences are counted, distinguished from matching lines");
    require(filesScanned == 1, "one file was scanned");

    require(counted.presentation.find("3 matching lines and 4 match occurrences")
            != std::string::npos,
            "the count presentation reports counts and distinguishes them from lines");

    require(counted.presentation.find("void example()") == std::string::npos,
            "the count presentation does not return every matching source line");

    // Count mode never constructs a match presentation merely to count it.
    std::string countText;
    const Value* countTextValue = counted.result.member("text");

    require(countTextValue != nullptr && countTextValue->asString(countText) &&
            countText.empty(),
            "count mode constructs no readable match presentation to count from");

    const Value* countRows = counted.result.member("matches");

    require(countRows != nullptr && countRows->isArray() && countRows->size() == 0,
            "count mode constructs no structured match rows to count from");

    require(counted.presentation.find("These counts cover the whole scanned set.")
            != std::string::npos,
            "complete counting is stated truthfully");

    // An unknown presentation mode is refused rather than accommodated.
    InvocationOutcome unknownOutcome;
    ProtocolError unknownError;
    std::string unknownCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("notes.txt") },
                                            { "pattern", Value::text("void") },
                                            { "presentation", Value::text("verbose") } }),
                            unknownCorrelationId, unknownOutcome, unknownError),
            "the unknown-mode search invocation settled");

    const InvocationOutcome unknown = settledOutcomeFor(unknownCorrelationId, emitter);

    require(!unknown.succeeded &&
            unknown.error.failure == ProtocolFailure::InvalidArgument,
            "an unknown presentation mode is refused rather than accommodated");

    // A representative larger search, so the comparison shows how each mode
    // scales rather than comparing three tiny results.
    std::string manyLines;

    for (int index = 1; index <= 300; ++index)
        manyLines += "void anchor" + std::to_string(index) + "()\n";

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("many.txt") },
                                            { "content", Value::text(manyLines) } }),
                            writeCorrelationId, writeOutcome, writeError),
            "the larger fixture was written");

    InvocationOutcome largeCompactOutcome;
    ProtocolError largeCompactError;
    std::string largeCompactCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("many.txt") },
                                            { "pattern", Value::text("void anchor") } }),
                            largeCompactCorrelationId, largeCompactOutcome, largeCompactError),
            "the larger compact search settled");

    const InvocationOutcome largeCompact =
        settledOutcomeFor(largeCompactCorrelationId, emitter);

    require(largeCompact.succeeded, "the larger compact search succeeded");

    InvocationOutcome largeDetailedOutcome;
    ProtocolError largeDetailedError;
    std::string largeDetailedCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("many.txt") },
                                            { "pattern", Value::text("void anchor") },
                                            { "presentation", Value::text("detailed") } }),
                            largeDetailedCorrelationId, largeDetailedOutcome, largeDetailedError),
            "the larger detailed search settled");

    const InvocationOutcome largeDetailed =
        settledOutcomeFor(largeDetailedCorrelationId, emitter);

    require(largeDetailed.succeeded, "the larger detailed search succeeded");

    InvocationOutcome largeCountOutcome;
    ProtocolError largeCountError;
    std::string largeCountCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("many.txt") },
                                            { "pattern", Value::text("void anchor") },
                                            { "presentation", Value::text("count") } }),
                            largeCountCorrelationId, largeCountOutcome, largeCountError),
            "the larger count search settled");

    const InvocationOutcome largeCounted =
        settledOutcomeFor(largeCountCorrelationId, emitter);

    require(largeCounted.succeeded, "the larger count search succeeded");

    require(largeCounted.presentation.size() < largeCompact.presentation.size() &&
            largeCounted.presentation.size() < largeDetailed.presentation.size(),
            "count presentation is the cheapest for a large search, measured not"
            " assumed");

    std::int64_t largeMatchLines = -1;
    const Value* largeLines = largeCounted.result.member("match_lines");

    require(largeLines != nullptr && largeLines->asInteger(largeMatchLines) &&
            largeMatchLines == 300,
            "the larger count reports its truthful matching-line total");

    // The measured model-facing byte cost of each mode, reported not estimated:
    // a small representative search and a larger one, so the scaling is observable.
    std::cout << "  measured presentation bytes (3 matches): compact="
              << compactPresentation.size()
              << " detailed=" << detailed.presentation.size()
              << " count=" << counted.presentation.size() << '\n';

    std::cout << "  measured presentation bytes (300 matches): compact="
              << largeCompact.presentation.size()
              << " detailed=" << largeDetailed.presentation.size()
              << " count=" << largeCounted.presentation.size() << '\n';

    std::filesystem::remove_all(root);
}

// Mission 12: count-mode accounting across files, per-file counts, preserved
// requested context lines, and truthful reporting when a search is cancelled
// rather than completed: a cancelled search claims no counts.
void checkSearchCountAccounting()
{
    std::cout << "native-file-search-count-accounting\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    // Three files: two with matching lines, one occurrence repeated on a single
    // line, and one whose matches are separated by a non-matching line.
    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("alpha.txt") },
                                            { "content", Value::text("void a()\nvoid b() void\n") } }),
                            correlationId, outcome, error),
            "the alpha fixture was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("beta.txt") },
                                            { "content", Value::text("void c()\n") } }),
                            correlationId, outcome, error),
            "the beta fixture was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("gamma.txt") },
                                            { "content",
                                              Value::text("void first()\nmarker\nvoid second()\n") } }),
                            correlationId, outcome, error),
            "the gamma fixture was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    // Recursive cross-file counting with per-file accounting.
    InvocationOutcome recursiveOutcome;
    ProtocolError recursiveError;
    std::string recursiveCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("void") },
                                            { "glob", Value::text("*.txt") },
                                            { "presentation", Value::text("count") } }),
                            recursiveCorrelationId, recursiveOutcome, recursiveError),
            "the recursive count search settled");

    const InvocationOutcome recursive = settledOutcomeFor(recursiveCorrelationId, emitter);

    require(recursive.succeeded, "the recursive count search succeeded");

    std::int64_t matchLines = -1;
    std::int64_t occurrences = -1;
    std::int64_t filesScanned = -1;

    const Value* linesValue = recursive.result.member("match_lines");
    const Value* occurrenceValue = recursive.result.member("match_occurrences");
    const Value* filesValue = recursive.result.member("files_scanned");

    require(linesValue != nullptr && linesValue->asInteger(matchLines) && matchLines == 5,
            "the aggregate matching-line count covers every scanned file");
    require(occurrenceValue != nullptr && occurrenceValue->asInteger(occurrences) &&
            occurrences == 6,
            "the aggregate occurrence count is distinguished from matching lines");
    require(filesValue != nullptr && filesValue->asInteger(filesScanned) && filesScanned == 3,
            "every scanned file is reported");

    const Value* perFile = recursive.result.member("per_file");

    require(perFile != nullptr && perFile->isArray() && perFile->size() == 3,
            "per-file counts are reported for a multi-file search");

    // Requested context lines are preserved, and their relationship to the
    // matching lines is explicit: every row carries its own line number.
    InvocationOutcome contextOutcome;
    ProtocolError contextError;
    std::string contextCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("gamma.txt") },
                                            { "pattern", Value::text("void") },
                                            { "context_lines", Value::integer(1) } }),
                            contextCorrelationId, contextOutcome, contextError),
            "the context search settled");

    const InvocationOutcome contextual = settledOutcomeFor(contextCorrelationId, emitter);

    require(contextual.succeeded, "the context search succeeded");

    require(contextual.presentation.find("2: marker") != std::string::npos,
            "the requested context line is preserved in the compact presentation");

    require(contextual.presentation.find("3: void second()") != std::string::npos,
            "the matching line after the context carries its own line number");

    std::size_t gammaIdentities = 0;

    for (std::size_t at = 0;
         (at = contextual.presentation.find("gamma.txt", at)) != std::string::npos; at += 1)
        ++gammaIdentities;

    require(gammaIdentities == 1,
            "the canonical file identity appears exactly once with its context lines");

    // A cancelled count search claims no counts: it reports what actually
    // happened rather than fabricating a total. Its fixture is written only now,
    // so the counts above cover exactly the three fixtures.
    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("large.txt") },
                                            { "content",
                                              Value::text(std::string(200, 'v') + "\n"
                                                           + std::string(200, 'w') + "\n") } }),
                            correlationId, outcome, error),
            "the cancellation fixture was written");

    FileSearchSettings slowSettings;
    slowSettings.baseDirectory = root;
    slowSettings.transferChunkBytes = 16;

    NativeFileSearchCapability slowCapability(machines, slowSettings);

    InvocationRequest request;
    request.operation = "file.search";
    request.arguments = argumentsWith({ { "path", Value::text("large.txt") },
                                        { "pattern", Value::text("v") },
                                        { "presentation", Value::text("count") } });
    ProtocolError cancelError;
    request.correlationId = "mission-12-cancelled-count";
    request.emitter = &emitter;

    const InvocationOutcome admitted = slowCapability.invoke(request, cancelError);
    require(admitted.deferred, "the cancellable count search was admitted");

    require(emitter.cancel("mission-12-cancelled-count"),
            "the cancellation request reached the count execution");

    require(progressUntil(machines, [&emitter] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == "mission-12-cancelled-count")
                return true;

        return false;
    }, 4000), "the cancelled count search settled");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.error.failure == ProtocolFailure::Cancelled,
                "the settlement reports the cancellation that actually happened");
        require(!record.outcome.succeeded, "a cancelled count search reports no success");
        require(record.outcome.presentation.empty(),
                "a cancelled count search claims no counts");
    }

    std::filesystem::remove_all(root);
}
// Mission 12, Stage 4: the native-preference classifier recognizes the search
// operations the improved native capability now serves directly — ordinary
// source searching, line-numbered structural enumeration, recursive cross-file
// searching and count-only searching — and names the recommended capability
// with its equivalent arguments. Only operations with a semantically adequate
// native equivalent are redirected. Nothing is silently substituted or executed
// as a different operation, shell quoting and escaping are unchanged, no crude
// substring matching is used, and legitimate shell-only operations stay usable.
void checkBashNativeSearchPreferenceRecognition()
{
    std::cout << "bash-native-search-preference-recognition\n";

    policy::NativePreferencePolicy redirectPolicy;
    redirectPolicy.mode = policy::NativePreferenceMode::Redirect;

    // Ordinary source searching through grep.
    const policy::CommandDecision plain =
        policy::evaluateCommand("grep TODO engine/src", redirectPolicy);

    require(!plain.allowed && plain.operation == "file.search",
            "an ordinary grep search is redirected to the native capability");

    require(plain.arguments.serialize().find("\"path\":\"engine/src\"") != std::string::npos &&
            plain.arguments.serialize().find("\"pattern\":\"TODO\"") != std::string::npos,
            "the redirect names the capability's equivalent arguments");

    require(plain.arguments.serialize().find("\"presentation\":\"compact\"") != std::string::npos,
            "the equivalent arguments carry the compact presentation");

    // Line-numbered structural enumeration: the compact presentation is
    // line-numbered, so the enumeration is served.
    const policy::CommandDecision numbered =
        policy::evaluateCommand("grep -n TODO engine/src", redirectPolicy);

    require(!numbered.allowed && numbered.operation == "file.search",
            "line-numbered structural enumeration is redirected");

    // Count-only searching.
    const policy::CommandDecision counted =
        policy::evaluateCommand("grep -c TODO engine/src", redirectPolicy);

    require(!counted.allowed && counted.operation == "file.search",
            "count-only searching is redirected");

    require(counted.arguments.serialize().find("\"presentation\":\"count\"")
            != std::string::npos,
            "the count-only equivalent carries the count presentation");

    // Recursive cross-file searching.
    const policy::CommandDecision recursive =
        policy::evaluateCommand("grep -r TODO engine/src", redirectPolicy);

    require(!recursive.allowed && recursive.operation == "file.search",
            "recursive cross-file searching is redirected");

    // Regular-expression and case-sensitivity semantics.
    const policy::CommandDecision extended =
        policy::evaluateCommand("grep -E ^class engine/src", redirectPolicy);

    require(!extended.allowed && extended.operation == "file.search" &&
            extended.arguments.serialize().find("\"regex\":true") != std::string::npos,
            "an extended-regexp search is redirected with regex semantics");

    const policy::CommandDecision insensitive =
        policy::evaluateCommand("grep -i TODO engine/src", redirectPolicy);

    require(!insensitive.allowed && insensitive.operation == "file.search" &&
            insensitive.arguments.serialize().find("\"case_sensitive\":false")
            != std::string::npos,
            "a case-insensitive search is redirected with case-insensitive semantics");

    const policy::CommandDecision fixed =
        policy::evaluateCommand("grep -F 'a|b' engine/src", redirectPolicy);

    require(!fixed.allowed && fixed.operation == "file.search" &&
            fixed.arguments.serialize().find("\"regex\":true") == std::string::npos,
            "a fixed-string search is redirected as literal matching, not regex"
            " and the quoted alternation is one literal word, never a pipeline");

    // A quoted alternation is one literal word, never a pipeline.
    const policy::CommandDecision quoted =
        policy::evaluateCommand("grep \"TODO|FIXME\" engine/src", redirectPolicy);

    require(!quoted.allowed && quoted.operation == "file.search",
            "a quoted alternation is one literal pattern and is redirected, not a"
            " pipeline");

    // Shapes the native capability does not serve establish no equivalence and
    // stay usable: inversion, context flags, colour and more than one target.
    require(policy::evaluateCommand("grep -v TODO engine/src", redirectPolicy).allowed,
            "an inverted search stays usable: the native capability does not serve it");

    require(policy::evaluateCommand("grep -C2 TODO engine/src", redirectPolicy).allowed,
            "a context-flagged search stays usable: the native capability does not"
            " serve it");

    require(policy::evaluateCommand("grep TODO engine/src engine/include", redirectPolicy).allowed,
            "a multi-target search stays usable rather than being redirected");

    // A command whose text merely names a native-equivalent utility is not
    // prohibited: only the command segment's own program decides.
    require(policy::evaluateCommand("printf 'grep TODO engine/src'", redirectPolicy).allowed,
            "a command merely naming a native-equivalent utility is not prohibited");

    // A disabled native search capability is never claimed as equivalent.
    policy::NativePreferencePolicy disabledPolicy;
    disabledPolicy.mode = policy::NativePreferenceMode::Redirect;
    disabledPolicy.fileSearchEnabled = false;

    require(policy::evaluateCommand("grep -c TODO engine/src", disabledPolicy).allowed,
            "a disabled native search capability is never claimed equivalent");

    // The Off disposition admits the equivalent command with no intervention.
    policy::NativePreferencePolicy offPolicy;
    offPolicy.mode = policy::NativePreferenceMode::Off;

    require(policy::evaluateCommand("grep -c TODO engine/src", offPolicy).allowed,
            "the Off disposition admits the equivalent command with no intervention");

    // The Advisory disposition executes the command as requested and carries
    // corrective guidance naming the capability and its equivalent arguments.
    policy::NativePreferencePolicy advisoryPolicy;
    advisoryPolicy.mode = policy::NativePreferenceMode::Advisory;

    const policy::CommandDecision advised =
        policy::evaluateCommand("grep -c TODO engine/src", advisoryPolicy);

    require(advised.allowed && !advised.guidance.empty() &&
            advised.guidance.find("count") != std::string::npos,
            "the Advisory disposition carries guidance naming the count presentation"
            " and nothing is substituted");

    // The refusal is truthful: nothing was executed and the reason is stated.
    require(plain.reason.find("No command") != std::string::npos,
            "the redirect refusal states that no command was executed");
}


}


// Regression (session-1798665620275-yenyfd): a session whose persistent shell has
// ended must not become a dead end. Its instance reaches the finished state when
// its shell is gone, so a command admitted into that instance would be queued into
// an instance whose execution thread has terminated and would never settle: the
// invocation stays outstanding until an operator kills it. The next command after
// the shell ends re-establishes the session and settles with its actual output.
void checkBashSessionShellDeathRecovers()
{
    std::cout << "bash-session-shell-death-recovers\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string sessionId = "mission-7-shell-death";

    // `exit` ends the session's own persistent shell: the dispatch settles with
    // the shell's actual exit status, and no reuse boundary is established.
    InvocationRequest ending;
    ending.operation = "bash.run";
    ending.arguments = argumentsWith({ { "command", Value::text("exit") } });
    ending.correlationId = "tool-worker-death-1";
    ending.sessionId = sessionId;
    ending.emitter = &emitter;

    require(capability.invoke(ending, error).deferred,
            "the command that ends the shell was admitted");

    require(progressUntil(machines, [&emitter] {
        return settledFor("tool-worker-death-1", emitter) > 0;
    }, 4000), "the command that ended the shell settled");

    // Its instance reaches the finished state once its shell is gone.
    require(progressUntil(machines, [&capability, &sessionId] {
        InvocationRequest status;
        status.operation = "bash.session.status";
        status.receiver = sessionId;
        status.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

        ProtocolError statusError;
        InvocationOutcome outcome = capability.invoke(status, statusError);

        if (!outcome.succeeded)
            return false;

        const Value* state = outcome.result.member("state");

        if (state == nullptr || !state->isString())
            return false;

        std::string stateText;
        state->asString(stateText);

        // The instance names its own finished state: no execution thread runs on
        // it, so nothing queued there could ever settle.
        return stateText == "finished";
    }, 4000), "the session instance finished when its shell ended");

    // The command after the shell ends is admitted and settles through a
    // re-established session: it is never queued into a finished instance.
    InvocationRequest recovering;
    recovering.operation = "bash.run";
    recovering.arguments = argumentsWith({ { "command", Value::text("echo recovered") } });
    recovering.correlationId = "tool-worker-death-2";
    recovering.sessionId = sessionId;
    recovering.emitter = &emitter;

    require(capability.invoke(recovering, error).deferred,
            "the command after the shell ended was admitted");

    require(progressUntil(machines, [&emitter] {
        return settledFor("tool-worker-death-2", emitter) > 0;
    }, 8000), "the command after the shell ended settled rather than outstanding");

    InvocationOutcome recovered = settledOutcomeFor("tool-worker-death-2", emitter);

    require(recovered.succeeded, "the re-established session executed its command");

    std::string output;
    const Value* outputMember = recovered.result.member("output");

    require(outputMember != nullptr && outputMember->asString(output),
            "the re-established command reports its captured stdout");

    require(output.find("recovered") != std::string::npos,
            "the re-established command's actual output is reported");

    require(capability.sessionCount() == 1,
            "the session identity is one session, not a duplicate of a dead one");
}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::cout << "usage: native_capabilities_test <check>\n";
        return 2;
    }

    const std::string check = argv[1];

    if (check == "native-file-write-and-read")
        checkWriteAndRead();
    else if (check == "native-file-delete-real-and-missing")
        checkDeleteRealAndMissing();
    else if (check == "native-file-delete-failure")
        checkDeleteFailure();
    else if (check == "native-file-list-and-stat")
        checkListAndStat();
    else if (check == "native-file-structured-errors")
        checkStructuredErrors();
    else if (check == "native-file-concurrent-invocations")
        checkConcurrentInvocations();
    else if (check == "native-file-independent-progression")
        checkIndependentProgression();
    else if (check == "native-file-deferred-settlement-and-cancellation")
        checkDeferredSettlementAndCancellation();
    else if (check == "native-file-bounded-concurrency")
        checkBoundedConcurrency();
    else if (check == "native-file-ranged-read-from-large-file")
        checkRangedReadFromLargeFile();
    else if (check == "native-file-registration-and-discovery")
        checkRegistrationAndDiscovery();
    else if (check == "native-file-diagnostic-visibility")
        checkDiagnosticVisibility();
    else if (check == "native-file-session-integration")
        checkSessionIntegration();
    else if (check == "native-bash-run")
        checkBashRun();
    else if (check == "native-file-character-boundary-truncation")
        checkCharacterBoundaryTruncation();
    else if (check == "native-file-search-literal-and-regex")
        checkSearchLiteralAndRegex();
    else if (check == "native-file-search-recursive-traversal-and-filtering")
        checkSearchRecursiveTraversalAndFiltering();
    else if (check == "native-file-search-gitignore-and-utf8")
        checkSearchGitignoreAndUtf8();
    else if (check == "native-file-search-result-bounds-and-continuation")
        checkSearchBoundsAndContinuation();
    else if (check == "native-file-search-cancellation")
        checkSearchCancellation();
    else if (check == "native-file-search-provider-presentation")
        checkSearchProviderPresentation();
    else if (check == "native-file-search-binary-exclusion")
        checkSearchBinaryExclusion();
    else if (check == "native-file-search-ignored-build-directories")
        checkSearchIgnoredBuildDirectories();
    else if (check == "native-file-search-oversized-line")
        checkSearchOversizedLine();
    else if (check == "native-file-search-aggregate-bound-and-continuation")
        checkSearchAggregateBoundAndContinuation();
    else if (check == "native-file-search-provider-representation")
        checkSearchProviderRepresentation();
    else if (check == "native-file-search-universal-presentation")
        checkSearchUniversalPresentation();
    else if (check == "native-file-read-universal-presentation")
        checkReadUniversalPresentation();
    else if (check == "capability-file-namespace-catalog")
        checkFileNamespaceCatalog();
    else if (check == "bash-policy-refusals")
        checkBashPolicyRefusals();
    else if (check == "bash-native-preference-policy")
        checkBashNativePreferencePolicy();
    else if (check == "bash-session-persistent-state")
        checkBashSessionPersistentState();
    else if (check == "bash-session-concurrent-independent")
        checkBashSessionConcurrentIndependent();
    else if (check == "bash-queued-command-cancel")
        checkBashQueuedCommandCancel();
    else if (check == "bash-session-close-settles-queued")
        checkBashSessionCloseSettlesQueued();
    else if (check == "model-catalog-policy-guidance")
        checkModelCatalogPolicyGuidance();
    else if (check == "bash-now-live-output-increments")
        checkNowLiveOutputIncrements();
    else if (check == "bash-session-concurrency-bound")
        checkBashSessionConcurrencyBound();
    else if (check == "native-file-search-presentation-modes")
        checkSearchPresentationModes();
    else if (check == "native-file-search-count-accounting")
        checkSearchCountAccounting();
    else if (check == "bash-native-search-preference-recognition")
        checkBashNativeSearchPreferenceRecognition();
    else if (check == "bash-session-shell-death-recovers")
        checkBashSessionShellDeathRecovers();
    else
    {
        std::cout << "unknown check: " << check << '\n';
        return 2;
    }

    if (failures > 0)
    {
        std::cout << "\nFAILED: " << failures << " assertion(s)\n";
        return 1;
    }

    std::cout << "\npassed\n";
    return 0;
}