//
// Focused native verification for the tool repetition intervention.
//
// Every check runs the actual production interfaces: the SessionStore's single
// bounded retrieval over the existing session database, the deterministic
// admission decision, the real ToolWorker state machine through the real
// native file capability, and the real Mission Commander observation.
// The guard is consulted at the common tool-dispatch admission boundary, so
// native and remotely supplied capabilities are covered identically; the
// remote path is exercised through the registry's own remote router.
//
// The corrective warning is committed truthfully as the refused invocation's
// correlated result through the existing persistence boundary; it is never an
// executed tool result, so it never counts toward a later repetition. No
// separate repetition-history database, no duplicated in-memory history, no
// continuously running detector and no repetition logic in AgentLoop exists.
//
// Every database lives in an isolated scratch directory created by the test
// itself; no production database, provider configuration or credential is
// touched.
//

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

#include "alice/engine/agent_loop.h"
#include "alice/engine/database.h"
#include "alice/engine/json.h"
#include "alice/engine/mission_commander.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/outgoing_inference.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/sqlite.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/threaded_registry.h"
#include "alice/engine/tool_repetition.h"
#include "alice/engine/tool_workers.h"

using namespace alice::engine;
using namespace alice::engine::database;
using namespace alice::engine::session;
using namespace alice::engine::protocol;
using namespace alice::engine::workers;
using namespace alice::engine::capabilities;
using namespace alice::engine::queue;
using namespace alice::engine::agent;
using namespace alice::engine::commander;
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

std::string scratchRoot(const std::string& checkName)
{
    return "/tmp/alice-native-engine-tool-repetition-test-" + checkName + "-" + std::to_string(getpid());
}

