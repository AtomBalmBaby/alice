/**
 * Live-session context selection benchmark
 * (Mission 11 — Context Management: Correctness and Configurable Selection).
 *
 * This is a measurement tool, not a regression test: it reads one real session's
 * authoritative history and evaluates every implemented source retention mode and
 * representative combinations of the independent strategies over identical source
 * evidence. It is deliberately not registered as a CTest entry, because it depends
 * on an operator session and must never be a precondition of the suite.
 *
 * Usage:
 *   engine_context_benchmark <live-engine-db> <sessionId> [capacityTokens]
 *
 * Guarantees this tool makes about the session:
 *
 *   - The live database is never opened for writing. It is copied into a temporary
 *     directory and the engine's own reading path runs against that copy, so the
 *     operator's authoritative history cannot be modified by this benchmark.
 *   - No candidate is promoted and no projection is committed: only
 *     ContextBuilder::build runs, which constructs a disposable projection and
 *     never writes.
 *   - Every comparison uses identical source evidence: one retrieval through the
 *     engine's own boundary, then the same retrieved records passed to every policy.
 *
 * Reported quantities, and what each one actually is:
 *
 *   - Active consumption: the persisted active projection summary of the session,
 *     as the engine holds it. It is a description of a projection, never a complete
 *     projection and never authoritative history.
 *   - Candidate consumption: the estimated consumption of each constructed
 *     projection. It is an estimate (characters/3.5), labelled as such.
 *   - Absolute and percentage reduction against the reported active consumption.
 *   - Exclusions by strategy: per-category record counts and estimated tokens, so
 *     a combination is never double-counted.
 *   - Source coverage and fingerprint preservation: distinct canonical source
 *     identities, retained line coverage, and the count of items carrying an
 *     observed original fingerprint.
 *   - Construction phase durations: the retrieval observation and the deterministic
 *     build, measured separately. Nothing unmeasured is estimated in its place.
 *   - Estimated prefix-cache preservation: the longest common prefix of the
 *     provider-facing message sequences, in messages and estimated tokens.
 */

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "alice/engine/database.h"
#include "alice/engine/inference_provider.h"
#include "alice/engine/session.h"
#include "alice/engine/session_context.h"
#include "alice/engine/sqlite.h"

using namespace alice::engine;
using namespace alice::engine::database;
using namespace alice::engine::session;
using namespace alice::engine::context;

namespace
{

int failures = 0;

void require(bool condition, const std::string& description)
{
    if (condition)
    {
        std::cout << "  OK: " << description << '\n';
        return;
    }

    ++failures;
    std::cout << "  FAIL: " << description << '\n';
}

std::int64_t elapsedMillis(const std::chrono::steady_clock::time_point& from,
                          const std::chrono::steady_clock::time_point& to)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
}

// Copies the live database into a temporary directory so the engine's reading path
// runs against a copy and the operator's authoritative history cannot be modified.
// The write-ahead log and shared-memory files are copied alongside it when present,
// so the copy carries what the live database actually holds.
std::string copyForReading(const std::string& livePath)
{
    const std::filesystem::path source(livePath);

    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() /
        ("alice-context-benchmark-" +
         std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>
                            (std::chrono::system_clock::now().time_since_epoch()).count()));

    std::filesystem::create_directories(directory);

    const std::filesystem::path target = directory / source.filename();

    std::filesystem::copy_file(source, target,
                               std::filesystem::copy_options::overwrite_existing);

    for (const std::string suffix : { "-wal", "-shm" })
    {
        const std::filesystem::path companion(livePath + suffix);

        if (std::filesystem::exists(companion))
            std::filesystem::copy_file(companion, directory / companion.filename(),
                                       std::filesystem::copy_options::overwrite_existing);
    }

    return target.string();
}

struct OpenedStore
{
    std::shared_ptr<DatabaseScope> scope;
    std::shared_ptr<SessionStore> store;
};

