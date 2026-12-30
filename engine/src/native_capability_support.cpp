//
// Shared native capability support (Mission 11 decomposition of
// native_capabilities.cpp).
//
// Uses: the whole-document content fingerprint, the source-document split,
// the coordinated-edit planning and application, the atomic whole-file write
// and the bounded whole-file read. Every declaration here is declared through
// engine/include/alice/engine/native_capability_support.h; no duplicate
// definition exists in any capability file.
//

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include <filesystem>
#include <system_error>

#include <openssl/evp.h>
#include <unistd.h>

#include "alice/engine/native_capability_support.h"

namespace alice::engine::capabilities
{
std::string contentFingerprint(const std::string& bytes)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLength = 0;

    EVP_MD_CTX* context = EVP_MD_CTX_new();

    if (context == nullptr)
        return std::string();

    EVP_DigestInit_ex(context, EVP_sha256(), nullptr);
    EVP_DigestUpdate(context, bytes.data(), bytes.size());
    EVP_DigestFinal_ex(context, digest, &digestLength);
    EVP_MD_CTX_free(context);

    static const char* hexadecimalDigits = "0123456789abcdef";

    std::string hex;
    hex.reserve(digestLength * 2);

    for (unsigned int index = 0; index < digestLength; ++index)
    {
        hex.push_back(hexadecimalDigits[(digest[index] >> 4) & 0x0f]);
        hex.push_back(hexadecimalDigits[digest[index] & 0x0f]);
    }

    return "sha256:" + hex;
}

bool verifyContentFingerprint(const std::string& bytes, const std::string& fingerprint,
                              std::string& message)
{
    message.clear();

    std::string algorithm;
    std::string digest;

    const std::size_t separator = fingerprint.find(':');

    if (separator == std::string::npos)
    {
        // A bare digest: its length names the algorithm.
        if (fingerprint.size() == 64)
            algorithm = "sha256";
        else
        {
            message = "the fingerprint is not a content fingerprint this capability can check";
            return false;
        }

        digest = fingerprint;
    }
    else
    {
        algorithm = fingerprint.substr(0, separator);
        digest = fingerprint.substr(separator + 1);

        for (char& character : algorithm)
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }

    if (algorithm != "sha256")
    {
        message = "unsupported content fingerprint algorithm: " + algorithm +
                  "; this capability fingerprints documents with sha256";
        return false;
    }

    if (digest.size() != 64)
    {
        message = "invalid sha256 content fingerprint";
        return false;
    }

    for (char character : digest)
    {
        const bool hexadecimal = (character >= '0' && character <= '9') ||
                                 (character >= 'a' && character <= 'f') ||
                                 (character >= 'A' && character <= 'F');

        if (!hexadecimal)
        {
            message = "invalid sha256 content fingerprint";
            return false;
        }
    }

    std::string lowered = digest;

    for (char& character : lowered)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));

    return contentFingerprint(bytes) == "sha256:" + lowered;
}



// The document split: a terminal newline is not an extra source line, every
// line keeps its own content exactly, and each line's offsets address the
// original text.

std::string documentEol(const std::string& text)
{
    if (text.find("\r\n") != std::string::npos)
        return "\r\n";

    if (text.find('\r') != std::string::npos)
        return "\r";

    return "\n";
}

SourceDocument splitSourceDocument(const std::string& text)
{
    SourceDocument document;
    document.text = text;

    if (text.empty())
        return document;

    std::size_t position = 0;

    while (position < text.size())
    {
        const std::size_t newline = text.find('\n', position);
        const std::size_t carriage = text.find('\r', position);

        if (newline == std::string::npos && carriage == std::string::npos)
        {
            document.lines.push_back(text.substr(position));
            document.starts.push_back(position);
            document.ends.push_back(text.size());
            document.terminated = false;
            position = text.size();
            break;
        }

        const std::size_t terminator = (newline == std::string::npos) ? carriage
                                      : (carriage == std::string::npos) ? newline
                                      : std::min(newline, carriage);

        document.lines.push_back(text.substr(position, terminator - position));
        document.starts.push_back(position);

        const std::size_t terminatorLength =
            (text[terminator] == '\r' && terminator + 1 < text.size() &&
             text[terminator + 1] == '\n') ? 2 : 1;

        document.ends.push_back(terminator + terminatorLength);
        document.terminated = true;
        position = terminator + terminatorLength;
    }

    return document;
}