void cleanup(const std::string& root)
{
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

// The isolated store: an actual SQLite database in the scratch directory with
// the versioned schema and the additive session schema, exactly as production
// establishes it.
struct StoreFixture
{
    std::shared_ptr<DatabaseScope> scope;
    std::shared_ptr<SessionStore> store;
    std::uint64_t observationCounter = 0;

    bool assemble(const std::string& root, const std::string& scopeName)
    {
        std::filesystem::create_directories(root);

        const std::string path = (std::filesystem::path(root) / (scopeName + ".db")).string();

        scope = std::make_shared<DatabaseScope>(scopeName, path, ConnectionSettings(), 64, nullptr);

        std::uint64_t handleId = 0;
        SubmissionFailure failure;

        const bool submitted = scope->submit(
            [path](Connection& connection, OperationResult& result)
            {
                ErrorInfo error;

                if (!connection.open(path, error))
                {
                    result.succeeded = false;
                    result.sqliteCode = error.code;
                    result.message = error.describe();
                    return;
                }

                if (!connection.applySettings(ConnectionSettings(), error))
                {
                    result.message = error.describe();
                    return;
                }

                SchemaOutcome schema;

                if (!initializeSchema(connection, demonstrationSchemaVersion, schema))
                {
                    result.message = schema.message;
                    return;
                }

                std::string message;

                if (!initializeSessionSchema(connection, message))
                {
                    result.message = message;
                    return;
                }

                result.succeeded = true;
            },
            handleId, failure, "fixture-schema");

        if (!submitted)
            return false;

        if (!waitCompleted("fixture-schema", handleId, 10000))
            return false;

        store = std::make_shared<SessionStore>(scope, nullptr);

        return true;
    }

    bool waitCompleted(const std::string& owner, std::uint64_t handleId, int timeoutMs)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        CompletedOperation record;

        while (std::chrono::steady_clock::now() < deadline)
        {
            if (scope->takeCompletedFor(owner, record) && record.id == handleId)
                return record.status == OperationStatus::Succeeded;

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        return false;
    }

    bool createSession(const std::string& sessionId)
    {
        const std::string owner = "test-create-" + std::to_string(++observationCounter);
        auto submitted = store->createSession(sessionId, "rep-test", sessionId, std::string(), "{}", owner);

        return submitted.submitted() && waitCompleted(owner, submitted.handle, 10000);
    }

    // One committed tool invocation, exactly as an inference commitment writes
    // it: the effective operation and the committed argument object.
    bool commitInvocation(const std::string& sessionId, const std::string& recordId,
                          const std::string& callId, const std::string& functionName,
                          const std::string& operation, const Value& arguments)
    {
        Value payload = Value::object();
        payload.setMember("index", Value::integer(0));
        payload.setMember("callId", Value::text(callId));
        payload.setMember("functionName", Value::text(functionName));
        payload.setMember("operation", Value::text(operation));
        payload.setMember("operationResolved", Value::boolean(true));
        payload.setMember("receiver", Value::text(""));
        payload.setMember("arguments", arguments);
        payload.setMember("argumentsParsed", Value::boolean(true));
        payload.setMember("complete", Value::boolean(true));
        payload.setMember("problem", Value::text(""));

        const std::string owner = "test-invocation-" + std::to_string(++observationCounter);
        auto submitted = store->appendRecord(sessionId, recordId, recordToolInvocation, "assistant",
                                             std::string(), std::string(), functionName,
                                             payload.serialize(), owner);

        return submitted.submitted() && waitCompleted(owner, submitted.handle, 10000);
    }

    // One committed tool result correlated to its invocation through the
    // authoritative correlation identity.
    bool commitResult(const std::string& sessionId, const std::string& invocationRecordId,
                      const std::string& status, const std::string& content,
                      const std::string& metadataPayload)
    {
        const std::string owner = "test-result-" + std::to_string(++observationCounter);
        auto submitted = store->recordToolResult(sessionId, invocationRecordId, status, content,
                                                metadataPayload, owner);

        return submitted.submitted() && waitCompleted(owner, submitted.handle, 10000);
    }

    // The guard's bounded repetition-evidence retrieval, exactly as the
    // admission boundary issues it: the session's persisted Repetition
    // lookback setting resolves the window, and the existing indexed query
    // retrieves the session's last that many actual tool executions.
    std::shared_ptr<RecentExecutionsOutcome> repetitionWindow(const std::string& sessionId)
    {
        const std::string owner = "test-window-" + std::to_string(++observationCounter);
        auto submitted = store->fetchRepetitionWindow(sessionId, owner);

        if (!submitted.submitted() || !waitCompleted(owner, submitted.handle, 10000))
            return nullptr;

        return submitted.outcome;
    }

    bool setLookback(const std::string& sessionId, const std::string& value)
    {
        const std::string owner = "test-lookback-set-" + std::to_string(++observationCounter);
        auto submitted = store->setSessionMetadata(sessionId, repetitionLookbackMetadataKey,
                                                  value, owner);

        return submitted.submitted() && waitCompleted(owner, submitted.handle, 10000);
    }
};

Value readArguments(const std::string& path)
{
    Value arguments = Value::object();
    arguments.setMember("path", Value::text(path));
    return arguments;
}

// ---------------------------------------------------------------------------
// HOTFIX — Fragmented File Read Detection: focused checks.
//
// The detection is the deterministic ToolRepetitionGuard::decideReadFragmentation
// over the retrieved window plus the proposal, under the configured policy. It
// is advisory: it never refuses, discards or expands a read and imposes no
// minimum read size. The checks below cover adjacent and overlapping small
// reads triggering, widely separated reads and different files not triggering,
// disabled configuration suppressing, modified thresholds honoured, and
// ordinary full-file and substantial range reads remaining unaffected. Session
// isolation is verified through the real session store.
// ---------------------------------------------------------------------------

// One committed file.read execution against a path with an inclusive line range,
// exactly as the bounded retrieval returns it: the effective operation and the
// committed argument text, with a truthful status and content.
RecentExecution readExecution(const std::string& invocationId, std::int64_t seq,
                              const std::string& path, std::int64_t startLine, std::int64_t endLine)
{
    RecentExecution execution;
    execution.invocationId = invocationId;
    execution.seq = seq;
    execution.operation = "file.read";
    execution.status = "succeeded";
    execution.content = "source content";
    execution.resultId = invocationId + ":result";

    Value arguments = Value::object();
    arguments.setMember("path", Value::text(path));
    arguments.setMember("start_line", Value::integer(startLine));
    arguments.setMember("end_line", Value::integer(endLine));
    execution.arguments = arguments.serialize();

    return execution;
}

Value readRangeArguments(const std::string& path, std::int64_t startLine, std::int64_t endLine)
{
    Value arguments = Value::object();
    arguments.setMember("path", Value::text(path));
    arguments.setMember("start_line", Value::integer(startLine));
    arguments.setMember("end_line", Value::integer(endLine));
    return arguments;
}

ReadFragmentationPolicy defaultFragmentationPolicy()
{
    ReadFragmentationPolicy policy;
    policy.enabled = true;
    policy.minimumCalls = 3;
    policy.maximumLineSpan = 20;
    return policy;
}

// Three adjacent small reads (1-3, 4-6, then the proposal 7-9) against one file
// trigger the detection: the run holds three calls and the combined inclusive
// span is nine lines, at or below the twenty-line maximum.
void checkReadFragmentationAdjacent()
{
    std::cout << "repetition-read-fragmentation-adjacent\n";

    const std::string path = "/tmp/alice-note.txt";

    std::vector<RecentExecution> window = {
        readExecution("inv-1", 1, path, 1, 3),
        readExecution("inv-2", 2, path, 4, 6)
    };

    const ReadFragmentationDecision decision = ToolRepetitionGuard::decideReadFragmentation(
        "file.read", readRangeArguments(path, 7, 9), window, defaultFragmentationPolicy());

    require(decision.detected, "three adjacent small reads trigger the detection");
    require(decision.callCount == 3, "the triggering run holds three calls including the proposal");
    require(decision.lineSpan == 9, "the combined inclusive line span is nine lines");
    require(decision.path == path, "the detection names the canonical file");
    require(decision.precedingInvocationIds.size() == 2 &&
            decision.precedingInvocationIds[0] == "inv-1" &&
            decision.precedingInvocationIds[1] == "inv-2",
            "the preceding matching executions are referenced oldest first");
    require(!decision.reason.empty(), "the detection reason is reported");
}

// Overlapping small reads (1-5, 3-8, then the proposal 2-6) trigger: the run
// holds three calls and the combined span from the lowest start to the highest
// end is eight lines.
void checkReadFragmentationOverlapping()
{
    std::cout << "repetition-read-fragmentation-overlapping\n";

    const std::string path = "/tmp/alice-note.txt";

    std::vector<RecentExecution> window = {
        readExecution("inv-1", 1, path, 1, 5),
        readExecution("inv-2", 2, path, 3, 8)
    };

    const ReadFragmentationDecision decision = ToolRepetitionGuard::decideReadFragmentation(
        "file.read", readRangeArguments(path, 2, 6), window, defaultFragmentationPolicy());

    require(decision.detected, "overlapping small reads trigger the detection");
    require(decision.callCount == 3, "the triggering run holds three calls including the proposal");
    require(decision.lineSpan == 8, "the combined inclusive span is eight lines (1 to 8)");
}

// One committed managed Bash execution whose command is an unambiguous single-source
// read, exactly as the bounded retrieval returns it: the effective operation and the
// committed argument text carrying the command.
RecentExecution bashReadExecution(const std::string& invocationId, std::int64_t seq,
                                 const std::string& path, std::int64_t startLine,
                                 std::int64_t endLine)
{
    RecentExecution execution;
    execution.invocationId = invocationId;
    execution.seq = seq;
    execution.operation = "bash.run";
    execution.status = "succeeded";
    execution.content = "source content";
    execution.resultId = invocationId + ":result";

    Value arguments = Value::object();
    arguments.setMember("command", Value::text("sed -n '" + std::to_string(startLine) +
                                              "," + std::to_string(endLine) + "p' " + path));
    execution.arguments = arguments.serialize();

    return execution;
}

Value bashCommandArguments(const std::string& command)
{
    Value arguments = Value::object();
    arguments.setMember("command", Value::text(command));
    return arguments;
}

// Mission 11 Stage 4: recognized single-line and narrow-range Bash source
// acquisitions participate in the same fragmented-source-read detection as native
// file reads. The canonical source identity and the actually requested ranges
// decide, regardless of the tool used; no separate repetition guard exists.
void checkReadFragmentationBashSource()
{
    std::cout << "repetition-read-fragmentation-bash-source\n";

    const std::string path = "/tmp/alice-note.txt";
    const ReadFragmentationPolicy policy = defaultFragmentationPolicy();

    // Three consecutive recognized Bash source reads (1-3, 4-6, then the proposal
    // 7-9) against one file trigger: the run holds three calls and the combined
    // inclusive span is nine lines.
    std::vector<RecentExecution> bashWindow = {
        bashReadExecution("bash-inv-1", 1, path, 1, 3),
        bashReadExecution("bash-inv-2", 2, path, 4, 6)
    };

    const ReadFragmentationDecision bashRun = ToolRepetitionGuard::decideReadFragmentation(
        "bash.run", bashCommandArguments("sed -n '7,9p' " + path), bashWindow, policy);

    require(bashRun.detected, "three consecutive Bash source reads trigger the detection");
    require(bashRun.callCount == 3, "the triggering run holds three calls including the proposal");
    require(bashRun.lineSpan == 9, "the combined inclusive line span is nine lines");
    require(bashRun.path == path, "the detection names the canonical source identity");
    require(bashRun.precedingInvocationIds.size() == 2 &&
            bashRun.precedingInvocationIds[0] == "bash-inv-1" &&
            bashRun.precedingInvocationIds[1] == "bash-inv-2",
            "the preceding matching executions are referenced oldest first");

    // A single-line acquisition participates: the proposal 6-6 against a run of
    // 1-3 and 4-6 gives the combined span 1 to 6, six lines.
    const ReadFragmentationDecision singleLine = ToolRepetitionGuard::decideReadFragmentation(
        "bash.run", bashCommandArguments("sed -n '6p' " + path), bashWindow, policy);

    require(singleLine.detected && singleLine.lineSpan == 6,
            "a single-line Bash source acquisition participates in the same detection");

    // Cross-capability: native file reads and recognized Bash source reads against
    // one canonical file participate in the same run.
    std::vector<RecentExecution> mixedWindow = {
        bashReadExecution("bash-inv-1", 1, path, 1, 3),
        readExecution("inv-2", 2, path, 4, 6)
    };

    const ReadFragmentationDecision mixed = ToolRepetitionGuard::decideReadFragmentation(
        "file.read", readRangeArguments(path, 7, 9), mixedWindow, policy);

    require(mixed.detected && mixed.callCount == 3,
            "native reads and recognized Bash source acquisitions form one run");

    // A different file does not trigger.
    std::vector<RecentExecution> otherFile = {
        bashReadExecution("bash-inv-1", 1, "/tmp/alice-other.txt", 1, 3),
        bashReadExecution("bash-inv-2", 2, "/tmp/alice-other.txt", 4, 6)
    };

    require(!ToolRepetitionGuard::decideReadFragmentation(
        "bash.run", bashCommandArguments("sed -n '7,9p' " + path), otherFile, policy).detected,
            "Bash source reads of a different file do not trigger");

    // A Bash command that establishes no source acquisition interrupts the run, so
    // the run does not reach the configured call count.
    std::vector<RecentExecution> interrupted = {
        bashReadExecution("bash-inv-1", 1, path, 1, 3),
        bashReadExecution("bash-inv-2", 2, path, 4, 6)
    };

    Value unrelated = Value::object();
    unrelated.setMember("command", Value::text("ls -l /tmp"));

    RecentExecution interruption;
    interruption.invocationId = "bash-inv-3";
    interruption.seq = 3;
    interruption.operation = "bash.run";
    interruption.status = "succeeded";
    interruption.content = "directory listing";
    interruption.resultId = "bash-inv-3:result";
    interruption.arguments = unrelated.serialize();

    interrupted.push_back(interruption);

    require(!ToolRepetitionGuard::decideReadFragmentation(
        "bash.run", bashCommandArguments("sed -n '7,9p' " + path), interrupted, policy).detected,
            "a Bash command that is not a source acquisition interrupts the run");

    // A whole-file acquisition makes the span unbounded and never triggers.
    require(!ToolRepetitionGuard::decideReadFragmentation(
        "bash.run", bashCommandArguments("cat " + path), bashWindow, policy).detected,
            "a whole-file Bash acquisition never triggers fragmented detection");

    // A Bash command that is not a source acquisition never triggers at all.
    require(!ToolRepetitionGuard::decideReadFragmentation(
        "bash.run", bashCommandArguments("ls -l /tmp"), bashWindow, policy).detected,
            "a non-source Bash command never triggers fragmented detection");

    // A disabled policy suppresses the detection entirely.
    ReadFragmentationPolicy disabled = policy;
    disabled.enabled = false;

    require(!ToolRepetitionGuard::decideReadFragmentation(
        "bash.run", bashCommandArguments("sed -n '7,9p' " + path), bashWindow, disabled).detected,
            "a disabled policy suppresses Bash source-read detection");
}

// Widely separated reads (1-3, 100-102, then the proposal 50-52) do not trigger:
// the combined span from the lowest start to the highest end is 102 lines,
// above the twenty-line maximum.
void checkReadFragmentationSeparated()
{
    std::cout << "repetition-read-fragmentation-separated\n";

    const std::string path = "/tmp/alice-note.txt";

    std::vector<RecentExecution> window = {
        readExecution("inv-1", 1, path, 1, 3),
        readExecution("inv-2", 2, path, 100, 102)
    };

    const ReadFragmentationDecision decision = ToolRepetitionGuard::decideReadFragmentation(
        "file.read", readRangeArguments(path, 50, 52), window, defaultFragmentationPolicy());

    require(!decision.detected, "widely separated reads do not trigger the detection");
    require(decision.callCount == 0 && decision.lineSpan == 0,
            "a non-triggering detection reports absence, never an invented span");
}

// Reads from different files do not trigger: the run is interrupted by a
// different canonical file, so the consecutive run against one file never forms.
void checkReadFragmentationDifferentFiles()
{
    std::cout << "repetition-read-fragmentation-different-files\n";

    const std::string note = "/tmp/alice-note.txt";
    const std::string other = "/tmp/alice-other.txt";

    std::vector<RecentExecution> window = {
        readExecution("inv-1", 1, other, 1, 3),
        readExecution("inv-2", 2, note, 4, 6)
    };

    // The proposal reads the note; the preceding execution reads a different
    // file, so the consecutive run against the note holds only the proposal.
    const ReadFragmentationDecision decision = ToolRepetitionGuard::decideReadFragmentation(
        "file.read", readRangeArguments(note, 7, 9), window, defaultFragmentationPolicy());

    require(!decision.detected, "reads from different files do not trigger the detection");

    // A run wholly against one file, interrupted then resumed against that file:
    // only the consecutive run since the interruption counts.
    std::vector<RecentExecution> sameFile = {
        readExecution("inv-1", 1, note, 1, 3),
        readExecution("inv-2", 2, note, 4, 6)
    };

    const ReadFragmentationDecision same = ToolRepetitionGuard::decideReadFragmentation(
        "file.read", readRangeArguments(note, 7, 9), sameFile, defaultFragmentationPolicy());

    require(same.detected, "a consecutive run against one file triggers the detection");
}

// A disabled configuration suppresses detection entirely: the same three
// adjacent small reads do not trigger when the policy is disabled.
void checkReadFragmentationDisabled()
{
    std::cout << "repetition-read-fragmentation-disabled\n";

    const std::string path = "/tmp/alice-note.txt";

    std::vector<RecentExecution> window = {
        readExecution("inv-1", 1, path, 1, 3),
        readExecution("inv-2", 2, path, 4, 6)
    };

    ReadFragmentationPolicy policy = defaultFragmentationPolicy();
    policy.enabled = false;

    const ReadFragmentationDecision decision = ToolRepetitionGuard::decideReadFragmentation(
        "file.read", readRangeArguments(path, 7, 9), window, policy);

    require(!decision.detected, "a disabled configuration suppresses detection");
    require(decision.callCount == 0 && decision.lineSpan == 0,
            "a suppressed detection reports absence, never an invented span");
}

// Modified thresholds are honoured: with minimumCalls 4 the three-call run does
// not trigger; with maximumLineSpan 8 the nine-line run does not trigger; with
// both relaxed to 3 and 12 the run triggers.
void checkReadFragmentationThresholds()
{
    std::cout << "repetition-read-fragmentation-thresholds\n";

    const std::string path = "/tmp/alice-note.txt";

    std::vector<RecentExecution> window = {
        readExecution("inv-1", 1, path, 1, 3),
        readExecution("inv-2", 2, path, 4, 6)
    };

    ReadFragmentationPolicy fourCalls = defaultFragmentationPolicy();
    fourCalls.minimumCalls = 4;

    require(!ToolRepetitionGuard::decideReadFragmentation(
                "file.read", readRangeArguments(path, 7, 9), window, fourCalls).detected,
            "a raised minimumCalls of 4 keeps the three-call run from triggering");

    ReadFragmentationPolicy smallSpan = defaultFragmentationPolicy();
    smallSpan.maximumLineSpan = 8;

    require(!ToolRepetitionGuard::decideReadFragmentation(
                "file.read", readRangeArguments(path, 7, 9), window, smallSpan).detected,
            "a lowered maximumLineSpan of 8 keeps the nine-line run from triggering");

    ReadFragmentationPolicy relaxed = defaultFragmentationPolicy();
    relaxed.minimumCalls = 3;
    relaxed.maximumLineSpan = 12;

    require(ToolRepetitionGuard::decideReadFragmentation(
                "file.read", readRangeArguments(path, 7, 9), window, relaxed).detected,
            "the configured thresholds are honoured when the run satisfies them");
}

// Ordinary full-file and substantial range reads remain unaffected: a read that
// requests no end line reads to the end of the file and makes the span
// unbounded, so it never triggers; a substantial range above the maximum never
// triggers. The detection imposes no minimum read size and never expands a range.
void checkReadFragmentationOrdinaryReadsUnaffected()
{
    std::cout << "repetition-read-fragmentation-ordinary-reads-unaffected\n";

    const std::string path = "/tmp/alice-note.txt";

    std::vector<RecentExecution> window = {
        readExecution("inv-1", 1, path, 1, 3),
        readExecution("inv-2", 2, path, 4, 6)
    };

    // A full-file read (no end_line) reads to the end of the file: unbounded,
    // never triggers regardless of the preceding reads.
    Value fullFile = Value::object();
    fullFile.setMember("path", Value::text(path));
    fullFile.setMember("start_line", Value::integer(7));

    require(!ToolRepetitionGuard::decideReadFragmentation(
                "file.read", fullFile, window, defaultFragmentationPolicy()).detected,
            "an ordinary full-file read remains unaffected");

    // A substantial range read (7-60, span 54) above the maximum never triggers.
    require(!ToolRepetitionGuard::decideReadFragmentation(
                "file.read", readRangeArguments(path, 7, 60), window,
                defaultFragmentationPolicy()).detected,
            "a substantial range read remains unaffected");

    // A preceding full-file read makes the combined span unbounded too: the run
    // is interrupted by the unbounded read and never triggers.
    std::vector<RecentExecution> unboundedWindow = {
        readExecution("inv-1", 1, path, 1, 3),
        readExecution("inv-2", 2, path, 4, 600)
    };

    require(!ToolRepetitionGuard::decideReadFragmentation(
                "file.read", readRangeArguments(path, 7, 9), unboundedWindow,
                defaultFragmentationPolicy()).detected,
            "a preceding unbounded read interrupts the bounded run");
}

// Independent sessions remain isolated: the detection considers only the
// originating session's retrieved window. A session whose window holds no
// matching consecutive reads never triggers, even when another session holds
// fragmented reads.
void checkReadFragmentationSessionIsolation()
{
    std::cout << "repetition-read-fragmentation-session-isolation\n";

    const std::string root = scratchRoot("read-fragmentation-isolation");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-read-fragmentation"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-read-fragmentation"))
        return;

    require(fixture.createSession("rep-frag-a"), "session A was created");
    require(fixture.createSession("rep-frag-b"), "session B was created");

    const std::string path = root + "/note.txt";

    // Session A commits three adjacent small reads against one file.
    require(fixture.commitInvocation("rep-frag-a", "a-1", "call-a1", "file_read",
                                     "file.read", readRangeArguments(path, 1, 3)),
            "session A's first read was committed");
    require(fixture.commitResult("rep-frag-a", "a-1", "succeeded", "content", "{}"),
            "session A's first result was committed");
    require(fixture.commitInvocation("rep-frag-a", "a-2", "call-a2", "file_read",
                                     "file.read", readRangeArguments(path, 4, 6)),
            "session A's second read was committed");
    require(fixture.commitResult("rep-frag-a", "a-2", "succeeded", "content", "{}"),
            "session A's second result was committed");

    // Session B commits a single unrelated read against a different file.
    require(fixture.commitInvocation("rep-frag-b", "b-1", "call-b1", "file_read",
                                     "file.read", readArguments(root + "/other.txt")),
            "session B's read was committed");
    require(fixture.commitResult("rep-frag-b", "b-1", "succeeded", "content", "{}"),
            "session B's result was committed");

    const std::shared_ptr<RecentExecutionsOutcome> windowA = fixture.repetitionWindow("rep-frag-a");
    const std::shared_ptr<RecentExecutionsOutcome> windowB = fixture.repetitionWindow("rep-frag-b");

    require(windowA != nullptr && windowA->succeeded, "session A's window retrieval completed");
    require(windowB != nullptr && windowB->succeeded, "session B's window retrieval completed");

    if (windowA == nullptr || windowB == nullptr)
    {
        cleanup(root);
        return;
    }

    // Session A's window holds the two adjacent reads; the proposal is the third.
    const ReadFragmentationDecision decisionA = ToolRepetitionGuard::decideReadFragmentation(
        "file.read", readRangeArguments(path, 7, 9), windowA->executions,
        defaultFragmentationPolicy());

    require(decisionA.detected, "session A's fragmented reads trigger within its own window");

    // Session B's window holds only its unrelated read; no fragmented run forms.
    const ReadFragmentationDecision decisionB = ToolRepetitionGuard::decideReadFragmentation(
        "file.read", readRangeArguments(path, 7, 9), windowB->executions,
        defaultFragmentationPolicy());

    require(!decisionB.detected, "independent sessions remain isolated: session B never triggers");

    cleanup(root);
}

}

