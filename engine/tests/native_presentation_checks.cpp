// Focused native verification for the Assignment 8 native capabilities —
// the universal presentation checks.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{

// The universal model-facing presentation of file.search: each file's path
// once, its matching lines grouped beneath it, the truthful summary and the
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

} // namespace nativeCapabilityChecks
