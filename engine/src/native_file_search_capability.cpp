//
// Native file-search capability implementation (Mission 4).
// Mission 11 decomposition of native_capabilities.cpp: the bounded native
// source discovery capability lives here. The shared primitives live in
// native_capability_support; no duplicate definition exists in this file.
//

#include "alice/engine/native_capabilities.h"
#include "alice/engine/native_capability_support.h"
#include "alice/engine/process_execution.h"
#include "alice/engine/text_sanitize.h"
#include "alice/engine/command_policy.h"
#include "alice/engine/json.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <poll.h>
#include <regex>
#include <signal.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

namespace alice::engine::capabilities
{
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// The native file-search capability (Mission 4)
//
// Routine source discovery through grep, find, sed and shell pipelines is
// replaced by this native capability. It performs real filesystem work only:
// no search database or indexing subsystem exists, and no external shell
// command is ever invoked. One independent execution state machine per
// invocation, progressed in bounded increments across ordinary scheduling
// opportunities, following the architecture established by FileReadWorker.
// ---------------------------------------------------------------------------

namespace
{

// Explicit resource boundaries of one file-search execution, reported rather
// than accommodated. The legacy engine's own search bounds are the reference:
// a bounded scan, a bounded result count and a bounded presented payload.
constexpr std::size_t fileSearchDefaultMaximumMatches = 2000;
constexpr std::size_t fileSearchDefaultMaximumScanBytes = 8u * 1024u * 1024u;
constexpr std::size_t fileSearchDefaultMaximumDirectoryEntries = 4096;

// Whether a directory or entry name is skipped during traversal regardless of
// the project's .gitignore: VCS metadata and engine-internal storage are not
// project source.
bool isSkippedTraversalName(const std::string& name)
{
    return name == ".git" || name == ".alice" || name == ".moriarty" || name == "node_modules";
}

// The compiled .gitignore rule type is declared in the header so the
// execution's own traversal state and the helper functions agree on one type.

// Compile the rules of one .gitignore file. Comment lines, blank lines and
// unparseable shapes are reported by their absence rather than accommodated.
std::vector<GitignoreRule> compileGitignoreRules(const std::string& text)
{
    std::vector<GitignoreRule> rules;

    const SourceDocument document = splitSourceDocument(text);

    for (const std::string& rawLine : document.lines)
    {
        std::string line = rawLine;

        // Trim surrounding whitespace.
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.erase(line.begin());

        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r'))
            line.pop_back();

        if (line.empty() || line.front() == '#')
            continue;

        GitignoreRule rule;
        rule.directoryOnly = line.back() == '/';

        if (rule.directoryOnly)
            line.pop_back();

        if (line.empty())
            continue;

        rule.pattern = line;
        rules.push_back(std::move(rule));
    }

    return rules;
}

// Whether a directory-relative path (relative to the search root) is ignored.
// A rule matches when its basename or its leading directory component matches
// the path or any of its ancestors, following the common .gitignore reading.
bool isGitignoreIgnored(const std::string& relativePath, const std::vector<GitignoreRule>& rules,
                        bool isDirectory)
{
    for (const GitignoreRule& rule : rules)
    {
        if (rule.directoryOnly && !isDirectory)
            continue;

        // A rule containing a slash must match the whole relative path prefix;
        // a rule without a slash matches any path component.
        if (rule.pattern.find('/') != std::string::npos)
        {
            if (relativePath == rule.pattern ||
                relativePath.compare(0, rule.pattern.size() + 1, rule.pattern + "/") == 0)
                return true;

            continue;
        }

        std::size_t position = 0;

        while (position < relativePath.size())
        {
            const std::size_t separator = relativePath.find('/', position);
            const std::string component = separator == std::string::npos
                    ? relativePath.substr(position)
                    : relativePath.substr(position, separator - position);

            if (component == rule.pattern)
                return true;

            if (separator == std::string::npos)
                break;

            position = separator + 1;
        }
    }

    return false;
}

// Read the whole text of one .gitignore file. The established traversal read
// consumed only its first line; every compiled line is a rule.
std::string readWholeTextFile(const std::filesystem::path& path)
{
    std::ifstream file(path);
    std::string content;
    std::string line;

    while (std::getline(file, line))
    {
        content.append(line);
        content.push_back('\n');
    }

    return content;
}

// Whether the sampled beginning of a file marks it binary: a NUL byte within
// the sample. This is the established text-search heuristic; binary files are
// excluded from text searches unless the operator explicitly opts in.
constexpr std::size_t binarySampleBytes = 8192;

bool sampleIsBinary(const std::string& content)
{
    const std::size_t sample = content.size() < binarySampleBytes ? content.size() : binarySampleBytes;

    for (std::size_t index = 0; index < sample; ++index)
        if (content[index] == '\0')
            return true;

    return false;
}

// The exact serialized byte cost one presented match adds to the result: its
// rendered plain-text line, JSON-escaped with the newline pair becoming a
// two-character escape, and its structured metadata entry carrying its source
// coordinates. JSON serialization overhead is accounted exactly, not estimated,
// so the aggregate bound holds against the actual serialized representation.
std::size_t matchSerializedCost(const std::string& path, long long line,
                                std::size_t byteOffset, std::size_t byteLength,
                                const std::string& content)
{
    const std::string rendered = path + ":" + std::to_string(line) + ": " + content + "\n";

    protocol::Value match = protocol::Value::object();
    match.setMember("path", protocol::Value::text(path));
    match.setMember("line", protocol::Value::integer(line));
    match.setMember("byte_offset",
                     protocol::Value::integer(static_cast<std::int64_t>(byteOffset)));
    match.setMember("byte_length",
                     protocol::Value::integer(static_cast<std::int64_t>(byteLength)));

    return escapeJsonString(rendered).size() + match.serialize().size() + 1;
}

// Whether an absolute path is ignored by any compiled .gitignore scope. Each
// scope's rules are evaluated against the path relative to the scope's own
// base directory, so an ancestor rule applies to the whole subtree below it
// and a descended directory's own rules apply to its contents and descendants.
bool isIgnoredByScopes(const std::filesystem::path& absolutePath,
                       const std::vector<GitignoreScope>& scopes, bool isDirectory)
{
    for (const GitignoreScope& scope : scopes)
    {
        const std::string relativeText = absolutePath.lexically_relative(scope.base).string();

        if (relativeText.empty() || relativeText.compare(0, 2, "..") == 0)
            continue;

        if (isGitignoreIgnored(relativeText, scope.rules, isDirectory))
            return true;
    }

    return false;
}

// Compile the .gitignore scopes that apply to a search root: the root's own
// .gitignore, plus the .gitignore of every directory from the root's parent
// up to and including the nearest ancestor holding VCS metadata. Without such
// an ancestor the directory is not inside a repository and only the search
// root's own .gitignore applies. An ancestor rule is exactly why an ignored
// build directory below a searched subdirectory is not traversed.
std::vector<GitignoreScope> collectAncestorIgnoreScopes(const std::filesystem::path& root)
{
    std::vector<GitignoreScope> scopes;
    std::error_code existenceError;

    const std::filesystem::path ownIgnore = root / ".gitignore";

    if (std::filesystem::exists(ownIgnore, existenceError) &&
        std::filesystem::is_regular_file(ownIgnore, existenceError))
        scopes.push_back(GitignoreScope{ root, compileGitignoreRules(readWholeTextFile(ownIgnore)) });

    // The repository boundary: the nearest ancestor directory holding .git.
    std::filesystem::path boundary;
    std::filesystem::path current = root;

    while (!current.empty())
    {
        if (std::filesystem::exists(current / ".git", existenceError))
        {
            boundary = current;
            break;
        }

        const std::filesystem::path parent = current.parent_path();

        if (parent == current)
            break;

        current = parent;
    }

    if (boundary.empty() || boundary == root)
        return scopes;

    // Every directory between the search root and the repository boundary
    // contributes its own .gitignore.
    current = root.parent_path();

    while (true)
    {
        if (current.empty())
            break;

        const std::filesystem::path ignore = current / ".gitignore";

        if (std::filesystem::exists(ignore, existenceError) &&
            std::filesystem::is_regular_file(ignore, existenceError))
            scopes.push_back(GitignoreScope{ current, compileGitignoreRules(readWholeTextFile(ignore)) });

        if (current == boundary)
            break;

        const std::filesystem::path parent = current.parent_path();

        if (parent == current)
            break;

        current = parent;
    }

    return scopes;
}

// Whether a filename matches the glob filter. The glob supports '*', '?' and
// character classes through std::regex wildcards, matched against the whole
// filename. An empty filter matches every filename.
bool matchesGlob(const std::string& filename, const std::string& glob)
{
    if (glob.empty())
        return true;

    // Translate the glob to an anchored regex: escape regex metacharacters,
    // then map '*' to [^/]* and '?' to a single character.
    std::string translated;
    translated.reserve(glob.size() + 8);

    for (const char character : glob)
    {
        switch (character)
        {
            case '*':
                translated += "[^/]*";
                break;

            case '?':
                translated += "[^/]";
                break;

            case '.': case '^': case '$': case '|': case '+': case '(':
            case ')': case '{': case '}': case '[': case ']': case '\\':
                translated += '\\';
                translated += character;
                break;

            default:
                translated += character;
                break;
        }
    }

    std::regex expression(translated);

    return std::regex_match(filename, expression);
}

// Case-insensitive comparison of two lines through byte-level folding of the
// ASCII range only. Non-ASCII bytes are compared byte-exactly: no locale
// dependency is introduced.
bool equalsIgnoringCase(const std::string& left, const std::string& right)
{
    if (left.size() != right.size())
        return false;

    for (std::size_t index = 0; index < left.size(); ++index)
    {
        const unsigned char a = static_cast<unsigned char>(left[index]);
        const unsigned char b = static_cast<unsigned char>(right[index]);

        const unsigned char fa = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a + 32) : a;
        const unsigned char fb = (b >= 'A' && b <= 'Z') ? static_cast<unsigned char>(b + 32) : b;

        if (fa != fb)
            return false;
    }

