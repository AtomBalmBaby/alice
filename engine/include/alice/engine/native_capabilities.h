#ifndef ALICE_ENGINE_NATIVE_CAPABILITIES_H
#define ALICE_ENGINE_NATIVE_CAPABILITIES_H

//
// Native capability implementations (Assignment 8).
//
// The engine-native capabilities: the consolidated file manipulation capability
// (write, edit, append, delete, move, copy, list, stat), the one authoritative
// file-reading implementation (Mission 3) and the one authoritative file-search
// implementation (Mission 4). They are registered, discovered and invoked through exactly the same
// universal capability contract as any bridged TypeScript capability, any remote
// capability or any future native one. Nothing here knows which invocation language
// originated a request, and nothing here knows which transport carries it.
// universal capability contract as any bridged TypeScript capability, any remote
// capability or any future native one. Nothing here knows which invocation language
// originated a request, and nothing here knows which transport carries it.
//
// These capabilities operate against the filesystem of the machine hosting the engine.
// Extension-hosted capabilities operate against the environment of their own host. That
// distinction is discoverable through the declaration's reporting information, which is
// explicitly not part of the functional contract.
//
// No VS Code file-operation restriction is reproduced here. The operating system and the
// engine's own configured boundaries apply. Every limit below is an explicit resource
// boundary that is reported rather than accommodated.
//
// Each execution owns its own progression, timing, result and cleanup: one independent
// state machine per invocation. A long or blocking operation therefore never obstructs
// unrelated state machines, because the work is progressed in bounded increments across
// ordinary scheduling opportunities rather than completed inside a blocking call.
//
// Deliberately absent: any second scheduler, any centralized transition manager, any
// invocation protocol of its own, any historical twinny_* naming, and any inference,
// context or agentic functionality.
//

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "alice/engine/session_context.h"
#include <filesystem>
#include <regex>
#include <utility>
#include <memory>
#include <mutex>
#include "alice/engine/project_registry.h"
#include "alice/engine/command_policy.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/execution_deadlines.h"
#include "alice/engine/process_execution.h"
#include "alice/engine/session.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/tool_workers.h"
#include "alice/engine/native_capability_support.h"

namespace alice::engine::capabilities
{

// The capability identity of the consolidated native file capabilities. Hierarchical,
// not a flat function name, and independent of the implementation language, the
// hosting process, the network transport and the serialization format. The file
// capability's read operation (Mission 3) and search operation (Mission 4) remain
// the one authoritative implementations of their kind; the file manipulation
// capability below serves write, edit, append, delete, move, copy, list and stat.
// The superseded filesystem and source namespaces are removed: one authoritative
// implementation exists per operation.
constexpr const char* fileNamespace = "file";

// Reporting information only. It states where a capability is implemented and which
// environment its operations act against, so the distinction is discoverable without
// becoming part of the functional contract.
constexpr const char* nativeHostingOrigin = "native-engine-c++";

// Which operations the consolidated native file-manipulation capability provides.
// Reading is deliberately absent: the one authoritative file-reading implementation
// is the file capability's read operation (Mission 3), so no second file reader
// exists here. Whole-file creation and replacement is one operation (write): a
// file that exists is replaced only against its verified fingerprint, reconciling
// the superseded create-or-refuse and replace semantics into one authoritative
// operation. Targeted text replacement is provided by the edit operation's
// replace_text against the fingerprint-verified snapshot, so no competing
// replace operation exists.
enum class FileOperation
{
    Unknown,
    Write,
    Edit,
    Append,
    Delete,
    Move,
    Copy,
    List,
    Stat
};

// Resolve one declared operation name.
FileOperation fileOperationFromName(std::string_view name);

// The whole-document content fingerprint: "sha256:" followed by the lowercase
// hex SHA-256 digest of the document bytes, through the established libcrypto
// boundary. Deterministic across processes and restarts. The canonical path and
// fingerprint established by file.read are the identity every fingerprint
// verification in this capability compares against.
std::string contentFingerprint(const std::string& bytes);

// Whether a supplied fingerprint matches the document bytes. The problem — an
// unsupported algorithm or a malformed digest — is reported rather than
// accommodated.
bool verifyContentFingerprint(const std::string& bytes, const std::string& fingerprint,
                              std::string& message);

// Explicit resource boundaries of the consolidated native file-manipulation
// capability. `baseDirectory` is working-directory semantics for a relative path,
// not a restriction: an absolute path is used exactly as supplied. No editor
// file-operation policy is reproduced in the native engine.
struct FileManipulationSettings
{
    std::string baseDirectory;

    // The workspace resolver used to resolve workspace-relative paths through
    // the originating session's project association (Mission 11.7, §5). Null
    // leaves relative paths resolving against baseDirectory as before; an
    // absolute path is always used exactly as supplied.
    projects::WorkspaceResolver* workspaceResolver = nullptr;