// One planned edit. Every offset addresses the original snapshot.

// How many times needle appears in haystack, counted left to right; the first
// offset is reported when at least one occurrence exists.
std::size_t countOccurrences(const std::string& haystack, const std::string& needle,
                             std::size_t& firstOffset)
{
    std::size_t count = 0;
    firstOffset = std::string::npos;

    if (needle.empty() || needle.size() > haystack.size())
        return 0;

    for (std::size_t from = 0; from <= haystack.size() - needle.size();)
    {
        const std::size_t offset = haystack.find(needle, from);

        if (offset == std::string::npos)
            break;

        if (count == 0)
            firstOffset = offset;

        ++count;
        from = offset + 1;
    }

    return count;
}

// The one-based line containing a zero-based offset in the original text.
long long lineOfOffset(const SourceDocument& document, std::size_t offset)
{
    long long line = 1;

    for (std::size_t index = 0; index < document.starts.size(); ++index)
    {
        if (document.starts[index] <= offset)
            line = static_cast<long long>(index) + 1;
        else
            break;
    }

    return line;
}

bool memberIsPresent(const protocol::Value& object, const std::string& name)
{
    const protocol::Value* member = object.member(name);
    return member != nullptr && !member->isNull();
}

bool integerMember(const protocol::Value& object, const std::string& name, long long& output)
{
    const protocol::Value* member = object.member(name);

    if (member == nullptr || member->isNull())
        return false;

    std::int64_t integer = 0;

    if (!member->isInteger() || !member->asInteger(integer))
        return false;

    if (integer < -9007199254740955LL || integer > 9007199254740955LL)
        return false;

    output = static_cast<long long>(integer);

    return true;
}

// Plans every edit against the original snapshot. All edits are validated
// before any patch is produced; overlapping or ambiguously targeted edits are
// rejected; the successful result is normalised bottom-to-top, so a range that
// changes the line count cannot move a range above it and the caller need not
// supply ranges in any order.
std::vector<SourceEditPatch> planSourceEdits(const SourceDocument& document,
                                             const protocol::Value& edits,
                                             std::size_t maximumEdits,
                                             protocol::ProtocolError& error)
{
    error = protocol::ProtocolError();

    std::vector<SourceEditPatch> patches;

    auto invalid = [&](const std::string& message)
    {
        error = failure(protocol::ProtocolFailure::InvalidArgument, message, false, true);
        return false;
    };

    if (!edits.isArray() || edits.size() == 0)
    {
        invalid("edits must be a nonempty JSON array of operation objects, not a string or another value.");
        return patches;
    }

    if (edits.size() > maximumEdits)
    {
        error = failure(protocol::ProtocolFailure::CapacityExhausted,
                        "the invocation supplies more edits than the configured bound of " +
                        std::to_string(maximumEdits), false, true);
        return patches;
    }

    const std::string eol = documentEol(document.text);
    const std::size_t totalLines = document.lines.size();

