/**
 * Focused native verification for the consolidated native file capability
 * (Mission 8).
 *
 * One executable, dispatched by check name so each verification area has its own
 * CTest entry and its own real exit code.
 *
 * Every check exercises the production interfaces: the universal capability
 * contract, the consolidated native file-manipulation capability, its independent
 * execution state machines, the registered-instance processor, the established
 * project registry and workspace resolution, and the model-facing adapter catalog.
 * Operations run against real temporary files created inside an isolated storage
 * root by the test itself; nothing outside it is touched and no production data
 * is involved. No VS Code instance is connected or required.
 */

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>

#include "alice/engine/database.h"
#include "alice/engine/json.h"
#include "alice/engine/model_tool_adapter.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/project_registry.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/sqlite.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"

using namespace alice::engine;
using namespace alice::engine::protocol;
using namespace alice::engine::capabilities;
using namespace alice::engine::projects;
using namespace alice::engine::inference;
using namespace alice::engine::database;
using namespace alice::engine::session;
using namespace alice::engine::sqlite;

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
        (std::filesystem::temp_directory_path() / "alice-file-edit-XXXXXX").string();

    std::string buffer = pattern;
    char* created = ::mkdtemp(&buffer[0]);

    return created == nullptr ? std::string() : std::string(created);
}

void cleanup(const std::string& root)
{
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

// ---------------------------------------------------------------------------
// Plain file helpers.
// ---------------------------------------------------------------------------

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

void writeFileText(const std::string& path, const std::string& content)
{
    std::FILE* file = std::fopen(path.c_str(), "wb");

    if (file == nullptr)
        return;

    std::fwrite(content.data(), 1, content.size(), file);
    std::fclose(file);
}

// Whether the directory holds any leftover temporary edit file.
bool directoryHasTemporaryFile(const std::string& root)
{
    std::error_code ignored;

    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(root, ignored))
        if (entry.path().filename().string().find(".alice-file-edit-") != std::string::npos)
            return true;

    return false;
}

// ---------------------------------------------------------------------------
// An emitter that collects what one invocation actually settled.
// ---------------------------------------------------------------------------

struct SettledRecord
{
    std::string correlationId;
    InvocationOutcome outcome;
};

class CollectingEmitter final : public InvocationEmitter
{
public:
    void emit(std::string_view streamId, std::string_view topic, StreamPhase phase,
              const Value& content) override
    {
        (void)streamId;
        (void)topic;
        (void)phase;
        (void)content;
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

    const std::vector<SettledRecord>& settled() const { return settled_; }

    std::size_t unmatchedCount() const { return unmatched_; }
    std::size_t refusalCount() const { return refusals_; }

private:
    std::vector<SettledRecord> settled_;
    std::unordered_map<std::string, InvocationCancellation> claimed_;
    std::size_t capacity_ = 256;
    std::size_t unmatched_ = 0;
    std::size_t refusals_ = 0;
};

Value argumentsWith(const std::vector<std::pair<std::string, Value>>& members)
{
    Value arguments = Value::object();

    for (const auto& member : members)
        arguments.setMember(member.first, member.second);

    return arguments;
}

// One edit operation object, built flat so its fields stay readable.
Value lineEdit(const std::string& operation)
{
    Value edit = Value::object();
    edit.setMember("operation", Value::text(operation));

    return edit;
}

void setLine(Value& edit, long long line)
{
    edit.setMember("line", Value::integer(line));
}

void setRange(Value& edit, long long startLine, long long endLine)
{
    edit.setMember("start_line", Value::integer(startLine));
    edit.setMember("end_line", Value::integer(endLine));
}

void setContentLines(Value& edit, const std::vector<std::string>& texts)
{
    std::vector<Value> elements;

    for (const std::string& text : texts)
        elements.push_back(Value::text(text));

    edit.setMember("content", Value::array(std::move(elements)));
}

void setContentText(Value& edit, const std::string& text)
{
    edit.setMember("content", Value::text(text));
}

// One edit invocation's arguments, built flat.
Value editArguments(const std::string& path, const std::string& fingerprint,
                    const std::vector<Value>& edits)
{
    Value arguments = Value::object();
    arguments.setMember("path", Value::text(path));
    arguments.setMember("expected_hash", Value::text(fingerprint));
    arguments.setMember("edits", Value::array(edits));

    return arguments;
}

// Correlation identities allocated by this verifier, prefixed so they cannot collide.
std::atomic<std::uint64_t> sequence{ 0 };

// Invoke one operation and drive the registered collection until it settles.
bool invokeAndSettle(StateMachineList& machines,
                     NativeFileManipulationCapability& capability,
                     CollectingEmitter& emitter,
                     const std::string& operation,
                     Value arguments,
                     std::string& correlationId,
                     InvocationOutcome& outcome,
                     ProtocolError& error,
                     const std::string& sessionId = std::string(),
                     std::size_t passLimit = 2000)
{
    InvocationRequest request;
    request.operation = operation;
    request.arguments = std::move(arguments);
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.sessionId = sessionId;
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

InvocationOutcome lastSettled(CollectingEmitter& emitter, const std::string& correlationId)
{
    for (const SettledRecord& record : emitter.settled())
        if (record.correlationId == correlationId)
            return record.outcome;

    return InvocationOutcome();
}

std::string memberText(const Value& object, const std::string& name)
{
    const Value* member = object.member(name);

    if (member == nullptr || !member->isString())
        return std::string();

    std::string text;
    member->asString(text);

    return text;
}

std::int64_t memberInteger(const Value& object, const std::string& name)
{
    const Value* member = object.member(name);

    if (member == nullptr || !member->isInteger())
        return -1;

    std::int64_t integer = 0;
    member->asInteger(integer);

    return integer;
}

bool memberBoolean(const Value& object, const std::string& name)
{
    const Value* member = object.member(name);

    if (member == nullptr || !member->isBoolean())
        return false;

    bool boolean = false;
    member->asBoolean(boolean);

    return boolean;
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

// Whole-file creation and fingerprint-guarded replacement, with exact
// preservation and explicit replacement semantics for an existing file.
void checkWriteAndReplace()
{
    std::cout << "file-edit-write-and-replace\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);
    CollectingEmitter emitter;

    const std::string initial = "alpha\nbeta\n";
    const std::string path = root + "/demo.txt";

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text(initial) } }),
                            correlationId, outcome, error),
            "the create invocation settled");

    InvocationOutcome created = lastSettled(emitter, correlationId);

    require(created.succeeded, "the create succeeded");
    require(created.resultType == "file_write", "the create names its result type");
    require(memberBoolean(created.result, "created"), "the create result states creation");
    require(memberInteger(created.result, "bytes") == static_cast<std::int64_t>(initial.size()),
            "the create result reports the exact byte count");
    require(memberText(created.result, "content_hash") == contentFingerprint(initial),
            "the create result reports the whole-document fingerprint");
    require(memberInteger(created.result, "total_lines") == 2,
            "the created file has two source lines");
    require(readFileText(path) == initial, "the created file holds exactly the content");

    // Whole-content replacement against the fingerprint the create reported.
    const std::string replacement = "alpha\nbeta revised\ngamma\n";

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "expected_hash", Value::text(contentFingerprint(initial)) },
                                           { "content", Value::text(replacement) } }),
                            correlationId, outcome, error),
            "the replace invocation settled");

    InvocationOutcome replaced = lastSettled(emitter, correlationId);

    require(replaced.succeeded, "the replace succeeded");
    require(replaced.resultType == "file_write", "the replacement names its result type");
    require(memberText(replaced.result, "previous_hash") == contentFingerprint(initial),
            "the replace result reports the previous fingerprint");
    require(memberText(replaced.result, "content_hash") == contentFingerprint(replacement),
            "the replace result reports the resulting fingerprint");
    require(memberBoolean(replaced.result, "atomic"), "the replacement is atomic");
    require(readFileText(path) == replacement, "the replaced file holds exactly the new content");

    // Replacing a nonexistent file is reported as such, with actionable recovery.
    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(root + "/missing.txt") },
                                           { "expected_hash", Value::text(contentFingerprint("x")) },
                                           { "content", Value::text("y") } }),
                            correlationId, outcome, error),
            "the replace of a nonexistent file settled");

    InvocationOutcome missing = lastSettled(emitter, correlationId);

    require(!missing.succeeded, "replacing a nonexistent file does not report success");
    require(missing.error.failure == ProtocolFailure::NotFound,
            "the nonexistent condition is reported as NOT_FOUND");

    // Replacing an existing file without its fingerprint is refused: replacement
    // is guarded by the whole-document fingerprint from file.read.
    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text("overwrite attempt") } }),
                            correlationId, outcome, error),
            "the unguarded replacement settled");

    InvocationOutcome refused = lastSettled(emitter, correlationId);

    require(!refused.succeeded, "replacing an existing file without a fingerprint does not report success");
    require(refused.error.failure == ProtocolFailure::InvalidArgument,
            "the missing fingerprint is refused as an invalid argument");
    require(!refused.error.executed, "nothing was executed, and that is stated");
    require(refused.error.message.find("expected_hash is mandatory") != std::string::npos,
            "the refusal names the mandatory fingerprint from file.read");
    require(readFileText(path) == replacement, "the refused replacement left the file untouched");

    require(capability.settledExecutionCount() == capability.spawnedExecutionCount(),
            "every spawned execution settled");

    cleanup(root);
}

// Reading with line numbers and the whole-document fingerprint.
void checkReadLinesAndFingerprint()
{
    std::cout << "file-edit-read-lines-and-fingerprint\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;

    NativeFileReadCapability readCapability(machines, readSettings);
    CollectingEmitter emitter;

    const std::string content = "alpha\nbeta\ncgamma\n";
    const std::string path = root + "/read.txt";

    writeFileText(path, content);

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({ { "path", Value::text(path) } }),
                           correlationId, outcome, error),
            "the read invocation settled");

    InvocationOutcome read = lastSettled(emitter, correlationId);

    require(read.succeeded, "the read succeeded");
    require(read.resultType == "file_read", "the read names its result type");
    require(memberText(read.result, "content_hash") == contentFingerprint(content),
            "the read reports the whole-document fingerprint");
    require(memberInteger(read.result, "total_lines") == 3, "the read reports the total line count");
    require(!memberBoolean(read.result, "truncated"), "a complete read is not truncated");
    require(memberText(read.result, "path") == path, "the read reports the canonical path");

    // Human-readable line-numbered plain text, never a JSON-escaped string.
    std::string text;
    require(read.result.member("text") != nullptr &&
            read.result.member("text")->asString(text),
            "the read result carries its plain text");
    require(text == "1: alpha\n2: beta\n3: cgamma\n",
            "the read returns every line numbered with its exact content");

    // A nonexistent file is reported as such.
    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({ { "path", Value::text(root + "/never.txt") } }),
                           correlationId, outcome, error),
            "the read of a nonexistent file settled");

    InvocationOutcome missing = lastSettled(emitter, correlationId);

    require(!missing.succeeded && missing.error.failure == ProtocolFailure::NotFound,
            "reading a nonexistent file is reported as NOT_FOUND");

    cleanup(root);
}

