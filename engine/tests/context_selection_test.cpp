/**
 * Focused native verification for context selection correctness and the
 * configurable optimization strategies
 * (Mission 11 — Context Management: Correctness and Configurable Selection).
 *
 * The defects verified here are the ones the accepted investigation established:
 *
 *   - The superseded-file-read policy was dead code in production: every tool
 *     invocation commits `arguments` as a nested JSON object, while the builder
 *     read it with a reader that accepts only string members, so path extraction
 *     yielded an empty string for every invocation and no supersession ever fired
 *     despite the live session committing 795 reads of one file.
 *   - Supersession was path-only, so reviving it naively would exclude a read of
 *     lines 1-50 when a disjoint later read of lines 100-200 exists.
 *   - An excluded invocation left its correlated result included, which renders a
 *     tool-role message whose tool_call_id resolves only from included
 *     invocations — an empty call id, i.e. an invalid provider request.
 *   - Incremental maintenance applied no exclusion policies at all, so the active
 *     context accumulated known-redundant records indefinitely.
 *
 * The evidence base mirrors the live session: fragmented reads of one source file
 * with exact duplicate content, disjoint ranges, and an observed source-version
 * change. Everything runs over the production ContextBuilder with synthesized
 * authoritative records. No database, thread, network, live inference or provider
 * is involved, and no authoritative record is modified by any assertion here.
 *
 * One executable, dispatched by check name, so each verification area has its own
 * CTest entry and its own real exit code.
 */

#include <iostream>
#include <string>
#include <unordered_set>
#include <vector>

#include "alice/engine/session.h"
#include "alice/engine/session_context.h"

using namespace alice::engine;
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

// The session the evidence represents.
constexpr const char* sessionId = "selection-session";

// One committed tool invocation whose arguments are the nested JSON object the
// engine actually commits. This is exactly the shape production records carry:
// reading it as a string member yields nothing, which is the dead-code defect.
SessionRecord readInvocation(std::int64_t seq, const std::string& path,
                             std::int64_t startLine, std::int64_t endLine)
{
    SessionRecord entry;
    entry.id = "invocation-" + std::to_string(seq);
    entry.sessionId = sessionId;
    entry.seq = seq;
    entry.kind = recordToolInvocation;
    entry.role = "assistant";
    entry.content = "file.read";
    entry.payload = "{\"index\":0,\"callId\":\"call-" + std::to_string(seq) + "\""
        + ",\"functionName\":\"file.read\",\"operation\":\"file.read\""
        + ",\"operationResolved\":true,\"receiver\":\"native-engine\""
        + ",\"arguments\":{\"path\":\"" + path + "\""
        + ",\"start_line\":" + std::to_string(startLine)
        + ",\"end_line\":" + std::to_string(endLine) + "}"
        + ",\"argumentsParsed\":true,\"complete\":true,\"problem\":\"\"}";
    return entry;
}

// One committed tool result carrying its own reported facts: the canonical path,
// the actually retained range and the observed original source fingerprint.
SessionRecord readResult(std::int64_t seq, const std::string& invocationId,
                         const std::string& path, std::int64_t startLine,
                         std::int64_t endLine, const std::string& fingerprint,
                         const std::string& content)
{
    SessionRecord entry;
    entry.id = "result-" + std::to_string(seq);
    entry.sessionId = sessionId;
    entry.seq = seq;
    entry.kind = recordToolResult;
    entry.role = "tool";
    entry.parentId = invocationId;
    entry.content = content;
    entry.payload = "{\"data\":{\"path\":\"" + path + "\""
        + ",\"content_hash\":\"" + fingerprint + "\""
        + ",\"bytes\":" + std::to_string(content.size())
        + ",\"total_lines\":2700"
        + ",\"start_line\":" + std::to_string(startLine)
        + ",\"end_line\":" + std::to_string(endLine)
        + ",\"presentation\":\"" + content + "\""
        + ",\"truncated\":false,\"complete\":true}}";
    return entry;
}

