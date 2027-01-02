#ifndef ALICE_ENGINE_TOOL_REPETITION_H
#define ALICE_ENGINE_TOOL_REPETITION_H

//
// Tool repetition intervention — the ported Twinny repeat guard.
//
// The original Twinny tool loop stops a model that keeps asking for what it
// already has: identical calls keyed by name and normalized arguments, counted
// against a three-call bound, refused before execution with a corrective
// message delivered through the ordinary tool-result path. This module ports
// that established semantics to the native engine at the common tool-dispatch
// admission boundary, so native and remotely supplied capabilities are covered
// identically, extended to a bounded lookback window: the guard considers the
// session's last N actual tool executions and matching executions need not be
// consecutive.
//
// The admission identity distinguishes meaningful operation arguments from
// incidental retrieval and presentation parameters. "limit", "after_line",
// "offset" and "context_lines" do not identify the acquisition being
// performed; their actual semantic effect appears in the committed result,
// and the result-equivalence check accounts for it: pagination, expanding
// retrieval, source modification and genuinely different searches each change
// the committed result and are never intercepted, while repeated acquisitions
// that produce the same committed result are intercepted even when their
// incidental parameters drift.
//
// It is one small indexed database query and one deterministic admission
// decision, not a subsystem:
//
//   - No separate repetition-history database, no duplicated in-memory
//     execution history, no continuously running detector, no dedicated
//     monitoring state machine and no per-tool implementations of the same
//     detector exist.
//   - The repetition evidence is read from the authoritative session database
//     through the existing SessionStore retrieval boundary: the originating
//     session's last N actual tool executions within its persistent
//     Repetition lookback setting (default 20, minimum 3), each invocation
//     joined to its correlated committed result through the authoritative
//     correlation identity, selected before any operation or argument
//     filtering. A synthetic repetition-refusal result is never execution
//     evidence.
//   - The corrective warning is never injected into a capability result. The
//     refused invocation's correlated result is committed truthfully through
//     the existing WAS persistence with its truthful refusal status and its
//     intervention marker; the corrective direction is the Mission Commander's
//     supervisor instruction, delivered through the existing instruction path
//     at the next eligible inference boundary. The refusal result is never an
//     executed tool result, so it never counts toward a later repetition.
//   - Detection logic never lives in AgentLoop: the tool workers consult this
//     guard at their own admission step and act on its decision.
//
// The intervention is independent of the Auto-continue setting and of the
// Mission Commander's availability: the refusal and its delivery proceed
// regardless. The occurrence published for the Mission Commander is recorded
// by the commander, which establishes the corrective supervisor instruction
// through the existing instruction delivery mechanism; no detection threshold,
// cancellation behaviour or enforcement policy is changed by that delivery.
//

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "alice/engine/mission_commander.h"
#include "alice/engine/protocol.h"
#include "alice/engine/session.h"

namespace alice::engine::workers
{

// The truthful correlated result content of an intercepted invocation. The
// repetition warning is never injected into it: the corrective direction is
// the Mission Commander's supervisor instruction, delivered separately
// through the existing instruction path. This content records the refusal
// fact only.
constexpr const char* repetitionRefusalContent =
    "This invocation was not executed: it was refused before execution by "
    "the tool repetition admission boundary. No tool output was produced. "
    "The corrective direction is delivered separately as a supervisory "
    "instruction.";

// The number of matching executions within the lookback window that establish
// the guard: the three most recent executions whose effective operation and
// canonical arguments match the proposal. They need not be consecutive.
constexpr std::int64_t repetitionThreshold = 3;

// The read-fragmentation detection policy held by the guard (HOTFIX —
// Fragmented File Read Detection). Resolved engine-wide from the
// engine-wide configuration's "repetition" section and carried here as plain
// data. The compiled defaults (enabled, three calls, twenty-line span) stand
// when no operator configuration is established.
struct ReadFragmentationPolicy
{
    bool enabled = true;
    std::int64_t minimumCalls = 3;
    std::int64_t maximumLineSpan = 20;
};

// One deterministic read-fragmentation detection. Advisory only: it never
// refuses, discards or expands a read and imposes no minimum read size. The
// detection triggers when the proposal plus the preceding consecutive
// file.read executions form a run of at least the configured call count
// against one canonical file whose combined inclusive line span — from the
// lowest requested start line to the highest requested end line — is at or
// below the configured maximum.
struct ReadFragmentationDecision
{
    // True when the detection triggered for this proposal.
    bool detected = false;

