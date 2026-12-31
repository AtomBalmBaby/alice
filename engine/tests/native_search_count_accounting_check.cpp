// Focused native verification for the Assignment 8 native capabilities —
// the Mission 12 search count-accounting checks.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{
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

} // namespace nativeCapabilityChecks
