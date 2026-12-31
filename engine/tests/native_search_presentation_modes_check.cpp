// Focused native verification for the Assignment 8 native capabilities —
// the Mission 12 search presentation-mode checks.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{
// ---------------------------------------------------------------------------
// Mission 12: the three presentation modes of the one authoritative native
// search implementation. All three are served by the same search execution: no
// second search engine, no parallel filesystem traversal and no separate
// counting engine exist. The model-facing byte cost of each mode is measured.
// ---------------------------------------------------------------------------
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

} // namespace nativeCapabilityChecks
