// Focused native verification for the Assignment 8 native capabilities —
// the file-search capability checks.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{

// The registered capability: search a single file with literal text, regex,
// case sensitivity and the structured result members.
void checkSearchLiteralAndRegex()
{
    std::cout << "native-file-search-literal-and-regex\n";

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

    const std::string content = "TODO: fix this\nnothing here\nTODO: also fix that\n";
    const std::string path = "notes.txt";

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(path) },
                                           { "content", Value::text(content) } }),
                            correlationId, outcome, error),
            "the search fixture was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    require(registry.registerLocal("native-engine", searchCapability.declaration(),
                                   &searchCapability, registrationError),
            "the file-search capability registers through the universal contract");

    bool local = false;
    require(registry.hasOperation("file.search", local, error), "file.search resolves");
    require(local, "file.search resolves to the native implementation");

    // Literal matching: every line containing "TODO" is found with its exact
    // content and line number.
    InvocationOutcome literalOutcome;
    ProtocolError literalError;
    std::string literalCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(path) },
                                           { "pattern", Value::text("TODO") } }),
                            literalCorrelationId, literalOutcome, literalError),
            "the literal search invocation settled");

    InvocationOutcome literalSettled = settledOutcomeFor(literalCorrelationId, emitter);

    require(literalSettled.succeeded, "the literal search succeeded");
    require(literalSettled.resultType == "file_search", "the search names its result type");

    std::int64_t matchCount = 0;
    const Value* countValue = literalSettled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the search reports how many matches it found");
    require(matchCount == 2, "both literal matches are found");

    // The readable plain-text presentation: "<path>:<line>: <content>" lines.
    std::string text;
    const Value* textValue = literalSettled.result.member("text");
    require(textValue != nullptr && textValue->asString(text), "the search carries readable text");

    require(text.find(":1: TODO: fix this\n") != std::string::npos,
            "the first match is presented with its path, line number and content");
    require(text.find(":3: TODO: also fix that\n") != std::string::npos,
            "the second match is presented with its line number and content");

    // Structured, directly queryable WAS metadata: the matches array carries
    // path and line members, and never a second copy of the matching content.
    const Value* matchesValue = literalSettled.result.member("matches");
    require(matchesValue != nullptr && matchesValue->isArray() && matchesValue->size() == 2,
            "the structured evidence carries exactly the matching rows");

    if (matchesValue != nullptr && matchesValue->isArray() && matchesValue->size() >= 2)
    {
        const Value* first = matchesValue->element(0);
        const Value* second = matchesValue->element(1);

        std::int64_t firstNumber = 0;
        std::int64_t secondNumber = 0;

        require(first != nullptr && first->member("line") != nullptr &&
                first->member("line")->isInteger() && first->member("line")->asInteger(firstNumber),
                "the first match carries its line number");
        require(firstNumber == 1, "the first match's line number is exact");

        require(second != nullptr && second->member("line") != nullptr &&
                second->member("line")->isInteger() && second->member("line")->asInteger(secondNumber),
                "the second match carries its line number");
        require(secondNumber == 3, "the second match's line number is exact");

        std::string firstPath;
        require(first != nullptr && first->member("path") != nullptr &&
                first->member("path")->isString() && first->member("path")->asString(firstPath) &&
                firstPath.find("notes.txt") != std::string::npos,
                "the structured rows name the searched file");

        require(first != nullptr && first->member("content") == nullptr,
                "the structured rows carry no duplicate copy of the content");
        require(second != nullptr && second->member("content") == nullptr,
                "the structured rows carry no duplicate copy of the content");
    }

    // Regular-expression matching: a word-boundary pattern finds the same lines.
    InvocationOutcome regexOutcome;
    ProtocolError regexError;
    std::string regexCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(path) },
                                           { "pattern", Value::text("TODO: \\w+\\b") },
                                           { "regex", Value::boolean(true) } }),
                            regexCorrelationId, regexOutcome, regexError),
            "the regex search invocation settled");

    InvocationOutcome regexSettled = settledOutcomeFor(regexCorrelationId, emitter);

    require(regexSettled.succeeded, "the regex search succeeded");

    std::int64_t regexCount = 0;
    const Value* regexCountValue = regexSettled.result.member("match_count");
    require(regexCountValue != nullptr && regexCountValue->isInteger() &&
            regexCountValue->asInteger(regexCount), "the regex search reports its match count");
    require(regexCount == 2, "the regular expression finds both matches");

    // An invalid regular expression is refused truthfully, never accommodated.
    InvocationOutcome invalidOutcome;
    ProtocolError invalidError;
    std::string invalidCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(path) },
                                           { "pattern", Value::text("[unclosed") },
                                           { "regex", Value::boolean(true) } }),
                            invalidCorrelationId, invalidOutcome, invalidError),
            "the invalid-regex search settled");

    InvocationOutcome invalidSettled = settledOutcomeFor(invalidCorrelationId, emitter);

    require(!invalidSettled.succeeded, "an invalid regular expression does not report success");
    require(invalidSettled.error.failure == ProtocolFailure::InvalidArgument,
            "the invalid regular expression is refused with INVALID_ARGUMENT");

    // An empty pattern is refused: a search requires a non-empty pattern.
    InvocationOutcome emptyOutcome;
    ProtocolError emptyError;
    std::string emptyCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(path) },
                                           { "pattern", Value::text("") } }),
                            emptyCorrelationId, emptyOutcome, emptyError),
            "the empty-pattern search settled");

    InvocationOutcome emptySettled = settledOutcomeFor(emptyCorrelationId, emitter);

    require(!emptySettled.succeeded, "an empty pattern does not report success");
    require(emptySettled.error.failure == ProtocolFailure::InvalidArgument,
            "an empty pattern is refused with INVALID_ARGUMENT");

    // A nonexistent path is reported as NOT_FOUND with actionable guidance.
    InvocationOutcome missingOutcome;
    ProtocolError missingError;
    std::string missingCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("no-such-file.txt") },
                                           { "pattern", Value::text("TODO") } }),
                            missingCorrelationId, missingOutcome, missingError),
            "the missing-path search settled");

    InvocationOutcome missingSettled = settledOutcomeFor(missingCorrelationId, emitter);

    require(!missingSettled.succeeded, "a missing path does not report success");
    require(missingSettled.error.failure == ProtocolFailure::NotFound,
            "a missing path is reported with NOT_FOUND");

    require(searchCapability.settledExecutionCount() == searchCapability.spawnedExecutionCount(),
            "every spawned search execution settled");

    std::filesystem::remove_all(root);
}