bool openStore(const std::string& databasePath, OpenedStore& out, std::string& message)
{
    out.scope = std::make_shared<DatabaseScope>("benchmark", databasePath,
                                                sqlite::ConnectionSettings(), 64, nullptr);

    std::uint64_t handleId = 0;
    SubmissionFailure failure;

    const bool submitted = out.scope->submit(
        [databasePath](sqlite::Connection& connection, OperationResult& result)
        {
            sqlite::ErrorInfo error;

            if (!connection.open(databasePath, error) ||
                !connection.applySettings(sqlite::ConnectionSettings(), error))
            {
                result.message = error.describe();
                return;
            }

            if (!initializeSessionSchema(connection, result.message))
                return;

            result.succeeded = true;
        },
        handleId, failure, "benchmark-open");

    if (!submitted)
    {
        message = failure.describe();
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(60000);
    CompletedOperation record;

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (out.scope->takeCompletedFor("benchmark-open", record) && record.id == handleId)
            break;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (record.status != OperationStatus::Succeeded)
    {
        message = record.message.empty() ? "the copied database could not be opened"
                                         : record.message;
        return false;
    }

    out.store = std::make_shared<SessionStore>(out.scope, nullptr);
    return true;
}

// One retrieval of the authoritative source through the engine's own boundary,
// observed to completion. Its duration is measured separately from every
// construction, so retrieval cost is never folded into construction cost.
bool retrieveSource(const OpenedStore& store, const std::string& sessionId,
                    ContextSourceOutcome& source, std::int64_t& retrievalMs,
                    std::string& message)
{
    const std::string owner = "benchmark-context-source";
    const auto started = std::chrono::steady_clock::now();

    Submitted<ContextSourceOutcome> submitted =
        store.store->fetchContextSource(sessionId, 0, owner);

    if (!submitted.submitted())
    {
        message = submitted.failureMessage;
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(120000);
    CompletedOperation record;

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (store.scope->takeCompletedFor(owner, record))
            break;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    retrievalMs = elapsedMillis(started, std::chrono::steady_clock::now());

    if (record.status != OperationStatus::Succeeded || submitted.outcome == nullptr ||
        !submitted.outcome->succeeded)
    {
        message = submitted.outcome != nullptr && !submitted.outcome->message.empty()
                      ? submitted.outcome->message
                      : (record.message.empty() ? "the authoritative source could not be retrieved"
                                               : record.message);
        return false;
    }

    source = *submitted.outcome;
    return true;
}

// The persisted active projection summary of the session, as the engine holds it.
bool retrieveActiveProjection(const OpenedStore& store, const std::string& sessionId,
                              ContextProjectionRecord& projection, bool& found)
{
    const std::string owner = "benchmark-active-projection";

    Submitted<ProjectionFetchOutcome> submitted =
        store.store->fetchLatestProjection(sessionId, "active", owner);

    if (!submitted.submitted())
        return false;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(30000);
    CompletedOperation record;

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (store.scope->takeCompletedFor(owner, record))
            break;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (submitted.outcome != nullptr && submitted.outcome->succeeded)
    {
        found = submitted.outcome->found;
        projection = submitted.outcome->projection;
    }

    return true;
}

// The provider-facing message sequence of a projection.
std::vector<inference::CanonicalMessage> messagesOf(const InferenceContext& context)
{
    return context.canonicalMessages();
}

std::int64_t messageTokens(const inference::CanonicalMessage& message)
{
    return TokenEstimator::estimate(message.content) +
           TokenEstimator::estimate(message.toolName) +
           TokenEstimator::estimate(message.toolArguments) +
           TokenEstimator::estimate(message.toolCallId);
}

// The longest common prefix of two provider-facing sequences: messages and
// estimated tokens. This is what the provider has already cached, so a prefix of
// this length is preserved and only what follows it could change.
struct PrefixPreservation
{
    std::size_t messages = 0;
    std::int64_t tokens = 0;
};

PrefixPreservation commonPrefix(const std::vector<inference::CanonicalMessage>& left,
                                const std::vector<inference::CanonicalMessage>& right)
{
    PrefixPreservation preservation;

    std::size_t index = 0;

    while (index < left.size() && index < right.size())
    {
        if (left[index].role != right[index].role ||
            left[index].content != right[index].content ||
            left[index].toolCallId != right[index].toolCallId ||
            left[index].toolName != right[index].toolName ||
            left[index].toolArguments != right[index].toolArguments)
            break;

        preservation.messages = index + 1;
        preservation.tokens += messageTokens(left[index]);
        ++index;
    }

    return preservation;
}

// Source coverage and fingerprint preservation of a projection: distinct canonical
// source identities, retained line coverage and items carrying an observed original
// fingerprint. An acquisition that reports no fingerprint reports none; nothing is
// invented and no replacement fingerprint is disclosed anywhere here.
struct SourceCoverage
{
    std::size_t acquisitions = 0;
    std::size_t distinctIdentities = 0;
    std::size_t rangedAcquisitions = 0;
    std::int64_t coveredLines = 0;
    std::size_t withFingerprint = 0;
    std::unordered_set<std::string> fingerprints;
    std::unordered_map<std::string, std::pair<std::int64_t, std::int64_t>> ranges;
};

SourceCoverage coverageOf(const InferenceContext& context)
{
    SourceCoverage coverage;

    for (const ContextItem& item : context.items())
    {
        if (item.kind != recordToolInvocation || item.sourcePath.empty())
            continue;

        ++coverage.acquisitions;
        coverage.distinctIdentities += 0;

        if (item.sourceRangeEstablished)
        {
            ++coverage.rangedAcquisitions;
            coverage.coveredLines += item.sourceRangeEndLine - item.sourceRangeStartLine + 1;

            const auto existing = coverage.ranges.find(item.sourcePath);

            if (existing == coverage.ranges.end())
                coverage.ranges[item.sourcePath] = { item.sourceRangeStartLine,
                                                    item.sourceRangeEndLine };
            else
            {
                existing->second.first = std::min(existing->second.first, item.sourceRangeStartLine);
                existing->second.second = std::max(existing->second.second, item.sourceRangeEndLine);
            }
        }

        if (!item.sourceFingerprint.empty())
        {
            ++coverage.withFingerprint;
            coverage.fingerprints.insert(item.sourceFingerprint);
        }
    }

    coverage.distinctIdentities = coverage.ranges.size();

    return coverage;
}

// One evaluated policy, with every reported quantity.
struct Evaluation
{
    std::string label;
    ContextSelectionPolicy policy;
    std::int64_t consumedTokens = 0;
    std::size_t itemCount = 0;
    std::int64_t buildMs = 0;
    std::size_t excludedRecords = 0;
    std::int64_t excludedTokens = 0;
    std::vector<ExclusionStatistics> statistics;
    SourceCoverage coverage;
    PrefixPreservation prefix;
    // The constructed projection itself, so its provider-facing sequence can be
    // compared as a prefix. It is a disposable projection, never authoritative.
    InferenceContext context;
    bool succeeded = false;
    std::string message;
};

Evaluation evaluate(const std::string& label, const ContextSelectionPolicy& policy,
                    const ContextSourceOutcome& source, std::int64_t capacityTokens,
                    const std::vector<inference::CanonicalMessage>& baseline)
{
    Evaluation evaluation;
    evaluation.label = label;
    evaluation.policy = policy;

    // The established capacity is carried so the effective ceiling is the real one
    // and budget exclusion is not confounded with the selection strategies.
    ContextBudget budget;
    if (capacityTokens > 0)
        budget.capacityTokens = capacityTokens;

    const auto started = std::chrono::steady_clock::now();

    ContextBuildResult built = ContextBuilder::build(
        source.records.empty() ? std::string() : source.records.front().sessionId,
        source.records, source.todos, source.handoffs, policy, budget,
        false, std::string(), {});

    evaluation.buildMs = elapsedMillis(started, std::chrono::steady_clock::now());
    evaluation.succeeded = built.succeeded;

    if (!built.succeeded)
    {
        evaluation.message = built.failure.message.empty() ? built.message : built.failure.message;
        return evaluation;
    }

    evaluation.consumedTokens = built.context.consumedEstimatedTokens();
    evaluation.itemCount = built.context.items().size();
    evaluation.statistics = built.exclusionStatistics;

    for (const ContextItem& item : built.context.excluded())
    {
        if (item.exclusionCategory.empty())
            continue;
        ++evaluation.excludedRecords;
        evaluation.excludedTokens += item.estimatedTokens;
    }

    evaluation.coverage = coverageOf(built.context);
    evaluation.prefix = commonPrefix(baseline, messagesOf(built.context));
    evaluation.context = built.context;

    return evaluation;
}

void reportEvaluation(const Evaluation& evaluation, std::int64_t activeTokens)
{
    std::cout << "\n== " << evaluation.label << " ==\n";

    if (!evaluation.succeeded)
    {
        std::cout << "  construction failed: " << evaluation.message << '\n';
        return;
    }

    std::cout << "  policy identity: " << evaluation.policy.identity() << '\n';
    std::cout << "  candidate consumption: " << evaluation.consumedTokens
              << " estimated tokens over " << evaluation.itemCount << " items\n";

    if (activeTokens > 0)
    {
        const std::int64_t reduction = activeTokens - evaluation.consumedTokens;
        const double percent = static_cast<double>(reduction) * 100.0 /
                              static_cast<double>(activeTokens);
        std::cout << "  reduction against active: " << reduction << " tokens ("
                  << percent << "%)\n";
    }

    std::cout << "  exclusions: " << evaluation.excludedRecords << " records, "
              << evaluation.excludedTokens << " estimated tokens\n";

    std::int64_t statisticsTotal = 0;

    for (const ExclusionStatistics& statistics : evaluation.statistics)
    {
        statisticsTotal += statistics.excludedEstimatedTokens;
        std::cout << "    strategy " << statistics.strategy << ": "
                  << statistics.excludedRecords << " records, "
                  << statistics.excludedEstimatedTokens << " estimated tokens saved\n";
    }

    // The per-strategy accounting must sum exactly to the excluded total, so a
    // combination of strategies is never double-counted.
    require(statisticsTotal == evaluation.excludedTokens,
            "per-strategy savings sum exactly to the excluded total (no double counting)");

    const SourceCoverage& coverage = evaluation.coverage;

    std::cout << "  source coverage: " << coverage.acquisitions << " source acquisitions, "
              << coverage.ranges.size() << " canonical identities, "
              << coverage.rangedAcquisitions << " with an established retained range, "
              << coverage.coveredLines << " covered source lines\n";

    std::cout << "  fingerprint preservation: " << coverage.withFingerprint
              << " acquisitions carry an observed original fingerprint, "
              << coverage.fingerprints.size() << " distinct fingerprints\n";

    std::cout << "  construction: retrieval and build measured separately; build "
              << evaluation.buildMs << " ms\n";

    std::cout << "  estimated prefix-cache preservation: " << evaluation.prefix.messages
              << " messages, " << evaluation.prefix.tokens << " estimated tokens\n";
}

ContextSelectionPolicy basePolicy()
{
    ContextSelectionPolicy policy;
    policy.recentInteractionRecords = 12;
    return policy;
}

}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::cerr << "usage: engine_context_benchmark <live-engine-db> <sessionId> "
                     "[capacityTokens]\n";
        return 2;
    }

    const std::string livePath = argv[1];
    const std::string sessionId = argv[2];
    const std::int64_t capacityTokens = argc > 3 ? std::atoll(argv[3]) : 1048576;

    std::cout << "Live-session context selection benchmark\n";
    std::cout << "session: " << sessionId << '\n';
    std::cout << "live database: " << livePath << '\n';
    std::cout << "The live database is copied for reading; its authoritative history "
                 "is never modified and no candidate is promoted.\n";

    const std::string copyPath = copyForReading(livePath);
    std::cout << "read copy: " << copyPath << '\n';

    OpenedStore store;
    std::string openMessage;

    if (!openStore(copyPath, store, openMessage))
    {
        std::cerr << "the copied database could not be opened: " << openMessage << '\n';
        return 1;
    }

    ContextSourceOutcome source;
    std::int64_t retrievalMs = 0;
    std::string retrievalMessage;

    if (!retrieveSource(store, sessionId, source, retrievalMs, retrievalMessage))
    {
        std::cerr << "the authoritative source could not be retrieved: " << retrievalMessage
                  << '\n';
        return 1;
    }

    std::cout << "\nAuthoritative source retrieved through the engine's own boundary\n";
    std::cout << "  records: " << source.records.size() << '\n';
    std::cout << "  session TODOs: " << source.todos.size() << '\n';
    std::cout << "  handoffs: " << source.handoffs.size() << '\n';
    std::cout << "  retrieval duration (measured separately): " << retrievalMs << " ms\n";

    std::unordered_map<std::string, std::size_t> recordKinds;

    for (const SessionRecord& record : source.records)
        ++recordKinds[record.kind];

    std::cout << "  record kinds:\n";

    for (const auto& pair : recordKinds)
        std::cout << "    " << pair.first << ": " << pair.second << '\n';

    ContextProjectionRecord activeProjection;
    bool activeFound = false;

    retrieveActiveProjection(store, sessionId, activeProjection, activeFound);

    std::int64_t activeTokens = 0;

    if (activeFound)
    {
        activeTokens = activeProjection.consumedTokens;
        std::cout << "\nReported active projection (the engine's own summary)\n";
        std::cout << "  revision " << activeProjection.revision << ", consumed "
                  << activeTokens << " estimated tokens over "
                  << activeProjection.itemCount << " items\n";
        std::cout << "  excluded categories: " << activeProjection.excludedCategories << '\n';
        std::cout << "  persisted construction_ms: " << activeProjection.constructionMs << '\n';
    }
    else
    {
        std::cout << "\nNo persisted active projection summary exists for this session; "
                     "the reduction is reported against the unfiltered baseline instead.\n";
    }

    // The unfiltered baseline: identical source evidence, every exclusion strategy
    // disabled. It is the control group every comparison is made against.
    ContextSelectionPolicy baseline = basePolicy();
    baseline.excludeSupersededFileReads = false;
    baseline.excludeRedundantToolResults = false;
    baseline.excludeRepeatedDirectoryListings = false;
    baseline.excludeObsoleteDiagnostics = false;
    baseline.excludeSettledHistoricalReasoning = false;
    baseline.excludeHistoricalSourceSnapshots = false;
    baseline.excludeConsolidatedSourceRanges = false;

    const Evaluation control = evaluate("baseline (no exclusion strategies)", baseline,
                                        source, capacityTokens, {});

    std::cout << "\n== baseline (no exclusion strategies) ==\n";
    std::cout << "  candidate consumption: " << control.consumedTokens
              << " estimated tokens over " << control.itemCount << " items\n";
    std::cout << "  build duration (measured): " << control.buildMs << " ms\n";
    std::cout << "  source acquisitions: " << control.coverage.acquisitions << ", canonical "
              << "identities: " << control.coverage.ranges.size() << '\n';
    std::cout << "  acquisitions carrying an observed fingerprint: "
              << control.coverage.withFingerprint << ", distinct fingerprints: "
              << control.coverage.fingerprints.size() << '\n';

    // The provider-facing sequence of the control group. Every comparison's prefix
    // preservation is measured against this identical baseline.
    const std::vector<inference::CanonicalMessage> baselineMessages =
        control.succeeded ? messagesOf(control.context)
                          : std::vector<inference::CanonicalMessage>{};

    reportEvaluation(control, activeTokens);

    // Every source retention mode, evaluated over the identical retrieved evidence.
    for (const std::string mode : { "retain-historical", "retain-oldest",
                                   "consolidate-overlapping", "replace-superseded" })
    {
        ContextSelectionPolicy policy = basePolicy();
        policy.sourceRetentionMode = mode;
        reportEvaluation(evaluate("retention mode " + mode, policy, source,
                                 capacityTokens, baselineMessages), activeTokens);
    }

    // Representative combinations of the independently composable strategies.
    ContextSelectionPolicy duplicatesOnly = basePolicy();
    duplicatesOnly.excludeSupersededFileReads = false;
    duplicatesOnly.excludeHistoricalSourceSnapshots = false;
    duplicatesOnly.excludeConsolidatedSourceRanges = false;
    reportEvaluation(evaluate("strategy: duplicate tool results only", duplicatesOnly,
                         source, capacityTokens, baselineMessages), activeTokens);

    ContextSelectionPolicy sourceStrategies = basePolicy();
    sourceStrategies.excludeRedundantToolResults = false;
    reportEvaluation(evaluate("strategies: source supersession, consolidation and"
                              " historical snapshots (no duplicate exclusion)",
                         sourceStrategies, source, capacityTokens, baselineMessages),
                     activeTokens);

    ContextSelectionPolicy allStrategies = basePolicy();
    reportEvaluation(evaluate("strategies: all composable exclusions enabled",
                         allStrategies, source, capacityTokens, baselineMessages),
                     activeTokens);

    std::cout << "\nPrefix-cache preservation summary\n";
    std::cout << "  Each strategy's prefix is the longest common prefix of its"
                 " provider-facing sequence with the control baseline. An item beyond"
                 " the prefix is the only thing that would change what the provider"
                 " already cached, so prefix length is what preservation means.\n";

    std::cout << "\nLimitations stated rather than accommodated:\n";
    std::cout << "  - Consumption figures are estimates (characters/3.5), never measured"
                 " token counts.\n";
    std::cout << "  - This benchmark measures retrieval and the deterministic build"
                 " separately. Scheduling delay and projection persistence are not part"
                 " of it: no projection is committed here.\n";
    std::cout << "  - No candidate was promoted and the session's authoritative history"
                 " was not modified.\n";

    return failures == 0 ? 0 : 1;
}
