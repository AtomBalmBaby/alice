/**
 * Focused native verification for universal capability composition (Mission 9).
 *
 * One executable, dispatched by check name so each verification area has its own
 * CTest entry and its own real exit code.
 *
 * Every check exercises the production interfaces: the universal capability
 * contract, the real composition capability and its independent execution state
 * machine, the real tool worker through the threaded registry, the real native
 * file-reading, file-manipulation and managed bash capabilities against real
 * temporary files, the real SessionStore committed WAS records, and the
 * model-facing adapter catalog. Every database lives in an isolated scratch
 * directory created by the test itself; nothing outside it is touched and no
 * production data, provider configuration or credential is involved.
 */

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

#include "alice/engine/capability_composition.h"
#include "alice/engine/database.h"
#include "alice/engine/json.h"
#include "alice/engine/model_tool_adapter.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/session.h"
#include "alice/engine/sqlite.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/threaded_registry.h"
#include "alice/engine/tool_workers.h"

using namespace alice::engine;
using namespace alice::engine::protocol;
using namespace alice::engine::capabilities;
using namespace alice::engine::database;
using namespace alice::engine::session;
using namespace alice::engine::sqlite;
using namespace alice::engine::workers;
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

bool progressUntil(StateMachineList& machines, const std::function<bool()>& condition,
                   std::size_t passLimit)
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
        (std::filesystem::temp_directory_path() / "alice-composition-XXXXXX").string();

    std::string buffer = pattern;
    char* created = ::mkdtemp(&buffer[0]);

    return created == nullptr ? std::string() : std::string(created);
}