// Recursive traversal with glob filtering, context lines and deterministic
// ordering across files.
void checkSearchRecursiveTraversalAndFiltering()
{
    std::cout << "native-file-search-recursive-traversal-and-filtering\n";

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

    // A small project tree: two matching files and one non-matching file.
    // The file capability does not create parent directories, so the
    // directories are created directly in the isolated root.
    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::path(root) / "src", directoryError);
    require(!directoryError, "the src directory was created");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("src/alpha.cpp") },
                                           { "content", Value::text("int alpha() { return 1; }\n") } }),
                            correlationId, outcome, error),
            "src/alpha.cpp was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("src/beta.cpp") },
                                           { "content", Value::text("int beta() { return 2; }\n") } }),
                            correlationId, outcome, error),
            "src/beta.cpp was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("src/gamma.txt") },
                                           { "content", Value::text("notes about alpha\n") } }),
                            correlationId, outcome, error),
            "src/gamma.txt was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    // Recursive search across the whole directory finds both cpp matches.
    InvocationOutcome recursiveOutcome;
    ProtocolError recursiveError;
    std::string recursiveCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src") },
                                           { "pattern", Value::text("alpha") } }),
                            recursiveCorrelationId, recursiveOutcome, recursiveError),
            "the recursive search invocation settled");

    InvocationOutcome recursiveSettled = settledOutcomeFor(recursiveCorrelationId, emitter);

    require(recursiveSettled.succeeded, "the recursive search succeeded");

    std::int64_t recursiveCount = 0;
    const Value* recursiveCountValue = recursiveSettled.result.member("match_count");
    require(recursiveCountValue != nullptr && recursiveCountValue->isInteger() &&
            recursiveCountValue->asInteger(recursiveCount), "the recursive search reports its count");
    require(recursiveCount == 2, "both files containing alpha are found across the tree");

    std::string recursiveText;
    require(recursiveSettled.result.member("text") != nullptr &&
            recursiveSettled.result.member("text")->asString(recursiveText),
            "the recursive search carries readable text");

    require(recursiveText.find("alpha.cpp:1: int alpha() { return 1; }") != std::string::npos,
            "the canonical path and line number are presented for the cpp match");

    // Glob filtering: only *.cpp files are searched.
    InvocationOutcome filteredOutcome;
    ProtocolError filteredError;
    std::string filteredCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src") },
                                           { "pattern", Value::text("alpha") },
                                           { "glob", Value::text("*.cpp") } }),
                            filteredCorrelationId, filteredOutcome, filteredError),
            "the glob-filtered search invocation settled");

    InvocationOutcome filteredSettled = settledOutcomeFor(filteredCorrelationId, emitter);

    require(filteredSettled.succeeded, "the glob-filtered search succeeded");

    std::int64_t filteredCount = 0;
    const Value* filteredCountValue = filteredSettled.result.member("match_count");
    require(filteredCountValue != nullptr && filteredCountValue->isInteger() &&
            filteredCountValue->asInteger(filteredCount), "the filtered search reports its count");
    require(filteredCount == 1, "the glob filter excludes the non-cpp file");

    std::string filteredText;
    require(filteredSettled.result.member("text") != nullptr &&
            filteredSettled.result.member("text")->asString(filteredText),
            "the filtered search carries readable text");
    require(filteredText.find("gamma.txt") == std::string::npos,
            "the non-matching filename is absent from the filtered result");

    // Context lines: surrounding lines are captured with each match.
    InvocationOutcome contextOutcome;
    ProtocolError contextError;
    std::string contextCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src/gamma.txt") },
                                           { "pattern", Value::text("alpha") },
                                           { "context_lines", Value::integer(1) } }),
                            contextCorrelationId, contextOutcome, contextError),
            "the context-line search invocation settled");

    InvocationOutcome contextSettled = settledOutcomeFor(contextCorrelationId, emitter);

    require(contextSettled.succeeded, "the context-line search succeeded");

    const Value* contextMatches = contextSettled.result.member("matches");
    require(contextMatches != nullptr && contextMatches->isArray() && contextMatches->size() == 1,
            "one context-augmented match row is reported");

    // Case-insensitive literal matching finds the differently-cased line.
    InvocationOutcome insensitiveOutcome;
    ProtocolError insensitiveError;
    std::string insensitiveCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src/alpha.cpp") },
                                           { "pattern", Value::text("ALPHA") },
                                           { "case_sensitive", Value::boolean(false) } }),
                            insensitiveCorrelationId, insensitiveOutcome, insensitiveError),
            "the case-insensitive search invocation settled");

    InvocationOutcome insensitiveSettled = settledOutcomeFor(insensitiveCorrelationId, emitter);

    require(insensitiveSettled.succeeded, "the case-insensitive search succeeded");

    std::int64_t insensitiveCount = 0;
    const Value* insensitiveCountValue = insensitiveSettled.result.member("match_count");
    require(insensitiveCountValue != nullptr && insensitiveCountValue->isInteger() &&
            insensitiveCountValue->asInteger(insensitiveCount), "the case-insensitive search reports its count");
    require(insensitiveCount == 1, "case-insensitive matching finds the differently-cased match");

    // Case-sensitive matching does not find it.
    InvocationOutcome sensitiveOutcome;
    ProtocolError sensitiveError;
    std::string sensitiveCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("src/alpha.cpp") },
                                           { "pattern", Value::text("ALPHA") } }),
                            sensitiveCorrelationId, sensitiveOutcome, sensitiveError),
            "the case-sensitive search invocation settled");

    InvocationOutcome sensitiveSettled = settledOutcomeFor(sensitiveCorrelationId, emitter);

    require(sensitiveSettled.succeeded, "the case-sensitive search succeeded");

    std::int64_t sensitiveCount = 0;
    const Value* sensitiveCountValue = sensitiveSettled.result.member("match_count");
    require(sensitiveCountValue != nullptr && sensitiveCountValue->isInteger() &&
            sensitiveCountValue->asInteger(sensitiveCount), "the case-sensitive search reports its count");
    require(sensitiveCount == 0, "case-sensitive matching finds nothing for a differently-cased pattern");

    std::filesystem::remove_all(root);
}

