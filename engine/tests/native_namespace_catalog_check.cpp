// Focused native verification for the Assignment 8 native capabilities —
// the file namespace catalog check.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{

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

} // namespace nativeCapabilityChecks