void cleanup(const std::string& root)
{
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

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

// ---------------------------------------------------------------------------
// The isolated database scope and its published session store, built exactly
// as the production subsystem establishes it.
// ---------------------------------------------------------------------------

std::uint64_t submitCounter{ 0 };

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

// ---------------------------------------------------------------------------
// The production fixture: the real capabilities, the real registry, the real
// session store and the real threaded registry, all over the isolated root.
// ---------------------------------------------------------------------------

struct CompositionFixture
{
    std::string root;
    StateMachineList machines;
    CapabilityRegistry registry;
    ThreadedRegistry threadWorkers;
    std::shared_ptr<DatabaseScope> scope;
    std::shared_ptr<SessionStore> store;
    // The check's explicitly small read bound for the fixture's file-reading
    // capability. Zero leaves the compiled default.
    std::size_t fileReadMaximumBytes = 0;

    std::unique_ptr<NativeFileReadCapability> fileRead;
    std::unique_ptr<NativeFileManipulationCapability> fileManipulation;
    std::unique_ptr<NativeBashCapability> bash;
    std::unique_ptr<NativeCompositionCapability> composition;

    ~CompositionFixture()
    {
        threadWorkers.requestShutdown();
        threadWorkers.joinAndRetire();
    }

    bool establish(const std::string& sessionId, std::string& message)
    {
        root = isolatedRoot();

        if (root.empty())
        {
            message = "an isolated storage root could not be created";
            return false;
        }

        std::filesystem::create_directories(std::filesystem::path(root) / "out");
        std::filesystem::create_directories(std::filesystem::path(root) / "src");

        scope = makeScope(root, "composition-store", message);

        if (scope == nullptr)
            return false;

        store = std::make_shared<SessionStore>(scope, nullptr);

        // The session exists as the production subsystem establishes it.
        const std::string createOwner = "test-session-create-" + std::to_string(++submitCounter);

        const auto created = store->createSession(sessionId, std::string(),
                                                 "composition fixture", std::string(),
                                                 std::string(), createOwner);

        CreateSessionOutcome createOutcome;

        if (!awaitSubmitted(scope, createOwner, created, createOutcome, message))
            return false;

        return buildCapabilities(message);
    }

    // Build and register the real capabilities over this fixture's machines
    // and registry.
    bool buildCapabilities(std::string& message)
    {
        FileReadSettings readSettings;
        readSettings.baseDirectory = root;
        // The check's explicitly small read bound, when one is set: a source
        // beyond it reports truncation truthfully rather than being refused.
        if (fileReadMaximumBytes > 0)
            readSettings.maximumReadBytes = fileReadMaximumBytes;
        fileRead = std::make_unique<NativeFileReadCapability>(machines, readSettings);

        FileManipulationSettings manipulationSettings;
        manipulationSettings.baseDirectory = root;

        fileManipulation = std::make_unique<NativeFileManipulationCapability>(machines,
                                                                              manipulationSettings);

        bash = std::make_unique<NativeBashCapability>(machines, NativeBashSettings{});

        CompositionSettings compositionSettings;
        compositionSettings.registry = &registry;
        compositionSettings.sessionStoreResolver = [this](const std::string&) { return store; };

        composition = std::make_unique<NativeCompositionCapability>(machines, compositionSettings);

        ProtocolError registrationError;

        if (!registry.registerLocal("native-engine", fileRead->declaration(), fileRead.get(),
                                   registrationError) ||
            !registry.registerLocal("native-engine", fileManipulation->declaration(),
                                   fileManipulation.get(), registrationError) ||
            !registry.registerLocal("native-engine", bash->declaration(), bash.get(),
                                   registrationError) ||
            !registry.registerLocal("native-engine", composition->declaration(), composition.get(),
                                   registrationError))
        {
            message = "a capability could not be registered: " + registrationError.describe();
            return false;
        }

        return true;
    }

    // Adopt an already-established scope and store for restart reconciliation:
    // the capabilities and registry are fresh, but the committed evidence and
    // the session are the same durable ones.
    bool adopt(const std::string& adoptedRoot,
               const std::shared_ptr<DatabaseScope>& adoptedScope,
               const std::shared_ptr<SessionStore>& adoptedStore, std::string& message)
    {
        root = adoptedRoot;
        scope = adoptedScope;
        store = adoptedStore;

        return buildCapabilities(message);
    }

    std::string path(const std::string& relative) const
    {
        return (std::filesystem::path(root) / relative).string();
    }
};

// ---------------------------------------------------------------------------
// Argument construction helpers.
// ---------------------------------------------------------------------------

Value referenceValue(const std::string& ref, const std::string& member = std::string(),
                     long long startLine = -1, long long endLine = -1)
{
    Value value = Value::object();

    value.setMember("ref", Value::text(ref));

    if (!member.empty())
        value.setMember("member", Value::text(member));

    if (startLine >= 0)
        value.setMember("start_line", Value::integer(startLine));

    if (endLine >= 0)
        value.setMember("end_line", Value::integer(endLine));

    return value;
}

Value stepValue(const std::string& id, const std::string& operation, Value arguments)
{
    Value value = Value::object();

    if (!id.empty())
        value.setMember("id", Value::text(id));

    value.setMember("operation", Value::text(operation));
    value.setMember("arguments", std::move(arguments));

    return value;
}

Value composeArguments(std::vector<Value> steps)
{
    Value arguments = Value::object();

    arguments.setMember("steps", Value::array(std::move(steps)));

    return arguments;
}

Value stringArguments(std::initializer_list<std::pair<const std::string, Value>> members)
{
    Value arguments = Value::object();

    for (const auto& member : members)
        arguments.setMember(member.first, member.second);

    return arguments;
}

// ---------------------------------------------------------------------------
// Driving one composed invocation through the actual tool worker.
// ---------------------------------------------------------------------------

struct CompositionRun
{
    bool dispatched = false;
    bool settled = false;
    bool finished = false;
    std::string status;
    std::string content;
};

bool driveComposition(CompositionFixture& fixture, const std::string& sessionId,
                      const std::string& invocationRecordId, const Value& arguments,
                      CompositionRun& run, std::size_t passLimit = 40000)
{
    auto worker = std::make_shared<ToolWorker>(
        sessionId, invocationRecordId, composeExecuteOperation, "compose_execute",
        "call-" + invocationRecordId, arguments, &fixture.registry, fixture.store,
        nullptr, std::string());

    fixture.threadWorkers.registerThread("tool-worker-" + invocationRecordId, worker);

    run.dispatched = true;

    run.settled = progressUntil(fixture.machines, [worker] { return worker->settled(); },
                                passLimit);

    // The worker publishes its result and execution evidence through the
    // existing persistence path on its own thread.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(15000);

    while (!worker->isFinished() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    run.finished = worker->isFinished();
    run.status = worker->resultStatus();
    run.content = worker->resultContent();

    return run.settled && run.finished;
}

bool fetchCommittedResult(const CompositionFixture& fixture, const std::string& sessionId,
                          const std::string& invocationRecordId, ToolResultOutcome& outcome,
                          std::string& message)
{
    const std::string owner = "test-fetch-result-" + std::to_string(++submitCounter);

    const auto submitted = fixture.store->fetchToolResult(sessionId, invocationRecordId, owner);

    if (!awaitSubmitted(fixture.scope, owner, submitted, outcome, message))
        return false;

    return outcome.found;
}

bool fetchHistoryKind(const CompositionFixture& fixture, const std::string& sessionId,
                      const std::string& kind, std::vector<SessionRecord>& records,
                      std::string& message)
{
    const std::string owner = "test-fetch-history-" + std::to_string(++submitCounter);

    const auto submitted = fixture.store->fetchHistory(sessionId, 0, kind, 256, owner);

    HistoryOutcome outcome;

    if (!awaitSubmitted(fixture.scope, owner, submitted, outcome, message))
        return false;

    records = outcome.records;

    return true;
}
// Whether one committed evidence record with this exact identity exists.
bool hasEvidenceRecord(const CompositionFixture& fixture, const std::string& sessionId,
                       const std::string& recordId, std::string& message)
{
    std::vector<SessionRecord> records;

    if (!fetchHistoryKind(fixture, sessionId, recordEvidence, records, message))
        return false;

    for (const SessionRecord& record : records)
        if (record.id == recordId)
            return true;

    return false;
}

// Commit one composed tool invocation record exactly as a settled inference
// completion commits it, so the committed record shape matches production.
bool commitComposedInvocation(const CompositionFixture& fixture, const std::string& sessionId,
                              const std::string& invocationRecordId, const Value& arguments,
                              std::string& message)
{
    const std::string owner = "test-invocation-commit-" + std::to_string(++submitCounter);

    Value payload = Value::object();

    payload.setMember("callId", Value::text("call-" + invocationRecordId));
    payload.setMember("functionName", Value::text("compose_execute"));
    payload.setMember("operation", Value::text(composeExecuteOperation));
    payload.setMember("arguments", Value::text(arguments.serialize()));
    payload.setMember("complete", Value::boolean(true));

    const auto submitted = fixture.store->appendRecord(sessionId, invocationRecordId,
                                                       recordToolInvocation, "assistant",
                                                       std::string(), std::string(),
                                                       "compose_execute", payload.serialize(),
                                                       owner);

    AppendRecordOutcome outcome;

    return awaitSubmitted(fixture.scope, owner, submitted, outcome, message);
}

// ---------------------------------------------------------------------------
// Checks.
// ---------------------------------------------------------------------------

// 1. Read a source file, select a range and write the exact selected content
// to a new file in one composed invocation.
void checkCopyRangeToNewFile()
{
    std::cout << "compose-copy-range-to-new-file\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-copy", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    writeFileText(fixture.path("src/source.txt"), "alpha\nbravo\ncharlie\ndelta\n");

    Value arguments = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/source.txt") },
                                   { "start_line", Value::integer(2) },
                                   { "end_line", Value::integer(3) } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/copy.txt") },
                                   { "content", referenceValue("source", "content") } }))
    });

    CompositionRun run;

    require(driveComposition(fixture, "session-copy", "invocation-copy", arguments, run),
            "the composed invocation settled through the real tool worker");

    require(run.status == "succeeded", "the composed invocation succeeded: " + run.content);

    require(readFileText(fixture.path("out/copy.txt")) == "bravo\ncharlie\n",
            "the exact selected source range was written to the new file");

    ToolResultOutcome result;

    require(fetchCommittedResult(fixture, "session-copy", "invocation-copy", result, message),
            "the composed result was committed as WAS evidence");

    require(result.content.find("out/copy.txt") != std::string::npos,
            "the committed result reports the destination concisely");

    require(fixture.composition->invocationCount() == 1 &&
            fixture.composition->settledExecutionCount() == 1,
            "the composition capability accounted for one settled execution");

    cleanup(fixture.root);
}