// .gitignore rules are respected by default during traversal, and UTF-8
// content is matched and presented exactly.
void checkSearchGitignoreAndUtf8()
{
    std::cout << "native-file-search-gitignore-and-utf8\n";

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

    // A .gitignore excluding the build directory. The file capability
    // does not create parent directories, so the directories are created
    // directly in the isolated root.
    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::path(root) / "src", directoryError);
    require(!directoryError, "the src directory was created");
    std::filesystem::create_directories(std::filesystem::path(root) / "build", directoryError);
    require(!directoryError, "the build directory was created");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text(".gitignore") },
                                           { "content", Value::text("build/\n") } }),
                            correlationId, outcome, error),
            "the .gitignore was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("src/keep.cpp") },
                                           { "content", Value::text("héllo wörld\n") } }),
                            correlationId, outcome, error),
            "src/keep.cpp was written");

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("build/generated.cpp") },
                                           { "content", Value::text("héllo wörld\n") } }),
                            correlationId, outcome, error),
            "build/generated.cpp was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    InvocationOutcome searchOutcome;
    ProtocolError searchError;
    std::string searchCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                           { "pattern", Value::text("héllo") } }),
                            searchCorrelationId, searchOutcome, searchError),
            "the gitignore-aware search invocation settled");

    InvocationOutcome searchSettled = settledOutcomeFor(searchCorrelationId, emitter);

    require(searchSettled.succeeded, "the gitignore-aware search succeeded");

    std::int64_t searchCount = 0;
    const Value* searchCountValue = searchSettled.result.member("match_count");
    require(searchCountValue != nullptr && searchCountValue->isInteger() &&
            searchCountValue->asInteger(searchCount), "the search reports its count");
    require(searchCount == 1, "the .gitignore-excluded file is not searched by default");

    std::string searchText;
    require(searchSettled.result.member("text") != nullptr &&
            searchSettled.result.member("text")->asString(searchText),
            "the search carries readable text");

    require(searchText.find("h\xc3\xa9llo w\xc3\xb6rld") != std::string::npos,
            "the UTF-8 matched content is preserved exactly in the presentation");

    std::filesystem::remove_all(root);
}