// ---------------------------------------------------------------------------
// Checks.
// ---------------------------------------------------------------------------

void checkAdmissionQuery()
{
    std::cout << "repetition-admission-query\n";

    const std::string root = scratchRoot("admission-query");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-admission"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-admission"))
        return;

    require(fixture.createSession("rep-query"), "the session was created");

    const std::string path = root + "/note.txt";
    {
        std::ofstream file(path);
        file << "hello from the agent";
    }

    // Three equivalent invocations with three equivalent committed results.
    require(fixture.commitInvocation("rep-query", "inv-1", "call-1", "file_read",
                                     "file.read", readArguments(path)),
            "the first invocation was committed");
    require(fixture.commitResult("rep-query", "inv-1", "succeeded", "hello from the agent", "{}"),
            "the first result was committed");
    require(fixture.commitInvocation("rep-query", "inv-2", "call-2", "file_read",
                                     "file.read", readArguments(path)),
            "the second invocation was committed");
    require(fixture.commitResult("rep-query", "inv-2", "succeeded", "hello from the agent", "{}"),
            "the second result was committed");
    require(fixture.commitInvocation("rep-query", "inv-3", "call-3", "file_read",
                                     "file.read", readArguments(path)),
            "the third invocation was committed");
    require(fixture.commitResult("rep-query", "inv-3", "succeeded", "hello from the agent", "{}"),
            "the third result was committed");

    const std::shared_ptr<RecentExecutionsOutcome> window = fixture.repetitionWindow("rep-query");

    require(window != nullptr && window->succeeded,
            "the bounded repetition-evidence retrieval completed");

    if (window == nullptr)
    {
        cleanup(root);
        return;
    }

    require(window->executions.size() == 3,
            "the window retrieval returned the session's last actual executions");
    require(window->lookback == defaultRepetitionLookback,
            "the unpersisted setting stays the documented default of 20 operations");
    require(!window->lookbackPersisted, "the unpersisted setting is reported as absence");
    require(window->executions.size() == 3 &&
            window->executions[0].seq < window->executions[1].seq &&
            window->executions[1].seq < window->executions[2].seq,
            "the executions are returned in chronological order");
    require(window->executions.size() == 3 &&
            window->executions[0].invocationId == "inv-1" &&
            window->executions[2].invocationId == "inv-3",
            "each execution carries its invocation identity");
    require(window->executions.size() == 3 && window->executions[0].operation == "file.read",
            "the effective operation was read from the committed invocation payload");
    require(window->executions.size() == 3 &&
            window->executions[0].status == "succeeded" &&
            window->executions[0].content == "hello from the agent",
            "the truthful result status and content were read from the correlated result");
    require(window->executions.size() == 3 && window->executions[0].resultId == "inv-1:result",
            "the result identity preserves the invocation correlation");

    const RepetitionDecision decision = ToolRepetitionGuard::decide(
        "file.read", readArguments(path), window->executions);

    require(decision.intercepted, "the fourth equivalent invocation would be intercepted");
    require(decision.repetitionCount == 3, "the repetition count is the observed matching count");
    require(decision.precedingInvocationIds.size() == 3 &&
            decision.precedingInvocationIds[0] == "inv-1" &&
            decision.precedingInvocationIds[2] == "inv-3",
            "the three most recent matching executions are referenced");
    require(!decision.reason.empty(), "the intervention reason is reported");

    // A different operation or different arguments does not match.
    require(!ToolRepetitionGuard::decide("file.write", readArguments(path),
                                         window->executions).intercepted,
            "a different operation does not match the sequence");
    require(!ToolRepetitionGuard::decide("file.read", readArguments(root + "/other.txt"),
                                         window->executions).intercepted,
            "changed arguments interrupt the matching sequence");

    // Fewer than three matching executions within the window never intercept.
    require(!ToolRepetitionGuard::decide("file.read", readArguments(path),
                                         std::vector<RecentExecution>(window->executions.begin(),
                                                                     window->executions.end() - 1)).intercepted,
            "fewer than three matching executions never intercept");

    cleanup(root);
}

// Three matching executions separated by an unrelated execution still trigger
// the guard: matching executions need not be consecutive within the window.
void checkInterleavedMatchesTriggered()
{
    std::cout << "repetition-interleaved-matches-triggered\n";

    const std::string root = scratchRoot("interleaved");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-interleaved"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-interleaved"))
        return;

    require(fixture.createSession("rep-interleave"), "the session was created");

    const std::string notePath = root + "/note.txt";
    const std::string otherPath = root + "/other.txt";

    // A matching run interrupted by an unrelated execution: the matching
    // executions are not consecutive, and the guard still selects them.
    require(fixture.commitInvocation("rep-interleave", "inv-a", "call-a", "file_read",
                                     "file.read", readArguments(notePath)),
            "the first matching invocation was committed");
    require(fixture.commitResult("rep-interleave", "inv-a", "succeeded", "note content", "{}"),
            "its result was committed");
    require(fixture.commitInvocation("rep-interleave", "inv-b", "call-b", "file_read",
                                     "file.read", readArguments(otherPath)),
            "the unrelated execution was committed");
    require(fixture.commitResult("rep-interleave", "inv-b", "succeeded", "other content", "{}"),
            "its result was committed");
    require(fixture.commitInvocation("rep-interleave", "inv-c", "call-c", "file_read",
                                     "file.read", readArguments(notePath)),
            "the second matching invocation was committed");
    require(fixture.commitResult("rep-interleave", "inv-c", "succeeded", "note content", "{}"),
            "its result was committed");
    require(fixture.commitInvocation("rep-interleave", "inv-d", "call-d", "file_read",
                                     "file.read", readArguments(notePath)),
            "the third matching invocation was committed");
    require(fixture.commitResult("rep-interleave", "inv-d", "succeeded", "note content", "{}"),
            "its result was committed");

    const std::shared_ptr<RecentExecutionsOutcome> window =
        fixture.repetitionWindow("rep-interleave");

    require(window != nullptr && window->succeeded,
            "the bounded repetition-evidence retrieval completed");

    if (window == nullptr)
    {
        cleanup(root);
        return;
    }

    require(window->executions.size() == 4,
            "all four executions are within the default window");
    require(window->executions.size() == 4 && window->executions[1].invocationId == "inv-b",
            "the unrelated execution is among the selected window");

    const RepetitionDecision decision = ToolRepetitionGuard::decide(
        "file.read", readArguments(notePath), window->executions);

    require(decision.intercepted,
            "three matching executions separated by an unrelated execution still trigger the guard");
    require(decision.precedingInvocationIds.size() == 3 &&
            decision.precedingInvocationIds[0] == "inv-a" &&
            decision.precedingInvocationIds[1] == "inv-c" &&
            decision.precedingInvocationIds[2] == "inv-d",
            "the three most recent matching executions are referenced oldest first");

    cleanup(root);
}