// 2. Read a source range and insert it into an existing file at a specified
// location, with the fingerprint bound from the same composition.
void checkInsertRangeIntoExistingFile()
{
    std::cout << "compose-insert-range-into-existing-file\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-insert", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    writeFileText(fixture.path("src/app.txt"), "line1\nline2\nline3\nline4\n");

    Value arguments = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/app.txt") } })),
        stepValue("", "file.edit",
                  stringArguments({
                      { "path", Value::text("src/app.txt") },
                      { "expected_hash", referenceValue("source", "content_hash") },
                      { "edits", Value::array(std::vector<Value>{
                          stringArguments({
                              { "operation", Value::text("insert_after") },
                              { "line", Value::integer(2) },
                              { "content", referenceValue("source", "content", 3, 4) }
                          })
                      }) }
                  }))
    });

    CompositionRun run;

    require(driveComposition(fixture, "session-insert", "invocation-insert", arguments, run),
            "the composed invocation settled through the real tool worker");

    require(run.status == "succeeded", "the composed invocation succeeded: " + run.content);

    require(readFileText(fixture.path("src/app.txt")) ==
                "line1\nline2\nline3\nline4\nline3\nline4\n",
            "the source range was inserted into the existing file at the specified location");

    cleanup(fixture.root);
}

// 3. Execute a Bash command and transfer stdout directly into a file without
// model-mediated reproduction.
void checkBashStdoutToFile()
{
    std::cout << "compose-bash-stdout-to-file\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-bash", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    Value arguments = composeArguments({
        stepValue("cmd", "bash.run",
                  stringArguments({ { "command", Value::text("echo transferred") } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/from_bash.txt") },
                                   { "content", referenceValue("cmd", "output") } }))
    });

    CompositionRun run;

    require(driveComposition(fixture, "session-bash", "invocation-bash", arguments, run),
            "the composed invocation settled through the real tool worker");

    require(run.status == "succeeded", "the composed invocation succeeded: " + run.content);

    require(readFileText(fixture.path("out/from_bash.txt")) == "transferred\n",
            "the command's stdout was transferred directly into the file");

    cleanup(fixture.root);
}

// 4. Compose a capability that has no file-specific knowledge with another
// independently declared capability, through one universal mechanism.
void checkUnrelatedCapabilities()
{
    std::cout << "compose-unrelated-capabilities\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-unrelated", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    writeFileText(fixture.path("src/source.txt"), "alpha\nbravo\n");

    Value arguments = composeArguments({
        stepValue("stat", "file.stat",
                  stringArguments({ { "path", Value::text("src/source.txt") } })),
        stepValue("", "bash.run",
                  stringArguments({ { "command", Value::text("echo composed") } }))
    });

    CompositionRun run;

    require(driveComposition(fixture, "session-unrelated", "invocation-unrelated", arguments, run),
            "two independently declared capabilities composed in one invocation");

    require(run.status == "succeeded", "the composition succeeded: " + run.content);

    // No composed variants of individual tools are registered: the catalog
    // carries the ordinary capabilities and the single composed operation.
    const std::vector<CapabilityDeclaration> catalog = fixture.registry.catalogFor("session-unrelated");

    std::size_t composeOperations = 0;
    bool hasComposedVariants = false;

    for (const CapabilityDeclaration& declaration : catalog)
    {
        if (declaration.namespaceName == composeNamespace)
            composeOperations = declaration.operations.size();

        for (const OperationDeclaration& operation : declaration.operations)
            if (operation.name.find("composed") != std::string::npos)
                hasComposedVariants = true;
    }

    require(composeOperations == 1, "the composition namespace declares exactly one operation");
    require(!hasComposedVariants, "no composed variant of any individual tool is registered");

    // The composition mechanism holds no capability-specific knowledge: the
    // result reports both constituents with their own correlation identities.
    require(run.content.find("file.stat") != std::string::npos &&
            run.content.find("bash.run") != std::string::npos,
            "the concise result reports both constituents");

    cleanup(fixture.root);
}