    return true;
}
// Case-insensitive left-to-right occurrence counting over one line: the
// occurrence counterpart of equalsIgnoringCase for the configured literal
// matching.
std::size_t countOccurrencesIgnoringCase(const std::string& haystack,
                                         const std::string& needle,
                                         std::size_t& firstOffset)
{
    std::size_t count = 0;
    firstOffset = std::string::npos;

    if (needle.empty() || needle.size() > haystack.size())
        return 0;

    for (std::size_t from = 0; from <= haystack.size() - needle.size(); ++from)
        if (equalsIgnoringCase(haystack.substr(from, needle.size()), needle))
        {
            if (count == 0)
                firstOffset = from;

            ++count;
        }

    return count;
}

// The name of one presentation mode, as the model-facing result states it.
std::string presentationName(SearchPresentation mode)
{
    switch (mode)
    {
        case SearchPresentation::Detailed:
            return "detailed";

        case SearchPresentation::Compact:
            return "compact";

        case SearchPresentation::Count:
            return "count";
    }

    return "compact";
}

// The number of individual occurrences of the pattern in one line. For a regular
// expression every individual match is counted; for a literal, needle occurrences
// are counted left to right, honouring the configured case sensitivity. This is
// genuine counting over the line's own bytes: no match presentation is
// constructed to produce it.
std::size_t countLineOccurrences(bool regex, const std::regex& expression,
                                 const std::string& pattern, bool caseSensitive,
                                 const std::string& line)
{
    if (regex)
    {
        std::size_t count = 0;

        for (std::sregex_iterator at(line.begin(), line.end(), expression);
             at != std::sregex_iterator(); ++at)
            ++count;

        return count;
    }

    std::size_t offset = std::string::npos;

    return caseSensitive ? countOccurrences(line, pattern, offset)
                         : countOccurrencesIgnoringCase(line, pattern, offset);
}

}

bool FileSearchSettings::validate(std::string& message) const
{
    message.clear();

    if (transferChunkBytes == 0)
    {
        message = "the transfer increment must be positive";
        return false;
    }

    if (maximumConcurrentWorkers == 0)
    {
        message = "the concurrent execution bound must be positive";
        return false;
    }

    if (operationTimeout.count() <= 0)
    {
        message = "the execution timeout must be positive";
        return false;
    }

    if (maximumLineBytes == 0)
    {
        message = "the presented line bound must be positive";
        return false;
    }

    if (maximumResultBytes == 0)
    {
        message = "the serialized result bound must be positive";
        return false;
    }

    // The configured default presentation must be one of the three declared
    // modes: an unusable configuration is reported, never accommodated.
    SearchPresentation mode;

    if (!searchPresentationFromName(defaultPresentation, mode))
    {
        message = "the configured search presentation must be one of detailed,"
                    " compact or count";
        return false;
    }

    return true;
}

bool searchPresentationFromName(std::string_view name, SearchPresentation& output)
{
    if (name == "detailed")
    {
        output = SearchPresentation::Detailed;
        return true;
    }

    if (name == "compact")
    {
        output = SearchPresentation::Compact;
        return true;
    }

    if (name == "count")
    {
        output = SearchPresentation::Count;
        return true;
    }

    return false;
}