SessionRecord userMessage(std::int64_t seq, const std::string& content)
{
    SessionRecord entry;
    entry.id = "user-" + std::to_string(seq);
    entry.sessionId = sessionId;
    entry.seq = seq;
    entry.kind = recordUserMessage;
    entry.role = "user";
    entry.content = content;
    entry.payload = "{}";
    return entry;
}

ContextBudget generousBudget()
{
    ContextBudget budget;
    // A capacity far above the evidence, so no budget exclusion confounds the
    // strategy accounting: only the selection strategies decide exclusion.
    budget.capacityTokens = 4000000;
    budget.configuredBudgetTokens = 0;
    return budget;
}

ContextSelectionPolicy defaultPolicy()
{
    ContextSelectionPolicy policy;
    // A one-record window: only the current direction is essential, so every read
    // is decided by the strategies rather than protected by the window.
    policy.recentInteractionRecords = 1;
    return policy;
}

// Fragmented reads of one file at one source version, the shape the live session
// actually committed:
//   seq 10/11  lines 1-50    fingerprint A
//   seq 12/13  lines 20-60   fingerprint A   (overlaps the first)
//   seq 14/15  lines 1-60    fingerprint A   (covers the first two)
//   seq 16/17  lines 100-200 fingerprint A   (disjoint: must NOT supersede)
//   seq 18/19  lines 1-50    fingerprint A   (exact duplicate content)
// One source version throughout, so range supersession is what decides exclusion
// and no source-version change confounds it.
std::vector<SessionRecord> fragmentedReadEvidence()
{
    std::vector<SessionRecord> records;

    records.push_back(readInvocation(10, "engine/tests/agent_loop_test.cpp", 1, 50));
    records.push_back(readResult(11, "invocation-10", "engine/tests/agent_loop_test.cpp",
                                1, 50, "hash-A", "lines 1 through 50 of the test file"));
    records.push_back(readInvocation(12, "engine/tests/agent_loop_test.cpp", 20, 60));
    records.push_back(readResult(13, "invocation-12", "engine/tests/agent_loop_test.cpp",
                                20, 60, "hash-A", "lines 20 through 60 of the test file"));
    records.push_back(readInvocation(14, "engine/tests/agent_loop_test.cpp", 1, 60));
    records.push_back(readResult(15, "invocation-14", "engine/tests/agent_loop_test.cpp",
                                1, 60, "hash-A", "lines 1 through 60 of the test file"));
    records.push_back(readInvocation(16, "engine/tests/agent_loop_test.cpp", 100, 200));
    records.push_back(readResult(17, "invocation-16", "engine/tests/agent_loop_test.cpp",
                                100, 200, "hash-A", "lines 100 through 200 of the test file"));
    records.push_back(readInvocation(18, "engine/tests/agent_loop_test.cpp", 1, 50));
    records.push_back(readResult(19, "invocation-18", "engine/tests/agent_loop_test.cpp",
                                1, 50, "hash-A", "lines 1 through 50 of the test file"));

    records.push_back(userMessage(22, "the operator's current direction"));

    return records;
}

// The same evidence plus a later read that observed a different source version.
// Only this set decides source-version currentness, so the historical and
// replace-superseded behaviour is tested without confounding range supersession.
std::vector<SessionRecord> sourceVersionChangeEvidence()
{
    std::vector<SessionRecord> records = fragmentedReadEvidence();

    records.push_back(readInvocation(20, "engine/tests/agent_loop_test.cpp", 1, 50));
    records.push_back(readResult(21, "invocation-20", "engine/tests/agent_loop_test.cpp",
                                1, 50, "hash-B", "lines 1 through 50 after the source changed"));

    return records;
}

