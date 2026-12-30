//
// command_policy.cpp — the one authoritative structural command classifier
// (Mission 7, Stage 3).
//
// Real shell-syntax tokenization with a conservative fallback: quotes, escapes
// and command substitutions are read as shell syntax, so quoted literal
// characters are never mistaken for operators. The classifier refuses; it never
// rewrites a command and never substitutes an operation.
//

#include "alice/engine/command_policy.h"

#include <cctype>
#include <string>
#include <vector>

namespace alice::engine::policy
{

namespace
{

bool isWhitespaceChar(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

bool isDigitChar(char c)
{
    return c >= '0' && c <= '9';
}

enum class OperatorClass
{
    None,
    Chain,
    Pipeline,
    Background,
    Redirection
};

struct OperatorMatch
{
    bool matched = false;
    std::string text;
    std::size_t length = 0;
    OperatorClass klass = OperatorClass::None;
};

// The operator starting at i, read as shell syntax. A digit prefix followed by
// a redirection character is an fd redirection (2>, 2>> and the 2>&1 form).
OperatorMatch matchOperatorAt(const std::string& text, std::size_t i)
{
    const std::size_t n = text.size();
    OperatorMatch match;

    if (std::isdigit(static_cast<unsigned char>(text[i])))
    {
        std::size_t j = i;

        while (j < n && std::isdigit(static_cast<unsigned char>(text[j])))
            ++j;

        if (j < n && (text[j] == '>' || text[j] == '<'))
        {
            std::size_t k = j;

            if (k + 1 < n && text[k + 1] == '&')
            {
                const std::size_t end =
                    (k + 2 < n && std::isdigit(static_cast<unsigned char>(text[k + 2])))
                        ? k + 3 : k + 2;

                match.matched = true;
                match.text = text.substr(i, end - i);
                match.length = end - i;
                match.klass = OperatorClass::Redirection;
                return match;
            }

            if (k + 1 < n && text[k + 1] == '>')
            {
                match.matched = true;
                match.text = text.substr(i, k + 2 - i);
                match.length = k + 2 - i;
                match.klass = OperatorClass::Redirection;
                return match;
            }

            match.matched = true;
            match.text = text.substr(i, k + 1 - i);
            match.length = k + 1 - i;
            match.klass = OperatorClass::Redirection;
            return match;
        }

        // The digits alone are a word, not an operator.
        return match;
    }

    if (i + 1 < n)
    {
        const std::string two = text.substr(i, 2);

        if (two == "&&" || two == "||")
        {
            match.matched = true;
            match.text = two;
            match.length = 2;
            match.klass = OperatorClass::Chain;
            return match;
        }

        if (two == "|&")
        {
            match.matched = true;
            match.text = two;
            match.length = 2;
            match.klass = OperatorClass::Pipeline;
            return match;
        }

        if (two == ">>" || two == "<<" || two == "&>" || two == ">&")
        {
            match.matched = true;
            match.text = two;
            match.length = 2;
            match.klass = OperatorClass::Redirection;
            return match;
        }
    }

    const char c = text[i];

    if (c == ';')
    {
        match.matched = true;
        match.text = ";";
        match.length = 1;
        match.klass = OperatorClass::Chain;
        return match;
    }

    if (c == '|')
    {
        match.matched = true;
        match.text = "|";
        match.length = 1;
        match.klass = OperatorClass::Pipeline;
        return match;
    }

    if (c == '&')
    {
        match.matched = true;
        match.text = "&";
        match.length = 1;
        match.klass = OperatorClass::Background;
        return match;
    }

    if (c == '>' || c == '<')
    {
        match.matched = true;
        match.text = std::string(1, c);
        match.length = 1;
        match.klass = OperatorClass::Redirection;
        return match;
    }

    return match;
}

// Whether an operator separates command segments.
bool isSegmentSeparator(const std::string& text)
{
    return text == ";" || text == "&&" || text == "||" ||
           text == "|" || text == "|&" || text == "&";
}

// Scans a $(...) or ${...} substitution starting at i. Returns false when it
// is never closed.
bool scanSubstitution(const std::string& text, std::size_t i, char open, char close,
                      std::size_t& end)
{
    std::size_t depth = 0;
    std::size_t j = i;

    while (j < text.size())
    {
        const char c = text[j];

        if (c == open)
            ++depth;
        else if (c == close)
        {
            --depth;

            if (depth == 0)
            {
                end = j + 1;
                return true;
            }
        }

        ++j;
    }

    return false;
}

bool parsePositiveInteger(const std::string& text, std::int64_t& value)
{
    if (text.empty())
        return false;

    std::int64_t accumulated = 0;

    for (char c : text)
    {
        if (!isDigitChar(c))
            return false;

        accumulated = accumulated * 10 + (c - '0');

        if (accumulated > 1000000000LL)
            return false;
    }

    value = accumulated;
    return true;
}

// Parses a sed print-only script into its actually requested inclusive line
// range: "Np" is one line and "N,Mp" is a range. Both bounds are positive integers
// and the start does not exceed the end. Any other address form — a line address
// expression, a substitution command, a flag — is not a plain read and is never
// recognized.
bool parsePrintRange(const std::string& script, std::int64_t& start, std::int64_t& end)
{
    if (script.empty() || script.back() != 'p')
        return false;

    const std::string address = script.substr(0, script.size() - 1);

    if (address.empty())
        return false;

    const std::size_t comma = address.find(',');

    if (comma == std::string::npos)
    {
        if (!parsePositiveInteger(address, start))
            return false;

        end = start;
        return true;
    }

    if (!parsePositiveInteger(address.substr(0, comma), start))
        return false;

    return parsePositiveInteger(address.substr(comma + 1), end);
}

// The registered native capability addresses the classifier names. These are
// the actual registered operations; an obsolete name is never offered.
constexpr const char* nativeReadOperation = "file.read";
constexpr const char* nativeSearchOperation = "file.search";

protocol::Value nativeReadArguments(const std::string& path,
                                    std::int64_t startLine, std::int64_t endLine)
{
    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("path", protocol::Value::text(path));

    if (startLine > 0)
        arguments.setMember("start_line", protocol::Value::integer(startLine));

    if (endLine > 0)
        arguments.setMember("end_line", protocol::Value::integer(endLine));

    return arguments;
}

// The presentation modes the registered native search capability declares, as
// the classifier names them. Only these are offered; no obsolete name is offered.
constexpr const char* searchPresentationCompact = "compact";
constexpr const char* searchPresentationCount = "count";

protocol::Value nativeSearchArguments(const std::string& pattern, const std::string& path,
                                     bool regex, bool caseSensitive,
                                     const std::string& presentation)
{
    protocol::Value arguments = protocol::Value::object();
    arguments.setMember("path", protocol::Value::text(path));
    arguments.setMember("pattern", protocol::Value::text(pattern));

    if (regex)
        arguments.setMember("regex", protocol::Value::boolean(true));

    if (!caseSensitive)
        arguments.setMember("case_sensitive", protocol::Value::boolean(false));

    if (!presentation.empty())
        arguments.setMember("presentation", protocol::Value::text(presentation));

    return arguments;
}

// One search command's recognized equivalence. Every recognized shape maps onto
// a native capability operation that actually serves it.
struct SearchRecognition
{
    bool recognized = false;
    std::string pattern;
    std::string path;
    bool regex = false;
    bool caseSensitive = true;
    std::string presentation;
};

// Recognize the plain search shapes the improved native search capability
// serves: ordinary source searching, line-numbered structural enumeration,
// recursive cross-file searching and count-only searching. Recognition reads the
// command's own literal words, so quoting and escaping are preserved and no
// crude substring matching is used. Anything outside these shapes — inversion,
// context flags, colour, include/exclude filters, occurrence limits, a pattern
// file, or more than one target — establishes no equivalence, so the command
// stays usable rather than being redirected to something that cannot do it.
void recognizeSearchEquivalent(const std::vector<std::string>& arguments,
                               SearchRecognition& output)
{
    bool recursive = false;
    bool extended = false;
    bool fixedStrings = false;
    bool countOnly = false;
    bool ignoreCase = false;

    std::string pattern;
    bool havePattern = false;
    std::vector<std::string> targets;

    for (std::size_t index = 0; index < arguments.size(); ++index)
    {
        const std::string& argument = arguments[index];

        // The pattern supplied as its own option.
        if (argument == "-e" || argument == "--regexp")
        {
            if (havePattern || index + 1 >= arguments.size())
                return;

            pattern = arguments[++index];
            havePattern = true;
            continue;
        }

        if (argument.size() > 1 && argument.front() == '-')
        {
            if (argument == "-n" || argument == "--line-number")
            {
                // Line-numbered enumeration: the compact presentation already
                // carries every matching line's number.
                continue;
            }

            if (argument == "-c" || argument == "--count")
                countOnly = true;
            else if (argument == "-r" || argument == "-R" || argument == "--recursive")
                recursive = true;
            else if (argument == "-E" || argument == "--extended-regexp")
                extended = true;
            else if (argument == "-F" || argument == "--fixed-strings")
                fixedStrings = true;
            else if (argument == "-i" || argument == "--ignore-case")
                ignoreCase = true;
            else
                // A flag the native capability does not serve: no equivalence is
                // claimed rather than guessed.
                return;

            continue;
        }

        if (havePattern)
            targets.push_back(argument);
        else
        {
            pattern = argument;
            havePattern = true;
        }
    }

    if (!havePattern || pattern.empty())
        return;

    // Exactly one target: the file, or the directory searched. A missing target
    // searches standard input, which this capability does not serve, and two
    // positional targets are not one search.
    if (targets.size() != 1)
        return;

    output.recognized = true;
    output.pattern = pattern;
    output.path = targets[0];
    output.regex = extended && !fixedStrings;
    output.caseSensitive = !ignoreCase;
    output.presentation = countOnly ? searchPresentationCount : searchPresentationCompact;

    (void)recursive;
}

// The unambiguous single-source read one plain command segment establishes. Every
// argument must be a literal word — never a substitution — and the argument shape
// must match a recognized acquisition exactly. Nothing outside these shapes is
// recognized, and no command is recognized merely because its text contains the
// name of a native-equivalent utility. A range bound that could not be established
// reliably stays zero: absence is never invented.
void recognizeReadEquivalent(const std::vector<ShellToken>& segment, SourceAcquisition& acquisition)
{
    if (segment.empty())
        return;

    const ShellToken& program = segment.front();

    if (program.kind != ShellToken::Kind::Word)
        return;

    std::vector<std::string> arguments;

    for (std::size_t i = 1; i < segment.size(); ++i)
    {
        // A substitution is never a plain literal argument: nothing is recognized
        // over it.
        if (segment[i].kind != ShellToken::Kind::Word)
            return;

        arguments.push_back(segment[i].text);
    }

    const std::string& name = program.text;

    if (name == "cat" && arguments.size() == 1)
    {
        // The whole file: the requested range is unbounded.
        acquisition.established = true;
        acquisition.path = arguments[0];
        acquisition.startLine = 1;
        acquisition.endLine = 0;
        return;
    }

    if (name == "head" && arguments.size() == 3 && arguments[0] == "-n")
    {
        std::int64_t count = 0;

        if (!parsePositiveInteger(arguments[1], count) || count == 0)
            return;

        acquisition.established = true;
        acquisition.path = arguments[2];
        acquisition.startLine = 1;
        acquisition.endLine = count;
        return;
    }

    if (name == "tail" && arguments.size() == 3 && arguments[0] == "-n")
    {
        std::int64_t count = 0;

        if (!parsePositiveInteger(arguments[1], count) || count == 0)
            return;

        // The last N lines are requested, but their absolute position depends on the
        // file's length, which this command does not establish. The range stays
        // unbounded rather than invented.
        acquisition.established = true;
        acquisition.path = arguments[2];
        return;
    }

    if (name == "sed" && arguments.size() == 3 && arguments[0] == "-n")
    {
        std::int64_t start = 0;
        std::int64_t end = 0;

        if (!parsePrintRange(arguments[1], start, end) || start > end)
            return;

        acquisition.established = true;
        acquisition.path = arguments[2];
        acquisition.startLine = start;
        acquisition.endLine = end;
        return;
    }
}

// The registered native operation and its usable arguments one plain segment
// establishes. A native operation that is not enabled is never claimed, so the
// command stays usable rather than being redirected to a capability the engine
// does not hold.
struct NativeClaim
{
    bool claimed = false;
    std::string operation;
    protocol::Value arguments;
};

void claimNativeEquivalence(const std::vector<ShellToken>& segment,
                           const NativePreferencePolicy& policy, NativeClaim& claim)
{
    if (segment.empty())
        return;

    const ShellToken& program = segment.front();

    if (program.kind != ShellToken::Kind::Word)
        return;

    std::vector<std::string> arguments;

    for (std::size_t i = 1; i < segment.size(); ++i)
    {
        if (segment[i].kind != ShellToken::Kind::Word)
            return;

        arguments.push_back(segment[i].text);
    }

    const std::string& name = program.text;

    if (policy.fileReadEnabled)
    {
        if (name == "cat" && arguments.size() == 1)
        {
            claim.claimed = true;
            claim.operation = nativeReadOperation;
            claim.arguments = nativeReadArguments(arguments[0], 0, 0);
            return;
        }

        if ((name == "head" || name == "tail") && arguments.size() == 3 &&
            arguments[0] == "-n")
        {
            std::int64_t count = 0;

            if (!parsePositiveInteger(arguments[1], count) || count == 0)
                return;

            claim.claimed = true;
            claim.operation = nativeReadOperation;

            if (name == "head")
                claim.arguments = nativeReadArguments(arguments[2], 0, count);
            else
                claim.arguments = nativeReadArguments(arguments[2], count, 0);

            return;
        }

        if (name == "sed" && arguments.size() == 3 && arguments[0] == "-n")
        {
            std::int64_t start = 0;
            std::int64_t end = 0;

            if (!parsePrintRange(arguments[1], start, end) || start > end)
                return;

            claim.claimed = true;
            claim.operation = nativeReadOperation;
            claim.arguments = nativeReadArguments(arguments[2], start, end);
            return;
        }
    }

    if ((name == "grep" || name == "rg") && policy.fileSearchEnabled)
    {
        // The recognized plain search shapes of the improved native search
        // capability: ordinary searching, line-numbered enumeration, recursive
        // cross-file searching and count-only searching. A substituted argument
        // is never a plain literal search, so nothing is recognized over it.
        SearchRecognition recognition;

        recognizeSearchEquivalent(arguments, recognition);

        if (!recognition.recognized)
            return;

        claim.claimed = true;
        claim.operation = nativeSearchOperation;
        claim.arguments = nativeSearchArguments(recognition.pattern, recognition.path,
                                                recognition.regex, recognition.caseSensitive,
                                                recognition.presentation);
    }
}

}

std::string NativePreferencePolicy::modeName() const
{
    switch (mode)
    {
        case NativePreferenceMode::Off:
            return "off";
        case NativePreferenceMode::Advisory:
            return "advisory";
        case NativePreferenceMode::Redirect:
            return "redirect";
    }

    return "redirect";
}

bool NativePreferencePolicy::loadFromConfiguration(
    const configuration::Configuration& configuration, NativePreferencePolicy& output,
    std::string& message)
{
    message.clear();

    output.mode = NativePreferenceMode::Redirect;
    output.fileReadEnabled = true;
    output.fileSearchEnabled = true;

    std::string disposition;

    if (!configuration.optionalString("bash.nativePreference", "redirect", disposition,
                                     message))
        return false;

    if (disposition == "off")
        output.mode = NativePreferenceMode::Off;
    else if (disposition == "advisory")
        output.mode = NativePreferenceMode::Advisory;
    else if (disposition == "redirect")
        output.mode = NativePreferenceMode::Redirect;
    else
    {
        message = "bash.nativePreference must be one of off, advisory or redirect";
        return false;
    }

    if (!configuration.optionalBoolean("bash.nativeFileReadEnabled", true,
                                      output.fileReadEnabled, message))
        return false;

    if (!configuration.optionalBoolean("bash.nativeFileSearchEnabled", true,
                                      output.fileSearchEnabled, message))
        return false;

    return true;
}

// The single-source acquisition one command establishes, recognized identically for
// every configured disposition and for every target filename. Only one plain
// command with no shell operator establishes one source acquisition: a pipeline,
// a chain, a redirection or an unclassifiable command establishes none.
SourceAcquisition recognizeSourceAcquisition(const std::string& command)
{
    SourceAcquisition acquisition;

    const CommandAnalysis analysis = analyzeCommand(command);

    if (!analysis.classified)
        return acquisition;

    for (const ShellToken& token : analysis.tokens)
        if (token.kind == ShellToken::Kind::Operator)
            return acquisition;

    recognizeReadEquivalent(analysis.tokens, acquisition);

    return acquisition;
}

CommandAnalysis analyzeCommand(const std::string& text)
{
    CommandAnalysis analysis;

    std::string word;
    bool haveWord = false;
    bool wordQuoted = false;

    const std::size_t n = text.size();
    std::size_t i = 0;

    auto flushWord = [&]() {
        if (haveWord)
        {
            ShellToken token;
            token.kind = ShellToken::Kind::Word;
            token.text = word;
            token.quoted = wordQuoted;
            analysis.tokens.push_back(token);
            word.clear();
            haveWord = false;
            wordQuoted = false;
        }
    };

    while (i < n)
    {
        const char c = text[i];

        if (isWhitespaceChar(c))
        {
            flushWord();
            ++i;
            continue;
        }

        // Single quotes: fully literal until the closing quote.
        if (c == '\'')
        {
            const std::size_t closing = text.find('\'', i + 1);

            if (closing == std::string::npos)
            {
                analysis.classified = false;
                analysis.unparseable = "an unterminated single quote was read";
                return analysis;
            }

            word.append(text, i + 1, closing - i - 1);
            haveWord = true;
            wordQuoted = true;
            i = closing + 1;
            continue;
        }

        // Double quotes: literal until the closing quote. A backslash escapes
        // the next character inside them; otherwise it is literal.
        if (c == '"')
        {
            std::size_t j = i + 1;
            bool closed = false;

            while (j < n)
            {
                if (text[j] == '"')
                {
                    closed = true;
                    ++j;
                    break;
                }

                if (text[j] == '\\' && j + 1 < n &&
                    (text[j + 1] == '"' || text[j + 1] == '$' || text[j + 1] == '`' ||
                     text[j + 1] == '\\' || text[j + 1] == '\n'))
                {
                    word.push_back(text[j + 1]);
                    j += 2;
                    continue;
                }

                word.push_back(text[j]);
                ++j;
            }

            if (!closed)
            {
                analysis.classified = false;
                analysis.unparseable = "an unterminated double quote was read";
                return analysis;
            }

            haveWord = true;
            wordQuoted = true;
            i = j;
            continue;
        }

        // A backslash outside quotes escapes the next character literally.
        if (c == '\\')
        {
            if (i + 1 >= n)
            {
                word.push_back('\\');
                haveWord = true;
                wordQuoted = true;
                ++i;
                continue;
            }

            word.push_back(text[i + 1]);
            haveWord = true;
            wordQuoted = true;
            i += 2;
            continue;
        }

        // A command or brace substitution is read as shell syntax, never an
        // operator.
        if (c == '$' && i + 1 < n && (text[i + 1] == '(' || text[i + 1] == '{'))
        {
            flushWord();

            const char open = text[i + 1];
            const char close = (open == '(') ? ')' : '}';
            std::size_t end = 0;

            if (!scanSubstitution(text, i, open, close, end))
            {
                analysis.classified = false;
                analysis.unparseable = "an unclosed command substitution was read";
                return analysis;
            }

            ShellToken token;
            token.kind = ShellToken::Kind::Substitution;
            token.text = text.substr(i, end - i);
            analysis.tokens.push_back(token);
            i = end;
            continue;
        }

        const OperatorMatch match = matchOperatorAt(text, i);

        if (match.matched)
        {
            flushWord();

            ShellToken token;
            token.kind = ShellToken::Kind::Operator;
            token.text = match.text;
            analysis.tokens.push_back(token);

            switch (match.klass)
            {
                case OperatorClass::Chain:
                    analysis.chained = true;
                    break;
                case OperatorClass::Pipeline:
                    analysis.pipelined = true;
                    break;
                case OperatorClass::Background:
                    analysis.backgrounded = true;
                    break;
                case OperatorClass::Redirection:
                    analysis.redirected = true;
                    break;
                default:
                    break;
            }

            i += match.length;
            continue;
        }

        word.push_back(c);
        haveWord = true;
        ++i;
    }

    flushWord();

    // Segment programs: the first literal or substituted word of each segment
    // separated by a segment-separating operator. An empty segment is a
    // classification failure, refused conservatively rather than accommodated.
    std::vector<std::vector<ShellToken>> segments;
    std::vector<ShellToken> current;

    for (const ShellToken& token : analysis.tokens)
    {
        if (token.kind == ShellToken::Kind::Operator && isSegmentSeparator(token.text))
        {
            segments.push_back(current);
            current.clear();
            continue;
        }

        current.push_back(token);
    }

    segments.push_back(current);

    for (const std::vector<ShellToken>& segment : segments)
    {
        bool hasProgram = false;

        for (const ShellToken& token : segment)
            if (token.kind == ShellToken::Kind::Word ||
                token.kind == ShellToken::Kind::Substitution)
            {
                analysis.segmentPrograms.push_back(token.text);
                hasProgram = true;
                break;
            }

        if (!hasProgram)
        {
            analysis.classified = false;
            analysis.unparseable = "an empty command segment was read";
            return analysis;
        }
    }

    // `sleep` is artificial waiting; nohup and disown leave work outside the
    // managed invocation; shell wrappers and eval circumvent the policy.
    for (const std::string& program : analysis.segmentPrograms)
    {
        if (program == "sleep")
            analysis.sleepCommand = true;

        if (program == "nohup" || program == "disown")
            analysis.backgrounded = true;

        if (program == "sh" || program == "bash" || program == "zsh" ||
            program == "ksh" || program == "dash" || program == "eval")
            analysis.shellWrapper = true;
    }

    return analysis;
}

CommandDecision evaluateCommand(const std::string& command,
                               const NativePreferencePolicy& policy)
{
    CommandDecision decision;

    if (command.empty())
    {
        decision.allowed = false;
        decision.reason = "a non-empty command is required";
        return decision;
    }

    const CommandAnalysis analysis = analyzeCommand(command);

    if (!analysis.classified)
    {
        decision.allowed = false;
        decision.reason = "the command could not be classified conservatively ("
                          + analysis.unparseable + "); nothing was run";
        return decision;
    }

    if (analysis.chained)
    {
        decision.allowed = false;
        decision.reason = "chained commands are not permitted in one managed invocation; "
                          "run each command as its own bash.run invocation. Nothing was run.";
        return decision;
    }

    if (analysis.pipelined)
    {
        decision.allowed = false;
        decision.reason = "pipelines are not permitted in one managed invocation; use "
                          "dependent bash.run invocations in one persistent session. "
                          "Nothing was run.";
        return decision;
    }

    if (analysis.redirected)
    {
        decision.allowed = false;
        decision.reason = "shell redirection is not permitted; stdout and stderr are "
                          "captured and reported separately. Nothing was run.";
        return decision;
    }

    if (analysis.sleepCommand)
    {
        decision.allowed = false;
        decision.reason = "sleep-based artificial waiting is not permitted; the engine "
                          "delivers completion through its event-driven path. Nothing was run.";
        return decision;
    }

    if (analysis.backgrounded)
    {
        decision.allowed = false;
        decision.reason = "unmanaged background execution is not permitted; a managed "
                          "invocation runs one foreground command to completion. "
                          "Nothing was run.";
        return decision;
    }

    if (analysis.shellWrapper)
    {
        decision.allowed = false;
        decision.reason = "shell wrappers and artificial indirection are not permitted; "
                          "they circumvent the managed execution policy. Nothing was run.";
        return decision;
    }

    // Native capability preference. The equivalence claim is established over one
    // plain command segment and the configured disposition decides what happens
    // with it. Nothing is silently translated and executed as a different
    // operation, and no repetition threshold precedes a redirect of an unambiguous
    // native-equivalent operation.
    std::vector<ShellToken> segment;

    for (const ShellToken& token : analysis.tokens)
    {
        if (token.kind == ShellToken::Kind::Operator)
            continue;

        segment.push_back(token);
    }

    NativeClaim claim;

    claimNativeEquivalence(segment, policy, claim);

    if (!claim.claimed)
        return decision;

    decision.operation = claim.operation;
    decision.arguments = claim.arguments;

    const std::string mechanism = claim.operation == nativeReadOperation
        ? "Native file reading is the preferred mechanism for source inspection."
        : "Native file searching is the preferred mechanism for source discovery:"
          " compact presentation returns line-numbered matching lines grouped under"
          " each canonical file identity, count presentation returns matching-line"
          " and occurrence counts per file, and a directory path searches recursively"
          " across files while additionally respecting .gitignore rules.";

    if (policy.mode == NativePreferenceMode::Redirect)
    {
        decision.allowed = false;
        decision.reason = "Native capability preference: this command is an unambiguous"
            " equivalent of the registered " + claim.operation + " capability. No command"
            " was executed. " + mechanism + " Use " + claim.operation + " with arguments "
            + claim.arguments.serialize() + ".";
        return decision;
    }

    if (policy.mode == NativePreferenceMode::Advisory)
    {
        decision.guidance = "Native capability preference: this command is an unambiguous"
            " equivalent of the registered " + claim.operation + " capability. The command"
            " was executed as requested; nothing was translated or substituted. "
            + mechanism + " " + claim.operation + " with arguments "
            + claim.arguments.serialize() + " is its native equivalent.";
    }

    return decision;
}

}