    // The number of file.read invocations in the triggering run, including
    // the proposal itself.
    std::int64_t callCount = 0;

    // The combined inclusive line span of the run, when bounded. A read that
    // requests no end line reads to the end of the file and makes the span
    // unbounded, so it never triggers; the span is then zero and reported as
    // absence.
    std::int64_t lineSpan = 0;

    // The canonical file every read in the run targeted.
    std::string path;

    // References to the preceding matching executions: their invocation record
    // identities and committed sequence positions, oldest first. The proposal
    // itself is not a preceding execution and is not referenced here.
    std::vector<std::string> precedingInvocationIds;
    std::vector<std::int64_t> precedingSeqs;

    // The detection reason, reported truthfully.
    std::string reason;
};
// One deterministic admission decision.
struct RepetitionDecision
{
    // True when the proposal was intercepted before execution.
    bool intercepted = false;

    // The three most recent matching executions observed within the lookback
    // window behind the proposal.
    std::int64_t repetitionCount = 0;

    // References to those three matching executions: their invocation record
    // identities and committed sequence positions, oldest first.
    std::vector<std::string> precedingInvocationIds;
    std::vector<std::int64_t> precedingSeqs;

    // The intervention reason, reported truthfully.
    std::string reason;
};

class ToolRepetitionGuard
{
public:
    explicit ToolRepetitionGuard(commander::MissionCommanderRegistry* commanders = nullptr);

    ToolRepetitionGuard(const ToolRepetitionGuard&) = delete;
    ToolRepetitionGuard& operator=(const ToolRepetitionGuard&) = delete;

    // Submit the single bounded retrieval of the originating session's last
    // lookback-window actual tool executions, bounded by the session's
    // persistent Repetition lookback setting. Never blocks; the caller
    // observes completion through the existing scope boundary.
    session::Submitted<session::RecentExecutionsOutcome> observe(
        session::SessionStore& store, const std::string& sessionId, const std::string& owner);

    // The deterministic admission decision: within the retrieved window the
    // three most recent executions whose effective operation and meaningful
    // argument identity match the proposal are selected — they need not be
    // consecutive — and the proposal is intercepted when their three committed
    // result contents are equivalent excluding incidental execution metadata.
    // Incidental retrieval and presentation parameters ("limit", "after_line",
    // "offset", "context_lines") are excluded from the identity, and their
    // actual semantics are accounted by the equivalence check: a variation
    // that genuinely retrieved new information changes the committed result
    // and never intercepts. Fewer than three matching executions within the
    // window, or a genuinely changed result among them, never intercept.
    static RepetitionDecision decide(const std::string& operation,
                                     const protocol::Value& arguments,
                                     const std::vector<session::RecentExecution>& recent);

    // The canonical argument identity: compact JSON with object keys in
    // lexicographic order and numeric values normalized, so key order, spacing
    // and numeric form never create a false difference.
    static std::string canonicalArguments(const protocol::Value& arguments);

    // The canonical identity of one committed argument text, parsed through
    // the existing JSON boundary. Unparseable text stays absence (empty) and
    // is never repaired.
    static std::string canonicalArgumentsJson(const std::string& committedJson);

    // The canonical identity of the meaningful operation arguments: compact
    // JSON with object keys in lexicographic order and numeric values
    // normalized, excluding the incidental retrieval and presentation
    // parameters ("limit", "after_line", "offset", "context_lines") whose
    // actual semantic effect appears in the committed result and is accounted
    // by the admission decision's result-equivalence check.
    static std::string canonicalMeaningfulArguments(const protocol::Value& arguments);