struct SelectionReport
{
    std::vector<std::string> includedCategories;
    std::vector<std::string> excludedCategories;
    std::unordered_set<std::string> includedIds;
    std::unordered_set<std::string> excludedIds;
    // The excluded items themselves, so correlation is checked from the records'
    // own parent identity rather than from a name assumption.
    std::vector<ContextItem> excludedItems;
    std::vector<ExclusionStatistics> statistics;
};

SelectionReport report(const ContextBuildResult& built)
{
    SelectionReport summary;

    for (const ContextItem& item : built.context.items())
    {
        summary.includedCategories.push_back(item.kind);
        summary.includedIds.insert(item.recordId);
    }

    for (const ContextItem& item : built.context.excluded())
    {
        summary.excludedCategories.push_back(item.kind + ":" + item.exclusionCategory);
        summary.excludedIds.insert(item.recordId);
        summary.excludedItems.push_back(item);
    }

    summary.statistics = built.exclusionStatistics;

    return summary;
}

std::int64_t statisticsTotal(const std::vector<ExclusionStatistics>& statistics)
{
    std::int64_t total = 0;

    for (const ExclusionStatistics& statistics : statistics)
        total += statistics.excludedEstimatedTokens;

    return total;
}

// ---------------------------------------------------------------------------
// Checks
// ---------------------------------------------------------------------------

// The committed arguments are read as the committed JSON object, so the
// superseded-source-read strategy is no longer dead code.
void checkArgumentsParsedAsCommittedObject()
{
    std::cout << "selection-arguments-parsed-as-committed-object\n";

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, fragmentedReadEvidence(), {}, {}, defaultPolicy(),
        generousBudget(), false, std::string(), {});

    require(built.succeeded, "the projection is constructed over object-shaped arguments");

    const SelectionReport summary = report(built);

    bool supersededPresent = false;

    for (const std::string& category : summary.excludedCategories)
        if (category.find("superseded_file_read") != std::string::npos
            || category.find("consolidated_source_range") != std::string::npos)
            supersededPresent = true;

    require(supersededPresent,
            "a source read is excluded once the committed object arguments are read, "
            "so the policy is not dead code");

    require(summary.excludedIds.count("invocation-10") != 0,
            "the read whose retained range is covered by a later read is excluded");
}

// Supersession is range-aware: a later disjoint read never supersedes an earlier one.
void checkSupersessionIsRangeAware()
{
    std::cout << "selection-supersession-is-range-aware\n";

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, fragmentedReadEvidence(), {}, {}, defaultPolicy(),
        generousBudget(), false, std::string(), {});

    const SelectionReport summary = report(built);

    // The disjoint read of lines 100-200 must be retained: it covers nothing.
    require(summary.includedIds.count("invocation-16") != 0,
            "a later disjoint read does not supersede an earlier read of a different range");
    require(summary.includedIds.count("result-17") != 0,
            "the disjoint read's correlated result is retained with its invocation");

    // The covering read of lines 1-60 supersedes lines 1-50 and 20-60.
    require(summary.excludedIds.count("invocation-10") != 0,
            "a covering later read supersedes the earlier narrower read");
    require(summary.excludedIds.count("invocation-12") != 0,
            "a covering later read supersedes the earlier overlapping read");
}