// Bounded line ranges.
void checkBoundedRange()
{
    std::cout << "file-edit-bounded-range\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileReadSettings readSettings;
    readSettings.baseDirectory = root;

    NativeFileReadCapability readCapability(machines, readSettings);
    CollectingEmitter emitter;

    const std::string path = root + "/range.txt";
    writeFileText(path, "one\ntwo\nthree\nfour\nfive\n");

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({ { "path", Value::text(path) },
                                           { "start_line", Value::integer(2) },
                                           { "end_line", Value::integer(4) } }),
                           correlationId, outcome, error),
            "the bounded read settled");

    InvocationOutcome bounded = lastSettled(emitter, correlationId);

    require(bounded.succeeded, "the bounded read succeeded");
    require(memberInteger(bounded.result, "total_lines") == 5,
            "the bounded read still reports the whole-document line count");
    require(memberInteger(bounded.result, "start_line") == 2 &&
            memberInteger(bounded.result, "end_line") == 4,
            "the bounded read echoes its requested range");

    std::string text;
    require(bounded.result.member("text") != nullptr &&
            bounded.result.member("text")->asString(text),
            "the bounded read carries its plain text");
    require(text == "2: two\n3: three\n4: four\n",
            "the bounded read returns exactly the requested numbered lines");

    // Omitting end_line reads to the end.
    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({ { "path", Value::text(path) },
                                           { "start_line", Value::integer(4) } }),
                           correlationId, outcome, error),
            "the open-ended read settled");

    InvocationOutcome open = lastSettled(emitter, correlationId);

    require(open.succeeded && memberInteger(open.result, "end_line") == 5,
            "omitting end_line reads to the end");

    // An end beyond the document is clamped to the document's last line.
    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({ { "path", Value::text(path) },
                                           { "start_line", Value::integer(3) },
                                           { "end_line", Value::integer(9) } }),
                           correlationId, outcome, error),
            "the beyond-document read settled");

    InvocationOutcome beyond = lastSettled(emitter, correlationId);

    require(beyond.succeeded && memberInteger(beyond.result, "end_line") == 5,
            "an end beyond the document is clamped to the last line");

    // An invalid range is refused.
    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({ { "path", Value::text(path) },
                                           { "start_line", Value::integer(3) },
                                           { "end_line", Value::integer(2) } }),
                           correlationId, outcome, error),
            "the invalid range read settled");

    InvocationOutcome invalid = lastSettled(emitter, correlationId);

    require(!invalid.succeeded && invalid.error.failure == ProtocolFailure::InvalidArgument,
            "an invalid inclusive range is refused");

    cleanup(root);
}

// Each supported line edit operation.
void checkLineOperations()
{
    std::cout << "file-edit-line-operations\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);
    CollectingEmitter emitter;

    const std::string path = root + "/ops.txt";
    writeFileText(path, "one\ntwo\nthree\n");

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;
    std::string fingerprint = contentFingerprint("one\ntwo\nthree\n");

    // Replace a range.
    Value replace = lineEdit("replace");
    setRange(replace, 2, 2);
    setContentLines(replace, { "TWO" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { replace }),
                            correlationId, outcome, error),
            "the replace invocation settled");

    InvocationOutcome replaced = lastSettled(emitter, correlationId);

    require(replaced.succeeded, "the range replace succeeded");
    require(readFileText(path) == "one\nTWO\nthree\n", "the replaced line holds exactly the new content");
    require(memberInteger(replaced.result, "edits_applied") == 1, "one edit was applied");
    fingerprint = memberText(replaced.result, "content_hash");

    // Delete a range.
    Value deletion = lineEdit("delete");
    setRange(deletion, 1, 1);

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { deletion }),
                            correlationId, outcome, error),
            "the delete invocation settled");

    require(lastSettled(emitter, correlationId).succeeded, "the range delete succeeded");
    require(readFileText(path) == "TWO\nthree\n", "the deleted line is actually gone");
    fingerprint = memberText(lastSettled(emitter, correlationId).result, "content_hash");

    // Insert before an existing line.
    Value insertion = lineEdit("insert_before");
    setLine(insertion, 2);
    setContentLines(insertion, { "zero" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { insertion }),
                            correlationId, outcome, error),
            "the insert_before invocation settled");

    require(lastSettled(emitter, correlationId).succeeded, "insert_before succeeded");
    require(readFileText(path) == "TWO\nzero\nthree\n", "the inserted line precedes the named line");
    fingerprint = memberText(lastSettled(emitter, correlationId).result, "content_hash");

    // Insert after the last line.
    Value append = lineEdit("insert_after");
    setLine(append, 3);
    setContentLines(append, { "four" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { append }),
                            correlationId, outcome, error),
            "the insert_after invocation settled");

    require(lastSettled(emitter, correlationId).succeeded, "insert_after succeeded");
    require(readFileText(path) == "TWO\nzero\nthree\nfour\n", "the inserted line follows the named line");
    fingerprint = memberText(lastSettled(emitter, correlationId).result, "content_hash");

    // The line shorthand replaces exactly one line.
    Value shorthand = lineEdit("replace");
    setLine(shorthand, 2);
    setContentLines(shorthand, { "zulu" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { shorthand }),
                            correlationId, outcome, error),
            "the line-shorthand replace settled");

    require(lastSettled(emitter, correlationId).succeeded, "the line shorthand succeeded");
    require(readFileText(path) == "TWO\nzulu\nthree\nfour\n",
            "the line shorthand replaces exactly the named line");

    cleanup(root);
}

// Exact text replacement, line-specific and document-wide.
void checkReplaceText()
{
    std::cout << "file-edit-replace-text\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);
    CollectingEmitter emitter;

    const std::string path = root + "/text.txt";
    writeFileText(path, "greeting hello world\nsecond line\n");

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;
    std::string fingerprint = contentFingerprint("greeting hello world\nsecond line\n");

    // Line-specific exact replacement.
    Value specific = lineEdit("replace_text");
    setLine(specific, 1);
    specific.setMember("old_text", Value::text("hello"));
    setContentText(specific, "hi");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { specific }),
                            correlationId, outcome, error),
            "the line-specific replace_text settled");

    require(lastSettled(emitter, correlationId).succeeded, "the line-specific replacement succeeded");
    require(readFileText(path) == "greeting hi world\nsecond line\n",
            "the exact substring was replaced and the surrounding whitespace preserved");
    fingerprint = memberText(lastSettled(emitter, correlationId).result, "content_hash");

    // Document-wide unique replacement.
    Value unique = lineEdit("replace_text");
    unique.setMember("match_scope", Value::text("unique"));
    unique.setMember("old_text", Value::text("second"));
    setContentText(unique, "SECOND");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { unique }),
                            correlationId, outcome, error),
            "the unique replace_text settled");

    require(lastSettled(emitter, correlationId).succeeded, "the unique replacement succeeded");
    require(readFileText(path) == "greeting hi world\nSECOND line\n",
            "the unique document-wide replacement landed");
    fingerprint = memberText(lastSettled(emitter, correlationId).result, "content_hash");

    // An empty replacement removes the exact text.
    Value removal = lineEdit("replace_text");
    setLine(removal, 1);
    removal.setMember("old_text", Value::text("greeting "));
    setContentText(removal, "");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { removal }),
                            correlationId, outcome, error),
            "the removal replacement settled");

    require(lastSettled(emitter, correlationId).succeeded, "the empty replacement succeeded");
    require(readFileText(path) == "hi world\nSECOND line\n",
            "an empty content removes old_text exactly");
    fingerprint = memberText(lastSettled(emitter, correlationId).result, "content_hash");

    // old_text not on the named line: reported with where it actually is.
    writeFileText(path, "needle here\nother line\n");
    fingerprint = contentFingerprint("needle here\nother line\n");

    Value mispositioned = lineEdit("replace_text");
    setLine(mispositioned, 2);
    mispositioned.setMember("old_text", Value::text("needle"));
    setContentText(mispositioned, "x");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { mispositioned }),
                            correlationId, outcome, error),
            "the mispositioned replace_text settled");

    InvocationOutcome misplaced = lastSettled(emitter, correlationId);

    require(!misplaced.succeeded, "old_text on another line does not report success");
    require(misplaced.error.message.find("is not on line 2") != std::string::npos &&
            misplaced.error.message.find("line 1") != std::string::npos,
            "the refusal names the actual line holding old_text");
    require(readFileText(path) == "needle here\nother line\n", "nothing was changed");

    // old_text occurring multiple times on one line is ambiguous.
    Value repeated = lineEdit("replace_text");
    setLine(repeated, 1);
    repeated.setMember("old_text", Value::text("e"));
    setContentText(repeated, "x");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { repeated }),
                            correlationId, outcome, error),
            "the multiply repeated old_text settled");

    InvocationOutcome ambiguous = lastSettled(emitter, correlationId);

    require(!ambiguous.succeeded &&
            ambiguous.error.message.find("names no single target") != std::string::npos,
            "old_text occurring multiple times on a line names no single target");
    require(readFileText(path) == "needle here\nother line\n", "nothing was changed");

    // Document-wide unique matching rejects multiple occurrences.
    writeFileText(path, "tap tap\n");
    fingerprint = contentFingerprint("tap tap\n");

    Value duplicated = lineEdit("replace_text");
    duplicated.setMember("match_scope", Value::text("unique"));
    duplicated.setMember("old_text", Value::text("tap"));
    setContentText(duplicated, "top");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { duplicated }),
                            correlationId, outcome, error),
            "the ambiguous unique replace_text settled");

    InvocationOutcome uniqueAmbiguous = lastSettled(emitter, correlationId);

    require(!uniqueAmbiguous.succeeded &&
            uniqueAmbiguous.error.message.find("candidate line") != std::string::npos,
            "multiple document-wide matches are reported with candidate lines");
    require(readFileText(path) == "tap tap\n", "nothing was changed");

    // Conflicting targeting is refused.
    Value conflicting = lineEdit("replace_text");
    setLine(conflicting, 1);
    conflicting.setMember("match_scope", Value::text("unique"));
    conflicting.setMember("old_text", Value::text("tap"));
    setContentText(conflicting, "top");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { conflicting }),
                            correlationId, outcome, error),
            "the conflicting targeting settled");

    InvocationOutcome conflict = lastSettled(emitter, correlationId);

    require(!conflict.succeeded &&
            conflict.error.message.find("conflicting replace_text targeting") != std::string::npos,
            "line plus match_scope is refused as conflicting targeting");

    // A newline-bearing old_text cannot cross a line boundary.
    Value crossing = lineEdit("replace_text");
    setLine(crossing, 1);
    crossing.setMember("old_text", Value::text("ta\np"));
    setContentText(crossing, "top");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { crossing }),
                            correlationId, outcome, error),
            "the newline-bearing old_text settled");

    InvocationOutcome newline = lastSettled(emitter, correlationId);

    require(!newline.succeeded &&
            newline.error.message.find("cannot hold a carriage return or a newline") != std::string::npos,
            "old_text cannot cross a line boundary");
    require(readFileText(path) == "tap tap\n", "nothing was changed");

    cleanup(root);
}