    // The canonical identity of the meaningful arguments of one committed
    // argument text, parsed through the existing JSON boundary. Unparseable
    // text stays absence (empty) and is never repaired.
    static std::string canonicalMeaningfulArgumentsJson(const std::string& committedJson);

    // The read-fragmentation detection policy the guard applies, as the
    // operator configuration resolved it. The compiled defaults stand until an
    // operator policy is set.
    void setReadFragmentationPolicy(ReadFragmentationPolicy policy);

    ReadFragmentationPolicy readFragmentationPolicy() const;

    // The deterministic read-fragmentation detection: the proposal and the
    // preceding consecutive file.read executions against one canonical file are
    // examined within the retrieved window. The run triggers when it holds at
    // least the configured call count and its combined inclusive line span is
    // at or below the configured maximum. Different arguments do not exempt a
    // call: only the canonical file and the combined span decide. A disabled
    // policy, a different file, a non-file.read interruption, a run below the
    // call count, a span above the maximum, or a read to the end of the file
    // never trigger. This is advisory: it never refuses or discards a read.
    static ReadFragmentationDecision decideReadFragmentation(
        const std::string& operation, const protocol::Value& arguments,
        const std::vector<session::RecentExecution>& recent,
        const ReadFragmentationPolicy& policy);

    // The canonical identity of the file one read invocation targets: its
    // "path" argument, lexically normalized, so incidental path spelling never
    // creates a false difference. Empty when the invocation names no path.
    static std::string canonicalReadPath(const protocol::Value& arguments);

    // The canonical identity of one committed argument text's target path,
    // parsed through the existing JSON boundary. Unparseable text stays absence
    // (empty) and is never repaired.
    static std::string canonicalReadPathJson(const std::string& committedJson);

    // Publish the read-fragmentation occurrence for the Mission Commander of
    // the originating session through the existing notification
    // infrastructure. Absence stays absence: with no registry or no commander
    // the occurrence is not published anywhere. The detection itself proceeds
    // regardless and never gates on the commander's availability.
    void publishReadFragmentation(const std::string& sessionId,
                                  const std::string& invocationRecordId,
                                  const std::string& operation,
                                  const ReadFragmentationDecision& decision) const;

    // Publish the intervention occurrence for the Mission Commander of the
    // originating session through the existing notification infrastructure.
    // Absence stays absence: with no registry or no commander the intervention
    // itself still proceeds.
    commander::InterventionLevel publishIntervention(const std::string& sessionId,
                             const std::string& invocationRecordId,
                             const std::string& operation,
                             const RepetitionDecision& decision) const;

    commander::MissionCommanderRegistry* commanders() const;

    // The effective per-session repetition lookback as the guard holds it, for
    // operator status reporting: refreshed from authoritative retrievals and
    // from operator settings, and the documented default until observed.
    std::int64_t lookback(const std::string& sessionId) const;

    // Whether the effective lookback is persisted for the session.
    bool lookbackPersisted(const std::string& sessionId) const;

    // Record the authoritative lookback for one session.
    void rememberLookback(const std::string& sessionId, std::int64_t value, bool persisted);

    // Whether the guard holds any recorded setting for one session.
    bool holdsLookback(const std::string& sessionId) const;

private:
    struct LookbackSetting
    {
        std::int64_t value = session::defaultRepetitionLookback;
        bool persisted = false;
    };

    commander::MissionCommanderRegistry* commanders_;
    mutable std::mutex lookbackMutex_;
    std::unordered_map<std::string, LookbackSetting> lookbackBySession_;
    mutable std::mutex fragmentationMutex_;
    ReadFragmentationPolicy fragmentationPolicy_;
};

}

#endif // ALICE_ENGINE_TOOL_REPETITION_H