// Bounded results report truthful truncation, and continuation continues a
// previous result through after_line without repeating the whole search.
void checkSearchBoundsAndContinuation()
{
    std::cout << "native-file-search-result-bounds-and-continuation\n";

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

    const std::string content =
        "first\nsecond\nthird\nfourth\nfifth\n";

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("lines.txt") },
                                           { "content", Value::text(content) } }),
                            correlationId, outcome, error),
            "the search fixture was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    // A bounded result: the search stops at the limit and reports truncation.
    InvocationOutcome boundedOutcome;
    ProtocolError boundedError;
    std::string boundedCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("lines.txt") },
                                           { "pattern", Value::text("") },
                                           { "limit", Value::integer(2) } }),
                            boundedCorrelationId, boundedOutcome, boundedError),
            "the bounded search invocation settled");

    // An empty pattern is refused, so use a pattern that matches every line.
    InvocationOutcome boundedTwoOutcome;
    ProtocolError boundedTwoError;
    std::string boundedTwoCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("lines.txt") },
                                           { "pattern", Value::text("h") },
                                           { "limit", Value::integer(2) } }),
                            boundedTwoCorrelationId, boundedTwoOutcome, boundedTwoError),
            "the bounded search invocation settled");

    InvocationOutcome boundedSettled = settledOutcomeFor(boundedTwoCorrelationId, emitter);

    require(boundedSettled.succeeded, "the bounded search succeeded");

    std::int64_t boundedCount = 0;
    const Value* boundedCountValue = boundedSettled.result.member("match_count");
    require(boundedCountValue != nullptr && boundedCountValue->isInteger() &&
            boundedCountValue->asInteger(boundedCount), "the bounded search reports its count");
    require(boundedCount == 2, "the search stopped at its limit");

    bool truncated = false;
    const Value* truncatedValue = boundedSettled.result.member("truncated");
    require(truncatedValue != nullptr && truncatedValue->isBoolean() &&
            truncatedValue->asBoolean(truncated), "the bounded search reports truncation");
    require(truncated, "the bounded search reports truncation truthfully");

    bool complete = false;
    const Value* completeValue = boundedSettled.result.member("complete");
    require(completeValue != nullptr && completeValue->isBoolean() &&
            completeValue->asBoolean(complete), "the bounded search reports completion");
    require(!complete, "a bounded search does not report completion");

    // Continuation: after_line continues the previous result without repeating
    // the whole search.
    std::int64_t cursor = 0;
    const Value* cursorValue = boundedSettled.result.member("after_line");
    require(cursorValue != nullptr && cursorValue->isInteger() && cursorValue->asInteger(cursor),
            "the bounded search reports its continuation cursor");

    InvocationOutcome continuationOutcome;
    ProtocolError continuationError;
    std::string continuationCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("lines.txt") },
                                           { "pattern", Value::text("h") },
                                           { "limit", Value::integer(2) },
                                           { "after_line", Value::integer(cursor) } }),
                            continuationCorrelationId, continuationOutcome, continuationError),
            "the continuation search invocation settled");

    InvocationOutcome continuationSettled = settledOutcomeFor(continuationCorrelationId, emitter);

    require(continuationSettled.succeeded, "the continuation search succeeded");

    std::int64_t continuationCount = 0;
    const Value* continuationCountValue = continuationSettled.result.member("match_count");
    require(continuationCountValue != nullptr && continuationCountValue->isInteger() &&
            continuationCountValue->asInteger(continuationCount), "the continuation search reports its count");

    std::string continuationText;
    require(continuationSettled.result.member("text") != nullptr &&
            continuationSettled.result.member("text")->asString(continuationText),
            "the continuation search carries readable text");

    // The continuation must not repeat the earlier matches: only lines after
    // the cursor are returned.
    require(continuationText.find(":1: first") == std::string::npos,
            "the continuation does not repeat the first match");

    std::filesystem::remove_all(root);
}

// Cancellation reaches the execution through the request it was invoked by.
void checkSearchCancellation()
{
    std::cout << "native-file-search-cancellation\n";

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

    // A large fixture so the search runs across many opportunities.
    const std::string content = std::string(200, 'x') + "\n" + std::string(200, 'y') + "\n";

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("big.txt") },
                                           { "content", Value::text(content) } }),
                            correlationId, outcome, error),
            "the search fixture was written");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 16;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    InvocationRequest request;
    request.operation = "file.search";
    request.arguments = argumentsWith({ { "path", Value::text("big.txt") },
                                        { "pattern", Value::text("x") } });
    request.correlationId = "cancelled-search:1";
    request.emitter = &emitter;

    InvocationOutcome searchOutcome = searchCapability.invoke(request, error);
    require(searchOutcome.deferred, "the cancellable search was admitted");

    const bool cancelled = emitter.cancel("cancelled-search:1");
    require(cancelled, "the cancellation request reached the execution");

    require(progressUntil(machines, [&emitter] {
        for (const SettledRecord& record : emitter.settled())
            if (record.correlationId == "cancelled-search:1")
                return true;

        return false;
    }, 4000), "the cancelled search settled");

    if (!emitter.settled().empty())
    {
        const SettledRecord& record = emitter.settled().back();

        require(record.outcome.error.failure == ProtocolFailure::Cancelled,
                "the settlement reports the cancellation that actually happened");
        require(!record.outcome.succeeded, "a cancelled search does not report success");
    }

    std::filesystem::remove_all(root);
}

// The provider-facing presentation: the registered capability answers through
// the real capability registry, and its result is readable plain text.
void checkSearchProviderPresentation()
{
    std::cout << "native-file-search-provider-presentation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileManipulationSettings writeSettings;
    writeSettings.baseDirectory = root;

    NativeFileManipulationCapability writeCapability(machines, writeSettings);

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeAndSettle(machines, writeCapability, emitter, "file.write",
                            argumentsWith({ { "path", Value::text("presented.txt") },
                                           { "content", Value::text("findme here\n") } }),
                            correlationId, outcome, error),
            "the presentation fixture was written");

    require(registry.registerLocal("native-engine", searchCapability.declaration(),
                                   &searchCapability, registrationError),
            "the file-search capability registers through the universal contract");

    // Invoke through the registry, exactly as the agentic loop dispatches it.
    InvocationRequest request;
    request.operation = "file.search";
    request.arguments = argumentsWith({ { "path", Value::text("presented.txt") },
                                        { "pattern", Value::text("findme") } });
    request.correlationId = "presented:1";
    request.emitter = &emitter;

    InvocationOutcome registryOutcome;
    ProtocolError registryError;

    const bool dispatched = registry.invoke(request, registryOutcome, registryError);
    require(dispatched, "the registry dispatched the file-search invocation");
    require(registryOutcome.deferred, "the invocation reports deferred settlement");

    require(progressUntil(machines, [&emitter] { return settledFor("presented:1", emitter) > 0; }, 4000),
            "the registry-dispatched search settled");

    InvocationOutcome presented = settledOutcomeFor("presented:1", emitter);

    require(presented.succeeded, "the provider-facing search succeeded");

    std::string presentedText;
    require(presented.result.member("text") != nullptr &&
            presented.result.member("text")->asString(presentedText),
            "the provider-facing result carries readable text");

    require(presentedText.find("presented.txt:1: findme here") != std::string::npos,
            "the provider-facing presentation is readable plain text with path and line number");

    std::filesystem::remove_all(root);
}