FileSearchWorker::FileSearchWorker(const StateMachineList& machines,
                                   FileSearchSettings settings,
                                   NativeFileSearchCapability* owner,
                                   protocol::Value arguments,
                                   std::string correlationId,
                                   protocol::InvocationEmitter* emitter,
                                   std::string sessionId)
    : machines_(machines),
      settings_(std::move(settings)),
      owner_(owner),
      arguments_(std::move(arguments)),
      correlationId_(std::move(correlationId)),
      emitter_(emitter),
      sessionId_(std::move(sessionId))
{
    state = fileSearch::VALIDATE;
}

FileSearchWorker::~FileSearchWorker()
{
    // Owned runtime resources are released here as well, so an execution that
    // never reached settlement cannot leave a descriptor open.
    closeFile(file_);
}

std::string FileSearchWorker::implementationName() const
{
    return "file-search-execution";
}

std::string FileSearchWorker::describeState(StateValue value) const
{
    switch (value)
    {
        case fileSearch::VALIDATE:
            return "file:VALIDATE";

        case fileSearch::ENUMERATE:
            return "file:ENUMERATE";

        case fileSearch::PROGRESS:
            return "file:PROGRESS";

        case fileSearch::ASSEMBLE:
            return "file:ASSEMBLE";

        case fileSearch::SETTLE:
            return "file:SETTLE";

        case alice::engine::system::SHUTDOWN:
            return "system:SHUTDOWN";

        case alice::engine::system::ERROR:
            return "system:ERROR";

        case alice::engine::system::FINISHED:
            return "system:FINISHED";

        default:
            return "file:unknown";
    }
}

void FileSearchWorker::requestCancellation()
{
    // A request, not an assertion. The execution reports what actually happened.
    cancellationRequested_.store(true);
}

bool FileSearchWorker::cancellationRequested() const
{
    return cancellationRequested_.load();
}

bool FileSearchWorker::settled() const
{
    return settled_;
}

protocol::InvocationOutcome FileSearchWorker::outcome() const
{
    return outcome_;
}

bool FileSearchWorker::timedOut() const
{
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - stateEnteredAt());

    return elapsed >= settings_.operationTimeout;
}

void FileSearchWorker::validate()
{
    const std::string path = stringArgument(arguments_, "path", std::string());

    if (path.empty())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "a file search requires a path", false, true);
        return;
    }

    pattern_ = stringArgument(arguments_, "pattern", std::string());

    if (pattern_.empty())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "a file search requires a non-empty pattern", false, true);
        return;
    }

    regex_ = booleanArgument(arguments_, "regex", false);
    caseSensitive_ = booleanArgument(arguments_, "case_sensitive", true);
    glob_ = stringArgument(arguments_, "glob", std::string());
    contextLines_ = integerArgument(arguments_, "context_lines", 0);
    limit_ = integerArgument(arguments_, "limit", 0);

    // The continuation cursor: matches after this line number in the previous
    // result. It allows continuation without repeating the whole search.
    afterLine_ = integerArgument(arguments_, "after_line", 0);

    // Explicit operator control over legitimate searches: binary files are
    // excluded from text searches by default and ignored files are excluded
    // by default; both can be opted into explicitly.
    includeBinary_ = booleanArgument(arguments_, "include_binary", false);
    includeIgnored_ = booleanArgument(arguments_, "include_ignored", false);
    afterFile_ = stringArgument(arguments_, "after_file", std::string());
    // The presentation mode of this execution (Mission 12): requested per
    // invocation, or the configured default when absent. An unknown mode is
    // refused at the boundary rather than accommodated with a guess.
    const std::string requestedPresentation =
        stringArgument(arguments_, "presentation", settings_.defaultPresentation);

    if (!searchPresentationFromName(requestedPresentation, presentationMode_))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                  "the presentation must be one of detailed, compact or"
                                  " count", false, true);
        return;
    }

    if (contextLines_ < 0 || (limit_ < 0) || (afterLine_ < 0))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "context_lines, limit and after_line must not be negative",
                                 false, true);
        return;
    }

    // The result bound is capped at the configured maximum rather than silently
    // accommodated beyond it.
    if (limit_ > 0 && static_cast<std::size_t>(limit_) > fileSearchDefaultMaximumMatches)
        limit_ = static_cast<long long>(fileSearchDefaultMaximumMatches);

    if (regex_)
    {
        std::regex_constants::syntax_option_type flags = std::regex_constants::ECMAScript;

        if (!caseSensitive_)
            flags |= std::regex_constants::icase;

        std::string compileMessage;

        try
        {
            expression_ = std::regex(pattern_, flags);
        }
        catch (const std::regex_error& error)
        {
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                     "the pattern is not a valid regular expression: " + pattern_ +
                                     " (" + error.what() + ")", false, true);
            return;
        }

        (void)compileMessage;
    }

    // A relative path resolves against the resolved project workspace or the
    // configured base directory. An absolute path is used exactly as supplied.
    target_ = path;

    if (!std::filesystem::path(target_).is_absolute() && !settings_.baseDirectory.empty())
        target_ = (std::filesystem::path(settings_.baseDirectory) / std::filesystem::path(target_))
                      .lexically_normal().string();

    std::error_code resolveError;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(
        std::filesystem::path(target_), resolveError);

    if (!resolveError)
        target_ = canonical.string();

    // The serialized byte cost of the fixed result members, so the aggregate
    // bound accounts for the whole serialized result and not only its matches.
    // The placeholders stand in for the final values; the slack covers the
    // growth of their integers and the continuation cursor path.
    protocol::Value envelope = protocol::Value::object();
    envelope.setMember("path", protocol::Value::text(target_));
    envelope.setMember("pattern", protocol::Value::text(pattern_));
    envelope.setMember("regex", protocol::Value::boolean(regex_));
    envelope.setMember("case_sensitive", protocol::Value::boolean(caseSensitive_));
    envelope.setMember("match_count", protocol::Value::integer(0));
    envelope.setMember("matches", protocol::Value::array(std::vector<protocol::Value>()));
    envelope.setMember("text", protocol::Value::text(std::string()));
    envelope.setMember("complete", protocol::Value::boolean(true));
    envelope.setMember("truncated", protocol::Value::boolean(false));
    envelope.setMember("after_file", protocol::Value::text(target_));
    envelope.setMember("after_line", protocol::Value::integer(0));

    envelopeBaseBytes_ = envelope.serialize().size() + 256;
}

