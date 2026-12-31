// Focused native verification for the Assignment 8 native capabilities —
// the character-boundary truncation check.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{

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

} // namespace nativeCapabilityChecks