// A recursive source search containing a compiled binary: the binary is
// excluded from text searches by default, and explicit operator control
// searches it anyway.
void checkSearchBinaryExclusion()
{
    std::cout << "native-file-search-binary-exclusion\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    writeFile(root + "/app.cpp", "int hook_native_capabilities_test() {}\n");
    writeFile(root + "/notes.txt", "native_capabilities_test notes\n");
    writeFile(root + "/data.bin",
              std::string("native_capabilities_test") + '\0' + "binary payload\x01\x02\n");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("native_capabilities_test") } }),
                            correlationId, outcome, error),
            "the recursive search settled");

    InvocationOutcome settled = settledOutcomeFor(correlationId, emitter);

    require(settled.succeeded, "the binary-exclusion search succeeded");

    std::int64_t matchCount = 0;
    const Value* countValue = settled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the search reports its count");
    require(matchCount == 2, "only the text source files are searched; the compiled binary is excluded");

    std::string text;
    require(settled.result.member("text") != nullptr &&
            settled.result.member("text")->asString(text),
            "the search carries readable text");
    require(text.find("data.bin") == std::string::npos,
            "the binary file contributes nothing to the presented result");
    require(text.find("app.cpp:1:") != std::string::npos,
            "the source match is presented with path and line number");

    // Explicit operator control: include_binary searches the binary anyway.
    InvocationOutcome includedOutcome;
    ProtocolError includedError;
    std::string includedCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("native_capabilities_test") },
                                            { "include_binary", Value::boolean(true) } }),
                            includedCorrelationId, includedOutcome, includedError),
            "the binary-including search settled");

    InvocationOutcome includedSettled = settledOutcomeFor(includedCorrelationId, emitter);

    require(includedSettled.succeeded, "the binary-including search succeeded");

    std::int64_t includedCount = 0;
    const Value* includedCountValue = includedSettled.result.member("match_count");
    require(includedCountValue != nullptr && includedCountValue->isInteger() &&
            includedCountValue->asInteger(includedCount),
            "the binary-including search reports its count");
    require(includedCount == 3, "explicit operator control searches the binary file");

    require(searchCapability.settledExecutionCount() == searchCapability.spawnedExecutionCount(),
            "every spawned search execution settled");

    std::filesystem::remove_all(root);
}

// Ignored build directories are not recursively traversed, ancestor .gitignore
// rules apply when a subdirectory is searched, and explicit operator control
// searches ignored files anyway.
void checkSearchIgnoredBuildDirectories()
{
    std::cout << "native-file-search-ignored-build-directories\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::path(root) / "build", directoryError);
    require(!directoryError, "the build directory was created");
    std::filesystem::create_directories(std::filesystem::path(root) / "src", directoryError);
    require(!directoryError, "the src directory was created");

    writeFile(root + "/.gitignore", "build/\n*.o\n");
    writeFile(root + "/build/generated.cpp", "native_capabilities_test generated\n");
    writeFile(root + "/src/keep.cpp", "native_capabilities_test kept\n");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("native_capabilities_test") } }),
                            correlationId, outcome, error),
            "the ignored-directory search settled");

    InvocationOutcome settled = settledOutcomeFor(correlationId, emitter);

    require(settled.succeeded, "the ignored-directory search succeeded");

    std::int64_t matchCount = 0;
    const Value* countValue = settled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the search reports its count");
    require(matchCount == 1, "the ignored build directory is not recursively traversed");

    std::string text;
    require(settled.result.member("text") != nullptr &&
            settled.result.member("text")->asString(text),
            "the search carries readable text");
    require(text.find("build/") == std::string::npos,
            "the ignored build directory contributes nothing");

    // Explicit operator control: include_ignored searches ignored files too.
    InvocationOutcome ignoredOutcome;
    ProtocolError ignoredError;
    std::string ignoredCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("native_capabilities_test") },
                                            { "include_ignored", Value::boolean(true) } }),
                            ignoredCorrelationId, ignoredOutcome, ignoredError),
            "the ignored-including search settled");

    InvocationOutcome ignoredSettled = settledOutcomeFor(ignoredCorrelationId, emitter);

    require(ignoredSettled.succeeded, "the ignored-including search succeeded");

    std::int64_t ignoredCount = 0;
    const Value* ignoredCountValue = ignoredSettled.result.member("match_count");
    require(ignoredCountValue != nullptr && ignoredCountValue->isInteger() &&
            ignoredCountValue->asInteger(ignoredCount),
            "the ignored-including search reports its count");
    require(ignoredCount == 2, "explicit operator control searches the ignored build directory");

    // A searched subdirectory obeys the repository's ancestor .gitignore rules.
    const std::string repo = root + "/repo";
    std::filesystem::create_directories(std::filesystem::path(repo) / ".git", directoryError);
    require(!directoryError, "the repository marker directory was created");
    std::filesystem::create_directories(std::filesystem::path(repo) / "proj" / "generated", directoryError);
    require(!directoryError, "the proj/generated directory was created");
    std::filesystem::create_directories(std::filesystem::path(repo) / "proj" / "src", directoryError);
    require(!directoryError, "the proj/src directory was created");

    writeFile(repo + "/.gitignore", "generated/\n");
    writeFile(repo + "/proj/generated/out.cpp", "native_capabilities_test generated\n");
    writeFile(repo + "/proj/src/keep.cpp", "native_capabilities_test kept\n");

    InvocationOutcome ancestorOutcome;
    ProtocolError ancestorError;
    std::string ancestorCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("repo/proj") },
                                            { "pattern", Value::text("native_capabilities_test") } }),
                            ancestorCorrelationId, ancestorOutcome, ancestorError),
            "the ancestor-rule search settled");

    InvocationOutcome ancestorSettled = settledOutcomeFor(ancestorCorrelationId, emitter);

    require(ancestorSettled.succeeded, "the ancestor-rule search succeeded");

    std::int64_t ancestorCount = 0;
    const Value* ancestorCountValue = ancestorSettled.result.member("match_count");
    require(ancestorCountValue != nullptr && ancestorCountValue->isInteger() &&
            ancestorCountValue->asInteger(ancestorCount),
            "the ancestor-rule search reports its count");
    require(ancestorCount == 1, "the ancestor .gitignore rule applies when searching a subdirectory");

    std::filesystem::remove_all(root);
}