// 5. Reject invalid ranges, incompatible types and unresolved references
// without executing the receiving capability.
void checkRejectInvalidReferences()
{
    std::cout << "compose-reject-invalid-range-type-reference\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-reject", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    writeFileText(fixture.path("src/source.txt"), "one\ntwo\n");

    // Invalid range: end before start.
    {
        Value arguments = composeArguments({
            stepValue("source", "file.read",
                      stringArguments({ { "path", Value::text("src/source.txt") } })),
            stepValue("", "file.write",
                      stringArguments({ { "path", Value::text("out/never.txt") },
                                       { "content", referenceValue("source", "content", 2, 1) } }))
        });

        CompositionRun run;

        driveComposition(fixture, "session-reject", "invocation-invalid-range", arguments, run);

        require(run.status == "failed", "an invalid inclusive range is refused");
        require(!std::filesystem::exists(fixture.path("out/never.txt")),
                "the receiving capability was not executed for an invalid range");
    }

    // Unresolved reference: names a step that does not exist.
    {
        Value arguments = composeArguments({
            stepValue("source", "file.read",
                      stringArguments({ { "path", Value::text("src/source.txt") } })),
            stepValue("", "file.write",
                      stringArguments({ { "path", Value::text("out/never.txt") },
                                       { "content", referenceValue("ghost", "content") } }))
        });

        CompositionRun run;

        driveComposition(fixture, "session-reject", "invocation-unresolved", arguments, run);

        require(run.status == "failed", "an unresolved reference is refused");
        require(!std::filesystem::exists(fixture.path("out/never.txt")),
                "the receiving capability was not executed for an unresolved reference");
    }

    // Reference to a later step: steps execute in declared order.
    {
        Value arguments = composeArguments({
            stepValue("", "file.write",
                      stringArguments({ { "path", Value::text("out/never.txt") },
                                       { "content", referenceValue("2", "content") } })),
            stepValue("", "file.read",
                      stringArguments({ { "path", Value::text("src/source.txt") } }))
        });

        CompositionRun run;

        driveComposition(fixture, "session-reject", "invocation-later", arguments, run);

        require(run.status == "failed", "a reference to a later step is refused");
        require(!std::filesystem::exists(fixture.path("out/never.txt")),
                "the receiving capability was not executed for a later-step reference");
    }

    // Missing result member.
    {
        Value arguments = composeArguments({
            stepValue("source", "file.read",
                      stringArguments({ { "path", Value::text("src/source.txt") } })),
            stepValue("", "file.write",
                      stringArguments({ { "path", Value::text("out/never.txt") },
                                       { "content", referenceValue("source", "nonexistent") } }))
        });

        CompositionRun run;

        driveComposition(fixture, "session-reject", "invocation-missing-member", arguments, run);

        require(run.status == "failed", "a missing result member is refused");
        require(!std::filesystem::exists(fixture.path("out/never.txt")),
                "the receiving capability was not executed for a missing member");
    }

    // Range beyond the available content.
    {
        Value arguments = composeArguments({
            stepValue("source", "file.read",
                      stringArguments({ { "path", Value::text("src/source.txt") } })),
            stepValue("", "file.write",
                      stringArguments({ { "path", Value::text("out/never.txt") },
                                       { "content", referenceValue("source", "content", 1, 100) } }))
        });

        CompositionRun run;

        driveComposition(fixture, "session-reject", "invocation-range-beyond", arguments, run);

        require(run.status == "failed", "a range beyond the available content is refused");
        require(!std::filesystem::exists(fixture.path("out/never.txt")),
                "the receiving capability was not executed for an unavailable range");
    }

    // Incompatible argument type: a whole-result reference bound to an integer
    // parameter.
    {
        Value arguments = composeArguments({
            stepValue("written", "file.write",
                      stringArguments({ { "path", Value::text("out/typed.txt") },
                                       { "content", Value::text("hello\n") } })),
            stepValue("", "file.list",
                      stringArguments({ { "path", Value::text("out") },
                                       { "limit", referenceValue("written") } }))
        });

        CompositionRun run;

        driveComposition(fixture, "session-reject", "invocation-incompatible", arguments, run);

        require(run.status == "failed", "an incompatible argument type is refused");
        require(run.content.find("limit") != std::string::npos,
                "the refusal names the incompatible parameter");
    }

    // Ambiguous binding: a reference object carrying an unrecognized member.
    {
        Value reference = referenceValue("source", "content");
        reference.setMember("extra", Value::text("ambiguous"));

        Value arguments = composeArguments({
            stepValue("source", "file.read",
                      stringArguments({ { "path", Value::text("src/source.txt") } })),
            stepValue("", "file.write",
                      stringArguments({ { "path", Value::text("out/never.txt") },
                                       { "content", std::move(reference) } }))
        });

        CompositionRun run;

        driveComposition(fixture, "session-reject", "invocation-ambiguous", arguments, run);

        require(run.status == "failed", "an ambiguous reference binding is refused");
        require(!std::filesystem::exists(fixture.path("out/never.txt")),
                "the receiving capability was not executed for an ambiguous binding");
    }

    cleanup(fixture.root);
}

// 6. Verify that upstream failure prevents downstream execution, with truthful
// per-step accounting.
void checkUpstreamFailureBlocksDownstream()
{
    std::cout << "compose-upstream-failure-blocks-downstream\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-upstream", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    Value arguments = composeArguments({
        stepValue("missing", "file.read",
                  stringArguments({ { "path", Value::text("no-such-file.txt") } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/never.txt") },
                                   { "content", Value::text("should not appear\n") } }))
    });

    CompositionRun run;

    require(driveComposition(fixture, "session-upstream", "invocation-upstream", arguments, run),
            "the composed invocation settled");

    require(run.status == "failed", "the upstream failure settled the composition as failed");
    require(!std::filesystem::exists(fixture.path("out/never.txt")),
            "the downstream operation was not executed");

    require(run.content.find("not-executed") != std::string::npos,
            "the accounting reports the downstream step as not-executed");

    // The upstream step's committed evidence reports its real failure.
    std::vector<SessionRecord> evidence;

    require(fetchHistoryKind(fixture, "session-upstream", recordEvidence, evidence, message),
            "the composition evidence was retrievable");

    bool upstreamFailureRecorded = false;

    for (const SessionRecord& record : evidence)
        if (record.content.find("file.read") != std::string::npos &&
            record.content.find("settled failed") != std::string::npos)
            upstreamFailureRecorded = true;

    require(upstreamFailureRecorded,
            "the upstream step's result evidence reports its truthful failure");

    cleanup(fixture.root);
}