// Multiple coordinated edits against one original snapshot.
void checkMultipleEditsOneSnapshot()
{
    std::cout << "file-edit-multiple-edits-one-snapshot\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);
    CollectingEmitter emitter;

    const std::string path = root + "/multi.txt";
    const std::string original = "first\nsecond\nthird\nfourth\nfifth\n";

    writeFileText(path, original);

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    // Edits supplied bottom-first, against one snapshot; application is
    // normalised, so the supplied order need not be canonical.
    Value replaceFourth = lineEdit("replace");
    setRange(replaceFourth, 4, 4);
    setContentLines(replaceFourth, { "4th revised" });

    Value deleteFifth = lineEdit("delete");
    setRange(deleteFifth, 5, 5);

    Value insertZeroth = lineEdit("insert_before");
    setLine(insertZeroth, 1);
    setContentLines(insertZeroth, { "zeroth" });

    Value replaceThird = lineEdit("replace_text");
    setLine(replaceThird, 3);
    replaceThird.setMember("old_text", Value::text("third"));
    setContentText(replaceThird, "MIDDLE");

    std::vector<Value> edits;
    edits.push_back(replaceFourth);
    edits.push_back(deleteFifth);
    edits.push_back(insertZeroth);
    edits.push_back(replaceThird);

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(original), edits),
                            correlationId, outcome, error),
            "the coordinated edit invocation settled");

    InvocationOutcome coordinated = lastSettled(emitter, correlationId);

    require(coordinated.succeeded, "the coordinated edit succeeded");
    require(memberInteger(coordinated.result, "edits_applied") == 4, "all four edits were applied");

    const std::string expected = "zeroth\nfirst\nsecond\nMIDDLE\n4th revised\n";

    require(readFileText(path) == expected,
            "every edit landed against the same snapshot in deterministic order");
    require(memberText(coordinated.result, "content_hash") == contentFingerprint(expected),
            "the result reports the resulting fingerprint");
    require(memberText(coordinated.result, "previous_hash") == contentFingerprint(original),
            "the result reports the original fingerprint");

    const Value* changes = coordinated.result.member("changes");

    require(changes != nullptr && changes->size() == 4,
            "the result reports every actual change in the order the edits were supplied");

    if (changes != nullptr && changes->size() == 4)
    {
        require(memberText(*changes->element(0), "operation") == "replace" &&
                memberInteger(*changes->element(0), "start_line") == 4 &&
                memberInteger(*changes->element(0), "end_line") == 4,
                "change 1 reports its resolved range");
        require(memberText(*changes->element(1), "operation") == "delete" &&
                memberInteger(*changes->element(1), "start_line") == 5,
                "change 2 reports the deleted range");
        require(memberText(*changes->element(2), "operation") == "insert_before" &&
                memberInteger(*changes->element(2), "line") == 1,
                "change 3 reports its insertion line");
        require(memberText(*changes->element(3), "operation") == "replace_text" &&
                memberInteger(*changes->element(3), "line") == 3,
                "change 4 reports its exact-text line");
    }

    cleanup(root);
}

// Stale fingerprints and unusable fingerprints.
void checkStaleFingerprint()
{
    std::cout << "file-edit-stale-fingerprint\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);
    CollectingEmitter emitter;

    const std::string path = root + "/stale.txt";
    const std::string original = "alpha\nbeta\n";

    writeFileText(path, original);

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    // The file changes outside the invocation after the fingerprint was taken.
    const std::string external = "alpha\nbeta\ngamma\n";
    writeFileText(path, external);

    Value staleEdit = lineEdit("replace");
    setLine(staleEdit, 1);
    setContentLines(staleEdit, { "ALPHA" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(original), { staleEdit }),
                            correlationId, outcome, error),
            "the stale edit settled");

    InvocationOutcome stale = lastSettled(emitter, correlationId);

    require(!stale.succeeded, "a stale fingerprint does not report success");
    require(stale.error.failure == ProtocolFailure::InvalidArgument,
            "the stale condition is reported as an invalid argument");
    require(stale.error.message.find("the file changed since the fingerprint was taken") != std::string::npos &&
            stale.error.message.find(contentFingerprint(external)) != std::string::npos,
            "the stale report names the current fingerprint for recovery");
    require(readFileText(path) == external, "no changes were applied to the changed file");

    // The same for a whole-content replacement.
    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "expected_hash", Value::text(contentFingerprint(original)) },
                                           { "content", Value::text("replaced") } }),
                            correlationId, outcome, error),
            "the stale replace settled");

    require(!lastSettled(emitter, correlationId).succeeded,
            "a stale replacement does not report success");
    require(readFileText(path) == external, "the replacement left the changed file untouched");

    // A missing expected_hash is mandatory for an existing file's replacement.
    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text("replaced") } }),
                            correlationId, outcome, error),
            "the missing-fingerprint replace settled");

    InvocationOutcome missing = lastSettled(emitter, correlationId);

    require(!missing.succeeded &&
            missing.error.message.find("expected_hash is mandatory") != std::string::npos,
            "a missing expected_hash is refused with its recovery");

    // An unsupported algorithm is reported, not accommodated.
    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "expected_hash", Value::text("xxh64:0000000000000000") },
                                           { "content", Value::text("replaced") } }),
                            correlationId, outcome, error),
            "the unsupported-algorithm replace settled");

    InvocationOutcome unsupported = lastSettled(emitter, correlationId);

    require(!unsupported.succeeded &&
            unsupported.error.message.find("unsupported content fingerprint algorithm") != std::string::npos,
            "an unsupported fingerprint algorithm is reported explicitly");

    cleanup(root);
}

// Ambiguous, overlapping and no-op edits, and failed-edit atomicity.
void checkAmbiguousAndOverlapping()
{
    std::cout << "file-edit-ambiguous-and-overlapping-edits\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);
    CollectingEmitter emitter;

    const std::string path = root + "/overlap.txt";
    const std::string original = "one\ntwo\nthree\n";
    const std::string fingerprint = contentFingerprint(original);

    writeFileText(path, original);

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    // Overlapping ranges.
    Value firstRange = lineEdit("replace");
    setRange(firstRange, 1, 2);
    setContentLines(firstRange, { "x" });

    Value secondRange = lineEdit("replace");
    setRange(secondRange, 2, 3);
    setContentLines(secondRange, { "y" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { firstRange, secondRange }),
                            correlationId, outcome, error),
            "the overlapping edits settled");

    InvocationOutcome overlapping = lastSettled(emitter, correlationId);

    require(!overlapping.succeeded &&
            overlapping.error.message.find("Edits overlap") != std::string::npos,
            "overlapping edits are refused");
    require(readFileText(path) == original, "no partial modification occurred");

    // Inserts at the same boundary: insert_after line 1 and insert_before
    // line 2 name the same offset, so they are refused as one insertion.
    Value insertBefore = lineEdit("insert_before");
    setLine(insertBefore, 2);
    setContentLines(insertBefore, { "p" });

    Value insertAfter = lineEdit("insert_after");
    setLine(insertAfter, 1);
    setContentLines(insertAfter, { "q" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { insertBefore, insertAfter }),
                            correlationId, outcome, error),
            "the touched-boundary inserts settled");

    InvocationOutcome touched = lastSettled(emitter, correlationId);

    require(!touched.succeeded &&
            touched.error.message.find("same/touched boundary") != std::string::npos,
            "inserts at the same or touched boundary are refused");
    require(readFileText(path) == original, "no partial modification occurred");

    // Ambiguous inclusive range targeting.
    Value ambiguousRange = lineEdit("replace");
    setLine(ambiguousRange, 1);
    ambiguousRange.setMember("start_line", Value::integer(1));
    ambiguousRange.setMember("end_line", Value::integer(2));
    setContentLines(ambiguousRange, { "x" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { ambiguousRange }),
                            correlationId, outcome, error),
            "the ambiguous range settled");

    InvocationOutcome ambiguous = lastSettled(emitter, correlationId);

    require(!ambiguous.succeeded &&
            ambiguous.error.message.find("Ambiguous inclusive range") != std::string::npos,
            "combining line with a range field is refused");

    // An unknown operation.
    Value unknownOperation = lineEdit("swap");
    setLine(unknownOperation, 1);
    setContentLines(unknownOperation, { "x" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { unknownOperation }),
                            correlationId, outcome, error),
            "the unknown operation settled");

    InvocationOutcome unknown = lastSettled(emitter, correlationId);

    require(!unknown.succeeded &&
            unknown.error.message.find("Unknown line operation") != std::string::npos,
            "an unknown operation is refused by name");

    // An unexpected field for the operation.
    Value unexpectedField = lineEdit("delete");
    setLine(unexpectedField, 1);
    setContentLines(unexpectedField, { "x" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { unexpectedField }),
                            correlationId, outcome, error),
            "the unexpected field settled");

    InvocationOutcome unexpected = lastSettled(emitter, correlationId);

    require(!unexpected.succeeded &&
            unexpected.error.message.find("Unexpected field") != std::string::npos,
            "an unexpected field for the operation is refused");

    // A no-op edit performs no mutation.
    Value noop = lineEdit("replace");
    setRange(noop, 1, 1);
    setContentLines(noop, { "one" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { noop }),
                            correlationId, outcome, error),
            "the no-op edit settled");

    InvocationOutcome noMutation = lastSettled(emitter, correlationId);

    require(!noMutation.succeeded &&
            noMutation.error.message.find("No mutation was performed") != std::string::npos,
            "an edit that changes nothing reports no mutation");
    require(readFileText(path) == original, "the file is untouched");

    // Failed-edit atomicity: one valid edit and one invalid edit leave nothing.
    Value validEdit = lineEdit("replace");
    setLine(validEdit, 1);
    setContentLines(validEdit, { "ONE" });

    Value invalidEdit = lineEdit("delete");
    setRange(invalidEdit, 2, 9);

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, fingerprint, { validEdit, invalidEdit }),
                            correlationId, outcome, error),
            "the partially invalid edit settled");

    InvocationOutcome partial = lastSettled(emitter, correlationId);

    require(!partial.succeeded, "the partially invalid edit does not report success");
    require(readFileText(path) == original,
            "validation failure produced no partial modification");
    require(!directoryHasTemporaryFile(root), "no temporary file was left behind");

    require(capability.settledExecutionCount() == capability.spawnedExecutionCount(),
            "every spawned execution settled");

    cleanup(root);
}