// An alternating sequence of two reads: the proposal matches the three most
// recent equivalent executions even though they alternate with unrelated ones.
void checkAlternatingMatchesTriggered()
{
    std::cout << "repetition-alternating-matches-triggered\n";

    const std::string root = scratchRoot("alternating");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-alternating"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-alternating"))
        return;

    require(fixture.createSession("rep-alternate"), "the session was created");

    const std::string notePath = root + "/note.txt";
    const std::string otherPath = root + "/other.txt";

    // note, other, note, other, note, other: the three most recent matching
    // executions are the note reads at positions one, three and five.
    for (int index = 1; index <= 6; ++index)
    {
        const std::string invocationId = "inv-" + std::to_string(index);
        const bool matching = index % 2 == 1;

        require(fixture.commitInvocation("rep-alternate", invocationId,
                                         "call-" + std::to_string(index), "file_read",
                                         "file.read",
                                         readArguments(matching ? notePath : otherPath)),
                "alternating invocation " + std::to_string(index) + " was committed");
        require(fixture.commitResult("rep-alternate", invocationId, "succeeded",
                                     matching ? "note content" : "other content", "{}"),
                "its result was committed");
    }

    const std::shared_ptr<RecentExecutionsOutcome> window =
        fixture.repetitionWindow("rep-alternate");

    require(window != nullptr && window->succeeded,
            "the bounded repetition-evidence retrieval completed");

    if (window == nullptr)
    {
        cleanup(root);
        return;
    }

    require(window->executions.size() == 6, "all six executions are within the default window");

    const RepetitionDecision decision = ToolRepetitionGuard::decide(
        "file.read", readArguments(notePath), window->executions);

    require(decision.intercepted,
            "an alternating sequence still triggers the guard on its three most recent matches");
    require(decision.precedingInvocationIds.size() == 3 &&
            decision.precedingInvocationIds[0] == "inv-1" &&
            decision.precedingInvocationIds[1] == "inv-3" &&
            decision.precedingInvocationIds[2] == "inv-5",
            "the three most recent matching executions are referenced oldest first");

    cleanup(root);
}

void checkChangedResultPreventsInterception()
{
    std::cout << "repetition-changed-result-prevents-interception\n";

    const std::string root = scratchRoot("changed-result");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-changed-result"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-changed-result"))
        return;

    require(fixture.createSession("rep-changed"), "the session was created");

    const std::string path = root + "/note.txt";

    require(fixture.commitInvocation("rep-changed", "inv-1", "call-1", "file_read",
                                     "file.read", readArguments(path)),
            "the first invocation was committed");
    require(fixture.commitResult("rep-changed", "inv-1", "succeeded", "first content", "{}"),
            "its result was committed");
    require(fixture.commitInvocation("rep-changed", "inv-2", "call-2", "file_read",
                                     "file.read", readArguments(path)),
            "the second invocation was committed");
    require(fixture.commitResult("rep-changed", "inv-2", "succeeded", "first content", "{}"),
            "its result was committed");
    require(fixture.commitInvocation("rep-changed", "inv-3", "call-3", "file_read",
                                     "file.read", readArguments(path)),
            "the third invocation was committed");
    // A genuinely changed result interrupts the matching sequence.
    require(fixture.commitResult("rep-changed", "inv-3", "succeeded", "changed content", "{}"),
            "its result was committed with changed content");

    const std::shared_ptr<RecentExecutionsOutcome> window =
        fixture.repetitionWindow("rep-changed");

    if (window == nullptr)
    {
        cleanup(root);
        return;
    }

    require(window->executions.size() == 3,
            "the three matching executions were retrieved within the window");

    const RepetitionDecision decision = ToolRepetitionGuard::decide(
        "file.read", readArguments(path), window->executions);

    require(!decision.intercepted,
            "genuinely changed results prevent inappropriate interception");

    cleanup(root);
}

void checkSessionIsolation()
{
    std::cout << "repetition-session-isolation\n";

    const std::string root = scratchRoot("isolation");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-isolation"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-isolation"))
        return;

    require(fixture.createSession("rep-session-x"), "session X was created");
    require(fixture.createSession("rep-session-y"), "session Y was created");

    const std::string path = root + "/note.txt";

    for (int index = 1; index <= 3; ++index)
    {
        const std::string invocationId = "inv-x-" + std::to_string(index);

        require(fixture.commitInvocation("rep-session-x", invocationId, "call-x-" + std::to_string(index),
                                         "file_read", "file.read", readArguments(path)),
                "session X invocation " + std::to_string(index) + " was committed");
        require(fixture.commitResult("rep-session-x", invocationId, "succeeded", "x content", "{}"),
                "session X result " + std::to_string(index) + " was committed");
    }

    const std::shared_ptr<RecentExecutionsOutcome> windowX =
        fixture.repetitionWindow("rep-session-x");
    const std::shared_ptr<RecentExecutionsOutcome> windowY =
        fixture.repetitionWindow("rep-session-y");

    if (windowX == nullptr || windowY == nullptr)
    {
        cleanup(root);
        return;
    }

    require(windowX->executions.size() == 3,
            "session X's executions are observed within its window");
    require(windowY->executions.empty(),
            "session Y observes no executions: repetition state does not leak between sessions");

    const RepetitionDecision decisionY = ToolRepetitionGuard::decide(
        "file.read", readArguments(path), windowY->executions);

    require(!decisionY.intercepted, "session Y is not intercepted by session X's history");

    // Session Y's own equivalent executions establish its own sequence.

    for (int index = 1; index <= 3; ++index)
    {
        const std::string invocationId = "inv-y-" + std::to_string(index);

        require(fixture.commitInvocation("rep-session-y", invocationId, "call-y-" + std::to_string(index),
                                         "file_read", "file.read", readArguments(path)),
                "session Y invocation " + std::to_string(index) + " was committed");
        require(fixture.commitResult("rep-session-y", invocationId, "succeeded", "y content", "{}"),
                "session Y result " + std::to_string(index) + " was committed");
    }

    const std::shared_ptr<RecentExecutionsOutcome> windowYAfter =
        fixture.repetitionWindow("rep-session-y");

    require(windowYAfter != nullptr && windowYAfter->executions.size() == 3,
            "session Y observes its own three executions within its window");
    require(windowYAfter != nullptr &&
            ToolRepetitionGuard::decide("file.read", readArguments(path),
                                        windowYAfter->executions).intercepted,
            "session Y's own equivalent sequence is intercepted independently");

    cleanup(root);
}

void checkRefusedResultIsNotAnExecution()
{
    std::cout << "repetition-refused-result-is-not-an-execution\n";

    const std::string root = scratchRoot("refused");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-refused"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-refused"))
        return;

    require(fixture.createSession("rep-refused"), "the session was created");

    const std::string path = root + "/note.txt";

    for (int index = 1; index <= 3; ++index)
    {
        const std::string invocationId = "inv-" + std::to_string(index);

        require(fixture.commitInvocation("rep-refused", invocationId, "call-" + std::to_string(index),
                                         "file_read", "file.read", readArguments(path)),
                "invocation " + std::to_string(index) + " was committed");
        require(fixture.commitResult("rep-refused", invocationId, "succeeded", "hello from the agent", "{}"),
                "result " + std::to_string(index) + " was committed");
    }

    // The fourth equivalent invocation is refused before execution: its
    // corrective response is committed truthfully, correlated to the
    // invocation, and never counted as an executed tool result.
    require(fixture.commitInvocation("rep-refused", "inv-4", "call-4", "file_read",
                                     "file.read", readArguments(path)),
            "the refused invocation was committed");
    require(fixture.commitResult("rep-refused", "inv-4", "refused", repetitionRefusalContent,
                                 "{\"intervention\":\"tool-repetition-refused\"}"),
            "the refusal response was committed truthfully and correlated");

    const std::shared_ptr<RecentExecutionsOutcome> window =
        fixture.repetitionWindow("rep-refused");

    require(window != nullptr && window->executions.size() == 3,
            "the synthetic repetition-refusal result is not mistaken for an executed tool result");
    require(window != nullptr &&
            ToolRepetitionGuard::decide("file.read", readArguments(path),
                                        window->executions).intercepted,
            "a retry of the equivalent invocation is still intercepted");

    // The corrective record stands in the committed history with its
    // correlation intact.
    const std::string owner = "test-history-" + std::to_string(++fixture.observationCounter);
    auto history = fixture.store->fetchHistory("rep-refused", 0, recordToolResult, 16, owner);

    bool foundRefused = false;
    bool refusalContentPresent = false;
    bool warningInjected = false;

    if (history.submitted() && fixture.waitCompleted(owner, history.handle, 10000) && history.outcome != nullptr)
    {
        for (const SessionRecord& record : history.outcome->records)
        {
            if (record.id == "inv-4:result" && record.parentId == "inv-4")
                foundRefused = true;

            if (record.content == repetitionRefusalContent)
                refusalContentPresent = true;

            // The correction: no repetition warning is injected into the
            // refused invocation's correlated result content.
            if (record.content.find("WARNING: You have performed the same tool call")
                    != std::string::npos)
                warningInjected = true;
        }
    }

    require(foundRefused, "the refusal result is committed correlated to its invocation");
    require(refusalContentPresent, "the truthful refusal content stands in the committed history");
    require(!warningInjected, "no repetition warning is injected into the tool-result content");

    cleanup(root);
}