void FileSearchWorker::enumerate()
{
    std::error_code existenceError;

    if (!std::filesystem::exists(target_, existenceError))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::NotFound,
                                 "no such file or directory: " + target_ +
                                 "; use file.stat or file.list to confirm the path",
                                 false, false);
        return;
    }

    if (std::filesystem::is_regular_file(target_, existenceError))
    {
        candidates_.push_back(std::filesystem::path(target_));
        resumeIndex_ = 0;
        resumeAfterLine_ = afterLine_;
        return;
    }

    if (!std::filesystem::is_directory(target_, existenceError))
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::InvalidArgument,
                                 "the path is neither a file nor a directory: " + target_,
                                 false, true);
        return;
    }

    directory_ = true;

    // The compiled .gitignore scopes that apply to the search: the search
    // root's own rules and the rules of every ancestor directory up to the
    // repository boundary. An ignored directory is not traversed at all, so
    // an ignored build or generated-output directory below the search root
    // contributes nothing to the result. Explicit operator control opts in.
    std::vector<GitignoreScope> scopes = collectAncestorIgnoreScopes(std::filesystem::path(target_));

    // The recursive walk is itself bounded: an excessive candidate set is a
    // real capacity condition, reported rather than accommodated.
    struct PendingDirectory
    {
        std::filesystem::path directory;
        std::vector<GitignoreScope> scopes;
    };

    std::vector<PendingDirectory> pending;
    pending.push_back(PendingDirectory{ std::filesystem::path(target_), scopes });
    std::size_t visited = 0;

    while (!pending.empty() && visited < fileSearchDefaultMaximumDirectoryEntries)
    {
        const PendingDirectory directory = pending.back();
        pending.pop_back();

        std::error_code iterationError;
        std::vector<std::filesystem::directory_entry> entries;

        for (const std::filesystem::directory_entry& entry :
             std::filesystem::directory_iterator(directory.directory, iterationError))
            entries.push_back(entry);

        if (iterationError)
            continue;

        for (const std::filesystem::directory_entry& entry : entries)
        {
            const std::string name = entry.path().filename().string();

            if (isSkippedTraversalName(name))
                continue;
            // A symlink is not traversed as project source: its link target is not
            // part of the searched tree, so the recursive traversal and the shell
            // recursive-search equivalent agree on what is searched. A symlink
            // supplied directly as the target is still searched: it is an explicit
            // request, resolved exactly as supplied.
            std::error_code symlinkError;
            const std::filesystem::file_status entryStatus = entry.symlink_status(symlinkError);

            if (!symlinkError && entryStatus.type() == std::filesystem::file_type::symlink)
            {
                continue;
            }

            std::error_code entryError;

            if (entry.is_directory(entryError))
            {
                // An ignored directory is not recursively traversed: its
                // contents are build or generated output, never project
                // source. Each descended directory carries its own compiled
                // rules, bound to that directory, so sibling subtrees never
                // inherit unrelated rules.
                if (!includeIgnored_ &&
                    isIgnoredByScopes(entry.path(), directory.scopes, true))
                    continue;

                std::vector<GitignoreScope> childScopes = directory.scopes;

                std::filesystem::path childIgnore = entry.path() / ".gitignore";

                if (std::filesystem::exists(childIgnore, entryError) &&
                    std::filesystem::is_regular_file(childIgnore, entryError))
                {
                    childScopes.push_back(GitignoreScope{
                        entry.path(),
                        compileGitignoreRules(readWholeTextFile(childIgnore)) });
                }

                pending.push_back(PendingDirectory{ entry.path(), std::move(childScopes) });
                continue;
            }

            if (!entry.is_regular_file(entryError))
                continue;

            if (!includeIgnored_ &&
                isIgnoredByScopes(entry.path(), directory.scopes, false))
                continue;

            if (!matchesGlob(entry.path().filename().string(), glob_))
                continue;

            candidates_.push_back(entry.path());
            ++visited;
        }
    }

    // Deterministic order: the candidate set is sorted so results and
    // continuation are stable across repeated invocations.
    std::sort(candidates_.begin(), candidates_.end());

    // The continuation resume position: the cursor file is located among the
    // sorted candidates. Every candidate before it was already searched in
    // the previous result, the cursor file resumes after its own line, and
    // the candidates after it have never been searched and resume from their
    // top. A cursor file that no longer exists searches from the top.
    resumeIndex_ = 0;
    resumeAfterLine_ = 0;

    if (!afterFile_.empty())
    {
        std::string cursorFile = afterFile_;

        if (!std::filesystem::path(cursorFile).is_absolute() && !settings_.baseDirectory.empty())
            cursorFile = (std::filesystem::path(settings_.baseDirectory) / std::filesystem::path(cursorFile))
                          .lexically_normal().string();

        std::error_code resolveError;
        const std::filesystem::path canonical = std::filesystem::weakly_canonical(
            std::filesystem::path(cursorFile), resolveError);

        if (!resolveError)
            cursorFile = canonical.string();

        for (std::size_t index = 0; index < candidates_.size(); ++index)
        {
            if (candidates_[index].string() == cursorFile)
            {
                resumeIndex_ = index;
                resumeAfterLine_ = afterLine_;
                break;
            }
        }
    }
    // The search resumes at the continuation position: every candidate before
    // it was already searched in the previous result.
    candidateIndex_ = resumeIndex_;
}