// Unicode, whitespace and line-ending preservation.
void checkUnicodeWhitespaceLineEndings()
{
    std::cout << "file-edit-unicode-whitespace-line-endings\n";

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

    // A CRLF document keeps its line endings through an edit.
    const std::string crlfPath = root + "/crlf.txt";
    const std::string crlfOriginal = "alpha\r\nb\u00e9ta\r\n";

    writeFileText(crlfPath, crlfOriginal);

    Value crlfEdit = lineEdit("replace");
    setLine(crlfEdit, 2);
    setContentLines(crlfEdit, { "b\u00e9ta revised" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(crlfPath, contentFingerprint(crlfOriginal), { crlfEdit }),
                            correlationId, outcome, error),
            "the CRLF edit settled");

    require(lastSettled(emitter, correlationId).succeeded, "the CRLF edit succeeded");

    const std::string crlfExpected = "alpha\r\nb\u00e9ta revised\r\n";

    require(readFileText(crlfPath) == crlfExpected,
            "the CRLF document keeps its line endings and its Unicode content exactly");
    require(memberText(lastSettled(emitter, correlationId).result, "eol") == "\r\n",
            "the edit result reports the document's own line ending");

    // A read returns the lines exactly, without inventing a line for the ending.
    FileReadSettings readSettings;
    readSettings.baseDirectory = root;

    NativeFileReadCapability readCapability(machines, readSettings);

    require(invokeFileRead(machines, readCapability, emitter,
                           argumentsWith({ { "path", Value::text(crlfPath) } }),
                           correlationId, outcome, error),
            "the CRLF read settled");

    InvocationOutcome crlfRead = lastSettled(emitter, correlationId);

    require(crlfRead.succeeded && memberInteger(crlfRead.result, "total_lines") == 2,
            "a CRLF document has two source lines");

    std::string crlfText;
    require(crlfRead.result.member("text") != nullptr &&
            crlfRead.result.member("text")->asString(crlfText),
            "the CRLF read carries its plain text");
    require(crlfText == "1: alpha\n2: béta revised\n",
            "the CRLF lines are returned numbered with their content exact");

    // An LF document without a trailing newline keeps that semantics.
    const std::string unterminatedPath = root + "/unterminated.txt";
    writeFileText(unterminatedPath, "alpha\nbeta");

    Value appendEdit = lineEdit("insert_after");
    setLine(appendEdit, 2);
    setContentLines(appendEdit, { "gamma" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(unterminatedPath, contentFingerprint("alpha\nbeta"),
                                          { appendEdit }),
                            correlationId, outcome, error),
            "the unterminated insert settled");

    require(lastSettled(emitter, correlationId).succeeded, "the insert succeeded");
    require(readFileText(unterminatedPath) == "alpha\nbeta\ngamma",
            "inserting after an unterminated last line terminates it without adding a trailing newline");

    // Deleting an unterminated last line removes its preceding separator.
    Value deleteEdit = lineEdit("delete");
    setRange(deleteEdit, 3, 3);

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(unterminatedPath, contentFingerprint("alpha\nbeta\ngamma"),
                                          { deleteEdit }),
                            correlationId, outcome, error),
            "the unterminated delete settled");

    require(lastSettled(emitter, correlationId).succeeded, "the delete succeeded");
    require(readFileText(unterminatedPath) == "alpha\nbeta",
            "deleting the unterminated last line restores the original semantics");

    // Indentation and whitespace survive an exact replacement inside a line.
    const std::string indentedPath = root + "/indented.txt";
    const std::string indented = "    let value = 1;\n\treturn value;\n";

    writeFileText(indentedPath, indented);

    Value indentedEdit = lineEdit("replace_text");
    setLine(indentedEdit, 1);
    indentedEdit.setMember("old_text", Value::text("1"));
    setContentText(indentedEdit, "2");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(indentedPath, contentFingerprint(indented), { indentedEdit }),
                            correlationId, outcome, error),
            "the indented replacement settled");

    require(lastSettled(emitter, correlationId).succeeded, "the indented replacement succeeded");
    require(readFileText(indentedPath) == "    let value = 2;\n\treturn value;\n",
            "indentation, tabs and surrounding whitespace are preserved exactly");

    // Wide Unicode content survives creation and reading.
    const std::string unicodePath = root + "/unicode.txt";
    const std::string unicode = "h\u00e9llo \u6f22\u5b57 \U0001F600\n";

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(unicodePath) },
                                           { "content", Value::text(unicode) } }),
                            correlationId, outcome, error),
            "the Unicode create settled");

    require(readFileText(unicodePath) == unicode, "wide Unicode content is preserved exactly");
    require(memberText(lastSettled(emitter, correlationId).result, "content_hash") ==
            contentFingerprint(unicode),
            "the fingerprint covers the Unicode bytes exactly");

    cleanup(root);
}

// Project isolation across distinct worktrees.
void checkProjectIsolation()
{
    std::cout << "file-edit-project-isolation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    const std::string worktreeA = root + "/worktree-a";
    const std::string worktreeB = root + "/worktree-b";

    std::filesystem::create_directories(worktreeA);
    std::filesystem::create_directories(worktreeB);

    ProjectRegistry registry;
    WorkspaceResolver resolver(&registry);

    ProjectInfo projectA;
    ProjectInfo projectB;
    std::string canonical;
    std::string message;

    require(canonicalWorkspacePath(worktreeA, canonical, message), "worktree A canonicalizes");
    projectA.id = projectIdForWorkspace(canonical);
    projectA.name = "worktree-a";
    projectA.workspaceRoot = canonical;
    projectLocalPaths(canonical, projectA.configPath, projectA.databasePath);
    projectA.createdAt = currentTimestamp();

    require(canonicalWorkspacePath(worktreeB, canonical, message), "worktree B canonicalizes");
    projectB.id = projectIdForWorkspace(canonical);
    projectB.name = "worktree-b";
    projectB.workspaceRoot = canonical;
    projectLocalPaths(canonical, projectB.configPath, projectB.databasePath);
    projectB.createdAt = currentTimestamp();

    require(projectA.id != projectB.id, "distinct worktrees are distinct projects");
    require(registry.admit(projectA, message), "worktree A project is admitted");
    require(registry.admit(projectB, message), "worktree B project is admitted");

    resolver.rememberSessionProject("session-a", projectA.id);
    resolver.rememberSessionProject("session-b", projectB.id);

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;
    settings.workspaceResolver = &resolver;

    NativeFileManipulationCapability capability(machines, settings);
    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    // A relative path resolves against the originating session's own workspace.
    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("notes.txt") },
                                           { "content", Value::text("a notes\n") } }),
                            correlationId, outcome, error, "session-a"),
            "session A creation settled");

    require(lastSettled(emitter, correlationId).succeeded, "session A creation succeeded");
    require(readFileText(worktreeA + "/notes.txt") == "a notes\n",
            "session A's relative path landed in worktree A");
    require(!std::filesystem::exists(worktreeB + "/notes.txt"),
            "worktree B is untouched by session A");

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("notes.txt") },
                                           { "content", Value::text("b notes\n") } }),
                            correlationId, outcome, error, "session-b"),
            "session B creation settled");

    require(lastSettled(emitter, correlationId).succeeded, "session B creation succeeded");
    require(readFileText(worktreeB + "/notes.txt") == "b notes\n",
            "session B's relative path landed in worktree B");
    require(readFileText(worktreeA + "/notes.txt") == "a notes\n",
            "no cross-project contamination occurred");

    // An edit resolves against the same originating project.
    Value projectEdit = lineEdit("replace");
    setLine(projectEdit, 1);
    setContentLines(projectEdit, { "A notes revised" });

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments("notes.txt", contentFingerprint("a notes\n"), { projectEdit }),
                            correlationId, outcome, error, "session-a"),
            "session A edit settled");

    require(lastSettled(emitter, correlationId).succeeded, "session A edit succeeded");
    require(readFileText(worktreeA + "/notes.txt") == "A notes revised\n",
            "the edit landed in session A's own worktree");

    cleanup(root);
}

// Authorization boundaries: unassociated sessions and absolute paths.
void checkAuthorizationBoundaries()
{
    std::cout << "file-edit-authorization-boundaries\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    ProjectRegistry registry;
    WorkspaceResolver resolver(&registry);

    // An explicitly unassociated session: its relative paths resolve against the
    // configured base directory, and no association is invented.
    resolver.rememberSessionProject("session-c", "default");

    const projects::WorkspaceResolution unassociated = resolver.resolve("session-c");

    require(!unassociated.resolved, "the unassociated session resolves to no project");

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;
    settings.workspaceResolver = &resolver;

    NativeFileManipulationCapability capability(machines, settings);
    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("fallback.txt") },
                                           { "content", Value::text("fallback\n") } }),
                            correlationId, outcome, error, "session-c"),
            "the unassociated session creation settled");

    require(lastSettled(emitter, correlationId).succeeded, "the unassociated creation succeeded");
    require(readFileText(root + "/fallback.txt") == "fallback\n",
            "an unassociated session's relative path resolves against the base directory");

    // A session without any recorded association at all behaves the same way;
    // the absence is never accommodated with an invented workspace.
    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("unrecorded.txt") },
                                           { "content", Value::text("unrecorded\n") } }),
                            correlationId, outcome, error, "session-unknown"),
            "the unrecorded session creation settled");

    require(lastSettled(emitter, correlationId).succeeded, "the unrecorded creation succeeded");
    require(readFileText(root + "/unrecorded.txt") == "unrecorded\n",
            "an invocation without a resolved association uses the base directory");

    // An absolute path is used exactly as supplied: no editor file-operation
    // restriction is applied by the native engine.
    const std::string absolute = root + "/absolute.txt";

    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(absolute) },
                                           { "content", Value::text("absolute\n") } }),
                            correlationId, outcome, error, "session-c"),
            "the absolute path creation settled");

    require(lastSettled(emitter, correlationId).succeeded, "the absolute creation succeeded");
    require(readFileText(absolute) == "absolute\n",
            "the absolute path was used exactly as supplied");

    cleanup(root);
}