    for (std::size_t index = 0; index < edits.size(); ++index)
    {
        const std::string name = "Edit " + std::to_string(index + 1) + ": ";
        const protocol::Value* element = edits.element(index);

        if (element == nullptr || !element->isObject())
        {
            invalid(name + "each edit must be an operation object.");
            return patches;
        }

        const protocol::Value& edit = *element;

        const protocol::Value* operationValue = edit.member("operation");

        if (operationValue == nullptr || operationValue->isNull())
        {
            invalid(name + "Unknown line operation (no \"operation\" field). Set \"operation\" to one of"
                          " replace, delete, insert_before, insert_after, replace_text.");
            return patches;
        }

        std::string operation;

        if (!operationValue->isString() || !operationValue->asString(operation))
        {
            invalid(name + "operation must be a string; use \"operation\", not \"type\" or \"op\".");
            return patches;
        }

        const bool insertion = operation == "insert_before" || operation == "insert_after";
        const bool substring = operation == "replace_text";

        if (!insertion && !substring && operation != "replace" && operation != "delete")
        {
            invalid(name + "Unknown line operation (\"operation\": " + operation + "). Set \"operation\" to"
                          " one of replace, delete, insert_before, insert_after, replace_text.");
            return patches;
        }

        // The fields this operation accepts; nothing else is read, and no
        // operation falls back to another.
        std::vector<std::string> allowed = { "operation" };

        if (substring)
            allowed = { "operation", "line", "match_scope", "old_text", "content" };
        else if (insertion)
            allowed = { "operation", "line", "content" };
        else
            allowed = { "operation", "line", "start_line", "end_line" };

        if (operation != "delete")
            allowed.push_back("content");

        std::vector<std::string> unexpected;

        for (const std::string& key : edit.keys())
        {
            if (std::find(allowed.begin(), allowed.end(), key) == allowed.end())
                unexpected.push_back(key);
        }

        if (!unexpected.empty())
        {
            std::string joined;
            for (const std::string& key : unexpected)
                joined += (joined.empty() ? "" : ", ") + key;

            std::string allowedJoined;
            for (const std::string& key : allowed)
                allowedJoined += (allowedJoined.empty() ? "" : ", ") + key;

            invalid(name + "Unexpected field" + (unexpected.size() > 1 ? "s" : "") +
                      " for " + operation + " operation: " + joined +
                      ". Allowed fields: " + allowedJoined + ".");
            return patches;
        }

        if (substring)
        {
            const protocol::Value* contentValue = edit.member("content");

            if (contentValue == nullptr || contentValue->isNull() || !contentValue->isString())
            {
                invalid(name + "replace_text needs content as a string; an empty string removes old_text.");
                return patches;
            }

            std::string replacement;
            contentValue->asString(replacement);

            const protocol::Value* oldTextValue = edit.member("old_text");

            if (oldTextValue == nullptr || oldTextValue->isNull() || !oldTextValue->isString())
            {
                invalid(name + "replace_text needs a nonempty old_text.");
                return patches;
            }

            std::string oldText;
            oldTextValue->asString(oldText);

            if (oldText.empty())
            {
                invalid(name + "replace_text needs a nonempty old_text.");
                return patches;
            }

            if (oldText.find('\r') != std::string::npos || oldText.find('\n') != std::string::npos ||
                replacement.find('\r') != std::string::npos || replacement.find('\n') != std::string::npos)
            {
                invalid(name + "replace_text old_text and content cannot hold a carriage return or a"
                          " newline; the match must stay within one line.");
                return patches;
            }

            bool unique = false;

            if (memberIsPresent(edit, "match_scope"))
            {
                std::string scope;
                edit.member("match_scope")->asString(scope);

                if (scope != "unique")
                {
                    invalid(name + "match_scope must be \"unique\" or omitted.");
                    return patches;
                }

                unique = true;
            }

            if (unique && memberIsPresent(edit, "line"))
            {
                invalid(name + "conflicting replace_text targeting: use line for line-specific matching"
                          " or match_scope=\"unique\" for document-wide matching, never both.");
                return patches;
            }

            SourceEditPatch patch;
            patch.operation = "replace_text";
            patch.editIndex = static_cast<int>(index) + 1;
            patch.text = replacement;

            if (unique)
            {
                std::size_t firstOffset = 0;
                const std::size_t count = countOccurrences(document.text, oldText, firstOffset);

                if (count == 0)
                {
                    invalid(name + "replace_text found no exact, case-sensitive match for old_text in the"
                              " fingerprint-verified document snapshot. Nothing was changed.");
                    return patches;
                }

                if (count > 1)
                {
                    std::vector<long long> candidateLines;
                    bool omitted = false;

                    for (std::size_t from = 0; from <= document.text.size() - oldText.size();)
                    {
                        const std::size_t offset = document.text.find(oldText, from);

                        if (offset == std::string::npos)
                            break;

                        const long long candidate = lineOfOffset(document, offset);

                        if (candidateLines.size() < 20)
                        {
                            if (std::find(candidateLines.begin(), candidateLines.end(), candidate)
                                == candidateLines.end())
                                candidateLines.push_back(candidate);
                        }
                        else
                            omitted = true;

                        from = offset + 1;
                    }

                    std::string joined;
                    for (long long candidate : candidateLines)
                        joined += (joined.empty() ? "" : ", ") + std::to_string(candidate);

                    invalid(name + "replace_text found " + std::to_string(count) +
                              " matching occurrences on candidate line" +
                              (candidateLines.size() > 1 ? "s " : " ") + joined +
                              (omitted ? ", with additional candidate lines omitted" : "") +
                              ". Refine or use line-specific replace_text; nothing was changed.");
                    return patches;
                }

                patch.start = firstOffset;
                patch.end = firstOffset + oldText.size();
                patch.line = lineOfOffset(document, firstOffset);
                patches.push_back(patch);
                continue;
            }

            long long line = 0;

            if (!integerMember(edit, "line", line))
            {
                invalid(name + "replace_text line must be an integer.");
                return patches;
            }

            if (line < 1 || line > static_cast<long long>(totalLines))
            {
                invalid(name + "replace_text needs a line from 1 through " +
                          std::to_string(totalLines) + " in the snapshot expected_hash names.");
                return patches;
            }

            const std::size_t lineStart = document.starts[static_cast<std::size_t>(line) - 1];
            const std::size_t lineEnd = document.ends[static_cast<std::size_t>(line) - 1];
            const std::string lineContent = document.text.substr(lineStart, lineEnd - lineStart);

            std::size_t matchOffset = 0;
            const std::size_t hits = countOccurrences(lineContent, oldText, matchOffset);

            if (hits == 0)
            {
                std::vector<long long> elsewhere;

                for (std::size_t other = 0; other < document.lines.size(); ++other)
                {
                    if (static_cast<long long>(other) + 1 == line)
                        continue;

                    if (document.lines[other].find(oldText) != std::string::npos)
                        elsewhere.push_back(static_cast<long long>(other) + 1);
                }

                std::string note;

                if (!elsewhere.empty())
                {
                    std::string joined;
                    for (long long entry : elsewhere)
                        joined += (joined.empty() ? "" : ", ") + std::to_string(entry);

                    note = std::string(" (it is on line") + (elsewhere.size() > 1 ? "s " : " ") + joined + ")";
                }

                invalid(name + "old_text is not on line " + std::to_string(line) + note +
                          ". Matching is literal and case-sensitive, and no other line is searched."
                          " Nothing was changed.");
                return patches;
            }

            if (hits > 1)
            {
                invalid(name + "old_text occurs " + std::to_string(hits) +
                          " times on line " + std::to_string(line) +
                          ", so it names no single target. Use a substring that matches once; nothing"
                          " was changed.");
                return patches;
            }

            patch.start = lineStart + matchOffset;
            patch.end = patch.start + oldText.size();
            patch.line = line;
            patches.push_back(patch);
            continue;
        }

        std::string content;

        if (operation != "delete")
        {
            // Mission 20: content accepts an ordinary multiline string — the
            // preferred shape — or the legacy array of complete lines. A string's
            // newlines are preserved as line separators and its lines are rejoined
            // with the document's own line ending, so indentation, blank lines and
            // intended source formatting survive exactly. A trailing newline is not
            // an extra line. The array shape stays accepted unchanged.
            const protocol::Value* contentValue = edit.member("content");

            if (contentValue == nullptr || contentValue->isNull())
            {
                invalid(name + "content is mandatory for " + operation + "; supply an ordinary"
                          " multiline string, for example \"content\": \"first line\nsecond line\n\","
                          " or the legacy array of complete lines. Use delete to remove lines.");
                return patches;
            }

            std::vector<std::string> contentLines;

            if (contentValue->isString())
            {
                std::string contentText;
                contentValue->asString(contentText);

                if (contentText.empty())
                {
                    invalid(name + "content must not be empty; use delete to remove lines.");
                    return patches;
                }

                contentLines = splitSourceDocument(contentText).lines;
            }
            else if (contentValue->isArray() && contentValue->size() > 0)
            {
                for (const protocol::Value& line : contentValue->elements())
                {
                    if (!line.isString())
                    {
                        invalid("content must be a nonempty array of complete lines without newline"
                                " characters; use delete to remove lines.");
                        return patches;
                    }

                    std::string lineText;
                    line.asString(lineText);

                    if (lineText.find('\r') != std::string::npos || lineText.find('\n') != std::string::npos)
                    {
                        invalid("content lines cannot hold a carriage return or a newline; send complete"
                                " lines and use delete to remove lines.");
                        return patches;
                    }

                    contentLines.push_back(lineText);
                }
            }
            else
            {
                invalid(name + "content must be a string or a nonempty array of complete lines."
                        " An ordinary multiline string is preferred, for example"
                        " \"content\": \"first line\nsecond line\n\"; use delete to remove lines.");
                return patches;
            }

            for (std::size_t position = 0; position < contentLines.size(); ++position)
            {
                if (position != 0)
                    content += eol;

                content += contentLines[position];
            }
        }

        if (insertion)
        {
            const bool before = operation == "insert_before";
            long long line = 0;

            if (!integerMember(edit, "line", line))
            {
                invalid(name + operation + " line must be an integer.");
                return patches;
            }

            const long long minimum = before ? 1 : (totalLines > 0 ? 1 : 0);
            const long long maximum = before ? static_cast<long long>(totalLines) + 1
                                             : static_cast<long long>(totalLines);

            if (line < minimum || line > maximum)
            {
                invalid(name + "Invalid insertion line; expected " + std::to_string(minimum) +
                          " through " + std::to_string(maximum) + ".");
                return patches;
            }

            SourceEditPatch patch;
            patch.operation = operation;
            patch.editIndex = static_cast<int>(index) + 1;
            patch.line = line;

            if (document.text.empty())
            {
                patch.text = content;
                patches.push_back(patch);
                continue;
            }

            const long long boundary = before ? line - 1 : line;
            const std::size_t offset =
                boundary < static_cast<long long>(document.lines.size())
                    ? document.starts[static_cast<std::size_t>(boundary)]
                    : document.text.size();

            patch.start = offset;
            patch.end = offset;

            // The inserted lines carry the document's own line ending, and an
            // insertion after an unterminated last line terminates that line.
            patch.text = (boundary < static_cast<long long>(document.lines.size()) ||
                          document.terminated) ? content + eol : eol + content;

            patches.push_back(patch);
            continue;
        }

        const bool hasLine = memberIsPresent(edit, "line");
        const bool hasStart = memberIsPresent(edit, "start_line");
        const bool hasEnd = memberIsPresent(edit, "end_line");

        if (hasLine && (hasStart || hasEnd))
        {
            invalid(name + "Ambiguous inclusive range: use line as shorthand for start_line=end_line,"
                      " or use start_line and end_line, never combine line with either range field.");
            return patches;
        }

        long long startLine = 0;
        long long endLine = 0;

        if (hasLine)
        {
            if (!integerMember(edit, "line", startLine))
            {
                invalid(name + "line must be an integer.");
                return patches;
            }

            if (startLine < 1 || startLine > static_cast<long long>(totalLines))
            {
                invalid(name + "Invalid line shorthand; expected 1 through " +
                          std::to_string(totalLines) + ".");
                return patches;
            }

            endLine = startLine;
        }
        else
        {
            if (!hasStart || !hasEnd)
            {
                invalid(name + "Invalid inclusive range: replace and delete require start_line and"
                          " end_line, or line as shorthand for both.");
                return patches;
            }

            if (!integerMember(edit, "start_line", startLine) ||
                !integerMember(edit, "end_line", endLine))
            {
                invalid(name + "start_line and end_line must be integers.");
                return patches;
            }

            if (startLine < 1 || startLine > static_cast<long long>(totalLines) ||
                endLine < startLine || endLine > static_cast<long long>(totalLines))
            {
                invalid(name + "Invalid inclusive range; expected lines 1 through " +
                          std::to_string(totalLines) + ".");
                return patches;
            }
        }

        SourceEditPatch patch;
        patch.operation = operation;
        patch.editIndex = static_cast<int>(index) + 1;
        patch.startLine = startLine;
        patch.endLine = endLine;

        patch.start = document.starts[static_cast<std::size_t>(startLine) - 1];
        patch.end = document.ends[static_cast<std::size_t>(endLine) - 1];

        if (operation == "delete")
        {
            // Removing an unterminated last line also removes its preceding separator.
            if (endLine == static_cast<long long>(totalLines) && !document.terminated &&
                patch.start > 0)
            {
                if (patch.start >= 2 && document.text.compare(patch.start - 2, 2, "\r\n") == 0)
                    patch.start -= 2;
                else
                    patch.start -= 1;
            }

            patch.text = std::string();
            patches.push_back(patch);
            continue;
        }

        patch.text = content + ((patch.end < document.text.size() || document.terminated)
                                ? eol : std::string());

        patches.push_back(patch);
    }