    // The session store resolver used for the stale-fingerprint recovery query.
    // It returns the session's published store for one session identity, or null
    // when none is published. The EXISTS query runs through the existing
    // SQL-backed memory on the existing database execution boundary; no second
    // history store exists. Null leaves a stale fingerprint refused.
    std::function<std::shared_ptr<alice::engine::session::SessionStore>(const std::string& sessionId)>
        sessionStoreResolver;

    // The engine-wide policy for stale-fingerprint recovery (Mission 10), resolved
    // from ~/.alice/alice.json's "file.allowStaleFingerprintRecovery" and read
    // once at engine startup. When true, a stale fingerprint the committed WAS
    // records establish was previously issued for the same session and path is
    // recovered with an explicit warning (the existing behaviour, preserved by
    // default). When false, the supplied fingerprint must match the current file;
    // a stale fingerprint is refused with actionable recovery guidance and never
    // silently recovered. In both modes an unknown or unusable fingerprint remains
    // subject to the existing rejection rules.
    bool allowStaleFingerprintRecovery = true;

    std::size_t maximumReadBytes = 4u * 1024u * 1024u;
    std::size_t maximumWriteBytes = 4u * 1024u * 1024u;
    std::size_t maximumListEntries = 4096u;

    // Bound on the number of edits one invocation may apply.
    std::size_t maximumEdits = 256;

    // Bounded number of simultaneously running file-manipulation executions.
    std::size_t maximumConcurrentWorkers = 32;

    // Bounded increment of blocking file work performed per execution opportunity.
    std::size_t transferChunkBytes = 64u * 1024u;
    // The execution's own timeout. Each execution owns and checks it.
    std::chrono::milliseconds operationTimeout{ 30000 };

    bool validate(std::string& message) const;
};

// Implementation-specific states of one file-manipulation execution.
namespace fileManipulation
{

enum State : StateValue
{
    // Resolve the path and the operation's preconditions.
    VALIDATE = 0x0100,

    // Perform the operation against the filesystem.
    EXECUTE = 0x0101,

    // A stale expected_hash is verified against the committed WAS records
    // through one SQL EXISTS query on the existing database execution boundary.
    // The execution returns promptly while the query runs.
    STALE_CHECK = 0x0103,

    // Account for the known outcome, report it and release owned resources.
    SETTLE = 0x0102
};

}

// Named here so an execution can account for its own settlement when it finishes.
class NativeFileManipulationCapability;

// One file-manipulation execution. It owns its identity, state, timing, result
// and cleanup. Several instances coexist, so several operations remain in flight
// independently. A cancellation request reaches this execution directly; it
// establishes nothing about the outcome, and the execution reports what actually
// happened.
class FileManipulationWorker final : public StateMachine
{
public:
    FileManipulationWorker(const StateMachineList& machines,
                           FileManipulationSettings settings,
                           NativeFileManipulationCapability* owner,
                           FileOperation operation,
                           std::string path,
                           protocol::Value arguments,
                           std::string correlationId,
                           protocol::InvocationEmitter* emitter,
                           std::string sessionId);

    ~FileManipulationWorker() override;

    FileManipulationWorker(const FileManipulationWorker&) = delete;
    FileManipulationWorker& operator=(const FileManipulationWorker&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    FileOperation operation() const;
    std::string path() const;

    // Cancellation reaches this execution. It requests cancellation; it does not assert it.
    void requestCancellation();
    bool cancellationRequested() const;

    bool settled() const;
    protocol::InvocationOutcome outcome() const;

protected:
    void execute() override;

private:
    void validate();
    void executeOperation();
    void executeWrite();
    void executeEdit();
    void executeAppend();
    void executeDelete();
    void executeMove();
    void executeCopy();
    void executeList();
    void executeStat();
    void resolveFingerprint(const std::string& expected, const std::string& text);
    void performWrite(const std::string& text, const std::string& warning);
    void performEdit(const std::string& text, const std::string& warning);
    void performAppend(const std::string& text, const std::string& warning);
    void settle(const protocol::InvocationOutcome& settledOutcome);
    bool timedOut() const;

    const StateMachineList& machines_;
    FileManipulationSettings settings_;
    NativeFileManipulationCapability* owner_;
    FileOperation operation_;
    std::string path_;
    protocol::Value arguments_;
    std::string correlationId_;
    protocol::InvocationEmitter* emitter_;
    std::string sessionId_;

    std::chrono::steady_clock::time_point enteredAt_{};
    std::atomic<bool> cancellationRequested_{ false };
    bool settled_ = false;
    protocol::InvocationOutcome outcome_;

    // Stale-fingerprint recovery state. The current file text is held while the
    // committed-history EXISTS query runs; the warning text is carried into the
    // successful result when the query establishes issuance.
    std::string pendingText_;
    bool staleCheckPending_ = false;
    std::shared_ptr<alice::engine::session::SessionStore> staleStore_;
    session::Submitted<session::SourceFingerprintOutcome> staleSubmission_;
    std::string staleOwner_;
};

// One registration describes every operation. An invocation claims its
// correlation identity for deferred settlement, admits one independent execution
// and returns: the terminal response arrives later from that execution,
// correlated to the identity that produced it. The capability performs no
// blocking work inside the invocation itself.
class NativeFileManipulationCapability final : public protocol::CapabilityImplementation
{
public:
    NativeFileManipulationCapability(StateMachineList& machines, FileManipulationSettings settings);