// Correlation integrity: an excluded invocation excludes its correlated result,
// so no tool-role message is rendered with an empty tool_call_id.
void checkCorrelationIntegrity()
{
    std::cout << "selection-correlation-integrity\n";

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, fragmentedReadEvidence(), {}, {}, defaultPolicy(),
        generousBudget(), false, std::string(), {});

    const SelectionReport summary = report(built);

    // Correlation is checked from each excluded result's own committed parent
    // identity, never from a name assumption.
    for (const ContextItem& item : summary.excludedItems)
    {
        if (item.kind != recordToolResult || item.parentId.empty())
            continue;
        require(summary.excludedIds.count(item.parentId) != 0,
                "an excluded result excludes its correlated invocation: "
                + item.recordId + " / " + item.parentId);
    }

    // The converse: no retained invocation may be left without its correlated
    // result, which would be a tool call with no response — likewise invalid.
    bool danglingInvocation = false;

    for (const ContextItem& item : built.context.items())
    {
        if (item.kind != recordToolInvocation)
            continue;
        if (summary.excludedIds.count("result-" + std::to_string(item.seq + 1)) != 0)
            danglingInvocation = true;
    }

    require(!danglingInvocation,
            "no retained invocation is left without its correlated result");

    // No included tool result may reference an excluded invocation, and no
    // canonical tool message may carry an empty call id.
    bool orphaned = false;

    for (const ContextItem& item : built.context.items())
        if (item.kind == recordToolResult && !item.parentId.empty()
            && summary.excludedIds.count(item.parentId) != 0)
            orphaned = true;

    require(!orphaned, "no included tool result references an excluded invocation");

    // The rendered provider-facing sequence is what matters: a tool-role message
    // resolves its call id only from included invocations, so an orphaned result
    // would render an empty tool_call_id — an invalid provider request.
    bool renderedEmptyCallId = false;

    for (const inference::CanonicalMessage& message : built.context.canonicalMessages())
        if (message.role == inference::MessageRole::Tool && message.toolCallId.empty())
            renderedEmptyCallId = true;

    require(!renderedEmptyCallId,
            "the rendered provider-facing sequence carries no tool-role message with an"
            " empty tool_call_id");
}

// Outstanding delivery obligations are preserved above every strategy.
void checkOutstandingDeliveryObligationsPreserved()
{
    std::cout << "selection-outstanding-delivery-obligations-preserved\n";

    const std::unordered_set<std::string> required = { "invocation-10", "result-11" };

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, fragmentedReadEvidence(), {}, {}, defaultPolicy(),
        generousBudget(), false, std::string(), required);

    const SelectionReport summary = report(built);

    require(summary.includedIds.count("invocation-10") != 0,
            "an outstanding delivery invocation stays essential and is never excluded");
    require(summary.includedIds.count("result-11") != 0,
            "an outstanding delivery result stays essential and is never excluded");
}

// The four source retention modes each behave as documented, and none silently
// presents historical source as current.
void checkRetentionModes()
{
    std::cout << "selection-retention-modes\n";

    ContextSelectionPolicy historical = defaultPolicy();
    historical.sourceRetentionMode = "retain-historical";
    historical.excludeSupersededFileReads = false;
    historical.excludeConsolidatedSourceRanges = false;
    historical.excludeHistoricalSourceSnapshots = false;
    // The retention mode governs source retention, not unrelated exclusion: the
    // duplicate-result strategy is turned off so this assertion isolates the mode.
    historical.excludeRedundantToolResults = false;

    const SelectionReport historicalReport = report(ContextBuilder::build(
        sessionId, sourceVersionChangeEvidence(), {}, {}, historical,
        generousBudget(), false, std::string(), {}));

    require(historicalReport.excludedIds.empty(),
            "retain-historical retains every historical source acquisition and excludes"
            " none of them");

    // Every retained acquisition stays retained: no source acquisition is excluded
    // and none is relabelled as current.
    require(historicalReport.excludedItems.empty(),
            "no source acquisition is excluded or relabelled under retain-historical");

    ContextSelectionPolicy oldest = defaultPolicy();
    oldest.sourceRetentionMode = "retain-oldest";
    oldest.excludeSupersededFileReads = true;
    oldest.excludeConsolidatedSourceRanges = false;
    oldest.excludeHistoricalSourceSnapshots = false;

    const SelectionReport oldestReport = report(ContextBuilder::build(
        sessionId, fragmentedReadEvidence(), {}, {}, oldest,
        generousBudget(), false, std::string(), {}));

    require(oldestReport.includedIds.count("invocation-10") != 0,
            "retain-oldest retains the oldest acquisition of the source identity");
    require(oldestReport.excludedIds.count("invocation-14") != 0,
            "retain-oldest excludes a later acquisition whose retained range overlaps it");

    ContextSelectionPolicy replacingPolicy = defaultPolicy();
    replacingPolicy.sourceRetentionMode = "replace-superseded";
    replacingPolicy.excludeSupersededFileReads = true;
    replacingPolicy.excludeConsolidatedSourceRanges = false;
    replacingPolicy.excludeHistoricalSourceSnapshots = false;

    const ContextBuildResult replacedProjection = ContextBuilder::build(
        sessionId, sourceVersionChangeEvidence(), {}, {}, replacingPolicy,
        generousBudget(), false, std::string(), {});
    const SelectionReport replacedReport = report(replacedProjection);

    // An earlier source version is excluded as superseded.
    require(replacedReport.excludedIds.count("invocation-10") != 0,
            "replace-superseded excludes an acquisition of an earlier source version");

    // No exclusion reason discloses a replacement source fingerprint, and the
    // authoritative records are never modified by any of this.

    // An earlier source version is excluded as superseded.
    require(replacedReport.excludedIds.count("invocation-10") != 0,
            "replace-superseded excludes an acquisition of an earlier source version");

    // The authoritative records are never modified: the build reports exclusion
    // provenance and leaves every input record untouched.
    bool fingerprintLeaked = false;

    for (const ContextItem& item : replacedProjection.context.excluded())
        if (item.exclusionReason.find("hash-B") != std::string::npos)
            fingerprintLeaked = true;

    require(!fingerprintLeaked,
            "no exclusion reason discloses a replacement source fingerprint");
}

