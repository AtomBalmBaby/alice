#ifndef ALICE_ENGINE_NATIVE_CAPABILITY_SUPPORT_H
#define ALICE_ENGINE_NATIVE_CAPABILITY_SUPPORT_H

//
// Shared capability primitives (Mission 11 decomposition of native_capabilities.cpp).
//
// The genuinely shared declarations the native capability translation units use:
// the declaration-building helpers, the argument-reading helpers, the one refusal
// builder, the operating-system helpers, the whole-document content fingerprint
// machinery, the source-document split, the coordinated-edit planning and
// application, and the atomic whole-file write and bounded whole-file read.
// Nothing here is capability-specific: every extracted capability translation
// unit includes this header instead of duplicating these definitions.
//

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include "alice/engine/protocol_capabilities.h"
#include <vector>

#include "alice/engine/protocol.h"

namespace alice::engine::capabilities
{

inline protocol::ParameterDeclaration parameter(const std::string& name, const std::string& type,
                                                const std::string& description, bool required,
                                                bool hasDefault = false, protocol::Value defaultValue = protocol::Value())
{
    protocol::ParameterDeclaration declaration;

    declaration.name = name;
    declaration.type = type;
    declaration.description = description;
    declaration.required = required;
    declaration.hasDefault = hasDefault;

    if (hasDefault)
        declaration.defaultValue = std::move(defaultValue);

    return declaration;
}

inline protocol::OperationDeclaration operation(const std::string& name, const std::string& description,
                                                const std::string& resultType,
                                                std::vector<protocol::ParameterDeclaration> parameters,
                                                bool streamed)
{
    protocol::OperationDeclaration declaration;

    declaration.name = name;
    declaration.description = description;
    declaration.resultType = resultType;
    declaration.parameters = std::move(parameters);
    declaration.streamed = streamed;
    declaration.receiverDependent = false;

    return declaration;
}

inline protocol::ProtocolError failure(protocol::ProtocolFailure kind, const std::string& message,
                                       bool executed, bool retryable)
{
    protocol::ProtocolError error;

    error.failure = kind;
    error.message = message;
    error.executed = executed;
    error.retryable = retryable;

    return error;
}

inline std::int64_t integerArgument(const protocol::Value& arguments, const std::string& name, std::int64_t fallback)
{
    const protocol::Value* value = arguments.member(name);

    if (value == nullptr || value->isNull())
        return fallback;

    std::int64_t integer = 0;

    if (value->isInteger() && value->asInteger(integer))
        return integer;

    return fallback;
}

inline std::string stringArgument(const protocol::Value& arguments, const std::string& name, const std::string& fallback)
{
    const protocol::Value* value = arguments.member(name);

    if (value == nullptr || value->isNull())
        return fallback;

    std::string text;

    if (value->isString() && value->asString(text))
        return text;

    return fallback;
}

inline bool booleanArgument(const protocol::Value& arguments, const std::string& name, bool fallback)
{
    const protocol::Value* value = arguments.member(name);

    if (value == nullptr || value->isNull())
        return fallback;

    bool boolean = false;

    if (value->isBoolean() && value->asBoolean(boolean))
        return boolean;

    return fallback;
}

// One refusal. The outcome carries the structured failure and the caller's error reports the
// same failure, so a refusal is stated consistently at both surfaces rather than only at
// one of them.
inline protocol::InvocationOutcome refusal(protocol::ProtocolError& error, protocol::ProtocolFailure kind,
                                           const std::string& message, bool executed, bool retryable)
{
    error = failure(kind, message, executed, retryable);

    protocol::InvocationOutcome outcome;

    outcome.succeeded = false;
    outcome.error = error;

    return outcome;
}

inline void closeFile(std::FILE*& file)
{
    if (file == nullptr)
        return;

    std::fclose(file);
    file = nullptr;
}

inline std::string posixError(int code)
{
    return "operating-system error " + std::to_string(code);
}

// The requested bound, limited by the configured maximum rather than silently
// accommodated beyond it.
inline std::size_t boundedRequest(std::int64_t requested, std::size_t maximum)
{
    if (requested <= 0)
        return maximum;

    const std::size_t value = static_cast<std::size_t>(requested);

    return value < maximum ? value : maximum;
}

// The whole-document content fingerprint: "sha256:" followed by the lowercase
// hex SHA-256 digest of the document bytes, through the established libcrypto
// boundary. Deterministic across processes and restarts.
std::string contentFingerprint(const std::string& bytes);

// Whether a supplied fingerprint matches the document bytes. The problem — an
// unsupported algorithm or a malformed digest — is reported rather than
// accommodated.
bool verifyContentFingerprint(const std::string& bytes, const std::string& fingerprint,
                              std::string& message);

// The document split: a terminal newline is not an extra source line, every
// line keeps its own content exactly, and each line's offsets address the
// original text.
struct SourceDocument
{
    std::string text;
    std::vector<std::string> lines;
    std::vector<std::size_t> starts;
    std::vector<std::size_t> ends;
    bool terminated = false;
};

std::string documentEol(const std::string& text);

SourceDocument splitSourceDocument(const std::string& text);

// One planned edit. Every offset addresses the original snapshot.
struct SourceEditPatch
{
    std::size_t start = 0;
    std::size_t end = 0;
    std::string text;
    std::string operation;
    int editIndex = 0;
    long long startLine = 0;
    long long endLine = 0;
    long long line = 0;
};

// Plans every edit against the original snapshot. All edits are validated
// before any patch is produced; overlapping or ambiguously targeted edits are
// rejected; the successful result is normalised bottom-to-top, so a range that
// changes the line count cannot move a range above it and the caller need not
// supply ranges in any order.
std::vector<SourceEditPatch> planSourceEdits(const SourceDocument& document,
                                             const protocol::Value& edits,
                                             std::size_t maximumEdits,
                                             protocol::ProtocolError& error);

// Applies the patches, already normalised bottom-to-top, to the original text.
std::string applySourcePatches(const std::string& text, const std::vector<SourceEditPatch>& patches);

// How many times needle appears in haystack, counted left to right; the first
// offset is reported when at least one occurrence exists.
std::size_t countOccurrences(const std::string& haystack, const std::string& needle,
                             std::size_t& firstOffset);

// The one-based line containing a zero-based offset in the original text.
long long lineOfOffset(const SourceDocument& document, std::size_t offset);

bool memberIsPresent(const protocol::Value& object, const std::string& name);

bool integerMember(const protocol::Value& object, const std::string& name, long long& output);

// The expected_hash precondition (Mission 20): absent and unusable are each
// reported as they are; a stale fingerprint is distinguished from an unusable
// one so the committed-history EXISTS recovery can run for it. The stale
// report still names the current fingerprint for recovery.
enum class FingerprintVerdict
{
    // The supplied fingerprint matches the current document bytes.
    Match,