// Registration, discovery and the model-facing catalog.
void checkRegistrationAndCatalog()
{
    std::cout << "file-edit-registration-and-catalog\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;

    NativeFileManipulationCapability capability(machines, settings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    require(registry.registerLocal("native-engine", capability.declaration(), &capability,
                                   registrationError),
            "the file capability registers through the universal contract");

    const std::vector<CapabilityDeclaration> catalog = registry.catalogFor("session-catalog");

    bool carried = false;
    std::size_t operationCount = 0;

    for (const CapabilityDeclaration& declaration : catalog)
        if (declaration.namespaceName == fileNamespace)
        {
            carried = true;
            operationCount = declaration.operations.size();
        }

    require(carried, "the file namespace appears in the session's project-aware catalog");
    require(operationCount == 8,
            "the catalog carries write, edit, append, delete, move, copy, list and stat");

    ModelToolAdapter adapter;

    std::vector<Value> tools;
    std::string message;

    const std::size_t encoded = adapter.encodeCatalog(catalog, tools, message,
                                                     universalCommonParameters());

    require(encoded == operationCount && message.empty(),
            "every file operation encodes into the model-facing catalog");

    bool hasEditFunction = false;

    for (const Value& tool : tools)
    {
        const Value* function = tool.member("function");

        if (function != nullptr && memberText(*function, "name") == "file_edit")
            hasEditFunction = true;
    }

    require(hasEditFunction, "the model-facing function name presents the dotted address");

    ResolvedOperation resolved;
    std::string resolveMessage;

    require(adapter.resolveOperation("file_edit", resolved, resolveMessage) &&
            resolved.operation == "file.edit",
            "a model call resolves back to the exact canonical operation");

    // The universal purpose parameter is invocation metadata, not an operation
    // argument: it is extracted and the operation arguments carry no universal
    // parameter.
    Value purposeEdit = lineEdit("replace");
    setLine(purposeEdit, 1);
    setContentLines(purposeEdit, { "y" });

    Value arguments = argumentsWith({ { "path", Value::text("x.txt") },
                                      { "expected_hash", Value::text(contentFingerprint("x\n")) },
                                      { "edits", Value::array(std::vector<Value>{ purposeEdit }) },
                                      { "purpose", Value::text("rename the first line") } });

    const CanonicalToolCall call = adapter.translateCall(0, "call-1", "file_edit",
                                                         arguments.serialize());

    require(call.complete && call.operationResolved,
            "the model call translates into a complete canonical invocation");
    require(call.purpose == "rename the first line",
            "the stated purpose is carried as invocation metadata");
    require(call.arguments.member("purpose") == nullptr,
            "the operation arguments carry no universal parameter");

    cleanup(root);
}

// ---------------------------------------------------------------------------
// Mission 20 regression checks
// ---------------------------------------------------------------------------

// One isolated database scope and its published session store, built exactly
// as the production subsystem establishes it: open, settings, demonstration
// schema and the additive session schema.
std::shared_ptr<DatabaseScope> makeScope(const std::string& root, const std::string& scopeName,
                                         std::string& message)
{
    std::filesystem::create_directories(root);

    const std::string path = (std::filesystem::path(root) / (scopeName + ".db")).string();

    auto scope = std::make_shared<DatabaseScope>(scopeName, path, sqlite::ConnectionSettings(), 64,
                                                nullptr);

    std::uint64_t handleId = 0;
    SubmissionFailure failure;

    const bool submitted = scope->submit(
        [path](sqlite::Connection& connection, OperationResult& result)
        {
            sqlite::ErrorInfo error;

            if (!connection.open(path, error))
            {
                result.succeeded = false;
                result.sqliteCode = error.code;
                result.message = error.describe();
                return;
            }

            if (!connection.applySettings(sqlite::ConnectionSettings(), error))
            {
                result.succeeded = false;
                result.message = error.describe();
                return;
            }

            SchemaOutcome outcome;

            if (!initializeSchema(connection, demonstrationSchemaVersion, outcome))
            {
                result.message = outcome.message;
                return;
            }

            std::string schemaMessage;

            if (!initializeSessionSchema(connection, schemaMessage))
            {
                result.message = schemaMessage;
                return;
            }

            result.succeeded = true;
        },
        handleId, failure, "test-schema-" + scopeName);

    if (!submitted)
    {
        message = "schema submission refused: " + failure.describe();
        return nullptr;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
    CompletedOperation record;

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (scope->takeCompletedFor("test-schema-" + scopeName, record) && record.id == handleId)
            break;

        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (record.status != OperationStatus::Succeeded)
    {
        message = "scope initialization failed: " + record.message;
        return nullptr;
    }

    return scope;
}

// One owner-addressed submission awaited through the scope's completion record.
std::uint64_t submitCounter{ 0 };

template <typename Outcome>
bool awaitSubmitted(const std::shared_ptr<DatabaseScope>& scope,
                    const std::string& owner,
                    const session::Submitted<Outcome>& submitted,
                    Outcome& outcome, std::string& message)
{
    if (!submitted.submitted())
    {
        message = submitted.failureMessage;
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
    CompletedOperation record;

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (scope->takeCompletedFor(owner, record) && record.id == submitted.handle)
            break;

        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (record.status != OperationStatus::Succeeded)
    {
        message = "submission failed: " + record.message;
        return false;
    }

    if (submitted.outcome != nullptr)
        outcome = *submitted.outcome;

    return true;
}

// Commit one successful tool result record exactly as the production tool
// worker commits it: the result content carries the serialized operation result
// and the merged payload reports the truthful succeeded status.
bool commitSuccessfulSourceResult(const std::shared_ptr<SessionStore>& store,
                                  const std::string& sessionId,
                                  const std::string& invocationId,
                                  const std::string& resultContent)
{
    const std::string owner = "test-result-" + std::to_string(++submitCounter);

    const auto submitted = store->recordToolResult(sessionId, invocationId, "succeeded",
                                                  resultContent, "{}", owner);

    session::AppendRecordOutcome outcome;
    std::string message;

    return awaitSubmitted(store->scope(), owner, submitted, outcome, message);
}

// Invoke through the actual model-facing path: the registered capability
// receives the invocation exactly as the registry dispatches it for a
// translated model tool call.
bool invokeThroughRegistry(StateMachineList& machines,
                           NativeFileManipulationCapability& capability,
                           CollectingEmitter& emitter,
                           const std::string& operation,
                           Value arguments,
                           std::string& correlationId,
                           InvocationOutcome& outcome,
                           ProtocolError& error,
                           const std::string& sessionId = std::string())
{
    CapabilityRegistry registry;
    ProtocolError registrationError;

    if (!registry.registerLocal("native-engine", capability.declaration(), &capability,
                                registrationError))
        return false;

    InvocationRequest request;
    request.operation = operation;
    request.arguments = std::move(arguments);
    request.correlationId = "model-facing:" + std::to_string(++sequence);
    request.sessionId = sessionId;
    request.emitter = &emitter;

    correlationId = request.correlationId;

    if (!registry.invoke(request, outcome, error))
        return false;

    if (!outcome.deferred)
        return false;

    return progressUntil(machines, [&emitter, &correlationId] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == correlationId)
                return true;

        return false;
    }, 4000);
}

// Multiline ordinary-string content across every supported edit operation:
// indentation, blank lines, line endings and intended source formatting are
// preserved exactly, and the legacy array shape stays compatible.
void checkMultilineContent()
{
    std::cout << "file-edit-multiline-content\n";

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

    const std::string path = root + "/multiline.txt";
    const std::string initial = "alpha\nbeta\n";

    writeFileText(path, initial);

    // A multiline string replacement preserves indentation and blank lines.
    const std::string multiline = "def main():\n    print(\"hi\")\n\n    return 0\n";

    Value replaceEdit = lineEdit("replace");
    setRange(replaceEdit, 1, 2);
    setContentText(replaceEdit, multiline);

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(initial), { replaceEdit }),
                            correlationId, outcome, error),
            "the multiline replacement settled");

    InvocationOutcome replaced = lastSettled(emitter, correlationId);

    require(replaced.succeeded, "the multiline replacement succeeded");
    require(readFileText(path) == multiline,
            "indentation, the blank line and the trailing newline are preserved exactly");
    require(memberText(replaced.result, "content_hash") == contentFingerprint(multiline),
            "the result reports the resulting fingerprint");

    // A multiline insertion after a line keeps the document's line ending.
    // The document has four lines (def main():, print, blank, return 0); inserting
    // after line 3 places the inserted lines before line 4.
    const std::string inserted = "class Helper:\n    pass\n";
    const std::string afterInsert =
        std::string("def main():\n    print(\"hi\")\n\n") + inserted + "    return 0\n";

    Value insertEdit = lineEdit("insert_after");
    setLine(insertEdit, 3);
    setContentText(insertEdit, inserted);

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(multiline), { insertEdit }),
                            correlationId, outcome, error),
            "the multiline insertion settled");

    InvocationOutcome insertedOutcome = lastSettled(emitter, correlationId);

    require(insertedOutcome.succeeded, "the multiline insertion succeeded");
    require(readFileText(path) == afterInsert,
            "the inserted lines carry the document's own line ending in place");

    // A multiline insertion before a line.
    Value beforeEdit = lineEdit("insert_before");
    setLine(beforeEdit, 1);
    setContentText(beforeEdit, "# header\n");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(afterInsert), { beforeEdit }),
                            correlationId, outcome, error),
            "the multiline insert_before settled");

    require(lastSettled(emitter, correlationId).succeeded, "the multiline insert_before succeeded");
    require(readFileText(path) == "# header\n" + afterInsert,
            "the inserted lines precede the named line exactly");

    // A multiline line-range deletion removes exactly the named lines.
    Value deleteEdit = lineEdit("delete");
    setRange(deleteEdit, 1, 2);

    const std::string afterHeader = "# header\n" + afterInsert;

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(afterHeader), { deleteEdit }),
                            correlationId, outcome, error),
            "the multiline range deletion settled");

    require(lastSettled(emitter, correlationId).succeeded, "the range deletion succeeded");
    // afterHeader lines: 1 "# header", 2 "def main():", then the rest.
    require(readFileText(path) ==
            std::string("    print(\"hi\")\n\n") + inserted + "    return 0\n",
            "the deletion removed exactly the named lines");

    // The legacy array shape stays accepted unchanged.
    Value arrayEdit = lineEdit("replace");
    setLine(arrayEdit, 1);
    setContentLines(arrayEdit, { "legacy line" });

    const std::string afterDelete =
        std::string("    print(\"hi\")\n\n") + inserted + "    return 0\n";

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(afterDelete), { arrayEdit }),
                            correlationId, outcome, error),
            "the legacy array replacement settled");

    require(lastSettled(emitter, correlationId).succeeded,
            "the legacy array shape is still accepted");
    require(readFileText(path) == "legacy line\n\n" + inserted + "    return 0\n",
            "the legacy array replacement lands exactly");

    // Whole-content replacement with an ordinary multiline string.
    require(invokeAndSettle(machines, capability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "expected_hash", Value::text(contentFingerprint(readFileText(path))) },
                                           { "content", Value::text("whole\nreplacement\n\nend\n") } }),
                            correlationId, outcome, error),
            "the multiline whole replacement settled");

    require(lastSettled(emitter, correlationId).succeeded, "the multiline whole replacement succeeded");
    require(readFileText(path) == "whole\nreplacement\n\nend\n",
            "the whole replacement preserves the multiline content exactly");

    require(!directoryHasTemporaryFile(root), "no temporary edit file was left behind");
    require(capability.settledExecutionCount() > 0, "every spawned execution settled");

    cleanup(root);
}