    const protocol::CapabilityDeclaration& declaration() const override;

    protocol::InvocationOutcome invoke(const protocol::InvocationRequest& request,
                                       protocol::ProtocolError& error) override;

    // Accounting for verification only. Counts, never contents.
    std::size_t invocationCount() const;
    std::size_t spawnedExecutionCount() const;
    std::size_t settledExecutionCount() const;
    std::size_t refusedExecutionCount() const;
    std::size_t deferredRefusalCount() const;

    std::size_t maximumConcurrentExecutions() const;

    // Called by one of its own executions when it settles, so the in-flight
    // count reflects executions that have actually settled.
    void recordExecutionSettled();

private:
    StateMachineList& machines_;
    FileManipulationSettings settings_;

    std::size_t invocationCount_ = 0;
    std::size_t spawnedExecutionCount_ = 0;
    std::size_t settledExecutionCount_ = 0;
    std::size_t refusedExecutionCount_ = 0;
    std::size_t deferredRefusalCount_ = 0;

    std::size_t inFlight_ = 0;
};


// ---------------------------------------------------------------------------
// The native bash capability (Mission 7, Stage 2: one execution authority).
//
// The engine's own managed shell execution, declared and served through exactly
// the same universal capability contract as every other capability. There is
// one execution authority for bash: an invocation is admitted through this
// capability into the originating session's one genuine persistent shell
// session, owned here. The shell process is long-lived: shell state, the
// working directory and the environment survive between invocations.
// Execution within a session is serialized; independent sessions run
// concurrently.
//
// Mission 7, Stage 3: one authoritative structural command classification is
// applied before any execution is admitted. Chaining, pipelines, shell
// redirection, sleep-based waiting, unmanaged background execution and
// circumvention through shell wrappers are refused. High-confidence native file
// reading and searching equivalents are refused with the registered capability
// and its usable arguments. Nothing is silently rewritten or substituted, and
// every refused attempt is recorded truthfully with executed:false.
//
// The capability performs no blocking work inside an invocation: it claims the
// correlation identity for deferred settlement, submits the command to the
// session's persistent worker and returns. The terminal response arrives later
// from that worker, correlated to the identity that produced it, and the
// invocation's tool worker publishes the result and its execution evidence
// through the existing persistence boundary.
//
// The capability identity. Hierarchical, not a flat function name.
constexpr const char* bashNamespace = "bash";

// The committed evidence of one execution, read by its identity through the
// existing persistence boundary: the separately retained stdout and stderr and
// their truthful discarded counts. Discarded bytes are not retained and are
// never reported as retrievable.
struct CommittedExecutionEvidence
{
    std::string stdoutData;
    std::string stderrData;
    std::uint64_t stdoutDiscarded = 0;
    std::uint64_t stderrDiscarded = 0;
};

// Explicit resource boundaries of the managed bash execution.
struct NativeBashSettings
{
    // Bounded increment of output read per pumping opportunity, per stream.
    std::size_t transferChunkBytes = 64u * 1024u;

    // Bound on each stream's retained output per command: the durable output
    // retention bound, applied independently to stdout and stderr. Output beyond
    // it is drained so the command is never obstructed, and its discarded byte
    // count is reported truthfully: discarded bytes are not retained and are
    // never claimed as retrievable. Zero states unbounded retention.
    //
    // It is separately configured from every model-facing delivery bound, so
    // increasing durable retention never increases model-facing output.
    std::size_t maximumOutputBytes = 1u * 1024u * 1024u;

    // The independently configurable model-facing presentation bound of one
    // settled command (Mission 12). It is a delivery boundary of its own, separate
    // from the durable retention bound above: increasing durable retention never
    // increases what reaches the inference context, and preview omission is not
    // durable deletion.
    ::alice::engine::workers::BashPresentationSettings presentation;

    // The model-facing page bound of the retained-output retrieval operations.
    // It caps one retrieval page for reading and the presented text of one
    // search, and reports when it did; it is separate from the durable retention
    // bound and from the settled-command presentation bound.
    std::size_t outputReadPageBytes = 64u * 1024u;

    // The bounded number of matching lines the retained-output search presents.
    // The search scans the whole retained stream and reports the truthful total,
    // so a bounded page is never described as the total number of matches.
    std::size_t outputSearchMatches = 1000u;

    // Bounded number of simultaneously held persistent bash sessions. A session
    // beyond it is refused explicitly rather than accommodated.
    std::size_t maximumConcurrentSessions = 8;

    // Bounded queue depth of one session's pending commands.
    std::size_t maximumQueueDepth = 64;

    // The one authoritative execution deadline policy. This capability takes
    // every command's deadline for its operation address from it, so the
    // dispatch and the independent deadline monitor never derive a bound of
    // their own. A zero deadline leaves a command unbounded only when the
    // policy itself says so.
    ::alice::engine::execution::DeadlinePolicy deadlinePolicy;