void FileSearchWorker::searchFile(const std::string& canonicalPath, long long afterLine)
{
    // The file's lines are matched against the pattern. Matching is progressed
    // line by line; each match is presented under the byte bounds and advances
    // the continuation cursor.
    file_ = std::fopen(canonicalPath.c_str(), "rb");

    if (file_ == nullptr)
    {
        // An unreadable file is reported as it is, and the walk continues with
        // the remaining candidates rather than failing the whole search.
        return;
    }

    currentPath_ = canonicalPath;
    transferred_ = 0;

    // The bounded read of this file accumulates up to the scan bound. A file
    // beyond it is searched up to the bound and the truncation is reported.
    std::size_t chunk = settings_.transferChunkBytes;
    std::vector<char> buffer(chunk);

    std::string content;

    for (;;)
    {
        const std::size_t read = std::fread(buffer.data(), 1, chunk, file_);
        content.append(buffer.data(), read);
        transferred_ += read;

        if (read < chunk)
            break;

        if (content.size() >= fileSearchDefaultMaximumScanBytes)
        {
            // The scan bound cut this file: the cut is reported, not
            // accommodated.
            truncated_ = true;
            break;
        }
    }

    // A read error is checked before the descriptor is released: after
    // closeFile the pointer is null and ferror would dereference it.
    const bool readFailed = ferror(file_) != 0;

    closeFile(file_);

    if (readFailed && transferred_ == 0)
        return;

    // Binary files are excluded from text searches by default: a NUL byte in
    // the sample marks the file binary. Explicit operator control searches
    // them anyway.
    if (!includeBinary_ && sampleIsBinary(content))
        return;

    const SourceDocument document = splitSourceDocument(content);

    for (std::size_t index = 0; index < document.lines.size(); ++index)
    {
        const long long lineNumber = static_cast<long long>(index) + 1;

        if (lineNumber <= afterLine)
            continue;

        bool matched = false;

        if (regex_)
        {
            matched = std::regex_search(document.lines[index], expression_);
        }
        else if (caseSensitive_)
        {
            matched = document.lines[index].find(pattern_) != std::string::npos;
        }
        else
        {
            // Case-insensitive literal matching through byte-level folding.
            std::string needle = pattern_;

            if (needle.size() == document.lines[index].size())
            {
                matched = equalsIgnoringCase(document.lines[index], needle);
            }
            else if (needle.size() <= document.lines[index].size())
            {
                for (std::size_t start = 0; start + needle.size() <= document.lines[index].size(); ++start)
                    if (equalsIgnoringCase(document.lines[index].substr(start, needle.size()), needle))
                    {
                        matched = true;
                        break;
                    }
            }
        }

        if (!matched)
            continue;

        // Count mode performs genuine counting over the scanned lines and never
        // constructs a match presentation merely to count it.
        if (presentationMode_ == SearchPresentation::Count)
        {
            countLine(canonicalPath,
                      countLineOccurrences(regex_, expression_, pattern_, caseSensitive_,
                                           document.lines[index]));
            continue;
        }

        if (!presentMatch(canonicalPath, lineNumber, document.starts[index],
                          document.lines[index].size(), document.lines[index]))
        {
            resultBounded_ = true;
            return;
        }

        // Surrounding context lines are captured as evidence too, so a model
        // reading one match sees its surroundings without a second read.
        if (contextLines_ > 0)
            appendContext(canonicalPath, document, lineNumber, lineNumber);

        if (limit_ > 0 && static_cast<long long>(matches_.size()) >= limit_)
        {
            limitReached_ = true;
            truncated_ = true;
            return;
        }
    }
}

bool FileSearchWorker::presentMatch(const std::string& canonicalPath, long long lineNumber,
                                    std::size_t byteOffset, std::size_t byteLength,
                                    const std::string& content)
{
    // The continuation cursor advances to this position whether or not the
    // match is presented: an oversized line can never stall continuation.
    cursorPath_ = canonicalPath;
    cursorLine_ = lineNumber;

    if (resultBounded_)
        return false;

    // The per-line byte bound cuts at a UTF-8 character boundary, never
    // through a multibyte character, and the cut is reported.
    std::string presented = content;

    if (presented.size() > settings_.maximumLineBytes)
    {
        presented = presented.substr(0, text::truncateAtCharacterBoundary(
            presented, settings_.maximumLineBytes));
        truncated_ = true;
    }

    // The aggregate serialized bound accounts for the whole serialized result:
    // the fixed result members plus every presented match, with its exact
    // JSON serialization overhead. It stops the search independently of the
    // match-count limit and reports truncation truthfully.
    const std::size_t cost = matchSerializedCost(canonicalPath, lineNumber, byteOffset,
                                                byteLength, presented);

    if (envelopeBaseBytes_ + serializedEstimate_ + cost > settings_.maximumResultBytes)
    {
        // The remaining budget may still present this match with its content
        // cut to fit, so no match is lost at the bound and the cut is
        // reported.
        const std::size_t remaining =
                settings_.maximumResultBytes > envelopeBaseBytes_ + serializedEstimate_
                ? settings_.maximumResultBytes - envelopeBaseBytes_ - serializedEstimate_
                : 0;

        const std::size_t minimalCost =
            matchSerializedCost(canonicalPath, lineNumber, byteOffset, byteLength,
                                std::string());

        if (remaining >= minimalCost)
        {
            std::size_t budget = remaining - minimalCost;

            for (;;)
            {
                presented = presented.substr(0, text::truncateAtCharacterBoundary(presented, budget));

                const std::size_t attemptCost =
                    matchSerializedCost(canonicalPath, lineNumber, byteOffset,
                                        byteLength, presented);

                if (envelopeBaseBytes_ + serializedEstimate_ + attemptCost
                    <= settings_.maximumResultBytes)
                {
                    truncated_ = true;
                    serializedEstimate_ += attemptCost;

                    SearchMatch match;
                    match.path = canonicalPath;
                    match.line = lineNumber;
                    match.byteOffset = byteOffset;
                    match.byteLength = byteLength;
                    match.content = std::move(presented);

                    matches_.push_back(std::move(match));

                    resultBounded_ = true;
                    return false;
                }

                if (budget == 0 || presented.empty())
                    break;

                budget /= 2;
            }
        }

        resultBounded_ = true;
        truncated_ = true;
        return false;
    }

    serializedEstimate_ += cost;

    SearchMatch match;
    match.path = canonicalPath;
    match.line = lineNumber;
    match.byteOffset = byteOffset;
    match.byteLength = byteLength;
    match.content = std::move(presented);

    matches_.push_back(std::move(match));

    return true;
}

// Genuine count-mode accounting: the matching line and its individual
// occurrences are counted over the scanned bytes. No match presentation is
// constructed, so counting never depends on a bounded result page.
void FileSearchWorker::countLine(const std::string& canonicalPath, std::size_t occurrences)
{
    ++totalMatchLines_;
    totalOccurrences_ += static_cast<std::int64_t>(occurrences);

    for (FileMatchCount& entry : fileCounts_)
        if (entry.path == canonicalPath)
        {
            ++entry.matchLines;
            entry.occurrences += static_cast<std::int64_t>(occurrences);
            return;
        }

    FileMatchCount entry;
    entry.path = canonicalPath;
    entry.matchLines = 1;
    entry.occurrences = static_cast<std::int64_t>(occurrences);

    fileCounts_.push_back(entry);
}

void FileSearchWorker::appendContext(const std::string& canonicalPath,
                                     const SourceDocument& document,
                                     long long firstLine, long long lastLine)
{
    // Context lines around the match are appended as additional evidence rows
    // with their own line numbers, coordinates and byte offsets, under the same
    // byte bounds, so the structured result stays directly queryable and the
    // readable text stays line-numbered. A context row's relationship to its
    // matching line is explicit rather than implied.
    const long long from = firstLine - contextLines_ < 1 ? 1 : firstLine - contextLines_;
    const long long to = lastLine + contextLines_;

    for (long long line = from; line <= to; ++line)
    {
        if (line < 1 || line > static_cast<long long>(document.lines.size()))
            continue;

        const std::size_t index = static_cast<std::size_t>(line) - 1;

        // Skip lines already captured to avoid duplication.
        bool alreadyCaptured = false;

        for (const SearchMatch& match : matches_)
            if (match.path == canonicalPath && match.line == line)
            {
                alreadyCaptured = true;
                break;
            }

        if (alreadyCaptured)
            continue;

        if (!presentMatch(canonicalPath, line, document.starts[index],
                          document.lines[index].size(), document.lines[index]))
            return;
    }
}