// 7. Verify truthful cancellation and partial execution outcomes.
void checkCancellationPartialExecution()
{
    std::cout << "compose-cancellation-partial-execution\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-cancel", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    Value arguments = composeArguments({
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/first.txt") },
                                   { "content", Value::text("done\n") } })),
        stepValue("", "bash.run",
                  stringArguments({ { "command", Value::text("tail -f /dev/null") } }))
    });

    auto worker = std::make_shared<ToolWorker>(
        "session-cancel", "invocation-cancel", composeExecuteOperation, "compose_execute",
        "call-invocation-cancel", arguments, &fixture.registry, fixture.store, nullptr,
        std::string());

    fixture.threadWorkers.registerThread("tool-worker-invocation-cancel", worker);

    // Drive until the first step has settled and its result evidence is
    // committed: the upstream operation stands as executed before the
    // cancellation is requested.
    const std::string stepOneResultId = "tool-worker-invocation-cancel-result-1";

    const bool stepOneSettled = progressUntil(fixture.machines, [&fixture, &stepOneResultId] {
        std::string ignored;

        return hasEvidenceRecord(fixture, "session-cancel", stepOneResultId, ignored);
    }, 40000);

    require(stepOneSettled, "the first step settled and its evidence was committed");

    // Cancellation is requested through the production path; it does not assert
    // the outcome. It reaches the composition's own execution and its running
    // constituent, and the settlement reports what actually happened.
    worker->requestCancellation();

    const bool settled = progressUntil(fixture.machines, [worker] { return worker->settled(); },
                                       40000);

    require(settled, "the composition settled after cancellation");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(15000);

    while (!worker->isFinished() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    require(worker->resultStatus() == "failed",
            "the cancelled composition settled as a truthful failure");

    require(readFileText(fixture.path("out/first.txt")) == "done\n",
            "the already-executed upstream step stands as executed");

    require(worker->resultContent().find("Step accounting") != std::string::npos &&
            worker->resultContent().find("succeeded") != std::string::npos,
            "the failure reports that the upstream step succeeded and executed");

    cleanup(fixture.root);
}

// 8. Verify independent concurrent compositions in different sessions.
void checkConcurrentSessions()
{
    std::cout << "compose-concurrent-sessions\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-concurrent-a", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }
    // The second session exists as the production subsystem establishes it:
    // records reference sessions through the established foreign key, so it
    // is created before any of its records are committed.
    const std::string createOwnerB = "test-session-create-b-" + std::to_string(++submitCounter);

    const auto createdB = fixture.store->createSession("session-concurrent-b", std::string(),
                                                       "composition fixture", std::string(),
                                                       std::string(), createOwnerB);

    CreateSessionOutcome createOutcomeB;

    require(awaitSubmitted(fixture.scope, createOwnerB, createdB, createOutcomeB, message),
            "the second session was created");

    writeFileText(fixture.path("src/a.txt"), "alpha\nbravo\n");
    writeFileText(fixture.path("src/b.txt"), "charlie\ndelta\n");

    // The second session uses the same established store: sessions are
    // independent durable identities over the one published store.
    Value argumentsA = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/a.txt") } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/a_copy.txt") },
                                   { "content", referenceValue("source", "content") } }))
    });

    Value argumentsB = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/b.txt") } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/b_copy.txt") },
                                   { "content", referenceValue("source", "content") } }))
    });

    auto workerA = std::make_shared<ToolWorker>(
        "session-concurrent-a", "invocation-a", composeExecuteOperation, "compose_execute",
        "call-a", argumentsA, &fixture.registry, fixture.store, nullptr, std::string());

    auto workerB = std::make_shared<ToolWorker>(
        "session-concurrent-b", "invocation-b", composeExecuteOperation, "compose_execute",
        "call-b", argumentsB, &fixture.registry, fixture.store, nullptr, std::string());

    fixture.threadWorkers.registerThread("tool-worker-invocation-a", workerA);
    fixture.threadWorkers.registerThread("tool-worker-invocation-b", workerB);

    const bool bothSettled = progressUntil(fixture.machines,
                                           [workerA, workerB] {
                                               return workerA->settled() && workerB->settled();
                                           },
                                           40000);

    require(bothSettled, "both concurrent compositions settled independently");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(15000);

    while ((!workerA->isFinished() || !workerB->isFinished()) &&
           std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    require(readFileText(fixture.path("out/a_copy.txt")) == "alpha\nbravo\n" &&
            readFileText(fixture.path("out/b_copy.txt")) == "charlie\ndelta\n",
            "each session's composition transferred its own content");

    require(fixture.composition->settledExecutionCount() == 2,
            "both compositions are accounted independently");

    cleanup(fixture.root);
}

// 9. Verify that intermediate payloads do not enter the provider-facing
// context unnecessarily.
void checkIntermediatePayloadsNotModelFacing()
{
    std::cout << "compose-intermediate-payloads-not-model-facing\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-payload", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    writeFileText(fixture.path("src/source.txt"), "alpha\nbravo\ncharlie\n");

    Value arguments = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/source.txt") },
                                   { "start_line", Value::integer(2) },
                                   { "end_line", Value::integer(2) } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/payload.txt") },
                                   { "content", referenceValue("source", "content") } }))
    });

    require(commitComposedInvocation(fixture, "session-payload", "invocation-payload", arguments,
                                     message),
            "the composed tool invocation record was committed as production commits it");

    CompositionRun run;

    require(driveComposition(fixture, "session-payload", "invocation-payload", arguments, run),
            "the composed invocation settled");

    require(run.status == "succeeded", "the composed invocation succeeded");

    // The committed tool result — what the context builder delivers as the
    // provider-facing tool message — carries concise outcomes only.
    require(run.content.find("bravo") == std::string::npos,
            "the committed composed result does not serialize the intermediate payload");

    require(run.content.find("out/payload.txt") != std::string::npos,
            "the committed composed result reports the destination concisely");

    // Constituent evidence is durable evidence, not dispatchable invocations:
    // exactly one tool_invocation record exists (the composed one), and the
    // constituent records are evidence kind.
    std::vector<SessionRecord> invocations;
    std::vector<SessionRecord> results;
    std::vector<SessionRecord> evidence;

    require(fetchHistoryKind(fixture, "session-payload", recordToolInvocation, invocations, message) &&
            fetchHistoryKind(fixture, "session-payload", recordToolResult, results, message) &&
            fetchHistoryKind(fixture, "session-payload", recordEvidence, evidence, message),
            "the committed record kinds were retrievable");

    require(invocations.size() == 1,
            "exactly one tool invocation record exists: the composed invocation");
    require(results.size() == 1,
            "exactly one tool result record exists: the composed result");
    require(evidence.size() == 4,
            "each constituent committed its invocation and result evidence (4 records)");

    cleanup(fixture.root);
}