    // The bounded wait for the verified reuse boundary after a cancellation or
    // an expired deadline. If it is never reached, the shell is ended and the
    // dispatch is reported as what actually happened.
    std::chrono::milliseconds boundaryGrace{ 2000 };

    // After a cancellation request, the command's descendants receive SIGTERM;
    // this bounded grace precedes their SIGKILL escalation.
    std::chrono::milliseconds cancelGrace{ 1000 };

    // The workspace resolver used to establish a session's working directory
    // through the originating session's project association (Mission 11.7,
    // §5). Null leaves the session running in the engine's working directory
    // as before. The engine's process-wide working directory is never changed.
    projects::WorkspaceResolver* workspaceResolver = nullptr;

    // The NOW tracker live command output increments are published through.
    // Null leaves live publication unperformed as before.
    session::NowTracker* nowTracker = nullptr;

    // The session store resolver for committed execution evidence retrieval:
    // bounded reading and searching of captured output by execution identity
    // over the existing records. It never re-executes a command. An absent
    // resolver leaves retrieval reported by its absence.
    std::function<std::shared_ptr<session::SessionStore>(const std::string& sessionId)>
        storeResolver;

    // The operator-configurable native-capability preference policy applied before
    // any command is admitted (Mission 11). Bash is the universal fallback for
    // operations the enabled native capabilities do not adequately serve, and is
    // never the default mechanism for ordinary file inspection and manipulation.
    // The compiled default is Redirect for clearly equivalent source-inspection
    // operations; a legitimate shell-specific operation stays available in every
    // disposition.
    ::alice::engine::policy::NativePreferencePolicy nativePreference;

    bool validate(std::string& message) const;
};

//
// One registration describes the operations and the session and execution
// resources. An invocation claims its correlation identity for deferred
// settlement, admits its command into the session's persistent worker and
// returns: the terminal response arrives later from that worker, correlated to
// the identity that produced it. The capability performs no blocking work
// inside the invocation itself.
//
class NativeBashCapability final : public protocol::CapabilityImplementation
{
public:
    NativeBashCapability(StateMachineList& machines, NativeBashSettings settings);

    const protocol::CapabilityDeclaration& declaration() const override;

    protocol::InvocationOutcome invoke(const protocol::InvocationRequest& request,
                                       protocol::ProtocolError& error) override;

    // Request the close of every held session: each settles its queued commands
    // truthfully through their own deferred identities and ends its shell.
    // Called at engine shutdown, so no session outlives the engine silently.
    void requestShutdown();

    // Accounting for verification only. Counts, never contents.
    std::size_t invocationCount() const;
    std::size_t spawnedExecutionCount() const;
    std::size_t refusedExecutionCount() const;
    std::size_t sessionCount() const;
    std::size_t maximumConcurrentSessions() const;

private:
    // The tracked execution identities, bounded: execution identity -> its
    // originating session and its tracking sequence. Eviction is reported by
    // absence, never invented.
    struct TrackedExecution
    {
        std::string sessionId;
        std::uint64_t sequence = 0;
    };

    // Admit one command into the session named by the receiver, or the
    // originating session when no receiver is supplied.
    protocol::InvocationOutcome runCommand(const protocol::InvocationRequest& request,
                                           const std::string& sessionKey,
                                           protocol::ProtocolError& error);

    // The evidence retrieval shared by the reading and searching operations:
    // the committed stdout and stderr of one execution, by its identity, with
    // their truthful discarded counts. It never re-executes the command; a
    // result that was never committed stays missing.
    bool retrieveCommittedStreams(const protocol::InvocationRequest& request,
                                  CommittedExecutionEvidence& evidence,
                                  std::string& stream, protocol::ProtocolError& error);

    // Bounded synchronous observation of one submitted store operation on the
    // caller's own explicit deadline. Retrieval is a small indexed read over
    // the existing records; the observation never blocks the scheduling path
    // and its bound is stated, not silent.
    bool observeStoreOperation(session::Submitted<session::ToolResultOutcome>& submitted,
                               const std::shared_ptr<session::SessionStore>& store,
                               const std::string& owner,
                               session::ToolResultOutcome& outcome, std::string& failureMessage);

    // The held session for one key, created when absent under the session
    // mutex, so a key never acquires two workers. Null when the bound is
    // exhausted.
    std::shared_ptr<workers::BashSessionWorker> ensureSession(const std::string& key,
                                                              const std::string& originatingSession);

    // Track one execution identity against its originating session.
    void trackExecution(const std::string& executionId, const std::string& sessionId);

    // The originating session of one tracked execution identity, or empty.
    std::string sessionForExecution(const std::string& executionId);