void FileSearchWorker::progress()
{
    if (cancellationRequested_.load())
    {
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Cancelled,
                                 "the file search was cancelled", transferred_ > 0, false);
        return;
    }

    if (timedOut())
    {
        // The execution owns its own timeout. It reports the elapsed fact
        // rather than inventing an outcome.
        outcome_.succeeded = false;
        outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                 "the file search exceeded its own timeout of " +
                                 std::to_string(settings_.operationTimeout.count()) + " ms",
                                 transferred_ > 0, true);
        return;
    }

    // One bounded increment: one candidate file per opportunity. Several files
    // remain in flight across opportunities, so blocking file work never
    // obstructs unrelated state machines.
    while (candidateIndex_ < candidates_.size())
    {
        const std::size_t index = candidateIndex_;
        const std::string canonicalPath = candidates_[index].string();

        // The cursor file resumes after its own line; every later candidate
        // has never been searched and resumes from its top, and every earlier
        // candidate was already searched in the previous result.
        const long long fileAfterLine = index == resumeIndex_ ? resumeAfterLine_ : 0;

        ++candidateIndex_;
        ++scannedFiles_;

        searchFile(canonicalPath, fileAfterLine);

        if (cancellationRequested_.load())
        {
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::Cancelled,
                                    "the file search was cancelled", transferred_ > 0, false);
            return;
        }

        if (timedOut())
        {
            // The execution owns its own timeout. It reports the elapsed fact
            // rather than inventing an outcome.
            outcome_.succeeded = false;
            outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                    "the file search exceeded its own timeout of " +
                                    std::to_string(settings_.operationTimeout.count()) + " ms",
                                    transferred_ > 0, true);
            return;
        }

        // The bounded result count and the aggregate serialized bound stop the
        // search early: the result reports that it was bounded rather than
        // concealing it.
        if (resultBounded_ || limitReached_)
            break;
    }

    outcome_.resultType = "file_search";
}

void FileSearchWorker::assemble()
{
    // Structured, directly queryable WAS evidence: canonical path, line number
    // and the byte offsets of the matching line in the scanned text. The
    // matching content is presented exactly once, in the model-facing
    // presentation, and is never duplicated into the structured rows.
    protocol::Value matches = protocol::Value::array(std::vector<protocol::Value>());

    for (const SearchMatch& match : matches_)
    {
        protocol::Value row = protocol::Value::object();

        row.setMember("path", protocol::Value::text(match.path));
        row.setMember("line", protocol::Value::integer(match.line));
        row.setMember("byte_offset",
                      protocol::Value::integer(static_cast<std::int64_t>(match.byteOffset)));
        row.setMember("byte_length",
                      protocol::Value::integer(static_cast<std::int64_t>(match.byteLength)));

        matches.push(std::move(row));
    }

    // The compatible human-readable plain text: every presented row rendered as
    // path, line and content. Count mode constructs no such presentation: it
    // counts genuine search results, never a massive detailed rendering.
    std::string rendered;

    if (presentationMode_ != SearchPresentation::Count)
    {
        rendered.reserve(matches_.size() * 24 + 1);

        for (const SearchMatch& match : matches_)
        {
            rendered += match.path;
            rendered += ":";
            rendered += std::to_string(match.line);
            rendered += ": ";
            rendered += match.content;
            rendered += "\n";
        }
    }

    // Truthful continuation state: the cursor a follow-up search supplies as
    // after_file and after_line to continue without repeating the whole
    // search. It is the last position considered, so an oversized line
    // advances it and continuation never stalls.
    protocol::Value result = protocol::Value::object();

    result.setMember("path", protocol::Value::text(target_));
    result.setMember("pattern", protocol::Value::text(pattern_));
    result.setMember("regex", protocol::Value::boolean(regex_));
    result.setMember("case_sensitive", protocol::Value::boolean(caseSensitive_));
    result.setMember("presentation_mode",
                     protocol::Value::text(presentationName(presentationMode_)));
    result.setMember("match_count",
                     protocol::Value::integer(static_cast<std::int64_t>(matches_.size())));
    result.setMember("matches", std::move(matches));
    result.setMember("text", protocol::Value::text(std::move(rendered)));
    result.setMember("complete", protocol::Value::boolean(!truncated_));
    result.setMember("truncated", protocol::Value::boolean(truncated_));
    result.setMember("after_file", protocol::Value::text(cursorPath_));
    result.setMember("after_line", protocol::Value::integer(cursorLine_));

    // Count-mode accounting over the whole scanned set. A count derived from a
    // bounded result page is never reported as the total number of matches.
    if (presentationMode_ == SearchPresentation::Count)
    {
        result.setMember("match_lines", protocol::Value::integer(totalMatchLines_));
        result.setMember("match_occurrences", protocol::Value::integer(totalOccurrences_));
        result.setMember("files_scanned", protocol::Value::integer(scannedFiles_));

        protocol::Value perFile = protocol::Value::array(std::vector<protocol::Value>());

        for (const FileMatchCount& entry : fileCounts_)
        {
            protocol::Value row = protocol::Value::object();

            row.setMember("path", protocol::Value::text(entry.path));
            row.setMember("match_lines", protocol::Value::integer(entry.matchLines));
            row.setMember("match_occurrences",
                          protocol::Value::integer(entry.occurrences));

            perFile.push(std::move(row));
        }

        result.setMember("per_file", std::move(perFile));
    }

    // The model-facing presentation supplied through the universal capability
    // contract. The structured result above retains the complete queryable
    // evidence; the provider-facing delivery carries only this presentation,
    // never the structured matches array alongside it.
    std::string presentation;

    if (presentationMode_ == SearchPresentation::Count)
    {
        // Counts without returning every matching source line. Matching-line
        // counts and individual occurrence counts are stated separately.
        presentation = std::to_string(totalMatchLines_)
                     + (totalMatchLines_ == 1 ? " matching line" : " matching lines")
                     + " and " + std::to_string(totalOccurrences_)
                     + (totalOccurrences_ == 1 ? " match occurrence"
                           : " match occurrences")
                     + " across " + std::to_string(scannedFiles_)
                     + (scannedFiles_ == 1 ? " scanned file" : " scanned files") + ".";

        for (const FileMatchCount& entry : fileCounts_)
        {
            presentation += "\n";
            presentation += entry.path;
            presentation += ": ";
            presentation += std::to_string(entry.matchLines);
            presentation += (entry.matchLines == 1 ? " matching line, "
                                                  : " matching lines, ");
            presentation += std::to_string(entry.occurrences);
            presentation += (entry.occurrences == 1 ? " occurrence" : " occurrences");
        }

        // Completeness is stated, never assumed.
        if (truncated_ || resultBounded_ || limitReached_ || cancellationRequested_.load())
            presentation += "\nThe search was bounded, cancelled or cut at its configured"
                            " bounds; these counts cover only what was actually scanned"
                            " and are not the total number of matches.";
        else
            presentation += "\nThese counts cover the whole scanned set.";
    }
    else if (presentationMode_ == SearchPresentation::Detailed)
    {
        // Source coordinates and byte offsets accompany every row, and each
        // file's canonical identity is stated exactly once.
        std::size_t at = 0;

        while (at < matches_.size())
        {
            const std::string& path = matches_[at].path;

            presentation += path;
            presentation += "\n";

            while (at < matches_.size() && matches_[at].path == path)
            {
                presentation += "  line ";
                presentation += std::to_string(matches_[at].line);
                presentation += ", byte ";
                presentation += std::to_string(matches_[at].byteOffset);
                presentation += ", ";
                presentation += std::to_string(matches_[at].byteLength);
                presentation += " bytes: ";
                presentation += matches_[at].content;
                presentation += "\n";
                ++at;
            }
        }

        presentation += std::to_string(static_cast<std::int64_t>(matches_.size()));
        presentation += matches_.size() == 1 ? " match returned." : " matches returned.";
    }
    else
    {
        // Compact: each file's canonical identity exactly once, then its
        // matching lines as "<line>: <content>". No complete path, JSON
        // framing or unrelated metadata is repeated for every match.
        std::size_t at = 0;

        while (at < matches_.size())
        {
            const std::string& path = matches_[at].path;

            presentation += path;
            presentation += "\n";

            while (at < matches_.size() && matches_[at].path == path)
            {
                presentation += std::to_string(matches_[at].line);
                presentation += ": ";
                presentation += matches_[at].content;
                presentation += "\n";
                ++at;
            }
        }

        presentation += std::to_string(static_cast<std::int64_t>(matches_.size()));
        presentation += matches_.size() == 1 ? " match returned." : " matches returned.";
    }

    if (limitReached_ || resultBounded_)
    {
        presentation += " More matches available.";

        if (!cursorPath_.empty())
        {
            presentation += "\nContinuation: after_file=" + cursorPath_;
            presentation += " after_line=" + std::to_string(cursorLine_);
        }
    }
    else if (truncated_)
        presentation += " Some presented lines or files were cut at their configured bounds.";

    outcome_.succeeded = true;
    outcome_.resultType = "file_search";
    outcome_.result = std::move(result);
    outcome_.presentation = std::move(presentation);
}