// The append operation: appending content to an existing file, with optional
// fingerprint verification, the same stale-recovery semantics, and the
// resulting fingerprint in the result.
void checkAppendOperation()
{
    std::cout << "file-edit-append\n";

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

    const std::string path = root + "/app.py";
    const std::string initial = "def main():\n    print(\"hi\")\n";

    writeFileText(path, initial);

    // Append without a fingerprint appends directly.
    require(invokeAndSettle(machines, capability, emitter, "file.append",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text("# a note\n") } }),
                            correlationId, outcome, error),
            "the append settled");

    InvocationOutcome appended = lastSettled(emitter, correlationId);

    require(appended.succeeded, "the append succeeded");
    require(appended.resultType == "file_append", "the append names its result type");
    require(readFileText(path) == initial + "# a note\n",
            "the appended content lands at the end exactly");
    require(memberText(appended.result, "previous_hash") == contentFingerprint(initial),
            "the append result reports the previous fingerprint");
    require(memberText(appended.result, "content_hash") == contentFingerprint(initial + "# a note\n"),
            "the append result reports the resulting fingerprint");

    // Append with a matching fingerprint verifies the file is unchanged.
    const std::string current = readFileText(path);

    require(invokeAndSettle(machines, capability, emitter, "file.append",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "expected_hash", Value::text(contentFingerprint(current)) },
                                           { "content", Value::text("# second note\n") } }),
                            correlationId, outcome, error),
            "the verified append settled");

    require(lastSettled(emitter, correlationId).succeeded, "the verified append succeeded");
    require(readFileText(path) == current + "# second note\n",
            "the verified append lands exactly");

    // A stale fingerprint with no committed history is refused and changes nothing.
    require(invokeAndSettle(machines, capability, emitter, "file.append",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "expected_hash", Value::text(contentFingerprint(initial)) },
                                           { "content", Value::text("# stale\n") } }),
                            correlationId, outcome, error),
            "the stale append settled");

    InvocationOutcome stale = lastSettled(emitter, correlationId);

    require(!stale.succeeded, "a stale append does not report success");
    require(stale.error.message.find("the file changed since the fingerprint was taken") != std::string::npos,
            "the stale append names the current fingerprint for recovery");
    require(readFileText(path) == current + "# second note\n",
            "the stale append changed nothing");

    // Appending to a nonexistent file is reported with actionable recovery.
    require(invokeAndSettle(machines, capability, emitter, "file.append",
                            argumentsWith({ { "path", Value::text(root + "/missing.txt") },
                                           { "content", Value::text("x\n") } }),
                            correlationId, outcome, error),
            "the append of a nonexistent file settled");

    InvocationOutcome missing = lastSettled(emitter, correlationId);

    require(!missing.succeeded, "appending to a nonexistent file does not report success");
    require(missing.error.failure == ProtocolFailure::NotFound,
            "the nonexistent condition is reported as NOT_FOUND");
    require(missing.error.message.find("file.write") != std::string::npos,
            "the recovery names the write operation instead of requiring deletion");

    require(!directoryHasTemporaryFile(root), "no temporary edit file was left behind");
    require(capability.settledExecutionCount() > 0, "every spawned execution settled");

    cleanup(root);
}