    // Deterministic ordering and overlap rejection, exactly as the legacy
    // semantics: edits that overlap or insert at the same or touched boundary
    // are refused rather than accommodated.
    std::stable_sort(patches.begin(), patches.end(),
                     [](const SourceEditPatch& left, const SourceEditPatch& right)
                     {
                         return left.start < right.start ||
                                (left.start == right.start && left.end < right.end);
                     });

    for (std::size_t position = 1; position < patches.size(); ++position)
    {
        const SourceEditPatch& previous = patches[position - 1];
        const SourceEditPatch& current = patches[position];

        if (current.start < previous.end ||
            (current.start == previous.end &&
             (previous.start == previous.end || current.start == current.end)))
        {
            error = failure(protocol::ProtocolFailure::InvalidArgument,
                            "Edits overlap or insert at the same/touched boundary. Combine them"
                            " into one operation; nothing was changed.", false, true);
            return std::vector<SourceEditPatch>();
        }
    }

    // Every range addresses the snapshot expected_hash names, so the order
    // applied is normalised bottom-to-top.
    std::reverse(patches.begin(), patches.end());

    return patches;
}

// Applies the patches, already normalised bottom-to-top, to the original text.
std::string applySourcePatches(const std::string& text, const std::vector<SourceEditPatch>& patches)
{
    std::string result = text;

    for (const SourceEditPatch& patch : patches)
        result = result.substr(0, patch.start) + patch.text + result.substr(patch.end);

    return result;
}