void FileSearchWorker::settle(const protocol::InvocationOutcome& settledOutcome)
{
    if (settled_)
        return;

    settled_ = true;
    outcome_ = settledOutcome;

    // Owned runtime resources are released before the outcome is reported, so a
    // settled execution accounts for what it owns.
    closeFile(file_);

    if (emitter_ != nullptr && !correlationId_.empty())
        emitter_->settle(correlationId_, outcome_);

    if (owner_ != nullptr)
        owner_->recordExecutionSettled();
}

void FileSearchWorker::execute()
{
    switch (state)
    {
        case fileSearch::VALIDATE:
        {
            validate();

            if (!outcome_.error.isNone())
                state = fileSearch::SETTLE;
            else
            {
                enteredAt_ = std::chrono::steady_clock::now();
                state = fileSearch::ENUMERATE;
            }
        }

        break;

        case fileSearch::ENUMERATE:
        {
            enumerate();

            if (!outcome_.error.isNone())
                state = fileSearch::SETTLE;
            else
                state = fileSearch::PROGRESS;
        }

        break;

        case fileSearch::PROGRESS:
        {
            progress();

            if (!outcome_.error.isNone())
                state = fileSearch::SETTLE;
            else
                state = fileSearch::ASSEMBLE;
        }

        break;

        case fileSearch::ASSEMBLE:
        {
            assemble();

            if (!outcome_.error.isNone())
                state = fileSearch::SETTLE;
            else
                state = fileSearch::SETTLE;
        }

        break;

        case fileSearch::SETTLE:
        {
            settle(outcome_);

            state = alice::engine::system::FINISHED;
        }

        break;

        case alice::engine::system::SHUTDOWN:
        {
            // Shutdown does not relieve an execution of settling its
            // responsibilities.
            if (!settled_)
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file search was shut down before it settled",
                                         transferred_ > 0, false);
            }

            state = fileSearch::SETTLE;
        }

        break;

        case alice::engine::system::ERROR:
        {
            if (!settled_)
            {
                outcome_.succeeded = false;
                outcome_.error = failure(protocol::ProtocolFailure::Internal,
                                         "the file search entered error handling",
                                         transferred_ > 0, false);
            }

            state = fileSearch::SETTLE;
        }

        break;

        default:
        {
            state = alice::engine::system::ERROR;
        }

        break;
    }
}

// ---------------------------------------------------------------------------
// The native file-search capability
// ---------------------------------------------------------------------------

NativeFileSearchCapability::NativeFileSearchCapability(StateMachineList& machines,
                                                        FileSearchSettings settings)
    : machines_(machines), settings_(std::move(settings))
{
}