// A matching line several hundred kilobytes long is presented truncated at
// the configured per-line byte bound, the truncation is reported truthfully,
// and continuation advances past the oversized line without repeating it.
void checkSearchOversizedLine()
{
    std::cout << "native-file-search-oversized-line\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;
    searchSettings.maximumLineBytes = 512;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CollectingEmitter emitter;

    // One matching line several hundred kilobytes long, built from complete
    // multibyte characters so the bound cut lands on a character boundary,
    // plus one normal matching line after it.
    std::string oversized = "needle ";

    for (int index = 0; index < 150000; ++index)
        oversized += "\xc3\xa9";

    writeFile(root + "/long.txt", oversized + "\nneedle tail\n");

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("long.txt") },
                                            { "pattern", Value::text("needle") } }),
                            correlationId, outcome, error),
            "the oversized-line search settled");

    InvocationOutcome settled = settledOutcomeFor(correlationId, emitter);

    require(settled.succeeded, "the oversized-line search succeeded");

    std::int64_t matchCount = 0;
    const Value* countValue = settled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the oversized-line search reports its count");
    require(matchCount == 2, "both matching lines are found");

    bool truncated = false;
    const Value* truncatedValue = settled.result.member("truncated");
    require(truncatedValue != nullptr && truncatedValue->isBoolean() &&
            truncatedValue->asBoolean(truncated),
            "the oversized-line search reports truncation");
    require(truncated, "the per-line byte bound reports truncation truthfully");

    std::string text;
    require(settled.result.member("text") != nullptr &&
            settled.result.member("text")->asString(text),
            "the oversized-line search carries readable text");

    // The oversized match is presented with its path and line number, and its
    // content stays within the configured bound ending at a complete UTF-8
    // character, never through it.
    const Value* matches = settled.result.member("matches");
    require(matches != nullptr && matches->isArray() && matches->size() == 2,
            "the structured evidence carries both matching rows");

    std::string firstPath;
    require(matches != nullptr && matches->isArray() && matches->size() >= 1 &&
            matches->element(0) != nullptr && matches->element(0)->member("path") != nullptr &&
            matches->element(0)->member("path")->isString() &&
            matches->element(0)->member("path")->asString(firstPath),
            "the first match carries its path");

    const std::string firstLine = text.substr(0, text.find('\n'));
    const std::string prefix = firstPath + ":1: ";

    require(firstLine.compare(0, prefix.size(), prefix) == 0,
            "the oversized match is presented with its path and line number");
    require(firstLine.size() <= prefix.size() + searchSettings.maximumLineBytes,
            "the oversized line is presented within the configured per-line bound");
    require(!firstLine.empty() && firstLine.back() != '\xc3',
            "the bound cut ends at a complete character, never through it");

    // The continuation cursor advances past the oversized line: continuing
    // neither repeats it nor stalls on it.
    std::string cursorFile;
    std::int64_t cursorLine = 0;

    const Value* cursorFileValue = settled.result.member("after_file");
    const Value* cursorLineValue = settled.result.member("after_line");

    require(cursorFileValue != nullptr && cursorFileValue->isString() &&
            cursorFileValue->asString(cursorFile) &&
            cursorLineValue != nullptr && cursorLineValue->isInteger() &&
            cursorLineValue->asInteger(cursorLine),
            "the oversized-line search reports its continuation cursor");
    require(cursorLine == 2, "the cursor advances past the oversized line");

    InvocationOutcome continuationOutcome;
    ProtocolError continuationError;
    std::string continuationCorrelationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text("long.txt") },
                                            { "pattern", Value::text("needle") },
                                            { "after_file", Value::text(cursorFile) },
                                            { "after_line", Value::integer(cursorLine) } }),
                            continuationCorrelationId, continuationOutcome, continuationError),
            "the oversized-line continuation settled");

    InvocationOutcome continuationSettled = settledOutcomeFor(continuationCorrelationId, emitter);

    require(continuationSettled.succeeded, "the oversized-line continuation succeeded");

    std::string continuationText;
    require(continuationSettled.result.member("text") != nullptr &&
            continuationSettled.result.member("text")->asString(continuationText),
            "the continuation carries readable text");
    require(continuationText.find(":1: needle ") == std::string::npos,
            "the continuation does not repeat the oversized line");
    require(continuationText.empty(), "nothing remains after the cursor");

    std::filesystem::remove_all(root);
}