void checkWorkerNative()
{
    std::cout << "repetition-worker-native\n";

    const std::string root = scratchRoot("worker-native");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-worker"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-worker"))
        return;

    require(fixture.createSession("rep-worker-session"), "the session was created");

    const std::string path = root + "/note.txt";
    {
        std::ofstream file(path);
        file << "hello from the agent";
    }

    StateMachineList machines;
    ThreadedRegistry workers;


    FileReadSettings fileReadSettings;
    fileReadSettings.baseDirectory = root;

    auto fileRead = std::make_unique<NativeFileReadCapability>(machines, fileReadSettings);

    CapabilityRegistry capabilities;
    ProtocolError registrationError;

    require(capabilities.registerLocal("native-engine", fileRead->declaration(), fileRead.get(),
                                       registrationError),
            "the native file-reading capability was registered");

    // The Mission Commander of the session: it observes and records the
    // intervention occurrence; no supervisory decision is established in
    // response.
    OutgoingInferenceQueue queue;
    AgentLoopSettings loopSettings;

    auto loop = std::make_shared<AgentLoop>(workers, loopSettings, "rep-worker-session",
                                            fixture.store, &capabilities, &queue, nullptr, nullptr, nullptr);

    std::vector<std::string> publishedOccurrences;

    auto commander = std::make_shared<MissionCommander>(
        "rep-worker-session", fixture.store, MissionCommanderSettings(), loop, &queue,
        nullptr, nullptr,
        [&publishedOccurrences](const protocol::Value& content)
        {
            publishedOccurrences.push_back(content.serialize());
        });

    MissionCommanderRegistry commanderRegistry;
    commanderRegistry.publish("rep-worker-session", commander);

    ToolRepetitionGuard guard(&commanderRegistry);

    for (int index = 1; index <= 3; ++index)
        require(fixture.commitInvocation("rep-worker-session", "inv-" + std::to_string(index),
                                         "call-" + std::to_string(index), "file_read",
                                         "file.read", readArguments(path)),
                "invocation " + std::to_string(index) + " was committed");

    // Three equivalent invocations execute through the real capability and
    // return equivalent results.
    for (int index = 1; index <= 3; ++index)
    {
        auto worker = std::make_shared<ToolWorker>(
            "rep-worker-session", "inv-" + std::to_string(index), "file.read",
            "file_read", "call-" + std::to_string(index), readArguments(path),
            &capabilities, fixture.store, &guard);

        workers.registerThread("tool-worker-rep-" + std::to_string(index), worker);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        bool finished = false;

        while (std::chrono::steady_clock::now() < deadline)
        {
            machines.processOnce();

            if (static_cast<StateValue>(worker->currentState()) == system::FINISHED)
            {
                finished = true;
                break;
            }

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        require(finished, "worker " + std::to_string(index) + " finished");
        require(worker->resultStatus() == "succeeded",
                "worker " + std::to_string(index) + " executed and succeeded");
        require(worker->resultContent().find("hello from the agent") != std::string::npos,
                "worker " + std::to_string(index) + " returned the equivalent result");
    }

    require(fileRead->invocationCount() == 3, "exactly three capability invocations were executed");

    // The fourth equivalent invocation is intercepted before execution.
    auto fourth = std::make_shared<ToolWorker>(
        "rep-worker-session", "inv-4", "file.read", "file_read", "call-4",
        readArguments(path), &capabilities, fixture.store, &guard);

    workers.registerThread("tool-worker-rep-4", fourth);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    bool finished = false;

    while (std::chrono::steady_clock::now() < deadline)
    {
        machines.processOnce();

        if (static_cast<StateValue>(fourth->currentState()) == system::FINISHED)
        {
            finished = true;
            break;
        }

        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    require(finished, "the fourth worker finished");
    require(fourth->resultStatus() == "refused", "the fourth equivalent invocation was refused before execution");
    require(fourth->resultContent() == repetitionRefusalContent,
            "the truthful refusal content was returned; no repetition warning was injected into it");
    require(fileRead->invocationCount() == 3, "the refused invocation was not executed");

    // A different subsequent invocation executes normally.
    auto different = std::make_shared<ToolWorker>(
        "rep-worker-session", "inv-5", "file.read", "file_read", "call-5",
        readArguments(root + "/other.txt"), &capabilities, fixture.store, &guard);

    workers.registerThread("tool-worker-rep-5", different);

    finished = false;

    while (std::chrono::steady_clock::now() < deadline)
    {
        machines.processOnce();

        if (static_cast<StateValue>(different->currentState()) == system::FINISHED)
        {
            finished = true;
            break;
        }

        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    require(finished, "the different invocation finished");
    require(different->resultStatus() == "failed",
            "a different subsequent invocation executes normally (the missing file is reported truthfully)");
    require(fileRead->invocationCount() == 4, "the different invocation was executed");

    // The Mission Commander received the intervention occurrence.
    require(!publishedOccurrences.empty(), "the intervention occurrence was published through the notification infrastructure");

    if (!publishedOccurrences.empty())
    {
        json::Document document;
        std::string message;

        require(json::Document::parse(publishedOccurrences.front(), document, message),
                "the published occurrence is coherent JSON");

        if (document.valid())
        {
            const json::Node& root = document.root();

            std::string kind;
            std::string sessionId;
            std::string invocationId;
            std::string operation;
            std::string capability;
            std::int64_t repetitionCount = 0;
            std::int64_t occurredAtMs = 0;

            if (const json::Node* member = root.member("kind"))
                member->asString(kind, message);
            if (const json::Node* member = root.member("sessionId"))
                member->asString(sessionId, message);
            if (const json::Node* member = root.member("invocationId"))
                member->asString(invocationId, message);
            if (const json::Node* member = root.member("operation"))
                member->asString(operation, message);
            if (const json::Node* member = root.member("capability"))
                member->asString(capability, message);
            if (const json::Node* member = root.member("repetitionCount"))
                member->asInteger(repetitionCount, message);
            if (const json::Node* member = root.member("occurredAtMs"))
                member->asInteger(occurredAtMs, message);

            require(kind == "repetition-intervention", "the occurrence identifies the intervention");
            require(sessionId == "rep-worker-session", "the occurrence carries the session identity");
            require(invocationId == "inv-4", "the occurrence carries the invocation identity");
            require(operation == "file.read", "the occurrence carries the capability operation");
            require(capability == "file", "the occurrence carries the capability namespace");
            require(repetitionCount == 3, "the occurrence carries the repetition count");
            require(occurredAtMs > 0, "the occurrence carries its timestamp");

            if (const json::Node* members = root.member("precedingInvocationIds"))
                require(members->size() == 3, "the occurrence references the preceding equivalent results");
            else
                require(false, "the occurrence references the preceding equivalent results");
        }
    }

    const CommanderStatus status = commander->status();

    require(!status.records.empty(), "the Mission Commander recorded the occurrence");

    if (!status.records.empty())
        require(status.records.front().decision == "repetition-intervention-observed" &&
                    status.records.front().obligationId == "inv-4",
                "the recorded occurrence carries the decision and the invocation identity");

    workers.requestShutdown();
    workers.joinAndRetire();

    cleanup(root);
}

void checkWorkerRemote()
{
    std::cout << "repetition-worker-remote\n";

    const std::string root = scratchRoot("worker-remote");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-remote"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-remote"))
        return;

    require(fixture.createSession("rep-remote-session"), "the session was created");

    StateMachineList machines;
    ThreadedRegistry workers;
    CapabilityRegistry capabilities;

    // One remotely registered capability: the same universal contract serves a
    // local capability and a remotely supplied one identically, so the
    // admission boundary covers both.
    CapabilityDeclaration declaration;
    declaration.namespaceName = "remote";
    declaration.description = "Fixture participant capability exercised through the registry's remote router.";
    declaration.origin = "fixture-participant";

    OperationDeclaration echo;
    echo.name = "echo";
    echo.description = "Echo the supplied text.";
    echo.resultType = "text";

    ParameterDeclaration text;
    text.name = "text";
    text.type = "string";
    text.description = "The text to echo.";
    text.required = true;
    echo.parameters.push_back(text);

    declaration.operations.push_back(echo);

    ProtocolError registrationError;

    require(capabilities.registerRemote("fixture-participant",
                                        std::vector<CapabilityDeclaration>{ declaration },
                                        std::string(), registrationError),
            "the remote capability was registered");

    std::size_t remoteInvocations = 0;

    capabilities.setRemoteRouter([&](const InvocationRequest& request, InvocationOutcome& output,
                                    ProtocolError& error)
    {
        ++remoteInvocations;

        if (request.emitter == nullptr || request.correlationId.empty())
        {
            error.failure = ProtocolFailure::Internal;
            error.message = "the remote invocation carries no emitter";
            error.executed = false;
            return false;
        }

        if (!request.emitter->defer(request.correlationId, InvocationCancellation()))
        {
            error.failure = ProtocolFailure::Internal;
            error.message = "the correlation identity could not be claimed";
            error.executed = false;
            return false;
        }

        // The participant settles from its own execution context: the same
        // result for the same text, so equivalent results are observable.
        InvocationOutcome settled;
        settled.succeeded = true;
        settled.result = Value::text("echoed: hello");
        settled.executionOrigin = "fixture-participant";

        output.deferred = true;

        request.emitter->settle(request.correlationId, settled);

        return true;
    });

    ToolRepetitionGuard guard(nullptr);

    for (int index = 1; index <= 3; ++index)
    {
        Value arguments = Value::object();
        arguments.setMember("text", Value::text("hello"));

        require(fixture.commitInvocation("rep-remote-session", "inv-" + std::to_string(index),
                                         "call-" + std::to_string(index), "remote_echo",
                                         "remote.echo", arguments),
                "remote invocation " + std::to_string(index) + " was committed");
        // The results are committed by the workers themselves as they execute,
        // exactly as production does; pre-committing them would make every
        // worker observe a completed equivalent sequence before it runs.
    }

    // Three equivalent remote invocations execute and return equivalent
    // results; the fourth equivalent invocation is intercepted before
    // execution, without reaching the participant.
    for (int index = 1; index <= 4; ++index)
    {
        Value arguments = Value::object();
        arguments.setMember("text", Value::text("hello"));

        auto worker = std::make_shared<ToolWorker>(
            "rep-remote-session", "inv-" + std::to_string(index), "remote.echo",
            "remote_echo", "call-" + std::to_string(index), arguments,
            &capabilities, fixture.store, &guard);

        workers.registerThread("tool-worker-remote-" + std::to_string(index), worker);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        bool finished = false;

        while (std::chrono::steady_clock::now() < deadline)
        {
            machines.processOnce();

            if (static_cast<StateValue>(worker->currentState()) == system::FINISHED)
            {
                finished = true;
                break;
            }

            std::this_thread::yield();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        require(finished, "remote worker " + std::to_string(index) + " finished");

        if (index < 4)
        {
            require(worker->resultStatus() == "succeeded",
                    "remote worker " + std::to_string(index) + " executed and succeeded");
            require(worker->resultContent() == "\"echoed: hello\"",
                    "remote worker " + std::to_string(index) + " returned the equivalent result");
        }
        else
        {
            require(worker->resultStatus() == "refused",
                    "the fourth equivalent remote invocation was intercepted before execution");
            require(worker->resultContent() == repetitionRefusalContent,
                    "the truthful refusal content was returned; no repetition warning was injected into it");
        }
    }

    require(remoteInvocations == 3, "the participant executed exactly three invocations; the fourth was never routed");

    workers.requestShutdown();
    workers.joinAndRetire();

    cleanup(root);
}

void checkQueryPlan()
{
    std::cout << "repetition-query-plan\n";

    const std::string root = scratchRoot("query-plan");
    cleanup(root);

    std::filesystem::create_directories(root);

    const std::string path = (std::filesystem::path(root) / "rep-plan.db").string();

    Connection connection;
    ErrorInfo error;

    require(connection.open(path, error), "the scratch database was opened");

    if (error.code != 0)
        return;

    require(connection.applySettings(ConnectionSettings(), error), "the connection settings were applied");

    SchemaOutcome schema;
    require(initializeSchema(connection, demonstrationSchemaVersion, schema), "the versioned schema was initialized");

    std::string message;
    require(initializeSessionSchema(connection, message), "the additive session schema was initialized");

    // The exact bounded retrieval the admission boundary issues.
    const std::string sql =
        "EXPLAIN QUERY PLAN "
        "SELECT inv.id, inv.seq, inv.payload, res.id, res.content, res.payload"
        " FROM (SELECT rec.id, rec.session_id, rec.seq, rec.payload"
        " FROM session_records rec"
        " WHERE rec.session_id = ? AND rec.kind = 'tool_invocation'"
        " AND EXISTS (SELECT 1 FROM session_records res"
        " WHERE res.parent_id = rec.id AND res.session_id = rec.session_id"
        " AND res.kind = 'tool_result'"
        " AND (res.payload LIKE '{\"status\":\"succeeded\",%'"
        " OR res.payload LIKE '{\"status\":\"failed\",%'))"
        " ORDER BY rec.seq DESC"
        " LIMIT ?) inv"
        " JOIN session_records res"
        " ON res.parent_id = inv.id AND res.session_id = inv.session_id"
        " AND res.kind = 'tool_result'"
        " WHERE (res.payload LIKE '{\"status\":\"succeeded\",%'"
        " OR res.payload LIKE '{\"status\":\"failed\",%')"
        " ORDER BY inv.seq ASC";

    Statement statement;
    require(connection.prepare(sql, statement, error), "the query plan was prepared");

    std::vector<std::string> plan;

    while (statement.step(error))
        plan.push_back(statement.columnText(3));

    for (const std::string& line : plan)
        std::cout << "  PLAN: " << line << '\n';

    require(!plan.empty(), "the query plan was observed");

    bool probeUsesIndex = false;

    for (const std::string& line : plan)
        if (line.find("session_records_parent_lookup") != std::string::npos)
            probeUsesIndex = true;

    require(probeUsesIndex,
            "the correlated-result probe uses the parent-lookup index, so retrieval cost does not grow with the history");

    connection.close();
    cleanup(root);
}

// The persisted Repetition lookback setting resolves the window: matching
// executions older than the window's last N executions have expired out of
// the evidence.
void checkExpiredWindow()
{
    std::cout << "repetition-expired-window\n";

    const std::string root = scratchRoot("expired-window");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-expired"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-expired"))
        return;

    require(fixture.createSession("rep-expired"), "the session was created");
    require(fixture.setLookback("rep-expired", "5"), "the lookback setting was persisted");

    const std::string notePath = root + "/note.txt";
    const std::string otherPath = root + "/other.txt";

    // Three matching executions first.
    for (int index = 1; index <= 3; ++index)
    {
        const std::string invocationId = "inv-m-" + std::to_string(index);

        require(fixture.commitInvocation("rep-expired", invocationId,
                                         "call-m-" + std::to_string(index), "file_read",
                                         "file.read", readArguments(notePath)),
                "matching invocation " + std::to_string(index) + " was committed");
        require(fixture.commitResult("rep-expired", invocationId, "succeeded", "note content", "{}"),
                "its result was committed");
    }

    // Five unrelated executions push the matches out of the five-operation
    // window.
    for (int index = 1; index <= 5; ++index)
    {
        const std::string invocationId = "inv-u-" + std::to_string(index);

        require(fixture.commitInvocation("rep-expired", invocationId,
                                         "call-u-" + std::to_string(index), "file_read",
                                         "file.read", readArguments(otherPath)),
                "unrelated invocation " + std::to_string(index) + " was committed");
        require(fixture.commitResult("rep-expired", invocationId, "succeeded", "other content", "{}"),
                "its result was committed");
    }

    const std::shared_ptr<RecentExecutionsOutcome> window =
        fixture.repetitionWindow("rep-expired");

    if (window == nullptr)
    {
        cleanup(root);
        return;
    }

    require(window->executions.size() == 5,
            "the window holds only the five most recent executions");
    require(window->lookback == 5, "the persisted setting resolves the window");
    require(window->lookbackPersisted, "the persisted setting is reported as persisted");

    const RepetitionDecision decision = ToolRepetitionGuard::decide(
        "file.read", readArguments(notePath), window->executions);

    require(!decision.intercepted,
            "matching executions that expired out of the window do not trigger the guard");

    // Widening the window brings the matches back into the evidence.
    require(fixture.setLookback("rep-expired", "8"), "the widened lookback setting was persisted");

    const std::shared_ptr<RecentExecutionsOutcome> widened =
        fixture.repetitionWindow("rep-expired");

    require(widened != nullptr && widened->executions.size() == 8,
            "the widened window holds all eight executions");
    require(widened != nullptr &&
            ToolRepetitionGuard::decide("file.read", readArguments(notePath),
                                        widened->executions).intercepted,
            "the matches inside the widened window trigger the guard");

    cleanup(root);
}