    protocol::InvocationOutcome sessionStatus(const protocol::InvocationRequest& request,
                                              protocol::ProtocolError& error);
    protocol::InvocationOutcome sessionClose(const protocol::InvocationRequest& request,
                                             protocol::ProtocolError& error);
    protocol::InvocationOutcome listSessions(const protocol::InvocationRequest& request,
                                             protocol::ProtocolError& error);
    protocol::InvocationOutcome executionStatus(const protocol::InvocationRequest& request,
                                                protocol::ProtocolError& error);
    protocol::InvocationOutcome executionCancel(const protocol::InvocationRequest& request,
                                                protocol::ProtocolError& error);
    protocol::InvocationOutcome outputRead(const protocol::InvocationRequest& request,
                                           protocol::ProtocolError& error);
    protocol::InvocationOutcome outputGrep(const protocol::InvocationRequest& request,
                                           protocol::ProtocolError& error);

    StateMachineList& machines_;
    NativeBashSettings settings_;

    mutable std::mutex sessionsMutex_;
    std::unordered_map<std::string, std::shared_ptr<workers::BashSessionWorker>> sessions_;

    std::unordered_map<std::string, TrackedExecution> executionSessions_;
    std::uint64_t executionSequence_ = 0;
    static constexpr std::size_t maximumTrackedExecutions = 256;

    std::size_t invocationCount_ = 0;
    std::size_t spawnedExecutionCount_ = 0;
    std::size_t refusedExecutionCount_ = 0;
};

// ---------------------------------------------------------------------------
// The native file-search capability (Mission 4).
//
// Routine source discovery through grep, find, sed and shell pipelines is
// replaced by this native capability. It searches a single file or a directory
// recursively, with literal text or regular expressions, case sensitivity,
// traversal respects .gitignore rules and excludes binary files by default.
// Results present matching content exactly once as readable plain text and
// retain canonical path-and-line metadata as structured WAS evidence.
// queryable WAS evidence, presented to the model as readable plain text.
//
// No search database or indexing subsystem exists. Search performs real
// filesystem work only, progressed in bounded increments on one independent
// execution state machine per invocation, following the architecture
// established by FileReadWorker. Never does search invoke an external shell
// command.
// ---------------------------------------------------------------------------

// The presentation modes of one native source search (Mission 12). All three are
// served by the one authoritative native search implementation: no second search
// engine, no parallel filesystem traversal and no separate counting engine exist.
//
//  - Detailed: the existing structured match presentation and metadata, with
//    canonical path, line number, byte offset and byte length where available.
//  - Compact: matching source lines presented efficiently as "<line>: <content>"
//    grouped under their canonical file identities, with a truthful count
//    summary. The preferred default for model-facing source searches.
//  - Count: counts without returning every matching source line. Matching-line
//    counts are distinguished from individual match occurrence counts, and
//    complete versus incomplete search status is reported.
enum class SearchPresentation
{
    Detailed,
    Compact,
    Count
};

// Resolve one declared presentation name. An unknown name is refused at the
// boundary rather than accommodated with a guess.
bool searchPresentationFromName(std::string_view name, SearchPresentation& output);

// One structured match row: canonical file identity, line number, its byte
// offsets in the scanned text and the matching content. Structured match
// evidence stays queryable through WAS independently of the compact
// presentation.
struct SearchMatch
{
    std::string path;
    long long line = 0;
    std::size_t byteOffset = 0;
    std::size_t byteLength = 0;
    std::string content;
};

// Per-file count-mode accounting: a canonical file identity with its matching
// line count and its individual occurrence count.
struct FileMatchCount
{
    std::string path;
    std::int64_t matchLines = 0;
    std::int64_t occurrences = 0;
};

// Explicit resource boundaries of the native file-search capability.
struct FileSearchSettings
{
    // Working-directory semantics for a relative path, not a restriction: an
    // absolute path is used exactly as supplied.
    std::string baseDirectory;

    // The workspace resolver used to resolve workspace-relative paths through
    // the originating session's project association. Null leaves relative paths
    // resolving against baseDirectory.
    projects::WorkspaceResolver* workspaceResolver = nullptr;

    // Bounded increment of blocking search work per execution opportunity.
    std::size_t transferChunkBytes = 64u * 1024u;

    // Bounded number of simultaneously running file-search executions.
    std::size_t maximumConcurrentWorkers = 32;

    // The execution's own timeout. Each execution owns and checks it.
    std::chrono::milliseconds operationTimeout{ 30000 };

    // Byte bound of one presented matching line. A line beyond it is presented
    // truncated at a UTF-8 character boundary, and the cut is reported.
    std::size_t maximumLineBytes = 4096;

    // Aggregate byte bound of the serialized result, independent of the
    // match-count limit. JSON serialization overhead is accounted. Reaching
    // the bound stops the search, reports truncation and leaves a
    // continuation cursor.
    std::size_t maximumResultBytes = 64u * 1024u;
    // The default model-facing presentation mode for a source search (Mission
    // 12), resolved from the engine-wide configuration file section. Compact is
    // the preferred default for model-facing source searches: line-numbered
    // content grouped under canonical file identities, rather than verbose
    // structured framing. Detailed and Count remain available per invocation.
    std::string defaultPresentation = "compact";

    bool validate(std::string& message) const;
};

// Implementation-specific states of one file-search execution.
namespace fileSearch
{

enum State : StateValue
{
    // Resolve the target, the pattern and the operation's preconditions.
    VALIDATE = 0x0100,