// The expected_hash precondition (Mission 20): absent and unusable are each
// reported as they are; a stale fingerprint is distinguished from an unusable
// one so the committed-history EXISTS recovery can run for it. The stale
// report still names the current fingerprint for recovery.

FingerprintVerdict resolveExpectedFingerprint(const std::string& fingerprint, const std::string& text,
                                              std::string& detail)
{
    detail.clear();

    if (fingerprint.empty())
        return FingerprintVerdict::Missing;

    std::string message;

    if (!verifyContentFingerprint(text, fingerprint, message))
    {
        if (!message.empty())
        {
            detail = message;
            return FingerprintVerdict::Unusable;
        }

        return FingerprintVerdict::Stale;
    }

    return FingerprintVerdict::Match;
}

// The refusal of an unusable or missing expected_hash, exactly as before.
protocol::ProtocolError expectedHashRefusal(FingerprintVerdict verdict, const std::string& detail)
{
    if (verdict == FingerprintVerdict::Missing)
        return failure(protocol::ProtocolFailure::InvalidArgument,
                        "expected_hash is mandatory; supply the whole-document fingerprint"
                        " from file.read.", false, true);

    return failure(protocol::ProtocolFailure::InvalidArgument,
                    "the expected_hash is not a usable content fingerprint: " + detail,
                    false, true);
}