// The lookback setting's resolution and the guard's per-session reporting.
void checkLookbackSetting()
{
    std::cout << "repetition-lookback-setting\n";

    require(resolveRepetitionLookback("", false) == defaultRepetitionLookback,
            "absence stays the documented default of 20 operations");
    require(resolveRepetitionLookback("7", true) == 7,
            "a persisted whole number resolves as itself");
    require(resolveRepetitionLookback("1", true) == minimumRepetitionLookback,
            "a value below the minimum is raised to the minimum of 3");
    require(resolveRepetitionLookback("0", true) == minimumRepetitionLookback,
            "zero is raised to the minimum of 3");
    require(resolveRepetitionLookback("not-a-number", true) == defaultRepetitionLookback,
            "unparseable text stays the default and is never repaired");
    require(resolveRepetitionLookback("25", true) == 25,
            "a persisted whole number above the default resolves as itself");

    ToolRepetitionGuard guard(nullptr);

    require(!guard.holdsLookback("rep-lookback"),
            "the unobserved session holds no recorded setting");
    require(guard.lookback("rep-lookback") == defaultRepetitionLookback,
            "the unobserved setting is the documented default");
    require(!guard.lookbackPersisted("rep-lookback"),
            "the unobserved setting is reported as absence");

    guard.rememberLookback("rep-lookback", 1, true);

    require(guard.lookback("rep-lookback") == minimumRepetitionLookback,
            "a recorded setting below the minimum is clamped");
    require(guard.holdsLookback("rep-lookback") && guard.lookbackPersisted("rep-lookback"),
            "the recorded setting is held and reported as persisted");
}

// ---------------------------------------------------------------------------
// This correction's focused checks: the meaningful acquisition identity, the
// authoritative real-world regression replay of session-1798733429863-0aw4tk,
// legitimate varied retrieval, and admission integrity under queue saturation.
// ---------------------------------------------------------------------------

Value replaySearchArguments(const std::string& path, const std::string& pattern,
                            std::int64_t contextLines, std::int64_t limit,
                            std::int64_t afterLine = 0)
{
    Value arguments = Value::object();
    arguments.setMember("path", Value::text(path));
    arguments.setMember("pattern", Value::text(pattern));
    arguments.setMember("context_lines", Value::integer(contextLines));
    arguments.setMember("limit", Value::integer(limit));

    if (afterLine > 0)
        arguments.setMember("after_line", Value::integer(afterLine));

    return arguments;
}

// The canonical identity excludes incidental retrieval and presentation
// parameters, preserves meaningful members, ignores key order and agrees
// between the protocol value and its committed text.
void checkMeaningfulIdentity()
{
    std::cout << "repetition-meaningful-identity\n";

    Value first = Value::object();
    first.setMember("path", Value::text("/home/stark/source/alice/engine/src/engine_settings.cpp"));
    first.setMember("pattern", Value::text("providerSelection"));
    first.setMember("context_lines", Value::integer(2));
    first.setMember("limit", Value::integer(2480));

    Value drifted = Value::object();
    drifted.setMember("limit", Value::integer(2496));
    drifted.setMember("after_line", Value::integer(668));
    drifted.setMember("context_lines", Value::integer(4));
    drifted.setMember("pattern", Value::text("providerSelection"));
    drifted.setMember("path", Value::text("/home/stark/source/alice/engine/src/engine_settings.cpp"));

    require(ToolRepetitionGuard::canonicalMeaningfulArguments(first) ==
            ToolRepetitionGuard::canonicalMeaningfulArguments(drifted),
            "drifting incidental retrieval and presentation parameters never create a false identity difference");

    require(ToolRepetitionGuard::canonicalMeaningfulArguments(first) ==
            ToolRepetitionGuard::canonicalMeaningfulArguments(first),
            "the identity is stable for the same arguments");

    Value differentPattern = Value::object();
    differentPattern.setMember("path", Value::text("/home/stark/source/alice/engine/src/engine_settings.cpp"));
    differentPattern.setMember("pattern", Value::text("providerSelection.defaultProvider"));
    differentPattern.setMember("context_lines", Value::integer(4));
    differentPattern.setMember("limit", Value::integer(1222));

    require(ToolRepetitionGuard::canonicalMeaningfulArguments(first) !=
            ToolRepetitionGuard::canonicalMeaningfulArguments(differentPattern),
            "a meaningfully different search is a different acquisition");

    require(ToolRepetitionGuard::canonicalMeaningfulArgumentsJson(first.serialize()) ==
            ToolRepetitionGuard::canonicalMeaningfulArguments(first),
            "the committed-text identity agrees with the protocol identity");

    require(ToolRepetitionGuard::canonicalMeaningfulArgumentsJson(drifted.serialize()) ==
            ToolRepetitionGuard::canonicalMeaningfulArguments(first),
            "a committed drifted-argument text carries the same meaningful identity");

    require(ToolRepetitionGuard::canonicalMeaningfulArgumentsJson("not json at all").empty(),
            "unparseable committed text stays absence and is never repaired");

    Value nestedFirst = Value::object();
    nestedFirst.setMember("pattern", Value::text("providerSelection"));
    Value nestedFilterA = Value::object();
    nestedFilterA.setMember("limit", Value::integer(3));
    nestedFilterA.setMember("name", Value::text("selection"));
    nestedFirst.setMember("filter", nestedFilterA);

    Value nestedSecond = Value::object();
    nestedSecond.setMember("pattern", Value::text("providerSelection"));
    Value nestedFilterB = Value::object();
    nestedFilterB.setMember("limit", Value::integer(9));
    nestedFilterB.setMember("name", Value::text("selection"));
    nestedSecond.setMember("filter", nestedFilterB);

    require(ToolRepetitionGuard::canonicalMeaningfulArguments(nestedFirst) ==
            ToolRepetitionGuard::canonicalMeaningfulArguments(nestedSecond),
            "incidental parameters are excluded at nested object levels too");

    Value nestedThird = Value::object();
    nestedThird.setMember("pattern", Value::text("providerSelection"));
    Value nestedFilterC = Value::object();
    nestedFilterC.setMember("limit", Value::integer(9));
    nestedFilterC.setMember("name", Value::text("budget"));
    nestedThird.setMember("filter", nestedFilterC);

    require(ToolRepetitionGuard::canonicalMeaningfulArguments(nestedFirst) !=
            ToolRepetitionGuard::canonicalMeaningfulArguments(nestedThird),
            "a meaningfully different nested member is still a different acquisition");
}