    // Enumerate the candidate set (one file, or a recursive directory walk).
    ENUMERATE = 0x0101,

    // Continue bounded increments of blocking search work across files.
    PROGRESS = 0x0102,

    // Assemble the readable text and the structured evidence.
    ASSEMBLE = 0x0103,

    // Account for the known outcome, report it and release owned resources.
    SETTLE = 0x0104
};

}

// One compiled .gitignore rule used during directory traversal: a
// directory-relative path pattern with a directory-only flag.
struct GitignoreRule
{
    std::string pattern;
    bool directoryOnly = false;
};

// One compiled .gitignore rule set bound to the directory whose .gitignore
// produced it. Its rules are evaluated against paths relative to that base,
// so an ancestor rule applies to the whole subtree below the search root and
// a descended directory's own rules apply to its contents and descendants.
struct GitignoreScope
{
    std::filesystem::path base;
    std::vector<GitignoreRule> rules;
};

class NativeFileSearchCapability;

// One file-search execution. It owns its identity, state, timing, result and
// cleanup. Several instances coexist, so several searches remain in flight
// independently. A cancellation request reaches this execution directly; it
// establishes nothing about the outcome, and the execution reports what
// actually happened.
class FileSearchWorker final : public StateMachine
{
public:
    FileSearchWorker(const StateMachineList& machines,
                     FileSearchSettings settings,
                     NativeFileSearchCapability* owner,
                     protocol::Value arguments,
                     std::string correlationId,
                     protocol::InvocationEmitter* emitter,
                     std::string sessionId);

    ~FileSearchWorker() override;

    FileSearchWorker(const FileSearchWorker&) = delete;
    FileSearchWorker& operator=(const FileSearchWorker&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    void requestCancellation();
    bool cancellationRequested() const;

    bool settled() const;
    protocol::InvocationOutcome outcome() const;

protected:
    void execute() override;

private:
    void validate();
    void enumerate();
    void progress();
    void assemble();
    void settle(const protocol::InvocationOutcome& settledOutcome);
    bool timedOut() const;

    // Search one file's lines for matches, honouring case sensitivity and the
    // context-line count. Match content is appended to the accumulated result.
    void searchFile(const std::string& canonicalPath, long long afterLine);
    void appendContext(const std::string& canonicalPath, const SourceDocument& document,
                       long long firstLine, long long lastLine);

    // Present one match under the byte bounds, advancing the continuation
    // cursor. Returns false when the aggregate serialized bound stopped the
    // search at this position.
    bool presentMatch(const std::string& canonicalPath, long long lineNumber,
                      std::size_t byteOffset, std::size_t byteLength,
                      const std::string& content);

    // Count one matching line without constructing any match presentation: the
    // genuine count-mode accounting. Count mode never builds a massive detailed
    // presentation merely to count it.
    void countLine(const std::string& canonicalPath, std::size_t occurrences);

    const StateMachineList& machines_;
    FileSearchSettings settings_;
    NativeFileSearchCapability* owner_;
    protocol::Value arguments_;
    std::string correlationId_;
    protocol::InvocationEmitter* emitter_;
    std::string sessionId_;

    // Resolved targets and pattern state.
    std::string target_;          // canonical file or directory path
    bool directory_ = false;
    std::string pattern_;         // literal text or regex source
    bool regex_ = false;
    bool caseSensitive_ = true;
    std::string glob_;            // filename filter for directory traversal
    long long contextLines_ = 0;
    long long limit_ = 0;         // bounded result count; 0 means unbounded within limits
    long long afterLine_ = 0;     // continuation cursor: matches after this line number
    std::string afterFile_;       // continuation cursor file: resume the search after it
    bool includeBinary_ = false;  // explicit operator control: search binary files too
    bool includeIgnored_ = false; // explicit operator control: search ignored files too
    // The presentation mode actually used for this execution (Mission 12).
    SearchPresentation presentationMode_ = SearchPresentation::Compact;

    std::regex expression_;       // compiled pattern when regex_

    // Directory traversal state.
    std::vector<std::filesystem::path> candidates_;   // sorted files still to search
    std::size_t candidateIndex_ = 0;
    // Continuation resume position: the candidate to resume at and the line
    // to resume after within it.
    std::size_t resumeIndex_ = 0;
    long long resumeAfterLine_ = 0;

    // Accumulated structured matches: canonical path, line number, byte offsets
    // in the scanned text and the matching content. Structured match evidence
    // stays queryable through WAS independently of the compact presentation.
    std::vector<SearchMatch> matches_;

    // Count-mode accounting: genuine counts over the whole scanned set, never
    // derived from a truncated presentation page.
    std::int64_t totalMatchLines_ = 0;
    std::int64_t totalOccurrences_ = 0;
    std::int64_t scannedFiles_ = 0;
    std::vector<FileMatchCount> fileCounts_;

    // Result bounding state, reported truthfully.
    bool truncated_ = false;             // a byte bound actually cut the result
    bool resultBounded_ = false;         // the aggregate serialized bound stopped the search
    bool limitReached_ = false;          // the match-count limit stopped the search
    std::size_t serializedEstimate_ = 0; // accumulated serialized bytes of presented matches
    std::size_t envelopeBaseBytes_ = 0;  // serialized bytes of the fixed result members
    // Continuation cursor: the last match position considered, presented or
    // not. An oversized line advances it, so continuation never stalls on one
    // line.
    std::string cursorPath_;
    long long cursorLine_ = 0;

    // Bounded increments of file work: the file currently being read.
    std::FILE* file_ = nullptr;
    std::string currentPath_;
    std::size_t transferred_ = 0;

    std::chrono::steady_clock::time_point enteredAt_{};
    std::atomic<bool> cancellationRequested_{ false };
    bool settled_ = false;
    protocol::InvocationOutcome outcome_;
};

// One registration describes the search operation. An invocation claims its
// correlation identity for deferred settlement, admits one independent
// execution and returns: the terminal response arrives later from that
// execution, correlated to the identity that produced it. The capability
// performs no blocking work inside the invocation itself.
class NativeFileSearchCapability final : public protocol::CapabilityImplementation
{
public:
    NativeFileSearchCapability(StateMachineList& machines, FileSearchSettings settings);

