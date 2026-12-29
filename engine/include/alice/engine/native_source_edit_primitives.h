#ifndef ALICE_ENGINE_NATIVE_SOURCE_EDIT_PRIMITIVES_H
#define ALICE_ENGINE_NATIVE_SOURCE_EDIT_PRIMITIVES_H

//
// Shared source-edit primitives for the native capability translation units
// (Mission 11 source decomposition).
//
// The document split, the edit planner, the patch applier, the fingerprint
// verdict resolution and the atomic replacement are common to the file
// manipulation execution, the file-reading execution and the file-search
// execution. They live in one internal namespace so the extracted translation
// units share one authoritative implementation instead of duplicating it. The
// behaviour is exactly the previously established one: these primitives were
// extracted unchanged from the consolidated native capability implementation,
// preserving the edit semantics of Mission 8 — fingerprint verification before
// planning, per-operation validation with actionable recovery messages,
// rejection of overlapping or ambiguously targeted edits, deterministic
// bottom-to-top application against the original snapshot, no-mutation
// detection, and atomic replacement through a temporary file and rename.
// Whitespace, indentation, line endings, UTF-8 content and trailing-newline
// semantics are preserved exactly.
//

#include <cstddef>
#include <string>
#include <vector>
#include "alice/engine/native_capabilities.h"
#include "alice/engine/native_capability_primitives.h"
#include "alice/engine/protocol.h"

namespace alice::engine::capabilities::internal
{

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

// How many times needle appears in haystack, counted left to right; the first
// offset is reported when at least one occurrence exists.
std::size_t countOccurrences(const std::string& haystack, const std::string& needle,
                             std::size_t& firstOffset);

// The one-based line containing a zero-based offset in the original text.
long long lineOfOffset(const SourceDocument& document, std::size_t offset);

bool memberIsPresent(const protocol::Value& object, const std::string& name);

bool integerMember(const protocol::Value& object, const std::string& name, long long& output);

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

// The refusal of an unusable or missing expected_hash, exactly as before.
protocol::ProtocolError expectedHashRefusal(FingerprintVerdict verdict, const std::string& detail);

// The stale refusal retained when no committed-history match exists: it names
// the current fingerprint for recovery.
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

#endif // ALICE_ENGINE_NATIVE_SOURCE_EDIT_PRIMITIVES_H