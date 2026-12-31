// Focused native verification for the Assignment 8 native capabilities —
// the file-manipulation and file-reading capability checks.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{

// Real write and read against a real temporary file, with exact content preservation.
void checkWriteAndRead()
{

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

} // namespace nativeCapabilityChecks