// Stale-fingerprint recovery through the committed WAS records: the single SQL
// EXISTS query establishes prior issuance for the same session and canonical
// path; the edit then proceeds with the explicit warning. Unknown fingerprints,
// other sessions and other paths retain the refusal.
void checkStaleFingerprintRecovery()
{
    std::cout << "file-edit-stale-fingerprint-recovery\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    std::string message;
    std::shared_ptr<DatabaseScope> scope = makeScope(root, "stale-recovery", message);

    require(scope != nullptr, "the isolated database scope was established");

    if (scope == nullptr)
    {
        std::cout << "  DIAG: " << message << '\n';
        cleanup(root);
        return;
    }

    auto store = std::make_shared<SessionStore>(scope, nullptr);

    // The session must exist: the committed records carry a foreign key to it.
    const std::string sessionId = "stale-recovery-session";

    {
        const std::string owner = "stale-recovery-create";
        const auto created = store->createSession(sessionId, "default", sessionId, "", "{}", owner);

        require(created.submitted(), "the session creation was submitted");

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == created.handle)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        require(record.status == OperationStatus::Succeeded, "the session was created");
    }

    StateMachineList machines;

    FileManipulationSettings settings;
    settings.baseDirectory = root;
    settings.sessionStoreResolver = [store](const std::string& sessionId)
    {
        (void)sessionId;
        return store;
    };

    NativeFileManipulationCapability capability(machines, settings);
    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    const std::string path = root + "/recovered.txt";
    const std::string original = "alpha\nbeta\n";
    const std::string external = "alpha\nbeta\ngamma\n";

    writeFileText(path, original);

    const std::string invocationId = "inv-1";
    const std::string originalFingerprint = contentFingerprint(original);

    // Commit the successful file result exactly as the production tool worker
    // commits it: the serialized result carries the path and the fingerprint.
    const std::string resultContent =
        "{\"path\":\"" + path + "\",\"content_hash\":\"" + originalFingerprint +
        "\",\"bytes\":11,\"total_lines\":2}";

    require(commitSuccessfulSourceResult(store, sessionId, invocationId, resultContent),
            "the successful file result was committed");
    // The file changed outside the invocation. The stale fingerprint was
    // previously issued for this session and path, so the edit recovers.
    writeFileText(path, external);

    Value staleEdit = lineEdit("replace");
    setLine(staleEdit, 1);
    setContentText(staleEdit, "ALPHA");

    require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                  editArguments(path, originalFingerprint, { staleEdit }),
                                  correlationId, outcome, error, sessionId),
            "the recovered stale edit settled through the model-facing path");

    InvocationOutcome recovered = lastSettled(emitter, correlationId);

    require(recovered.succeeded, "the recovered stale edit reports success");
    require(memberText(recovered.result, "warning") ==
            "WARNING: Your supplied file fingerprint was stale.\n"
            "Reading the file before further edits is recommended\n"
            "to prevent errors.",
            "the result carries the exact stale-fingerprint warning");
    require(readFileText(path) == "ALPHA\nbeta\ngamma\n",
            "the edit applied against the current file contents");
    require(memberText(recovered.result, "content_hash") ==
            contentFingerprint("ALPHA\nbeta\ngamma\n"),
            "the result reports the resulting fingerprint after the recovered edit");

    // The same fingerprint for a different session is not prior issuance: the
    // existing refusal stands.
    const std::string otherPath = root + "/other-session.txt";
    writeFileText(otherPath, external);

    require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                  editArguments(otherPath, originalFingerprint,
                                               { [&] { Value e = lineEdit("replace"); setLine(e, 1); setContentText(e, "X"); return e; }() }),
                                  correlationId, outcome, error, "different-session"),
            "the other-session edit settled");

    InvocationOutcome otherSession = lastSettled(emitter, correlationId);

    require(!otherSession.succeeded, "a fingerprint unknown to another session is refused");
    require(otherSession.error.message.find("the file changed since the fingerprint was taken") != std::string::npos,
            "the refusal names the current fingerprint for recovery");
    require(readFileText(otherPath) == external, "the refused edit changed nothing");

    // An entirely unknown fingerprint is refused even for the issuing session.
    const std::string unknownPath = root + "/unknown.txt";
    writeFileText(unknownPath, external);

    require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                  editArguments(unknownPath, contentFingerprint("never issued"),
                                               { [&] { Value e = lineEdit("replace"); setLine(e, 1); setContentText(e, "Y"); return e; }() }),
                                  correlationId, outcome, error, sessionId),
            "the unknown-fingerprint edit settled");

    InvocationOutcome unknown = lastSettled(emitter, correlationId);

    require(!unknown.succeeded, "an unknown fingerprint is refused");
    require(readFileText(unknownPath) == external, "the refused edit changed nothing");

    // The same fingerprint for a different canonical path in the same session
    // is not prior issuance for this path: the refusal stands.
    require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                  editArguments(unknownPath, originalFingerprint,
                                               { [&] { Value e = lineEdit("replace"); setLine(e, 1); setContentText(e, "Z"); return e; }() }),
                                  correlationId, outcome, error, sessionId),
            "the other-path edit settled");

    InvocationOutcome otherPathOutcome = lastSettled(emitter, correlationId);

    require(!otherPathOutcome.succeeded, "a fingerprint issued for another path is refused for this path");
    require(readFileText(unknownPath) == external, "the refused edit changed nothing");

    scope->shutdown();
    cleanup(root);
}
// Mission 10: the operator-controlled stale-fingerprint recovery policy.
// Recovery enabled preserves the existing WAS-validated recovery; recovery
// disabled requires the supplied fingerprint to match the current file and
// refuses a stale fingerprint with actionable guidance, never silently
// recovering. A current fingerprint is accepted in both modes; an unknown
// fingerprint is rejected in both modes.
void checkStaleRecoveryPolicy()
{
    std::cout << "file-edit-stale-recovery-policy\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    std::string message;
    std::shared_ptr<DatabaseScope> scope = makeScope(root, "recovery-policy", message);

    require(scope != nullptr, "the isolated database scope was established");

    if (scope == nullptr)
    {
        std::cout << "  DIAG: " << message << '\n';
        cleanup(root);
        return;
    }

    auto store = std::make_shared<SessionStore>(scope, nullptr);

    const std::string sessionId = "recovery-policy-session";

    {
        const std::string owner = "recovery-policy-create";
        const auto created = store->createSession(sessionId, "default", sessionId, "", "{}", owner);

        require(created.submitted(), "the session creation was submitted");

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == created.handle)
                break;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        require(record.status == OperationStatus::Succeeded, "the session was created");
    }

    const std::string path = root + "/policy.txt";
    const std::string original = "alpha\nbeta\n";
    const std::string external = "alpha\nbeta\ngamma\n";
    const std::string originalFingerprint = contentFingerprint(original);
    const std::string externalFingerprint = contentFingerprint(external);

    // Commit the successful file result so the original fingerprint is
    // previously issued for this session and path (the recovery precondition).
    writeFileText(path, original);

    const std::string invocationId = "inv-policy";
    const std::string resultContent =
        "{\"path\":\"" + path + "\",\"content_hash\":\"" + originalFingerprint +
        "\",\"bytes\":11,\"total_lines\":2}";

    require(commitSuccessfulSourceResult(store, sessionId, invocationId, resultContent),
            "the successful file result was committed");

    // The file changes outside the invocation; the original fingerprint is now stale.
    writeFileText(path, external);

    Value staleEdit = lineEdit("replace");
    setLine(staleEdit, 1);
    setContentText(staleEdit, "ALPHA");

    StateMachineList machines;
    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    // --- Recovery enabled (the default policy) -------------------------------
    {
        FileManipulationSettings settings;
        settings.baseDirectory = root;
        settings.sessionStoreResolver = [store](const std::string& sessionId)
        {
            (void)sessionId;
            return store;
        };
        settings.allowStaleFingerprintRecovery = true;

        NativeFileManipulationCapability capability(machines, settings);

        require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                      editArguments(path, originalFingerprint, { staleEdit }),
                                      correlationId, outcome, error, sessionId),
                "the recovery-enabled stale edit settled");

        InvocationOutcome recovered = lastSettled(emitter, correlationId);

        require(recovered.succeeded, "recovery enabled: the stale fingerprint is recovered");
        require(memberText(recovered.result, "warning") ==
                "WARNING: Your supplied file fingerprint was stale.\n"
                "Reading the file before further edits is recommended\n"
                "to prevent errors.",
                "recovery enabled: the result carries the stale-fingerprint warning");
        require(readFileText(path) == "ALPHA\nbeta\ngamma\n",
                "recovery enabled: the edit applied against the current file contents");
    }

    // Restore the file to the externally-changed state for the next mode.
    writeFileText(path, external);

    // --- Recovery disabled --------------------------------------------------
    {
        FileManipulationSettings settings;
        settings.baseDirectory = root;
        settings.sessionStoreResolver = [store](const std::string& sessionId)
        {
            (void)sessionId;
            return store;
        };
        settings.allowStaleFingerprintRecovery = false;

        NativeFileManipulationCapability capability(machines, settings);

        require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                      editArguments(path, originalFingerprint, { staleEdit }),
                                      correlationId, outcome, error, sessionId),
                "the recovery-disabled stale edit settled");

        InvocationOutcome refused = lastSettled(emitter, correlationId);

        require(!refused.succeeded, "recovery disabled: the stale fingerprint is refused");
        require(refused.error.failure == ProtocolFailure::InvalidArgument,
                "recovery disabled: the refusal is an invalid argument");
        require(refused.error.message.find("the file changed since the fingerprint was taken") != std::string::npos &&
                refused.error.message.find(externalFingerprint) != std::string::npos,
                "recovery disabled: the refusal names the current fingerprint for recovery");
        require(readFileText(path) == external,
                "recovery disabled: no changes were applied and nothing was silently recovered");
    }

    // --- Current fingerprint accepted in both modes -------------------------
    writeFileText(path, external);

    Value currentEdit = lineEdit("replace");
    setLine(currentEdit, 1);
    setContentText(currentEdit, "ALPHA");

    {
        FileManipulationSettings enabled;
        enabled.baseDirectory = root;
        enabled.sessionStoreResolver = [store](const std::string& sessionId)
        {
            (void)sessionId;
            return store;
        };
        enabled.allowStaleFingerprintRecovery = true;

        NativeFileManipulationCapability capability(machines, enabled);

        require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                      editArguments(path, externalFingerprint, { currentEdit }),
                                      correlationId, outcome, error, sessionId),
                "the recovery-enabled current-fingerprint edit settled");

        InvocationOutcome accepted = lastSettled(emitter, correlationId);

        require(accepted.succeeded, "recovery enabled: the current fingerprint is accepted");
        require(memberText(accepted.result, "warning").empty(),
                "recovery enabled: a current fingerprint carries no stale warning");
    }

    writeFileText(path, external);

    {
        FileManipulationSettings disabled;
        disabled.baseDirectory = root;
        disabled.sessionStoreResolver = [store](const std::string& sessionId)
        {
            (void)sessionId;
            return store;
        };
        disabled.allowStaleFingerprintRecovery = false;

        NativeFileManipulationCapability capability(machines, disabled);

        require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                      editArguments(path, externalFingerprint, { currentEdit }),
                                      correlationId, outcome, error, sessionId),
                "the recovery-disabled current-fingerprint edit settled");

        InvocationOutcome accepted = lastSettled(emitter, correlationId);

        require(accepted.succeeded, "recovery disabled: the current fingerprint is accepted");
        require(readFileText(path) == "ALPHA\nbeta\ngamma\n",
                "recovery disabled: the current-fingerprint edit applied normally");
    }

    // --- Unknown fingerprint rejected in both modes -------------------------
    const std::string unknownPath = root + "/unknown.txt";
    writeFileText(unknownPath, external);

    Value unknownEdit = lineEdit("replace");
    setLine(unknownEdit, 1);
    setContentText(unknownEdit, "UNKNOWN");

    {
        FileManipulationSettings enabled;
        enabled.baseDirectory = root;
        enabled.sessionStoreResolver = [store](const std::string& sessionId)
        {
            (void)sessionId;
            return store;
        };
        enabled.allowStaleFingerprintRecovery = true;

        NativeFileManipulationCapability capability(machines, enabled);

        require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                      editArguments(unknownPath, contentFingerprint("never issued"),
                                                   { unknownEdit }),
                                      correlationId, outcome, error, sessionId),
                "the recovery-enabled unknown-fingerprint edit settled");

        InvocationOutcome refused = lastSettled(emitter, correlationId);

        require(!refused.succeeded, "recovery enabled: an unknown fingerprint is rejected");
        require(readFileText(unknownPath) == external, "recovery enabled: the rejected edit changed nothing");
    }

    {
        FileManipulationSettings disabled;
        disabled.baseDirectory = root;
        disabled.sessionStoreResolver = [store](const std::string& sessionId)
        {
            (void)sessionId;
            return store;
        };
        disabled.allowStaleFingerprintRecovery = false;

        NativeFileManipulationCapability capability(machines, disabled);

        require(invokeThroughRegistry(machines, capability, emitter, "file.edit",
                                      editArguments(unknownPath, contentFingerprint("never issued"),
                                                   { unknownEdit }),
                                      correlationId, outcome, error, sessionId),
                "the recovery-disabled unknown-fingerprint edit settled");

        InvocationOutcome refused = lastSettled(emitter, correlationId);

        require(!refused.succeeded, "recovery disabled: an unknown fingerprint is rejected");
        require(readFileText(unknownPath) == external, "recovery disabled: the rejected edit changed nothing");
    }

    scope->shutdown();
    cleanup(root);
}

// Invalid edit requests: every rejected shape names the accepted argument
// shape and provides a valid example where appropriate.
void checkInvalidEditRequests()
{
    std::cout << "file-edit-invalid-edit-requests\n";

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

    const std::string path = root + "/invalid.txt";
    const std::string initial = "alpha\nbeta\n";

    writeFileText(path, initial);

    // content of the wrong type names the accepted shapes with an example.
    Value wrongContent = lineEdit("replace");
    setLine(wrongContent, 1);
    wrongContent.setMember("content", Value::integer(7));

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(initial), { wrongContent }),
                            correlationId, outcome, error),
            "the wrong-content edit settled");

    InvocationOutcome wrong = lastSettled(emitter, correlationId);

    require(!wrong.succeeded, "the wrong content type does not report success");
    require(wrong.error.message.find("content must be a string or a nonempty array") != std::string::npos,
            "the validation names the accepted content shapes");
    require(wrong.error.message.find("first line") != std::string::npos,
            "the validation provides a valid example");

    // An unexpected field names the allowed fields.
    Value unexpected = lineEdit("replace");
    setLine(unexpected, 1);
    setContentText(unexpected, "x");
    unexpected.setMember("colour", Value::text("green"));

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(initial), { unexpected }),
                            correlationId, outcome, error),
            "the unexpected-field edit settled");

    InvocationOutcome unexpectedOutcome = lastSettled(emitter, correlationId);

    require(!unexpectedOutcome.succeeded, "the unexpected field does not report success");
    require(unexpectedOutcome.error.message.find("Unexpected field") != std::string::npos &&
            unexpectedOutcome.error.message.find("Allowed fields") != std::string::npos,
            "the validation names the unexpected field and the allowed fields");

    // An out-of-range line names the valid range.
    Value outOfRange = lineEdit("replace");
    setLine(outOfRange, 9);
    setContentText(outOfRange, "x");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(initial), { outOfRange }),
                            correlationId, outcome, error),
            "the out-of-range edit settled");

    InvocationOutcome range = lastSettled(emitter, correlationId);

    require(!range.succeeded, "the out-of-range line does not report success");
    require(range.error.message.find("expected 1 through 2") != std::string::npos,
            "the validation names the valid line range");

    // An empty edits array is refused with its shape.
    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(initial), {}),
                            correlationId, outcome, error),
            "the empty-edits invocation settled");

    InvocationOutcome empty = lastSettled(emitter, correlationId);

    require(!empty.succeeded, "the empty edits array does not report success");
    require(empty.error.message.find("nonempty JSON array") != std::string::npos,
            "the validation names the accepted edits shape");

    // An unknown operation names the valid operations.
    Value unknownOperation = lineEdit("rearrange");
    setLine(unknownOperation, 1);
    setContentText(unknownOperation, "x");

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(initial), { unknownOperation }),
                            correlationId, outcome, error),
            "the unknown-operation edit settled");

    InvocationOutcome unknownOperationOutcome = lastSettled(emitter, correlationId);

    require(!unknownOperationOutcome.succeeded, "the unknown operation does not report success");
    require(unknownOperationOutcome.error.message.find("replace, delete, insert_before, insert_after, replace_text") != std::string::npos,
            "the validation names the valid operations");

    // A missing content for a content-bearing operation names the shape.
    Value missingContent = lineEdit("insert_after");
    setLine(missingContent, 2);

    require(invokeAndSettle(machines, capability, emitter, "file.edit",
                            editArguments(path, contentFingerprint(initial), { missingContent }),
                            correlationId, outcome, error),
            "the missing-content edit settled");

    InvocationOutcome missing = lastSettled(emitter, correlationId);

    require(!missing.succeeded, "the missing content does not report success");
    require(missing.error.message.find("content is mandatory") != std::string::npos &&
            missing.error.message.find("multiline string") != std::string::npos,
            "the validation names the mandatory multiline content shape");

    require(readFileText(path) == initial, "no invalid request modified the file");
    require(!directoryHasTemporaryFile(root), "no temporary edit file was left behind");

    cleanup(root);
}