    // No fingerprint was supplied.
    Missing,

    // The fingerprint is unusable: an unsupported algorithm or malformed digest.
    Unusable,

    // The fingerprint is well formed but does not match the current document.
    Stale
};

FingerprintVerdict resolveExpectedFingerprint(const std::string& fingerprint, const std::string& text,
                                              std::string& detail);

protocol::ProtocolError expectedHashRefusal(FingerprintVerdict verdict, const std::string& detail);

protocol::ProtocolError staleFingerprintRefusal(const std::string& fingerprint, const std::string& text);

// The warning carried in the result when a stale fingerprint is recovered
// through the committed WAS records (Mission 20).
extern const char* staleFingerprintWarning;

// The atomic replacement: the complete content is written to a temporary file
// in the target's own directory, synchronised, and renamed over the target.
// A failure before the rename leaves the target untouched; the temporary file
// is removed. Nothing is partially modified.
bool writeAtomically(const std::string& path, const std::string& content, std::string& message);

// Reads the whole file within the configured read bound. A file beyond it, a
// nonexistent file and an unreadable file are each reported as they are.
protocol::ProtocolError readWholeSourceFile(const std::string& path, std::size_t maximumBytes,
                                            std::string& text);

}

#endif // ALICE_ENGINE_NATIVE_CAPABILITY_SUPPORT_H