// The stale refusal retained when no committed-history match exists: it names
// the current fingerprint for recovery.
protocol::ProtocolError staleFingerprintRefusal(const std::string& fingerprint, const std::string& text)
{
    return failure(protocol::ProtocolFailure::InvalidArgument,
                    "the file changed since the fingerprint was taken: expected " + fingerprint +
                    ", current " + contentFingerprint(text) +
                    ". Reread the file and use the current fingerprint; no changes were applied.",
                    false, true);
}

// The warning carried in the result when a stale fingerprint is recovered
// through the committed WAS records (Mission 20).
const char* staleFingerprintWarning =
    "WARNING: Your supplied file fingerprint was stale.\n"
    "Reading the file before further edits is recommended\n"
    "to prevent errors.";

// The atomic replacement: the complete content is written to a temporary file
// in the target's own directory, synchronised, and renamed over the target.
// A failure before the rename leaves the target untouched; the temporary file
// is removed. Nothing is partially modified.
std::atomic<std::uint64_t> temporarySequence{ 0 };

bool writeAtomically(const std::string& path, const std::string& content, std::string& message)
{
    message.clear();

    const std::string temporary = path + ".alice-file-edit-" +
        std::to_string(static_cast<unsigned long>(::getpid())) + "-" +
        std::to_string(temporarySequence.fetch_add(1));

    std::FILE* file = std::fopen(temporary.c_str(), "wb");

    if (file == nullptr)
    {
        message = "the temporary file could not be created: " + temporary +
                  " (" + posixError(errno) + ")";
        return false;
    }

    const std::size_t written = std::fwrite(content.data(), 1, content.size(), file);
    const bool flushed = std::fflush(file) == 0;
    const bool synchronised = ::fsync(::fileno(file)) == 0;

    std::fclose(file);

    if (written != content.size() || !flushed)
    {
        std::remove(temporary.c_str());
        message = "the content could not be written completely to " + temporary;
        return false;
    }

    if (!synchronised)
    {
        std::remove(temporary.c_str());
        message = "the content could not be synchronised: " + posixError(errno);
        return false;
    }

    if (::rename(temporary.c_str(), path.c_str()) != 0)
    {
        std::remove(temporary.c_str());
        message = "the replacement could not be committed to " + path +
                  " (" + posixError(errno) + ")";
        return false;
    }

    return true;
}