    const protocol::CapabilityDeclaration& declaration() const override;

    protocol::InvocationOutcome invoke(const protocol::InvocationRequest& request,
                                        protocol::ProtocolError& error) override;

    // Accounting for verification only. Counts, never contents.
    std::size_t invocationCount() const;
    std::size_t spawnedExecutionCount() const;
    std::size_t settledExecutionCount() const;
    std::size_t refusedExecutionCount() const;
    std::size_t deferredRefusalCount() const;

    std::size_t maximumConcurrentExecutions() const;

    // Called by one of its own executions when it settles, so the in-flight
    // count reflects executions that have actually settled.
    void recordExecutionSettled();

private:
    StateMachineList& machines_;
    FileSearchSettings settings_;

    std::size_t invocationCount_ = 0;
    std::size_t spawnedExecutionCount_ = 0;
    std::size_t settledExecutionCount_ = 0;
    std::size_t refusedExecutionCount_ = 0;
    std::size_t deferredRefusalCount_ = 0;

    std::size_t inFlight_ = 0;
};
// The one authoritative native file-reading capability (Mission 3).
//
// One registration through the universal capability contract with a single
// read operation. It accepts a file path and an optional inclusive line
// range, reads the file as real operating-system work progressed in bounded
// increments on its own independent execution state machine, and returns
// human-readable line-numbered plain text together with the canonical path,
// the whole-document content fingerprint, the total line count and the
// actual returned range. It replaces the superseded filesystem.read and
// source.read readers; exactly one file-reading implementation exists.
//
// The structured result keeps path and content_hash as queryable members of
// the committed WAS result content, so SQLite can query the canonical path
// and fingerprint directly and the existing stale-fingerprint recovery used
// by file editing stays compatible.
// ---------------------------------------------------------------------------

// Explicit resource boundaries of the native file-reading capability.
struct FileReadSettings
{
    // Working-directory semantics for a relative path, not a restriction: an
    // absolute path is used exactly as supplied.
    std::string baseDirectory;

    // The workspace resolver used to resolve workspace-relative paths through
    // the originating session's project association. Null leaves relative paths
    // resolving against baseDirectory.
    projects::WorkspaceResolver* workspaceResolver = nullptr;

    // Bound on the file bytes one read accumulates. A file beyond it is
    // reported as the real capacity condition, never silently accommodated.
    std::size_t maximumReadBytes = 4u * 1024u * 1024u;

    // Bounded increment of blocking file work per execution opportunity.
    std::size_t transferChunkBytes = 64u * 1024u;

    // Bounded number of simultaneously running file-read executions.
    std::size_t maximumConcurrentWorkers = 32;

    // The execution's own timeout. Each execution owns and checks it.
    std::chrono::milliseconds operationTimeout{ 30000 };

    bool validate(std::string& message) const;
};

// Implementation-specific states of one file-read execution.
namespace fileRead
{

enum State : StateValue
{
    // Resolve the path and the operation's preconditions.
    VALIDATE = 0x0100,

    // Perform the operating-system read work.
    EXECUTE = 0x0101,

    // Continue one bounded increment of blocking file work.
    PROGRESS = 0x0102,

    // Account for the known outcome, report it and release owned resources.
    SETTLE = 0x0103
};

}

class NativeFileReadCapability;

// One file-read execution. It owns its identity, state, timing, result and
// cleanup. Several instances coexist, so several reads remain in flight
// independently. A cancellation request reaches this execution directly; it
// establishes nothing about the outcome, and the execution reports what
// actually happened.
class FileReadWorker final : public StateMachine
{
public:
    FileReadWorker(const StateMachineList& machines,
                   FileReadSettings settings,
                   NativeFileReadCapability* owner,
                   std::string path,
                   protocol::Value arguments,
                   std::string correlationId,
                   protocol::InvocationEmitter* emitter,
                   std::string sessionId);