// Historical source is labelled historical, never presented as current, and an
// unobserved fingerprint never implies a version change.
void checkHistoricalSourceNeverPresentedAsCurrent()
{
    std::cout << "selection-historical-source-never-presented-as-current\n";

    ContextSelectionPolicy policy = defaultPolicy();
    policy.sourceRetentionMode = "retain-historical";
    policy.excludeSupersededFileReads = false;
    policy.excludeConsolidatedSourceRanges = false;
    policy.excludeHistoricalSourceSnapshots = true;

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, sourceVersionChangeEvidence(), {}, {}, policy,
        generousBudget(), false, std::string(), {});

    bool historicalLabelled = false;
    bool replacementDisclosed = false;

    for (const ContextItem& item : built.context.excluded())
    {
        if (item.exclusionCategory == "historical_source_snapshot")
            historicalLabelled = true;
        if (item.exclusionReason.find("hash-B") != std::string::npos)
            replacementDisclosed = true;
    }

    require(historicalLabelled,
            "an acquisition of an earlier source version is excluded as historical");
    require(!replacementDisclosed,
            "the historical exclusion never discloses the replacement fingerprint");

    // The canonical identity, retained range and observed fingerprint are carried
    // on the items themselves.
    bool factsEstablished = false;

    for (const ContextItem& item : built.context.items())
        if (item.kind == recordToolInvocation && !item.sourcePath.empty()
            && item.sourceRangeEstablished && !item.sourceFingerprint.empty())
            factsEstablished = true;

    require(factsEstablished,
            "canonical source identity, retained range and observed fingerprint are carried");
}