// 10. Verify exact source content preservation: whitespace, indentation,
// line endings and the final-newline state.
void checkExactContentPreservation()
{
    std::cout << "compose-exact-content-preservation\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-fidelity", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    // Whitespace, indentation, a CRLF line, Unicode and no final newline.
    const std::string source = "  indented\tvalue\nfirst\r\nünïcödé, no final newline";

    writeFileText(fixture.path("src/exact.txt"), source);

    // Whole-file transfer preserves every byte exactly.
    Value wholeArguments = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/exact.txt") } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/exact_copy.txt") },
                                   { "content", referenceValue("source", "content") } }))
    });

    CompositionRun wholeRun;

    require(driveComposition(fixture, "session-fidelity", "invocation-exact", wholeArguments,
                             wholeRun),
            "the whole-file composition settled");

    require(readFileText(fixture.path("out/exact_copy.txt")) == source,
            "the whole-file transfer preserved whitespace, indentation, line endings and the "
            "missing final newline exactly");

    // A range transfer preserves its exact bytes including line terminators.
    Value rangeArguments = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/exact.txt") },
                                   { "start_line", Value::integer(1) },
                                   { "end_line", Value::integer(2) } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/exact_range.txt") },
                                   { "content", referenceValue("source", "content") } }))
    });

    CompositionRun rangeRun;

    require(driveComposition(fixture, "session-fidelity", "invocation-range", rangeArguments,
                             rangeRun),
            "the range composition settled");

    require(readFileText(fixture.path("out/exact_range.txt")) == "  indented\tvalue\nfirst\r\n",
            "the range transfer preserved its exact bytes including the CRLF terminator");

    // A trailing-newline source keeps its final newline state.
    writeFileText(fixture.path("src/terminated.txt"), "a\nb\n");

    Value terminatedArguments = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/terminated.txt") } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/terminated_copy.txt") },
                                   { "content", referenceValue("source", "content") } }))
    });

    CompositionRun terminatedRun;

    require(driveComposition(fixture, "session-fidelity", "invocation-terminated",
                             terminatedArguments, terminatedRun),
            "the terminated-source composition settled");

    require(readFileText(fixture.path("out/terminated_copy.txt")) == "a\nb\n",
            "the final-newline state was preserved exactly");

    cleanup(fixture.root);
}

// 11. Verify ordinary non-composed invocations remain functional.
void checkOrdinaryInvocationsUnchanged()
{
    std::cout << "compose-ordinary-invocations-unchanged\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-ordinary", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    writeFileText(fixture.path("src/ordinary.txt"), "first\nsecond\nthird\n");

    // An ordinary file.read still returns its line-numbered presentation with
    // the canonical path and fingerprint, plus the authoritative content member.
    CollectingEmitter emitter;

    InvocationRequest readRequest;

    readRequest.operation = "file.read";
    readRequest.arguments = stringArguments({ { "path", Value::text("src/ordinary.txt") } });
    readRequest.correlationId = "ordinary-read";
    readRequest.sessionId = "session-ordinary";
    readRequest.emitter = &emitter;

    InvocationOutcome readOutcome;
    ProtocolError readError;

    require(fixture.registry.invoke(readRequest, readOutcome, readError) && readOutcome.deferred,
            "the ordinary file.read invocation was admitted");

    require(progressUntil(fixture.machines, [&emitter] { return !emitter.settled().empty(); },
                          20000),
            "the ordinary file.read settled");

    const InvocationOutcome& settled = emitter.settled().front().outcome;

    require(settled.succeeded && settled.resultType == "file_read",
            "the ordinary file.read succeeded unchanged");

    std::string text;
    std::string content;

    require(settled.result.member("text") != nullptr && settled.result.member("text")->asString(text) &&
            text.find("1: first") != std::string::npos,
            "the line-numbered presentation remains as it was");

    require(settled.result.member("content") != nullptr &&
            settled.result.member("content")->asString(content) &&
            content == "first\nsecond\nthird\n",
            "the authoritative content member carries the exact source bytes");

    // An ordinary file.write still works exactly as before.
    InvocationRequest writeRequest;

    writeRequest.operation = "file.write";
    writeRequest.arguments = stringArguments({
        { "path", Value::text("out/ordinary.txt") },
        { "content", Value::text("written ordinarily\n") }
    });
    writeRequest.correlationId = "ordinary-write";
    writeRequest.sessionId = "session-ordinary";
    writeRequest.emitter = &emitter;

    InvocationOutcome writeOutcome;
    ProtocolError writeError;

    require(fixture.registry.invoke(writeRequest, writeOutcome, writeError) && writeOutcome.deferred,
            "the ordinary file.write invocation was admitted");

    require(progressUntil(fixture.machines, [&emitter] {
                for (const SettledRecord& record : emitter.settled())
                    if (record.correlationId == "ordinary-write")
                        return true;

                return false;
            }, 20000),
            "the ordinary file.write settled");

    require(readFileText(fixture.path("out/ordinary.txt")) == "written ordinarily\n",
            "the ordinary file.write worked unchanged");

    // Composition did not bypass the fingerprint protections: a guarded
    // replacement against a stale fingerprint is still refused.
    InvocationRequest guardedRequest;

    guardedRequest.operation = "file.write";
    guardedRequest.arguments = stringArguments({
        { "path", Value::text("out/ordinary.txt") },
        { "content", Value::text("replacement\n") },
        { "expected_hash", Value::text("sha256:0000000000000000000000000000000000000000000000000000000000000000") }
    });
    guardedRequest.correlationId = "ordinary-guarded";
    guardedRequest.sessionId = "session-ordinary";
    guardedRequest.emitter = &emitter;

    InvocationOutcome guardedOutcome;
    ProtocolError guardedError;

    require(fixture.registry.invoke(guardedRequest, guardedOutcome, guardedError) &&
            guardedOutcome.deferred,
            "the guarded replacement was admitted");

    require(progressUntil(fixture.machines, [&emitter] {
                for (const SettledRecord& record : emitter.settled())
                    if (record.correlationId == "ordinary-guarded")
                        return true;

                return false;
            }, 20000),
            "the guarded replacement settled");

    const bool refused = emitter.settled().back().outcome.error.failure == ProtocolFailure::InvalidArgument ||
                         emitter.settled().back().outcome.error.failure == ProtocolFailure::NotFound;

    require(refused && readFileText(fixture.path("out/ordinary.txt")) == "written ordinarily\n",
            "the fingerprint protection was not bypassed");

    cleanup(fixture.root);
}