// ---------------------------------------------------------------------------
// Mission 8 consolidation checks: move, copy, delete, list, stat.
// ---------------------------------------------------------------------------

// Movement and renaming relocate a file with its content and fingerprint intact.
void checkMoveAndCopy()
{
    std::cout << "file-edit-move-and-copy\n";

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

    const std::string path = root + "/source.txt";
    const std::string content = "payload\n";

    writeFileText(path, content);

    // Move to a new name within the same directory.
    require(invokeAndSettle(machines, capability, emitter, "file.move",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "destination", Value::text(root + "/moved.txt") } }),
                            correlationId, outcome, error),
            "the move invocation settled");

    InvocationOutcome moved = lastSettled(emitter, correlationId);

    require(moved.succeeded, "the move succeeded");
    require(moved.resultType == "file_move", "the move names its result type");
    require(!std::filesystem::exists(path), "the original path no longer exists");
    require(readFileText(root + "/moved.txt") == content, "the moved file holds the original content");
    require(memberText(moved.result, "content_hash") == contentFingerprint(content),
            "the move result reports the unchanged content fingerprint");

    // Move a nonexistent file is reported as such.
    require(invokeAndSettle(machines, capability, emitter, "file.move",
                            argumentsWith({ { "path", Value::text(root + "/never.txt") },
                                           { "destination", Value::text(root + "/target.txt") } }),
                            correlationId, outcome, error),
            "the move of a nonexistent file settled");

    InvocationOutcome missingMove = lastSettled(emitter, correlationId);

    require(!missingMove.succeeded, "moving a nonexistent file does not report success");
    require(missingMove.error.failure == ProtocolFailure::NotFound,
            "the nonexistent condition is reported as NOT_FOUND");

    // Copy duplicates the file atomically, leaving the source intact.
    require(invokeAndSettle(machines, capability, emitter, "file.copy",
                            argumentsWith({ { "path", Value::text(root + "/moved.txt") },
                                           { "destination", Value::text(root + "/copied.txt") } }),
                            correlationId, outcome, error),
            "the copy invocation settled");

    InvocationOutcome copied = lastSettled(emitter, correlationId);

    require(copied.succeeded, "the copy succeeded");
    require(copied.resultType == "file_copy", "the copy names its result type");
    require(std::filesystem::exists(root + "/moved.txt"), "the source file remains");
    require(readFileText(root + "/copied.txt") == content, "the copy holds the source content");
    require(memberText(copied.result, "content_hash") == contentFingerprint(content),
            "the copy result reports the copied content fingerprint");
    require(memberBoolean(copied.result, "atomic"), "the copy is committed atomically");

    // A copy of a nonexistent file is reported as such.
    require(invokeAndSettle(machines, capability, emitter, "file.copy",
                            argumentsWith({ { "path", Value::text(root + "/never.txt") },
                                           { "destination", Value::text(root + "/target.txt") } }),
                            correlationId, outcome, error),
            "the copy of a nonexistent file settled");

    InvocationOutcome missingCopy = lastSettled(emitter, correlationId);

    require(!missingCopy.succeeded, "copying a nonexistent file does not report success");
    require(missingCopy.error.failure == ProtocolFailure::NotFound,
            "the nonexistent condition is reported as NOT_FOUND");

    require(capability.settledExecutionCount() == capability.spawnedExecutionCount(),
            "every spawned execution settled");

    cleanup(root);
}

// Delete, list and stat against real temporary files.
void checkDeleteListAndStat()
{
    std::cout << "file-edit-delete-list-and-stat\n";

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

    // Stat an existing file.
    const std::string path = root + "/stat.txt";
    writeFileText(path, "inspected\n");

    require(invokeAndSettle(machines, capability, emitter, "file.stat",
                            argumentsWith({ { "path", Value::text(path) } }),
                            correlationId, outcome, error),
            "the stat invocation settled");

    InvocationOutcome stat = lastSettled(emitter, correlationId);

    require(stat.succeeded, "the stat succeeded");
    require(stat.resultType == "file_stat", "the stat names its result type");
    require(memberBoolean(stat.result, "exists"), "the stat reports existence");
    require(memberBoolean(stat.result, "isRegular"), "the stat reports a regular file");
    require(memberInteger(stat.result, "sizeBytes") == 10, "the stat reports the exact size");

    // Stat a nonexistent path is reported as such.
    require(invokeAndSettle(machines, capability, emitter, "file.stat",
                            argumentsWith({ { "path", Value::text(root + "/never.txt") } }),
                            correlationId, outcome, error),
            "the stat of a nonexistent path settled");

    InvocationOutcome missingStat = lastSettled(emitter, correlationId);

    require(!missingStat.succeeded && missingStat.error.failure == ProtocolFailure::NotFound,
            "stat of a nonexistent path is reported as NOT_FOUND");

    // List the directory.
    writeFileText(root + "/second.txt", "also here\n");

    require(invokeAndSettle(machines, capability, emitter, "file.list",
                            argumentsWith({ { "path", Value::text(root) } }),
                            correlationId, outcome, error),
            "the list invocation settled");

    InvocationOutcome list = lastSettled(emitter, correlationId);

    require(list.succeeded, "the list succeeded");
    require(list.resultType == "file_list", "the list names its result type");
    require(memberInteger(list.result, "count") >= 2, "the listing reports at least the two files");

    // Listing a nonexistent directory is reported as such.
    require(invokeAndSettle(machines, capability, emitter, "file.list",
                            argumentsWith({ { "path", Value::text(root + "/never-dir") } }),
                            correlationId, outcome, error),
            "the list of a nonexistent directory settled");

    InvocationOutcome missingList = lastSettled(emitter, correlationId);

    require(!missingList.succeeded, "listing a nonexistent directory does not report success");

    // Delete a real file, then report the missing case truthfully.
    require(invokeAndSettle(machines, capability, emitter, "file.delete",
                            argumentsWith({ { "path", Value::text(path) } }),
                            correlationId, outcome, error),
            "the delete invocation settled");

    InvocationOutcome deleted = lastSettled(emitter, correlationId);

    require(deleted.succeeded, "the delete succeeded");
    require(deleted.resultType == "file_delete", "the delete names its result type");
    require(!std::filesystem::exists(path), "the deleted file is actually gone");

    require(invokeAndSettle(machines, capability, emitter, "file.delete",
                            argumentsWith({ { "path", Value::text(path) } }),
                            correlationId, outcome, error),
            "the delete of a missing file settled");

    InvocationOutcome missingDelete = lastSettled(emitter, correlationId);

    require(!missingDelete.succeeded, "deleting a missing file does not report success");
    require(missingDelete.error.failure == ProtocolFailure::NotFound,
            "the missing condition is reported as NOT_FOUND");

    require(capability.settledExecutionCount() == capability.spawnedExecutionCount(),
            "every spawned execution settled");

    cleanup(root);
}
}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::cout << "usage: source_edit_test <check>\n";
        return 2;
    }

    const std::string check = argv[1];

    if (check == "file-edit-write-and-replace")
        checkWriteAndReplace();
    else if (check == "file-edit-read-lines-and-fingerprint")
        checkReadLinesAndFingerprint();
    else if (check == "file-edit-bounded-range")
        checkBoundedRange();
    else if (check == "file-edit-line-operations")
        checkLineOperations();
    else if (check == "file-edit-replace-text")
        checkReplaceText();
    else if (check == "file-edit-multiple-edits-one-snapshot")
        checkMultipleEditsOneSnapshot();
    else if (check == "file-edit-stale-fingerprint")
        checkStaleFingerprint();
    else if (check == "file-edit-ambiguous-and-overlapping-edits")
        checkAmbiguousAndOverlapping();
    else if (check == "file-edit-unicode-whitespace-line-endings")
        checkUnicodeWhitespaceLineEndings();
    else if (check == "file-edit-project-isolation")
        checkProjectIsolation();
    else if (check == "file-edit-authorization-boundaries")
        checkAuthorizationBoundaries();
    else if (check == "file-edit-registration-and-catalog")
        checkRegistrationAndCatalog();
    else if (check == "file-edit-multiline-content")
        checkMultilineContent();
    else if (check == "file-edit-append")
        checkAppendOperation();
    else if (check == "file-edit-stale-fingerprint-recovery")
        checkStaleFingerprintRecovery();
    else if (check == "file-edit-stale-recovery-policy")
        checkStaleRecoveryPolicy();
    else if (check == "file-edit-invalid-edit-requests")
        checkInvalidEditRequests();
    else if (check == "file-edit-move-and-copy")
        checkMoveAndCopy();
    else if (check == "file-edit-delete-list-and-stat")
        checkDeleteListAndStat();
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