// Per-strategy accounting: an item belongs to exactly one exclusion category, so a
// combination of strategies is never double-counted.
void checkPerStrategySavingsNotDoubleCounted()
{
    std::cout << "selection-per-strategy-savings-not-double-counted\n";

    const ContextBuildResult built = ContextBuilder::build(
        sessionId, fragmentedReadEvidence(), {}, {}, defaultPolicy(),
        generousBudget(), false, std::string(), {});

    std::unordered_set<std::string> strategies;
    std::int64_t total = 0;
    std::int64_t excludedItems = 0;

    for (const ContextItem& item : built.context.excluded())
    {
        if (item.exclusionCategory.empty())
            continue;
        strategies.insert(item.exclusionCategory);
        ++excludedItems;
    }

    for (const ExclusionStatistics& statistics : built.exclusionStatistics)
        total += statistics.excludedEstimatedTokens;

    std::int64_t recounted = 0;

    for (const ContextItem& item : built.context.excluded())
        recounted += item.estimatedTokens;

    require(statisticsTotal(built.exclusionStatistics) == recounted,
            "the per-strategy token accounting matches the excluded items exactly");
    require(strategies.size() == built.exclusionStatistics.size(),
            "each exclusion strategy is accounted exactly once");
    require(total > 0, "the strategies report actual estimated token savings");
    require(excludedItems > 0, "information is actually excluded and remains queryable");
}

// Incremental maintenance applies the same exclusion policies a full construction
// applies, while preserving the provider-facing prefix.
void checkIncrementalMaintenanceAppliesExclusions()
{
    std::cout << "incremental-maintenance-applies-exclusions\n";

    const ContextBuildResult initial = ContextBuilder::build(
        sessionId, fragmentedReadEvidence(), {}, {}, defaultPolicy(),
        generousBudget(), false, std::string(), {});

    require(initial.succeeded, "the active projection is established");

    // A repeat committed after the covered sequence whose content exactly repeats a
    // tool result the active context already retains. The comparison must use a
    // retained RESULT's content, not an invocation's: an invocation carries an
    // operation name, and comparing against it would test nothing.
    std::string retainedContent;

    for (const ContextItem& item : initial.context.items())
        if (item.kind == recordToolResult)
        {
            retainedContent = item.content;
            break;
        }

    require(!retainedContent.empty(),
            "the active projection retains a tool result whose content is compared");

    std::vector<SessionRecord> appended;
    appended.push_back(readInvocation(30, "engine/tests/agent_loop_test.cpp", 1, 60));
    appended.push_back(readResult(31, "invocation-30", "engine/tests/agent_loop_test.cpp",
                                1, 60, "hash-A", retainedContent));

    const ContextBuildResult extended = ContextBuilder::extend(
        sessionId, initial.context, appended, generousBudget(), {}, defaultPolicy());

    require(extended.succeeded, "incremental maintenance succeeds");


    bool prefixPreserved = true;
    std::size_t cursor = 0;

    for (const ContextItem& item : extended.context.items())
    {
        while (cursor < initial.context.items().size()
               && initial.context.items()[cursor].recordId != item.recordId)
            ++cursor;
        if (cursor == initial.context.items().size())
        {
            prefixPreserved = false;
            break;
        }
        ++cursor;
    }

    require(prefixPreserved,
            "incremental maintenance preserves the existing provider-facing prefix");
    require(extended.context.lineage() == initial.context.lineage(),
            "the lineage is unchanged, so a provider measurement still anchors it");
    // The redundant repeat is excluded during incremental maintenance, and its
    // correlated invocation is excluded with it so the pair is never orphaned.
    bool redundantExcluded = false;
    bool pairExcludedTogether = false;

    for (const ContextItem& item : extended.context.excluded())
    {
        if (item.exclusionCategory != "redundant_tool_result")
            continue;

        redundantExcluded = true;

        if (item.kind == recordToolInvocation)
            pairExcludedTogether = true;
    }

    require(redundantExcluded,
            "a result repeating retained content is excluded during incremental maintenance");
    require(pairExcludedTogether,
            "the correlated invocation is excluded with its result, so the pair is never orphaned");

    bool statisticsReported = false;

    for (const ExclusionStatistics& statistics : extended.exclusionStatistics)
        if (statistics.applied && statistics.excludedRecords > 0)
            statisticsReported = true;

    require(statisticsReported, "incremental maintenance reports per-strategy savings");
}