// 12. Verify restart reconciliation does not duplicate execution.
void checkRestartReconciliation()
{
    std::cout << "compose-restart-reconciliation\n";

    std::string message;

    std::string firstRoot;
    std::shared_ptr<DatabaseScope> firstScope;
    std::shared_ptr<SessionStore> firstStore;

    Value arguments = composeArguments({
        stepValue("", "file.append",
                  stringArguments({ { "path", Value::text("out/log.txt") },
                                   { "content", Value::text("first\n") } })),
        stepValue("", "file.read",
                  stringArguments({ { "path", Value::text("out/log.txt") } }))
    });

    {
        // The first run over an isolated fixture: the composition settles
        // through its own execution, but the engine is gone before the
        // publication boundary — the composed tool result is never committed.
        CompositionFixture first;

        if (!first.establish("session-restart", message))
        {
            require(false, "the first fixture was established: " + message);
            return;
        }
        // The append target exists: append appends to an existing document.
        writeFileText(first.path("out/log.txt"), "");

        CollectingEmitter firstEmitter;

        InvocationRequest firstRequest;

        firstRequest.operation = composeExecuteOperation;
        firstRequest.arguments = arguments;
        firstRequest.correlationId = "tool-worker-invocation-restart";
        firstRequest.sessionId = "session-restart";
        firstRequest.emitter = &firstEmitter;

        InvocationOutcome firstOutcome;
        ProtocolError firstError;

        require(first.registry.invoke(firstRequest, firstOutcome, firstError) && firstOutcome.deferred,
                "the first composition run was admitted");

        const bool firstSettled = progressUntil(first.machines,
                                               [&firstEmitter] { return !firstEmitter.settled().empty(); },
                                               40000);

        require(firstSettled, "the first run's composition settled");
        require(!firstEmitter.settled().empty() && firstEmitter.settled().front().outcome.succeeded,
                "the first run's composition succeeded");

        require(readFileText(first.path("out/log.txt")) == "first\n",
                "the append step executed exactly once in the first run");

        firstRoot = first.root;
        firstScope = first.scope;
        firstStore = first.store;
    }

    // The first engine is gone: its instances are retired with the fixture,
    // and the composed tool result was never committed.

    // The second run: a fresh fixture over the same committed store and the
    // same invocation record identity. Restart re-dispatches the invocation;
    // the composition reconciles the committed evidence.
    CompositionFixture second;

    if (!second.adopt(firstRoot, firstScope, firstStore, message))
    {
        require(false, "the reconciling fixture was established: " + message);
        cleanup(firstRoot);
        return;
    }

    CollectingEmitter secondEmitter;

    InvocationRequest secondRequest;

    secondRequest.operation = composeExecuteOperation;
    secondRequest.arguments = arguments;
    secondRequest.correlationId = "tool-worker-invocation-restart";
    secondRequest.sessionId = "session-restart";
    secondRequest.emitter = &secondEmitter;

    InvocationOutcome secondOutcome;
    ProtocolError secondError;

    require(second.registry.invoke(secondRequest, secondOutcome, secondError) && secondOutcome.deferred,
            "the reconciling composition run was admitted");

    const bool secondSettled = progressUntil(second.machines,
                                            [&secondEmitter] { return !secondEmitter.settled().empty(); },
                                            40000);

    require(secondSettled, "the reconciling composition settled");

    const InvocationOutcome& settled = secondEmitter.settled().front().outcome;

    require(settled.succeeded, "restart reconciliation settled the composition as succeeded");

    // The append step is reused from its committed evidence and never
    // re-executed: its content stands exactly once.
    require(readFileText(second.path("out/log.txt")) == "first\n",
            "the settled append step was not re-executed during recovery");

    const Value* steps = settled.result.member("steps");

    require(steps != nullptr && steps->isArray() && steps->elements().size() == 2,
            "the reconciling result reports both steps");

    // A reused step is never reported as unexecuted: truthful accounting
    // across the restart boundary.
    bool allSucceeded = steps != nullptr;

    if (steps != nullptr)
    {
        for (const Value& entry : steps->elements())
        {
            std::string status;

            const Value* statusValue = entry.member("status");

            if (statusValue == nullptr || !statusValue->isString() ||
                !statusValue->asString(status) || status != "succeeded")
                allSucceeded = false;
        }
    }

    require(allSucceeded, "no settled step is reported as unexecuted during recovery");

    cleanup(firstRoot);
}