// The authoritative real-world regression case: session-1798733429863-0aw4tk.
//
// A compact deterministic replay of the observed alternating search sequence
// (committed records seq 3877 onward): file.search alternates between
// "providerSelection" (context_lines 2) and "providerSelection.defaultProvider"
// (context_lines 4) against engine_settings.cpp, with the limit monotonically
// drifting on every invocation, and each pattern always committing the same
// result. The original exact-identity semantics never intercept — every call
// carries a unique canonical identity. The corrected meaningful-identity guard
// intercepts the seventh invocation: six calls are permitted before
// intervention in the recorded failure sequence.
void checkAw4tkReplay()
{
    std::cout << "repetition-0aw4tk-replay\n";

    const std::string root = scratchRoot("0aw4tk-replay");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-0aw4tk"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-0aw4tk"))
        return;

    require(fixture.createSession("rep-0aw4tk"), "the session was created");

    const std::string path = root + "/engine_settings.cpp";

    const std::string providerSelectionResult =
        "engine_settings.cpp provider-selection loadFromConfiguration block; 14 matches";
    const std::string defaultProviderResult = "0 matches returned.";

    struct ReplayCall
    {
        std::string pattern;
        std::int64_t contextLines;
        std::int64_t limit;
        std::string result;
    };

    // The observed sequence, committed exactly as the authoritative records
    // carry it: alternating patterns, monotonically drifting limits.
    const std::vector<ReplayCall> sequence = {
        { "providerSelection", 2, 100, providerSelectionResult },
        { "providerSelection.defaultProvider", 4, 34, defaultProviderResult },
        { "providerSelection", 2, 104, providerSelectionResult },
        { "providerSelection.defaultProvider", 4, 36, defaultProviderResult },
        { "providerSelection", 2, 108, providerSelectionResult },
        { "providerSelection.defaultProvider", 4, 38, defaultProviderResult },
        { "providerSelection", 2, 112, providerSelectionResult },
        { "providerSelection.defaultProvider", 4, 40, defaultProviderResult },
    };

    int interceptedAt = 0;
    bool originalEverIntercepted = false;
    RepetitionDecision interceptedDecision;

    for (std::size_t index = 0; index < sequence.size(); ++index)
    {
        const ReplayCall& call = sequence[index];
        const std::string invocationId = "inv-" + std::to_string(index + 1);

        require(fixture.commitInvocation("rep-0aw4tk", invocationId,
                                         "call-" + std::to_string(index + 1), "file_search",
                                         "file.search",
                                         replaySearchArguments(path, call.pattern,
                                              call.contextLines, call.limit)),
                "replay invocation " + std::to_string(index + 1) + " was committed");

        const std::shared_ptr<RecentExecutionsOutcome> window =
            fixture.repetitionWindow("rep-0aw4tk");

        if (window == nullptr)
        {
            cleanup(root);
            return;
        }

        Value proposal = replaySearchArguments(path, call.pattern,
                                               call.contextLines, call.limit);

        // The original implementation: exact canonical argument identity,
        // which the monotonically drifting limit defeats on every call.
        std::int64_t exactMatches = 0;
        const std::string exactProposal = ToolRepetitionGuard::canonicalArguments(proposal);

        for (const session::RecentExecution& execution : window->executions)
            if (execution.operation == "file.search" &&
                ToolRepetitionGuard::canonicalArgumentsJson(execution.arguments) == exactProposal)
                ++exactMatches;

        if (exactMatches >= 3)
            originalEverIntercepted = true;

        // The corrected guard: meaningful acquisition identity plus committed
        // result equivalence.
        const RepetitionDecision decision = ToolRepetitionGuard::decide(
            "file.search", proposal, window->executions);

        if (decision.intercepted && interceptedAt == 0)
        {
            interceptedAt = static_cast<int>(index + 1);
            interceptedDecision = decision;
        }

        require(fixture.commitResult("rep-0aw4tk", invocationId, "succeeded",
                                    call.result, "{}"),
                "replay result " + std::to_string(index + 1) + " was committed");
    }

    require(!originalEverIntercepted,
            "the original exact-identity semantics never intercepted the recorded sequence");

    require(interceptedAt == 7,
            "the corrected guard intercepts the seventh invocation of the recorded sequence");

    require(interceptedDecision.repetitionCount == 3,
            "the interception reports the three most recent matching acquisitions");

    require(interceptedDecision.precedingInvocationIds.size() == 3 &&
            interceptedDecision.precedingInvocationIds[0] == "inv-1" &&
            interceptedDecision.precedingInvocationIds[1] == "inv-3" &&
            interceptedDecision.precedingInvocationIds[2] == "inv-5",
            "the intercepted references are the three preceding matching acquisitions, oldest first");

    require(!interceptedDecision.reason.empty(),
            "the interception reports its truthful reason");

    cleanup(root);
}

// Legitimate varied retrieval is never intercepted: pagination that acquires
// new pages, expanding retrieval that omits nothing previously seen, and
// searches after the underlying source changed each commit genuinely
// different results, and the equivalence check accounts for them. A repeated
// acquisition whose incidental parameters drifted but whose committed results
// are identical acquires no new information and is intercepted.
void checkLegitimatePaginationPermitted()
{
    std::cout << "repetition-legitimate-pagination-permitted\n";

    const std::string root = scratchRoot("legitimate-pagination");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-pagination"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-pagination"))
        return;

    const std::string path = root + "/source.cpp";

    auto commitSearch = [&fixture, &path](const std::string& sessionId,
                                          const std::string& invocationId,
                                          std::int64_t limit, std::int64_t afterLine,
                                          const std::string& result)
    {
        return fixture.commitInvocation(sessionId, invocationId,
                                         "call-" + invocationId, "file_search", "file.search",
                                         replaySearchArguments(path, "providerSelection",
                                              2, limit, afterLine)) &&
               fixture.commitResult(sessionId, invocationId, "succeeded", result, "{}");
    };

    auto propose = [&path](std::int64_t limit, std::int64_t afterLine)
    {
        return replaySearchArguments(path, "providerSelection", 2, limit, afterLine);
    };

    // Scenario 1 — legitimate pagination: successive pages acquire new
    // results; a new page and an expanded retrieval are never intercepted.
    require(fixture.createSession("rep-page-session"), "the pagination session was created");

    require(commitSearch("rep-page-session", "inv-p1", 2, 0, "matches: 1-2"),
            "the first page was committed");
    require(commitSearch("rep-page-session", "inv-p2", 2, 2, "matches: 3-4"),
            "the second page was committed");
    require(commitSearch("rep-page-session", "inv-p3", 4, 0, "matches: 1-4"),
            "the expanded retrieval was committed");

    const std::shared_ptr<RecentExecutionsOutcome> pages =
        fixture.repetitionWindow("rep-page-session");

    if (pages == nullptr)
    {
        cleanup(root);
        return;
    }

    require(!ToolRepetitionGuard::decide("file.search", propose(2, 4), pages->executions).intercepted,
            "pagination that acquires a previously unseen page is never intercepted");

    require(!ToolRepetitionGuard::decide("file.search", propose(8, 0), pages->executions).intercepted,
            "expanding retrieval is never intercepted");

    // Scenario 2 — equivalent results with different retrieval arguments:
    // three acquisitions whose incidental parameters drifted but whose
    // committed results are identical acquire no new information.
    require(fixture.createSession("rep-repeat-session"), "the repeated-page session was created");

    require(commitSearch("rep-repeat-session", "inv-r1", 2, 0, "matches: 1-2"),
            "the first acquisition was committed");
    require(commitSearch("rep-repeat-session", "inv-r2", 3, 0, "matches: 1-2"),
            "the drifted acquisition was committed with the identical result");
    require(commitSearch("rep-repeat-session", "inv-r3", 4, 0, "matches: 1-2"),
            "the third drifted acquisition was committed with the identical result");

    const std::shared_ptr<RecentExecutionsOutcome> repeats =
        fixture.repetitionWindow("rep-repeat-session");

    if (repeats == nullptr)
    {
        cleanup(root);
        return;
    }

    const RepetitionDecision repeated =
        ToolRepetitionGuard::decide("file.search", propose(5, 0), repeats->executions);

    require(repeated.intercepted,
            "a repeated acquisition with drifted incidental parameters and identical results is intercepted");
    require(repeated.repetitionCount == 3,
            "the interception reports the three matching acquisitions");

    // Scenario 3 — source modification between searches: the genuinely
    // changed result prevents interception even with three semantic matches.
    require(fixture.createSession("rep-modified-session"), "the modified-source session was created");

    require(commitSearch("rep-modified-session", "inv-m1", 2, 0, "old source content"),
            "the pre-modification acquisition was committed");
    require(commitSearch("rep-modified-session", "inv-m2", 4, 0, "new source content"),
            "the post-modification acquisition was committed");
    require(commitSearch("rep-modified-session", "inv-m3", 6, 0, "new source content"),
            "the follow-up acquisition was committed");

    const std::shared_ptr<RecentExecutionsOutcome> modified =
        fixture.repetitionWindow("rep-modified-session");

    if (modified == nullptr)
    {
        cleanup(root);
        return;
    }

    require(!ToolRepetitionGuard::decide("file.search", propose(8, 0), modified->executions).intercepted,
            "searches following a source modification are never intercepted");

    cleanup(root);
}

// The admission-integrity correction under queue saturation: the admission
// retrieval is retried with bounded pacing instead of being silently
// abandoned, and once its attempts are exhausted the invocation proceeds with
// the truthful result-metadata report that the admission boundary was not
// evaluated. Occupancy and refusal accounting remain observable under
// saturation. The probe's deferred settlement lands after the saturation
// clears, so its result commitment is observable.
void checkAdmissionDeferralUnderSaturation()
{
    std::cout << "repetition-admission-deferral-under-saturation\n";

    const std::string root = scratchRoot("admission-deferral");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-admission"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-admission"))
        return;

    require(fixture.createSession("rep-admission-session"), "the session was created");

    StateMachineList machines;
    ThreadedRegistry workers;
    CapabilityRegistry capabilities;

    CapabilityDeclaration declaration;
    declaration.namespaceName = "admit";
    declaration.description = "Fixture probe capability with a controlled deferred settlement.";
    declaration.origin = "fixture-participant";

    OperationDeclaration probe;
    probe.name = "probe";
    probe.description = "Probe the capability.";
    probe.resultType = "text";

    ParameterDeclaration text;
    text.name = "text";
    text.type = "string";
    text.description = "The probe text.";
    text.required = true;
    probe.parameters.push_back(text);

    declaration.operations.push_back(probe);

    ProtocolError registrationError;

    require(capabilities.registerRemote("fixture-participant",
                                        std::vector<CapabilityDeclaration>{ declaration },
                                        std::string(), registrationError),
            "the probe capability was registered");

    std::mutex pendingMutex;
    std::vector<std::pair<protocol::InvocationEmitter*, std::string>> pendingSettlements;
    std::size_t probeInvocations = 0;

    capabilities.setRemoteRouter([&](const InvocationRequest& request, InvocationOutcome& output,
                                    ProtocolError& error)
    {
        ++probeInvocations;

        if (request.emitter == nullptr || request.correlationId.empty())
        {
            error.failure = ProtocolFailure::Internal;
            error.message = "the probe invocation carries no emitter";
            error.executed = false;
            return false;
        }

        if (!request.emitter->defer(request.correlationId, InvocationCancellation()))
        {
            error.failure = ProtocolFailure::Internal;
            error.message = "the correlation identity could not be claimed";
            error.executed = false;
            return false;
        }

        std::lock_guard<std::mutex> lock(pendingMutex);
        pendingSettlements.emplace_back(request.emitter, request.correlationId);

        output.deferred = true;
        return true;
    });

    // The probe invocation is committed before saturation: its commitment is
    // ordinary authoritative work, not part of the saturation.
    ToolRepetitionGuard guard(nullptr);

    Value arguments = Value::object();
    arguments.setMember("text", Value::text("probe"));

    require(fixture.commitInvocation("rep-admission-session", "inv-probe", "call-probe",
                                     "probe", "admit.probe", arguments),
            "the probe invocation was committed");

    // Saturate the scope: one blocking operation occupies the worker and the
    // queue is filled to its bound.
    std::uint64_t blocking = 0;
    SubmissionFailure failure;

    require(fixture.scope->submit(
        [](Connection&, OperationResult& result)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            result.succeeded = true;
        },
        blocking, failure),
        "the blocking operation was submitted");

    for (std::size_t attempt = 0; attempt < 1000 && !fixture.scope->isActive(); ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    require(fixture.scope->isActive(), "the blocking operation is executing on the scope worker");

    for (std::size_t index = 0; index < 64; ++index)
    {
        std::uint64_t handle = 0;
        require(fixture.scope->submit([](Connection&, OperationResult&) { }, handle, failure),
                "filler submission " + std::to_string(index) + " was accepted");
    }

    require(fixture.scope->pendingCount() == 64,
            "the queue occupancy is observable at its bound under saturation");
    require(fixture.scope->submissionRejectionCount() == 0,
            "no submission was refused before saturation");


    auto worker = std::make_shared<ToolWorker>(
        "rep-admission-session", "inv-probe", "admit.probe", "probe", "call-probe",
        arguments, &capabilities, fixture.store, &guard);

    workers.registerThread("tool-worker-admission", worker);

    // The admission retrieval is refused while the scope is saturated: the
    // bounded, paced deferral stands and the invocation must not hang. Once
    // the saturation clears, the probe settles so its result commitment is
    // observable.
    const auto settleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);

    bool finished = false;

    while (std::chrono::steady_clock::now() < settleDeadline)
    {
        machines.processOnce();

        if (fixture.scope->pendingCount() == 0 && !fixture.scope->isActive())
        {
            std::lock_guard<std::mutex> lock(pendingMutex);

            if (!pendingSettlements.empty())
            {
                const auto entry = pendingSettlements.front();
                pendingSettlements.erase(pendingSettlements.begin());

                InvocationOutcome settledOutcome;
                settledOutcome.succeeded = true;
                settledOutcome.result = Value::text("probed");
                settledOutcome.executionOrigin = "fixture-participant";

                entry.first->settle(entry.second, settledOutcome);
            }
        }

        if (static_cast<StateValue>(worker->currentState()) == system::FINISHED)
        {
            finished = true;
            break;
        }

        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    require(finished, "the invocation settled; the bounded deferral did not hang");
    require(worker->resultStatus() == "succeeded", "the probe executed and succeeded after the deferral");
    require(probeInvocations == 1, "exactly one probe invocation was executed");
    require(fixture.scope->submissionRejectionCount() >= 5,
            "the refused admission submissions are accounted under saturation");

    // The truthful admission-integrity report stands in the committed result.
    const std::string owner = "test-history-" + std::to_string(++fixture.observationCounter);
    auto history = fixture.store->fetchHistory("rep-admission-session", 0, recordToolResult, 16, owner);

    require(history.submitted() && fixture.waitCompleted(owner, history.handle, 10000) &&
            history.outcome != nullptr,
            "the probe result history was observed");

    bool markerFound = false;

    if (history.outcome != nullptr)
        for (const SessionRecord& record : history.outcome->records)
            if (record.parentId == "inv-probe" &&
                record.payload.find("\"repetitionAdmission\":\"unobserved\"") != std::string::npos)
                markerFound = true;

    require(markerFound,
            "the result metadata truthfully reports that the admission boundary was not evaluated");

    workers.requestShutdown();
    workers.joinAndRetire();

    cleanup(root);
}