    ~FileReadWorker() override;

    FileReadWorker(const FileReadWorker&) = delete;
    FileReadWorker& operator=(const FileReadWorker&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    std::string path() const;

    void requestCancellation();
    bool cancellationRequested() const;

    bool settled() const;
    protocol::InvocationOutcome outcome() const;

protected:
    void execute() override;

private:
    void validate();
    void executeOperation();
    void progress();
    void assembleResult();
    void settle(const protocol::InvocationOutcome& settledOutcome);
    bool timedOut() const;

    const StateMachineList& machines_;
    FileReadSettings settings_;
    NativeFileReadCapability* owner_;
    std::string path_;
    protocol::Value arguments_;
    std::string correlationId_;
    protocol::InvocationEmitter* emitter_;
    std::string sessionId_;

    std::chrono::steady_clock::time_point enteredAt_{};
    std::atomic<bool> cancellationRequested_{ false };
    bool settled_ = false;
    protocol::InvocationOutcome outcome_;

    // Owned runtime resources of this execution, released when it settles.
    std::FILE* file_ = nullptr;
    std::string accumulated_;
    std::size_t transferred_ = 0;

    // The bound this execution accumulates within, limited by the configured
    // maximum. A read reaches the bound and is reported as truncated rather than
    // refused outright, so a small range stays readable from a large file.
    std::size_t bound_ = 0;
};

// One registration describes the read operation. An invocation claims its
// correlation identity for deferred settlement, admits one independent
// execution and returns: the terminal response arrives later from that
// execution, correlated to the identity that produced it. The capability
// performs no blocking work inside the invocation itself.
class NativeFileReadCapability final : public protocol::CapabilityImplementation,
                                       public context::FreshSourceAcquirer
{
public:
    NativeFileReadCapability(StateMachineList& machines, FileReadSettings settings);

    const protocol::CapabilityDeclaration& declaration() const override;

    protocol::InvocationOutcome invoke(const protocol::InvocationRequest& request,
                                        protocol::ProtocolError& error) override;

    // The engine-owned fresh acquisition boundary for the replace-fresh mode:
    // one synchronous whole-file read through this capability's own bounded read
    // path, so no secondary filesystem reader exists beside it. A refusal is
    // reported with its real reason; nothing is invented about it.
    bool acquire(const std::string& path, context::FreshSourceAcquirer::Result& result,
                 std::string& message);

    // Accounting for verification only. Counts, never contents.
    std::size_t invocationCount() const;
    std::size_t spawnedExecutionCount() const;
    std::size_t settledExecutionCount() const;
    std::size_t refusedExecutionCount() const;
    std::size_t deferredRefusalCount() const;

    std::size_t maximumConcurrentExecutions() const;

    // Called by one of its own executions when it settles, so the in-flight
    // count reflects executions that have actually settled.
    void recordExecutionSettled();

private:
    StateMachineList& machines_;
    FileReadSettings settings_;

    std::size_t invocationCount_ = 0;
    std::size_t spawnedExecutionCount_ = 0;
    std::size_t settledExecutionCount_ = 0;
    std::size_t refusedExecutionCount_ = 0;
    std::size_t deferredRefusalCount_ = 0;

    std::size_t inFlight_ = 0;
};
// Read-only Git status capability for the selected session's authoritative project workspace.
// Only the `status` operation is declared: it returns machine-readable porcelain data
// and never depends on a connected VS Code participant.
struct GitStatusSettings
{
    projects::WorkspaceResolver* workspaceResolver = nullptr;
};

class NativeGitStatusCapability final : public protocol::CapabilityImplementation
{
public:
    explicit NativeGitStatusCapability(GitStatusSettings settings);

    const protocol::CapabilityDeclaration& declaration() const override;
    protocol::InvocationOutcome invoke(const protocol::InvocationRequest& request,
                                        protocol::ProtocolError& error) override;

    std::size_t invocationCount() const;

private:
    GitStatusSettings settings_;
    std::size_t invocationCount_ = 0;
};

// Engine-side worktree change detection: stat authoritative project directories and
// Git metadata, then publish one coalesced notification per changed project. This
// avoids creating Git processes or polling from the browser.
using GitChangeSink = std::function<void(const projects::ProjectInfo& project)>;

class GitChangeWatcher final : public StateMachine
{
public:
    enum State : StateValue
    {
        OBSERVE = 0x0100
    };

    GitChangeWatcher(projects::ProjectRegistry& registry, GitChangeSink sink,
                     std::chrono::milliseconds cadence = std::chrono::milliseconds(500));

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

protected:
    void execute() override;

private:
    projects::ProjectRegistry& registry_;
    GitChangeSink sink_;
    std::chrono::milliseconds cadence_;
    std::chrono::steady_clock::time_point lastObserveAt_;
    std::unordered_map<std::string, std::string> snapshots_;
};
}

#endif // ALICE_ENGINE_NATIVE_CAPABILITIES_H