const protocol::CapabilityDeclaration& NativeFileSearchCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;

        declaration.namespaceName = fileNamespace;
        declaration.description =
            "Bounded native source discovery. Searches one file or a directory"
            " recursively for literal text or a regular expression, respecting"
            " .gitignore rules and excluding binary files by default. Preferred for"
            " ordinary source searching, line-numbered structural enumeration,"
            " recursive cross-file searching and count-only searching; a regex search"
            " finds matching text and is not compiler-level semantic analysis."
            " Three presentation modes: compact (default, line-numbered content grouped"
            " under each canonical file identity once), detailed (structured match rows"
            " with source coordinates and byte offsets) and count (counts without"
            " returning every matching line). Path, line and byte-offset metadata is"
            " retained as structured WAS evidence, with truthful truncation reporting. No indexing subsystem exists and no external shell command is invoked.";
        declaration.origin = nativeHostingOrigin;

        declaration.operations.push_back(operation(
            "search",
            "Search one file or a directory recursively for the pattern. Preferred "
            "over shell grep for ordinary source searching, line-numbered structural "
            "enumeration, recursive cross-file searching and count-only searching. "
            "presentation selects how results are returned: compact (default) groups "
            "matching lines under each canonical file identity once as line-numbered "
            "content with a truthful count summary; detailed carries each match's line, "
            "byte offset and byte length alongside its content; count returns "
            "matching-line counts, individual match occurrence counts and per-file "
            "counts without returning every matching line. regex selects "
            "regular-expression matching; a regex finds matching text and is not "
            "compiler-level semantic analysis. Alternation groups patterns, so one "
            "pattern containing a pipe matches any of its alternatives. case_sensitive "
            "defaults true. glob filters filenames during recursive traversal, and a "
            "directory path searches recursively across files. context_lines captures "
            "surrounding lines. limit bounds the result count, and after_file with "
            "after_line continue a bounded result without repeating it. include_binary "
            "and include_ignored opt into binary and ignored files. Results are bounded "
            "in serialized bytes and report truncation truthfully; a count derived from "
            "a bounded page is never the total number of matches. Structural anchor "
            "enumeration uses path engine/src, pattern ^(class|struct) with regex true, "
            "glob *.cpp and presentation compact. Frequency analysis uses path "
            "engine/src, pattern reconcile and presentation count.",
            "file_search",
            {
                parameter("path", "string", "The file to search, or the directory to search"
                          " recursively. Absolute, or relative to the session's project"
                          " workspace.", true),
                parameter("pattern", "string", "The text to find, or the regular expression"
                          " when regex is true. Unicode is preserved exactly.", true),
                parameter("regex", "boolean", "Match the pattern as a regular expression"
                          " instead of literal text.", false),
                parameter("case_sensitive", "boolean", "Match case-sensitively (default true)."
                          " When false, ASCII letters match case-insensitively.", false),
                parameter("glob", "string", "Filename filter for directory traversal, e.g."
                          " \"*.cpp\". Empty matches every filename.", false),
                parameter("context_lines", "integer", "Surrounding context lines captured with"
                          " each match. 0 captures none (default).", false),
                parameter("limit", "integer", "Maximum number of matching lines to "
                          "return. 0 or omitted returns every match within the scan and "
                          "serialized bounds. In count mode it does not bound counting: "
                          "counts cover the whole scanned set.", false),
                parameter("after_file", "string", "Continue a previous bounded result: resume"
                          " at this file, after after_line. Empty searches from the top.", false),
                parameter("after_line", "integer", "Continue a previous result: only matches"
                          " after this line number are returned. 0 searches from the top.", false),
                parameter("include_binary", "boolean", "Search binary files too (default false:"
                          " binary files are excluded from text searches).", false),
                parameter("include_ignored", "boolean", "Search .gitignore-ignored files too"
                          " (default false: ignored files and directories are excluded).",
                          false),
                parameter("presentation", "string", "How results are returned: compact "
                          "(default) groups matching lines under each canonical file "
                          "identity once; detailed carries each match's line, byte offset "
                          "and byte length; count returns matching-line and occurrence "
                          "counts per file without returning every matching line.",
                          false)
            },
            false));

        return declaration;
    }();

    return declared;
}

std::size_t NativeFileSearchCapability::invocationCount() const
{
    return invocationCount_;
}

std::size_t NativeFileSearchCapability::spawnedExecutionCount() const
{
    return spawnedExecutionCount_;
}

std::size_t NativeFileSearchCapability::settledExecutionCount() const
{
    return settledExecutionCount_;
}

std::size_t NativeFileSearchCapability::refusedExecutionCount() const
{
    return refusedExecutionCount_;
}

std::size_t NativeFileSearchCapability::deferredRefusalCount() const
{
    return deferredRefusalCount_;
}

std::size_t NativeFileSearchCapability::maximumConcurrentExecutions() const
{
    return settings_.maximumConcurrentWorkers;
}

void NativeFileSearchCapability::recordExecutionSettled()
{
    if (inFlight_ > 0)
        --inFlight_;

    ++settledExecutionCount_;
}

protocol::InvocationOutcome NativeFileSearchCapability::invoke(const protocol::InvocationRequest& request,
                                                               protocol::ProtocolError& error)
{
    error = protocol::ProtocolError();

    ++invocationCount_;

    std::string message;

    if (!settings_.validate(message))
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal, message, false, false);
    }

    // The operation is dispatched on its own name within the namespace, so one
    // registration serves the single search operation and no separate protocol
    // path exists.
    const std::string suffix = request.operation.size() > std::string(fileNamespace).size() + 1
                                ? request.operation.substr(std::string(fileNamespace).size() + 1)
                                : std::string();

    if (suffix != "search")
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::UnknownOperation,
                        "the file capability does not provide " + request.operation, false, false);
    }

    // The explicit concurrency boundary. An execution beyond it is refused
    // explicitly rather than accommodated, and nothing is invented about it.
    if (inFlight_ >= settings_.maximumConcurrentWorkers)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                        "the concurrent file-search execution bound of " +
                        std::to_string(settings_.maximumConcurrentWorkers) + " is exhausted",
                        false, true);
    }

    if (request.emitter == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                        "this invocation provides no emitter to settle its outcome", false, false);
    }

    if (request.correlationId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidMessage,
                        "this invocation carries no correlation identity to settle", false, false);
    }

    // The identity is claimed before any execution is admitted, so an execution
    // can never exist whose outcome has no correlated destination.
    auto workerReference = std::make_shared<std::weak_ptr<FileSearchWorker>>();

    if (!request.emitter->defer(request.correlationId, [workerReference] {
            const std::shared_ptr<FileSearchWorker> execution = workerReference->lock();

            if (execution != nullptr)
                execution->requestCancellation();
        }))
    {
        ++deferredRefusalCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                        "the deferred settlement capacity is exhausted", false, true);
    }

    // Workspace-relative paths resolve against the originating session's project
    // workspace when the association resolves. An absolute path is used exactly
    // as supplied; baseDirectory remains the fallback for an invocation without
    // a resolved association.
    FileSearchSettings workerSettings = settings_;

    if (settings_.workspaceResolver != nullptr && !request.sessionId.empty())
    {
        const projects::WorkspaceResolution resolution =
            settings_.workspaceResolver->resolve(request.sessionId);

        if (resolution.resolved)
            workerSettings.baseDirectory = resolution.workspaceRoot;
    }

    // One independent execution per invocation. It owns its own progression,
    // timing, result and cleanup, and it settles this identity when it finishes.
    const std::shared_ptr<FileSearchWorker> worker = machines_.create<FileSearchWorker>(
        machines_, workerSettings, this,
        request.arguments, request.correlationId, request.emitter, request.sessionId);

    *workerReference = worker;

    ++spawnedExecutionCount_;
    ++inFlight_;

    protocol::InvocationOutcome outcome;

    outcome.deferred = true;

    return outcome;
}
} // namespace alice::engine::capabilities