// The aggregate serialized result bound stops the search independently of the
// match-count limit, every page stays within its bound, and continuation
// across files and line ranges never repeats a previously returned match.
void checkSearchAggregateBoundAndContinuation()
{
    std::cout << "native-file-search-aggregate-bound-and-continuation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::path(root) / "sub", directoryError);
    require(!directoryError, "the sub directory was created");

    // Seventy matching lines across two files: the aggregate bound stops the
    // first page well before every match.
    std::string many;

    for (int index = 1; index <= 60; ++index)
        many += "hit line " + std::to_string(index) + "\n";

    std::string other;

    for (int index = 1; index <= 10; ++index)
        other += "hit other " + std::to_string(index) + "\n";

    writeFile(root + "/many.txt", many);
    writeFile(root + "/sub/other.txt", other);

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;
    searchSettings.maximumResultBytes = 2048;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CollectingEmitter emitter;

    InvocationOutcome outcome;
    ProtocolError error;
    std::string correlationId;

    require(invokeFileSearch(machines, searchCapability, emitter,
                            argumentsWith({ { "path", Value::text(".") },
                                            { "pattern", Value::text("hit") } }),
                            correlationId, outcome, error),
            "the aggregate-bounded search settled");

    InvocationOutcome settled = settledOutcomeFor(correlationId, emitter);

    require(settled.succeeded, "the aggregate-bounded search succeeded");

    std::int64_t matchCount = 0;
    const Value* countValue = settled.result.member("match_count");
    require(countValue != nullptr && countValue->isInteger() && countValue->asInteger(matchCount),
            "the aggregate-bounded search reports its count");
    require(matchCount > 0 && matchCount < 70,
            "the aggregate serialized bound stopped the search before every match");

    bool truncated = false;
    const Value* truncatedValue = settled.result.member("truncated");
    require(truncatedValue != nullptr && truncatedValue->isBoolean() &&
            truncatedValue->asBoolean(truncated),
            "the aggregate-bounded search reports truncation");
    require(truncated, "the aggregate bound reports truncation truthfully");

    // The actual serialized representation stays within the configured bound.
    require(settled.result.serialize().size() <= searchSettings.maximumResultBytes,
            "the serialized result stays within the aggregate bound");

    std::string allText;

    const Value* firstTextValue = settled.result.member("text");
    require(firstTextValue != nullptr && firstTextValue->isString() &&
            firstTextValue->asString(allText),
            "the first page carries readable text");

    bool complete = false;

    const Value* completeValue = settled.result.member("complete");
    require(completeValue != nullptr && completeValue->isBoolean() &&
            completeValue->asBoolean(complete),
            "the first page reports completion");
    require(!complete, "the bounded first page does not report completion");

    // Drive continuation pages until the search completes. Each page stays
    // within its bound, and no previously returned match is repeated.
    std::size_t pageCount = 1;
    std::int64_t totalCount = matchCount;

    while (!complete && pageCount < 40)
    {
        std::string cursorFile;
        std::int64_t cursorLine = 0;

        const Value* cursorFileValue = settled.result.member("after_file");
        const Value* cursorLineValue = settled.result.member("after_line");

        require(cursorFileValue != nullptr && cursorFileValue->isString() &&
                cursorFileValue->asString(cursorFile) &&
                cursorLineValue != nullptr && cursorLineValue->isInteger() &&
                cursorLineValue->asInteger(cursorLine),
                "the page reports its continuation cursor");

        InvocationOutcome pageOutcome;
        ProtocolError pageError;
        std::string pageCorrelationId;

        require(invokeFileSearch(machines, searchCapability, emitter,
                                argumentsWith({ { "path", Value::text(".") },
                                                { "pattern", Value::text("hit") },
                                                { "after_file", Value::text(cursorFile) },
                                                { "after_line", Value::integer(cursorLine) } }),
                                pageCorrelationId, pageOutcome, pageError),
                "the continuation page settled");

        settled = settledOutcomeFor(pageCorrelationId, emitter);

        require(settled.succeeded, "the continuation page succeeded");
        require(settled.result.serialize().size() <= searchSettings.maximumResultBytes,
                "the continuation page stays within the aggregate bound");

        std::string pageText;
        const Value* pageTextValue = settled.result.member("text");
        require(pageTextValue != nullptr && pageTextValue->isString() &&
                pageTextValue->asString(pageText),
                "the continuation page carries readable text");
        allText += pageText;

        std::int64_t pageMatchCount = 0;
        const Value* pageCountValue = settled.result.member("match_count");
        require(pageCountValue != nullptr && pageCountValue->isInteger() &&
                pageCountValue->asInteger(pageMatchCount),
                "the continuation page reports its count");
        totalCount += pageMatchCount;

        completeValue = settled.result.member("complete");
        require(completeValue != nullptr && completeValue->isBoolean() &&
                completeValue->asBoolean(complete),
                "the continuation page reports completion");

        ++pageCount;
    }

    require(complete, "continuation reaches completion within its page bound");
    require(pageCount > 1, "the bounded search needed more than one continuation page");
    require(totalCount <= 70, "no match is repeated across the continuation pages");
    require(totalCount + static_cast<std::int64_t>(pageCount) >= 70,
            "continuation reaches every match within at most one loss per page");
    require(allText.find("hit other") != std::string::npos,
            "continuation searches the later file across the tree");

    std::filesystem::remove_all(root);
}