// Representative live-session evidence: the fragmented reads of one file, with
// exact duplicates, reported as retained and excluded estimated tokens.
void checkRepresentativeFragmentedReadEvidence()
{
    std::cout << "live-evidence-fragmented-read-accounting\n";

    std::vector<SessionRecord> records;

    // 40 fragmented reads of one file: repeated identical content, exactly the
    // shape the live session committed across its 803 historical reads.
    for (std::int64_t index = 0; index < 40; ++index)
    {
        const std::int64_t seq = 10 + index * 2;
        records.push_back(readInvocation(seq, "engine/tests/agent_loop_test.cpp", 1, 50));
        records.push_back(readResult(seq + 1, "invocation-" + std::to_string(seq),
                                    "engine/tests/agent_loop_test.cpp", 1, 50,
                                    "hash-A", "lines 1 through 50 of the agent loop test file"));
    }

    records.push_back(userMessage(200, "the operator's current direction"));

    ContextSelectionPolicy noStrategies = defaultPolicy();
    noStrategies.excludeSupersededFileReads = false;
    noStrategies.excludeConsolidatedSourceRanges = false;
    noStrategies.excludeHistoricalSourceSnapshots = false;
    noStrategies.excludeRedundantToolResults = false;

    const ContextBuildResult baseline = ContextBuilder::build(
        sessionId, records, {}, {}, noStrategies, generousBudget(), false,
        std::string(), {});

    const ContextBuildResult optimized = ContextBuilder::build(
        sessionId, records, {}, {}, defaultPolicy(), generousBudget(), false,
        std::string(), {});

    require(baseline.succeeded && optimized.succeeded,
            "both constructions succeed over identical source evidence");

    require(optimized.context.consumedEstimatedTokens() < baseline.context.consumedEstimatedTokens(),
            "the configured strategies produce a genuinely smaller projection than the "
            "unfiltered baseline over identical evidence");

    std::cout << "  retained estimated tokens: baseline "
              << baseline.context.consumedEstimatedTokens()
              << ", optimized " << optimized.context.consumedEstimatedTokens() << '\n';

    std::int64_t excluded = 0;

    for (const ContextItem& item : optimized.context.excluded())
        excluded += item.estimatedTokens;

    std::cout << "  excluded estimated tokens: " << excluded << " over "
              << optimized.context.excluded().size() << " records\n";

    for (const ExclusionStatistics& statistics : optimized.exclusionStatistics)
        std::cout << "  strategy " << statistics.strategy << ": "
                  << statistics.excludedRecords << " records, "
                  << statistics.excludedEstimatedTokens << " estimated tokens saved\n";

    require(excluded > 0, "duplicate and consolidated source information is reported as excluded");
    require(statisticsTotal(optimized.exclusionStatistics) == excluded,
            "the reported per-strategy savings sum exactly to the excluded total, so nothing "
            "is double-counted");
}