// The bounded, paced deferral recovers: once the saturation clears, the
// admission retrieval succeeds within its attempts and the guard evaluates
// normally — a repeated acquisition is intercepted even though its admission
// was deferred, and no unobserved-admission marker stands.
void checkAdmissionDeferralRecovers()
{
    std::cout << "repetition-admission-deferral-recovers\n";

    const std::string root = scratchRoot("admission-recovery");
    cleanup(root);

    StoreFixture fixture;
    require(fixture.assemble(root, "rep-admission-recovery"), "the isolated store was assembled");

    if (!fixture.assemble(root, "rep-admission-recovery"))
        return;

    require(fixture.createSession("rep-admission-recovery-session"),
            "the session was created");

    StateMachineList machines;
    ThreadedRegistry workers;
    CapabilityRegistry capabilities;

    CapabilityDeclaration declaration;
    declaration.namespaceName = "admit";
    declaration.description = "Fixture probe capability.";
    declaration.origin = "fixture-participant";

    OperationDeclaration probe;
    probe.name = "probe";
    probe.description = "Probe the capability.";
    probe.resultType = "text";

    ParameterDeclaration text;
    text.name = "text";
    text.type = "string";
    text.description = "The probe text.";
    text.required = true;
    probe.parameters.push_back(text);

    declaration.operations.push_back(probe);

    ProtocolError registrationError;

    require(capabilities.registerRemote("fixture-participant",
                                        std::vector<CapabilityDeclaration>{ declaration },
                                        std::string(), registrationError),
            "the probe capability was registered");

    std::size_t probeInvocations = 0;

    capabilities.setRemoteRouter([&](const InvocationRequest& request, InvocationOutcome& output,
                                    ProtocolError& error)
    {
        ++probeInvocations;

        if (request.emitter == nullptr || request.correlationId.empty())
        {
            error.failure = ProtocolFailure::Internal;
            error.message = "the probe invocation carries no emitter";
            error.executed = false;
            return false;
        }

        if (!request.emitter->defer(request.correlationId, InvocationCancellation()))
        {
            error.failure = ProtocolFailure::Internal;
            error.message = "the correlation identity could not be claimed";
            error.executed = false;
            return false;
        }

        InvocationOutcome settled;
        settled.succeeded = true;
        settled.result = Value::text("probed");
        settled.executionOrigin = "fixture-participant";

        output.deferred = true;

        request.emitter->settle(request.correlationId, settled);

        return true;
    });

    // Three equivalent preceding acquisitions, committed before saturation.
    Value arguments = Value::object();
    arguments.setMember("text", Value::text("hello"));

    for (int index = 1; index <= 3; ++index)
    {
        require(fixture.commitInvocation("rep-admission-recovery-session",
                                         "inv-pre-" + std::to_string(index),
                                         "call-pre-" + std::to_string(index),
                                         "probe", "admit.probe", arguments),
                "preceding invocation " + std::to_string(index) + " was committed");
        require(fixture.commitResult("rep-admission-recovery-session",
                                    "inv-pre-" + std::to_string(index), "succeeded",
                                    "equivalent probe result", "{}"),
                "preceding result " + std::to_string(index) + " was committed");
    }
    // The repeated invocation is committed before saturation: its commitment
    // is ordinary authoritative work, not part of the saturation.
    require(fixture.commitInvocation("rep-admission-recovery-session", "inv-pre-4",
                                     "call-pre-4", "probe", "admit.probe", arguments),
            "the repeated invocation was committed");

    // Saturate the scope briefly: the admission retrieval is refused at first
    // and succeeds once the saturation clears.
    std::uint64_t blocking = 0;
    SubmissionFailure failure;

    require(fixture.scope->submit(
        [](Connection&, OperationResult& result)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            result.succeeded = true;
        },
        blocking, failure),
        "the blocking operation was submitted");

    for (std::size_t attempt = 0; attempt < 1000 && !fixture.scope->isActive(); ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    for (std::size_t index = 0; index < 64; ++index)
    {
        std::uint64_t handle = 0;
        require(fixture.scope->submit([](Connection&, OperationResult&) { }, handle, failure),
                "filler submission " + std::to_string(index) + " was accepted");
    }

    ToolRepetitionGuard guard(nullptr);


    auto worker = std::make_shared<ToolWorker>(
        "rep-admission-recovery-session", "inv-pre-4", "admit.probe", "probe",
        "call-pre-4", arguments, &capabilities, fixture.store, &guard);

    workers.registerThread("tool-worker-admission-recovery", worker);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    bool finished = false;

    while (std::chrono::steady_clock::now() < deadline)
    {
        machines.processOnce();

        if (static_cast<StateValue>(worker->currentState()) == system::FINISHED)
        {
            finished = true;
            break;
        }

        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    require(finished, "the deferred admission settled");
    require(worker->resultStatus() == "refused",
            "the repeated acquisition was intercepted after the deferred admission");
    require(worker->resultContent() == repetitionRefusalContent,
            "the truthful refusal content was returned");
    require(probeInvocations == 0, "the intercepted invocation was never executed");

    const std::string owner = "test-history-" + std::to_string(++fixture.observationCounter);
    auto history = fixture.store->fetchHistory("rep-admission-recovery-session", 0,
                                              recordToolResult, 16, owner);

    require(history.submitted() && fixture.waitCompleted(owner, history.handle, 10000) &&
            history.outcome != nullptr,
            "the refusal result history was observed");

    bool markerFound = false;
    bool interventionFound = false;

    if (history.outcome != nullptr)
        for (const SessionRecord& record : history.outcome->records)
            if (record.parentId == "inv-pre-4")
            {
                if (record.payload.find("\"repetitionAdmission\"") != std::string::npos)
                    markerFound = true;
                if (record.payload.find("tool-repetition-refused") != std::string::npos)
                    interventionFound = true;
            }

    require(!markerFound, "the admitted-after-deferral invocation carries no unobserved-admission marker");
    require(interventionFound, "the refusal carries its truthful intervention marker");

    workers.requestShutdown();
    workers.joinAndRetire();

    cleanup(root);
}

int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : std::string();

    if (check == "repetition-admission-query")
        checkAdmissionQuery();
    else if (check == "repetition-lookback-setting")
        checkLookbackSetting();
    else if (check == "repetition-interleaved-matches-triggered")
        checkInterleavedMatchesTriggered();
    else if (check == "repetition-alternating-matches-triggered")
        checkAlternatingMatchesTriggered();
    else if (check == "repetition-changed-result-prevents-interception")
        checkChangedResultPreventsInterception();
    else if (check == "repetition-expired-window")
        checkExpiredWindow();
    else if (check == "repetition-session-isolation")
        checkSessionIsolation();
    else if (check == "repetition-refused-result-is-not-an-execution")
        checkRefusedResultIsNotAnExecution();
    else if (check == "repetition-worker-native")
        checkWorkerNative();
    else if (check == "repetition-worker-remote")
        checkWorkerRemote();
    else if (check == "repetition-query-plan")
        checkQueryPlan();
    else if (check == "repetition-read-fragmentation-adjacent")
        checkReadFragmentationAdjacent();
    else if (check == "repetition-read-fragmentation-overlapping")
        checkReadFragmentationOverlapping();
    else if (check == "repetition-read-fragmentation-bash-source")
        checkReadFragmentationBashSource();
    else if (check == "repetition-read-fragmentation-separated")
        checkReadFragmentationSeparated();
    else if (check == "repetition-read-fragmentation-different-files")
        checkReadFragmentationDifferentFiles();
    else if (check == "repetition-read-fragmentation-disabled")
        checkReadFragmentationDisabled();
    else if (check == "repetition-read-fragmentation-thresholds")
        checkReadFragmentationThresholds();
    else if (check == "repetition-read-fragmentation-ordinary-reads-unaffected")
        checkReadFragmentationOrdinaryReadsUnaffected();
    else if (check == "repetition-read-fragmentation-session-isolation")
        checkReadFragmentationSessionIsolation();
    else if (check == "repetition-meaningful-identity")
        checkMeaningfulIdentity();
    else if (check == "repetition-0aw4tk-replay")
        checkAw4tkReplay();
    else if (check == "repetition-legitimate-pagination-permitted")
        checkLegitimatePaginationPermitted();
    else if (check == "repetition-admission-deferral-under-saturation")
        checkAdmissionDeferralUnderSaturation();
    else if (check == "repetition-admission-deferral-recovers")
        checkAdmissionDeferralRecovers();
    else
    {
        std::cout << "unknown check: " << check << '\n';
        return 2;
    }

    if (failures > 0)
    {
        std::cout << failures << " checks failed\n";
        return 1;
    }

    std::cout << "all checks passed\n";
    return 0;
}