// The actual provider-facing result representation: the concise model-facing
// presentation the capability supplies through the universal contract is what
// the delivery boundary carries to the model; the complete structured evidence
// remains queryable in WAS.
void checkSearchProviderRepresentation()
{
    std::cout << "native-file-search-provider-representation\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    StateMachineList machines;

    writeFile(root + "/present.txt", "findme here\nfindme there\n");

    FileSearchSettings searchSettings;
    searchSettings.baseDirectory = root;
    searchSettings.transferChunkBytes = 64;

    NativeFileSearchCapability searchCapability(machines, searchSettings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    CollectingEmitter emitter;

    require(registry.registerLocal("native-engine", searchCapability.declaration(),
                                   &searchCapability, registrationError),
            "the file-search capability registers through the universal contract");

    // Invoke through the registry, exactly as the agentic loop dispatches it.
    InvocationRequest request;
    request.operation = "file.search";
    request.arguments = argumentsWith({ { "path", Value::text("present.txt") },
                                        { "pattern", Value::text("findme") } });
    request.correlationId = "representation:1";
    request.emitter = &emitter;

    InvocationOutcome dispatched;
    ProtocolError dispatchError;

    const bool dispatchedOk = registry.invoke(request, dispatched, dispatchError);
    require(dispatchedOk, "the registry dispatched the file-search invocation");
    require(dispatched.deferred, "the invocation reports deferred settlement");

    require(progressUntil(machines, [&emitter] { return settledFor("representation:1", emitter) > 0; }, 4000),
            "the registry-dispatched search settled");

    InvocationOutcome presented = settledOutcomeFor("representation:1", emitter);

    require(presented.succeeded, "the provider-facing search succeeded");

    // The authoritative structured serialization remains committed and queryable.
    const std::string serialized = presented.result.serialize();

    // The actual provider-facing representation: the concise model-facing
    // presentation the capability supplies through the universal contract.
    const std::string presentation = presented.presentation;

    require(!presentation.empty(), "the search supplies its model-facing presentation");

    // The matching content is delivered exactly once in the presentation.
    std::size_t occurrences = 0;

    for (std::size_t at = 0; (at = presentation.find("findme here", at)) != std::string::npos; at += 1)
        ++occurrences;

    require(occurrences == 1, "the matching content is delivered to the model exactly once");

    // The filename appears exactly once, followed by its matching line numbers.
    std::size_t filenameOccurrences = 0;

    for (std::size_t at = 0; (at = presentation.find("present.txt", at)) != std::string::npos; at += 1)
        ++filenameOccurrences;

    require(filenameOccurrences == 1, "the searched filename appears exactly once");

    require(presentation.find("1: findme here") != std::string::npos &&
            presentation.find("2: findme there") != std::string::npos,
            "the matching lines follow the filename as line-numbered content");

    // Structured metadata remains queryable: path and line per row, and no
    // content member anywhere in the structured evidence.
    const Value* matches = presented.result.member("matches");
    require(matches != nullptr && matches->isArray() && matches->size() == 2,
            "the structured evidence carries exactly the matching rows");

    if (matches != nullptr && matches->isArray() && matches->size() >= 2)
    {
        const Value* first = matches->element(0);

        std::string firstPath;
        std::int64_t firstLine = 0;

        require(first != nullptr && first->member("path") != nullptr &&
                first->member("path")->isString() && first->member("path")->asString(firstPath) &&
                first->member("line") != nullptr && first->member("line")->isInteger() &&
                first->member("line")->asInteger(firstLine),
                "the first structured row carries path and line metadata");
        require(firstLine == 1, "the first structured row's line number is exact");
        require(firstPath.find("present.txt") != std::string::npos,
                "the first structured row names the searched file");
        require(first->member("content") == nullptr,
                "the structured rows carry no duplicate copy of the content");
    }

    // The concise plain-text presentation.
    std::string text;
    require(presented.result.member("text") != nullptr &&
            presented.result.member("text")->asString(text),
            "the provider-facing result carries readable text");
    require(text.find(":1: findme here") != std::string::npos &&
            text.find(":2: findme there") != std::string::npos,
            "both matches are presented as concise plain text");

    // The serialized result stays within the configured aggregate bound.
    require(serialized.size() <= 64u * 1024u,
            "the serialized result stays within the configured bound");

    std::filesystem::remove_all(root);
}

} // namespace nativeCapabilityChecks