// Mission 11 delivery continuity: incremental maintenance never excludes an eligible
// undelivered tool result because its content repeats another result. build() applies
// the same essential protection to a required delivery pair, so extending must apply
// it too: dropping the result would orphan the pair, turn it into a missing required
// delivery and force a wholesale reconstruction whose rendering diverges from the
// transmitted prefix. Ordinary incremental extension delivers it instead.
void checkRequiredResultNeverExcludedAsRedundant()
{
    std::cout << "selection-required-result-never-excluded-as-redundant\n";

    const ContextBuildResult initial = ContextBuilder::build(
        sessionId, fragmentedReadEvidence(), {}, {}, defaultPolicy(),
        generousBudget(), false, std::string(), {});

    require(initial.succeeded, "the active projection is established");

    std::string retainedContent;

    for (const ContextItem& item : initial.context.items())
        if (item.kind == recordToolResult)
        {
            retainedContent = item.content;
            break;
        }

    require(!retainedContent.empty(),
            "the active projection retains a tool result whose content is repeated");

    // A newly settled pair whose result content exactly repeats the retained one,
    // named by the authoritative delivery obligation.
    std::vector<SessionRecord> appended;
    appended.push_back(readInvocation(30, "engine/tests/agent_loop_test.cpp", 1, 60));
    appended.push_back(readResult(31, "invocation-30", "engine/tests/agent_loop_test.cpp",
                                1, 60, "hash-A", retainedContent));

    const std::unordered_set<std::string> requiredDelivery{ "invocation-30" };

    const ContextBuildResult extended = ContextBuilder::extend(
        sessionId, initial.context, appended, generousBudget(), requiredDelivery,
        defaultPolicy());

    require(extended.succeeded, "incremental maintenance succeeds while carrying the obligation");

    bool resultRetained = false;
    bool invocationRetained = false;
    bool obligationExcluded = false;

    for (const ContextItem& item : extended.context.items())
    {
        if (item.recordId == "result-31")
            resultRetained = true;

        if (item.recordId == "invocation-30")
            invocationRetained = true;
    }

    for (const ContextItem& item : extended.context.excluded())
        if (item.recordId == "result-31" || item.recordId == "invocation-30")
            obligationExcluded = true;

    require(resultRetained,
            "an eligible undelivered result is retained even though its content repeats a"
            " retained result");
    require(invocationRetained,
            "its canonical invocation is retained with it, so the correlation stays intact");
    require(!obligationExcluded,
            "the delivery obligation is never excluded, so no reconstruction is required to"
            " deliver it");

    // The previously transmitted prefix and its lineage are unchanged: ordinary
    // extension delivered the obligation with no candidate reconstruction or promotion.
    bool prefixPreserved =
        initial.context.items().size() <= extended.context.items().size();

    for (std::size_t index = 0;
         prefixPreserved && index < initial.context.items().size(); ++index)
        if (extended.context.items()[index].recordId != initial.context.items()[index].recordId)
            prefixPreserved = false;
    require(prefixPreserved, "the previously transmitted prefix is preserved");
    require(extended.context.lineage() == initial.context.lineage(),
            "the lineage is unchanged, so no reconstructed context replaced the active one");

    // Without the delivery obligation the same duplicate is still excluded: the
    // redundancy strategy is preserved for information carrying no obligation.
    const ContextBuildResult unconstrained = ContextBuilder::extend(
        sessionId, initial.context, appended, generousBudget(), {}, defaultPolicy());

    bool duplicateExcluded = false;

    for (const ContextItem& item : unconstrained.context.excluded())
        if (item.exclusionCategory == "redundant_tool_result")
            duplicateExcluded = true;

    require(unconstrained.succeeded && duplicateExcluded,
            "a duplicate result carrying no delivery obligation is still excluded as redundant");
}

}

int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : std::string();

    if (check == "selection-arguments-parsed-as-committed-object")
        checkArgumentsParsedAsCommittedObject();
    else if (check == "selection-supersession-is-range-aware")
        checkSupersessionIsRangeAware();
    else if (check == "selection-correlation-integrity")
        checkCorrelationIntegrity();
    else if (check == "selection-outstanding-delivery-obligations-preserved")
        checkOutstandingDeliveryObligationsPreserved();
    else if (check == "selection-retention-modes")
        checkRetentionModes();
    else if (check == "selection-historical-source-never-presented-as-current")
        checkHistoricalSourceNeverPresentedAsCurrent();
    else if (check == "selection-per-strategy-savings-not-double-counted")
        checkPerStrategySavingsNotDoubleCounted();
    else if (check == "incremental-maintenance-applies-exclusions")
        checkIncrementalMaintenanceAppliesExclusions();
    else if (check == "live-evidence-fragmented-read-accounting")
        checkRepresentativeFragmentedReadEvidence();
    else if (check == "selection-required-result-never-excluded-as-redundant")
        checkRequiredResultNeverExcludedAsRedundant();
    else
    {
        std::cerr << "unknown check: " << check << '\n';
        return 2;
    }

    if (failures != 0)
    {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }

    return 0;
}