// Reads the whole file within the configured read bound. A file beyond it, a
// nonexistent file and an unreadable file are each reported as they are.
protocol::ProtocolError readWholeSourceFile(const std::string& path, std::size_t maximumBytes,
                                            std::string& text)
{
    std::error_code sizeError;
    const std::uintmax_t size = std::filesystem::file_size(path, sizeError);

    if (!sizeError && size > maximumBytes)
        return failure(protocol::ProtocolFailure::CapacityExhausted,
                        "the file exceeds the configured read bound of " +
                        std::to_string(maximumBytes) + " bytes: " + path, false, false);

    std::FILE* file = std::fopen(path.c_str(), "rb");

    if (file == nullptr)
    {
        const int code = errno;

        return failure(code == ENOENT ? protocol::ProtocolFailure::NotFound
                                      : protocol::ProtocolFailure::Internal,
                        code == ENOENT ? "no such file: " + path
                                       : "the file could not be opened: " + path +
                                         " (" + posixError(code) + ")",
                        false, code == ENOENT ? false : true);
    }

    text.clear();

    std::vector<char> buffer(64u * 1024u);

    while (true)
    {
        const std::size_t read = std::fread(buffer.data(), 1, buffer.size(), file);
        text.append(buffer.data(), read);

        if (ferror(file) != 0)
        {
            std::fclose(file);
            return failure(protocol::ProtocolFailure::Internal,
                            "the file could not be read completely: " + path, true, true);
        }

        if (read < buffer.size())
            break;
    }

    std::fclose(file);

    return failure(protocol::ProtocolFailure::None, std::string(), false, false);
}
} // namespace alice::engine::capabilities