// 13. Registration, discovery and the model-facing contract.
void checkRegistrationAndCatalog()
{
    std::cout << "compose-registration-and-catalog\n";

    std::string message;
    CompositionFixture fixture;

    if (!fixture.establish("session-catalog", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    const std::vector<CapabilityDeclaration> catalog = fixture.registry.catalogFor("session-catalog");

    bool composeCarried = false;

    for (const CapabilityDeclaration& declaration : catalog)
        if (declaration.namespaceName == composeNamespace)
            composeCarried = true;

    require(composeCarried, "the composition namespace appears in the session's catalog");

    ModelToolAdapter adapter;

    std::vector<Value> tools;
    std::string encodeMessage;

    const std::size_t encoded = adapter.encodeCatalog(catalog, tools, encodeMessage,
                                                     universalCommonParameters());

    require(encoded > 0 && encodeMessage.empty(),
            "the catalog encodes into the model-facing representation");

    bool hasComposeFunction = false;

    for (const Value& tool : tools)
    {
        const Value* function = tool.member("function");

        if (function != nullptr && function->member("name") != nullptr &&
            function->member("name")->isString())
        {
            std::string name;

            function->member("name")->asString(name);

            if (name == "compose_execute")
                hasComposeFunction = true;
        }
    }

    require(hasComposeFunction, "the model-facing function name presents the dotted address");

    ResolvedOperation resolved;
    std::string resolveMessage;

    require(adapter.resolveOperation("compose_execute", resolved, resolveMessage) &&
            resolved.operation == composeExecuteOperation,
            "a model call resolves back to the exact canonical operation");

    // The model constructs the complete composition in one invocation; the
    // universal purpose parameter is metadata, not an operation argument.
    Value arguments = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/app.cpp") } }))
    });

    Value withPurpose = Value::object();

    withPurpose.setMember("steps", arguments.member("steps") != nullptr
                              ? *arguments.member("steps")
                              : Value::array(std::vector<Value>{}));
    withPurpose.setMember("purpose", Value::text("copy the source range"));

    const CanonicalToolCall call = adapter.translateCall(0, "call-1", "compose_execute",
                                                         withPurpose.serialize());

    require(call.complete && call.operationResolved,
            "the model call translates into a complete canonical invocation");
    require(call.purpose == "copy the source range",
            "the stated purpose is carried as invocation metadata");
    require(call.arguments.member("purpose") == nullptr &&
            call.arguments.member("steps") != nullptr,
            "the operation arguments carry the steps and no universal parameter");

    cleanup(fixture.root);
}

}

// 14. Composition refuses explicitly incomplete source content rather than
// silently consuming it as though it were complete.
void checkRejectsIncompleteSourceContent()
{
    std::cout << "compose-rejects-incomplete-source-content\n";

    std::string message;
    CompositionFixture fixture;

    // The fixture's explicitly small read bound: the source exceeds it, so its
    // read result truthfully reports truncation.
    fixture.fileReadMaximumBytes = 64;

    if (!fixture.establish("session-incomplete", message))
    {
        require(false, "the fixture was established: " + message);
        return;
    }

    std::string large;

    for (int index = 0; index < 20; ++index)
        large += "line " + std::to_string(index) + " of the source\n";

    writeFileText(fixture.path("src/large.txt"), large);

    Value arguments = composeArguments({
        stepValue("source", "file.read",
                  stringArguments({ { "path", Value::text("src/large.txt") } })),
        stepValue("", "file.write",
                  stringArguments({ { "path", Value::text("out/copied.txt") },
                                    { "content", referenceValue("source", "content") } }))
    });

    CompositionRun run;

    require(driveComposition(fixture, "session-incomplete", "invocation-incomplete", arguments, run),
            "the composed invocation settled through the real tool worker");

    require(run.status == "failed",
            "composition refuses an explicitly incomplete source instead of consuming it: "
            + run.content);

    require(run.content.find("incomplete") != std::string::npos,
            "the refusal states the source is explicitly incomplete");

    require(!std::filesystem::exists(fixture.path("out/copied.txt")),
            "the incomplete content was never written downstream");

    cleanup(fixture.root);
}

int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : std::string();

    if (check == "compose-copy-range-to-new-file")
        checkCopyRangeToNewFile();
    else if (check == "compose-insert-range-into-existing-file")
        checkInsertRangeIntoExistingFile();
    else if (check == "compose-bash-stdout-to-file")
        checkBashStdoutToFile();
    else if (check == "compose-unrelated-capabilities")
        checkUnrelatedCapabilities();
    else if (check == "compose-reject-invalid-range-type-reference")
        checkRejectInvalidReferences();
    else if (check == "compose-upstream-failure-blocks-downstream")
        checkUpstreamFailureBlocksDownstream();
    else if (check == "compose-cancellation-partial-execution")
        checkCancellationPartialExecution();
    else if (check == "compose-concurrent-sessions")
        checkConcurrentSessions();
    else if (check == "compose-intermediate-payloads-not-model-facing")
        checkIntermediatePayloadsNotModelFacing();
    else if (check == "compose-exact-content-preservation")
        checkExactContentPreservation();
    else if (check == "compose-ordinary-invocations-unchanged")
        checkOrdinaryInvocationsUnchanged();
    else if (check == "compose-restart-reconciliation")
        checkRestartReconciliation();
    else if (check == "compose-registration-and-catalog")
        checkRegistrationAndCatalog();
    else if (check == "compose-rejects-incomplete-source-content")
        checkRejectsIncompleteSourceContent();
    else
    {
        std::cerr << "unknown check: " << check << '\n';
        return 2;
    }

    std::cout << (failures == 0 ? "all checks passed" : "checks failed") << '\n';

    return failures == 0 ? 0 : 1;
}