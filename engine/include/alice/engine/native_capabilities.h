#ifndef ALICE_ENGINE_NATIVE_CAPABILITIES_H
#define ALICE_ENGINE_NATIVE_CAPABILITIES_H

//
// Native capability implementations (Assignment 8).
//
// The first useful engine-native capabilities: file reading (the one authoritative
// implementation), filesystem write, delete, list and stat. They are registered, discovered and invoked through exactly the same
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
#include <filesystem>
#include <regex>
#include <utility>
#include <memory>
#include <mutex>
#include "alice/engine/project_registry.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/execution_deadlines.h"
#include "alice/engine/process_execution.h"
#include "alice/engine/session.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/tool_workers.h"

namespace alice::engine::capabilities
{

// The capability identity. Hierarchical, not a flat function name, and independent of
// the implementation language, the hosting process, the network transport and the
// serialization format.
constexpr const char* filesystemNamespace = "filesystem";
// The capability identity of the one authoritative native file-reading
// implementation (Mission 3). Hierarchical, not a flat function name, and
// independent of the implementation language, the hosting process, the network
// transport and the serialization format. It replaces the superseded
// filesystem.read and source.read readers; one implementation exists.
constexpr const char* fileNamespace = "file";

// Reporting information only. It states where a capability is implemented and which
// environment its operations act against, so the distinction is discoverable without
// becoming part of the functional contract.
constexpr const char* nativeHostingOrigin = "native-engine-c++";

// Which operations this capability provides. Reading is deliberately absent:
// the one authoritative file-reading implementation is the file capability's
// read operation (Mission 3), so no second file reader exists here.
enum class FilesystemOperation
{
    Unknown,
    Write,
    Delete,
    List,
    Stat
};

// Resolve one declared operation name.
FilesystemOperation filesystemOperationFromName(std::string_view name);

// Explicit resource boundaries and the working directory of relative paths.
//
// `baseDirectory` is working-directory semantics for a relative path, not a restriction:
// an absolute path is used exactly as supplied. No editor file-operation policy is
// reproduced in the native engine.
struct NativeCapabilitySettings
{
    std::string baseDirectory;

    // The workspace resolver used to resolve workspace-relative paths through
    // the originating session's project association (Mission 11.7, §5). Null
    // leaves relative paths resolving against baseDirectory as before; an
    // absolute path is always used exactly as supplied.
    projects::WorkspaceResolver* workspaceResolver = nullptr;

    std::size_t maximumReadBytes = 4u * 1024u * 1024u;
    std::size_t maximumWriteBytes = 4u * 1024u * 1024u;
    std::size_t maximumListEntries = 4096u;

    // Bounded increment of blocking file work performed per execution opportunity.
    std::size_t transferChunkBytes = 64u * 1024u;

    // Bounded number of simultaneously running filesystem executions.
    std::size_t maximumConcurrentWorkers = 32;

    // The execution's own timeout. Each execution owns and checks it.
    std::chrono::milliseconds operationTimeout{ 30000 };

    bool validate(std::string& message) const;
};

// Named here so an execution can account for its own settlement when it finishes.
class NativeFilesystemCapability;

// One filesystem execution. It is an ordinary independently registered state machine.
namespace filesystem
{

// Implementation-specific states. Progression is decided by this implementation alone,
// through ordinary switch statements: no dispatch table and no transition map.
enum State : StateValue
{
    // Resolve the path and the operation's preconditions.
    VALIDATE = 0x0100,

    // Perform the operating-system operation. A small operation completes here.
    EXECUTE = 0x0101,

    // Continue one bounded increment of blocking file work, publishing increments.
    PROGRESS = 0x0102,

    // Account for the known outcome, report it and release owned resources.
    SETTLE = 0x0103
};

}

//
// One filesystem execution.
//
// It owns its identity, state, timing, result and cleanup. Several instances coexist, so
// several filesystem operations remain in flight independently and each progresses on its
// own. A cancellation request reaches this execution directly; it does not establish that
// cancellation succeeded, and the execution reports what actually happened.
//
class FilesystemWorker final : public StateMachine
{
public:
    FilesystemWorker(const StateMachineList& machines,
                      NativeCapabilitySettings settings,
                      NativeFilesystemCapability* owner,
                      FilesystemOperation operation,
                      std::string path,
                      protocol::Value arguments,
                      std::string correlationId,
                      protocol::InvocationEmitter* emitter);

    ~FilesystemWorker() override;

    FilesystemWorker(const FilesystemWorker&) = delete;
    FilesystemWorker& operator=(const FilesystemWorker&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    FilesystemOperation operation() const;
    std::string path() const;

    // Cancellation reaches this execution. It requests cancellation; it does not assert it.
    void requestCancellation();
    bool cancellationRequested() const;

    // Accounting for verification only. Counts, never contents.
    std::size_t incrementsEmitted() const;
    std::size_t bytesTransferred() const;
    bool settled() const;

    // The settled outcome, readable after settlement. Before settlement it is not a
    // claimed result; it is whatever is actually known.
    protocol::InvocationOutcome outcome() const;

protected:
    void execute() override;

private:
    void validate();
    void executeOperation();
    void progress();
    void settle(const protocol::InvocationOutcome& settled);
    bool timedOut() const;

    const StateMachineList& machines_;
    NativeCapabilitySettings settings_;
    NativeFilesystemCapability* owner_;
    FilesystemOperation operation_;
    std::string path_;
    protocol::Value arguments_;
    std::string correlationId_;
    protocol::InvocationEmitter* emitter_;

    // Owned runtime resources of this execution, released when it settles.
    std::FILE* file_ = nullptr;
    std::string accumulated_;
    std::size_t transferred_ = 0;

    // The bound this execution works within, limited by the configured maximum.
    std::size_t bound_ = 0;

    std::size_t incrementsEmitted_ = 0;
    std::string streamId_;
    bool streamOpen_ = false;

    std::atomic<bool> cancellationRequested_{ false };
    bool settled_ = false;
    protocol::InvocationOutcome outcome_;
};

//
// The native filesystem capability.
//
// One registration describes every operation. An invocation claims its correlation
// identity for deferred settlement, admits one independent execution and returns: the
// terminal response arrives later from that execution, correlated to the identity that
// produced it. The capability performs no blocking work inside the invocation itself.
//
class NativeFilesystemCapability final : public protocol::CapabilityImplementation
{
public:
        NativeFilesystemCapability(StateMachineList& machines, NativeCapabilitySettings settings);

    const protocol::CapabilityDeclaration& declaration() const override;

    protocol::InvocationOutcome invoke(const protocol::InvocationRequest& request,
                                       protocol::ProtocolError& error) override;

    // Accounting for verification only. Counts, never contents.
    std::size_t invocationCount() const;
    std::size_t spawnedExecutionCount() const;
    std::size_t settledExecutionCount() const;
    std::size_t refusedExecutionCount() const;
    std::size_t cancelledExecutionCount() const;
    std::size_t deferredRefusalCount() const;

    std::size_t maximumConcurrentExecutions() const;

    // Called by one of its own executions when it settles, so the in-flight count reflects
    // executions that have actually settled rather than those merely spawned.
    void recordExecutionSettled();

private:
        StateMachineList& machines_;
    NativeCapabilitySettings settings_;

    std::size_t invocationCount_ = 0;
    std::size_t spawnedExecutionCount_ = 0;
    std::size_t settledExecutionCount_ = 0;
    std::size_t refusedExecutionCount_ = 0;
    std::size_t cancelledExecutionCount_ = 0;
    std::size_t deferredRefusalCount_ = 0;

    // Executions currently in flight, so the concurrency bound is observable.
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

// Explicit resource boundaries of the managed bash execution.
struct NativeBashSettings
{
    // Bounded increment of output read per pumping opportunity, per stream.
    std::size_t transferChunkBytes = 64u * 1024u;

    // Bound on each stream's retained output per command: the durable output
    // retention bound. Output beyond it is drained so the command is never
    // obstructed, and its discarded byte count is reported truthfully. It is
    // separate from any model-facing delivery limit: retrieval pages carry
    // their own bounded page size.
    std::size_t maximumOutputBytes = 1u * 1024u * 1024u;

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
    // the committed stdout and stderr of one execution, by its identity. It
    // never re-executes the command; a result that was never committed stays
    // missing.
    bool retrieveCommittedStreams(const protocol::InvocationRequest& request,
                                  std::string& stdoutData, std::string& stderrData,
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
// Native source editing capability (Mission 11.9, Mission 20 ergonomics).
//
// Source editing over the filesystem of the machine hosting the engine: reading
// source files with line numbers and whole-document content fingerprints,
// creating files, appending content, replacing complete contents and applying coordinated line
// edits against one original document snapshot. It extends the existing native
// capability architecture: one registration through the same universal
// capability contract, one independent execution state machine per invocation,
// explicit resource boundaries and the established workspace resolution through
// the originating session's project association. No parallel filesystem or
// editing subsystem exists, no VS Code participant is required and the engine's
// process working directory is never consulted as a fallback beyond the
// configured base directory of an invocation without a resolved association.
//
// Edit integrity preserves the semantics established in the legacy
// implementation: fingerprint-based stale-document detection, validation of all
// edits before any modification, deterministic bottom-to-top application
// against the original snapshot, rejection of ambiguous or overlapping edits,
// atomic file replacement where supported, no partial modification when
// validation fails, and truthful reporting of the changes actually applied.
//
// Mission 20 ergonomics: ordinary multiline strings are accepted for content
// (an ordinary string is joined with the document's own line ending; the legacy
// array of complete lines stays accepted); content is appended through a
// dedicated operation; line and range argument names are standardized across
// operations; every successful operation returns the resulting whole-document
// fingerprint. A stale expected_hash is recovered through one SQL EXISTS query
// against the committed WAS records: when the fingerprint was previously issued
// by a successful native source operation for the same session and canonical
// path, the edit proceeds against the current file with an explicit warning;
// otherwise the existing fingerprint refusal stands. No history table, cache or
// state machine is introduced; when the fingerprints match, no history query
// happens at all.
//
// The capability identity. Hierarchical, not a flat function name.
constexpr const char* sourceNamespace = "source";
// Which operations this capability provides. Reading is deliberately absent:
// the one authoritative file-reading implementation is the file capability's
// read operation (Mission 3), so no second file reader exists here.
enum class SourceOperation
{
    Unknown,
    Create,
    Append,
    Replace,
    Edit
};

// Resolve one declared operation name.
SourceOperation sourceOperationFromName(std::string_view name);

// The whole-document content fingerprint: "sha256:" followed by the lowercase
// hex SHA-256 digest of the document bytes, through the established libcrypto
// boundary. Deterministic across processes and restarts.
std::string contentFingerprint(const std::string& bytes);

// Whether a supplied fingerprint matches the document bytes. The problem — an
// unsupported algorithm or a malformed digest — is reported rather than
// accommodated.
bool verifyContentFingerprint(const std::string& bytes, const std::string& fingerprint,
                              std::string& message);

// Explicit resource boundaries of the native source-editing capability.
struct SourceEditSettings
{
    // Working-directory semantics for a relative path, not a restriction: an
    // absolute path is used exactly as supplied.
    std::string baseDirectory;

    // The workspace resolver used to resolve workspace-relative paths through
    // the originating session's project association. Null leaves relative paths
    // resolving against baseDirectory.
    projects::WorkspaceResolver* workspaceResolver = nullptr;

    // Mission 20: the session store resolver used for the stale-fingerprint
    // recovery query. It returns the session's published store for one session
    // identity, or null when none is published. The EXISTS query runs through
    // the existing SQL-backed memory on the existing database execution
    // boundary; no second history store exists. Null leaves a stale fingerprint
    // refused exactly as before.
    std::function<std::shared_ptr<alice::engine::session::SessionStore>(const std::string& sessionId)>
        sessionStoreResolver;

    std::size_t maximumReadBytes = 4u * 1024u * 1024u;
    std::size_t maximumWriteBytes = 4u * 1024u * 1024u;

    // Bound on the number of edits one invocation may apply.
    std::size_t maximumEdits = 256;

    // Bounded increment of blocking file work per execution opportunity.
    std::size_t transferChunkBytes = 64u * 1024u;

    // Bounded number of simultaneously running source-editing executions.
    std::size_t maximumConcurrentWorkers = 32;

    // The execution's own timeout. Each execution owns and checks it.
    std::chrono::milliseconds operationTimeout{ 30000 };

    bool validate(std::string& message) const;
};

// Implementation-specific states of one source-editing execution.
namespace sourceEdit
{

enum State : StateValue
{
    // Resolve the path and the operation's preconditions.
    VALIDATE = 0x0100,

    // Perform the source operation against the filesystem.
    EXECUTE = 0x0101,

    // Mission 20: a stale expected_hash is verified against the committed WAS
    // records through one SQL EXISTS query on the existing database execution
    // boundary. The execution returns promptly while the query runs.
    STALE_CHECK = 0x0103,

    // Account for the known outcome, report it and release owned resources.
    SETTLE = 0x0102
};

}

class NativeSourceEditCapability;

//
// One source-editing execution. It owns its identity, state, timing, result
// and cleanup. Several instances coexist, so several source operations remain
// in flight independently. A cancellation request reaches this execution
// directly; it establishes nothing about the outcome, and the execution reports
// what actually happened.
//
class SourceEditWorker final : public StateMachine
{
public:
    SourceEditWorker(const StateMachineList& machines,
                      SourceEditSettings settings,
                      NativeSourceEditCapability* owner,
                      SourceOperation operation,
                      std::string path,
                      protocol::Value arguments,
                      std::string correlationId,
                      protocol::InvocationEmitter* emitter,
                      std::string sessionId);

    ~SourceEditWorker() override;

    SourceEditWorker(const SourceEditWorker&) = delete;
    SourceEditWorker& operator=(const SourceEditWorker&) = delete;

    std::string implementationName() const override;
    std::string describeState(StateValue value) const override;

    SourceOperation operation() const;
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
    void executeCreate();
    void executeAppend();
    void executeReplace();
    void executeEdit();
    void resolveFingerprint(const std::string& expected, const std::string& text);
    void performAppend(const std::string& text, const std::string& warning);
    void performReplace(const std::string& text, const std::string& warning);
    void performEdit(const std::string& text, const std::string& warning);
    void settle(const protocol::InvocationOutcome& settledOutcome);
    bool timedOut() const;

    const StateMachineList& machines_;
    SourceEditSettings settings_;
    NativeSourceEditCapability* owner_;
    SourceOperation operation_;
    std::string path_;
    protocol::Value arguments_;
    std::string correlationId_;
    protocol::InvocationEmitter* emitter_;
    std::string sessionId_;

    std::chrono::steady_clock::time_point enteredAt_{};
    std::atomic<bool> cancellationRequested_{ false };
    bool settled_ = false;
    protocol::InvocationOutcome outcome_;

    // Mission 20 stale-fingerprint recovery state. The current file text is
    // held while the committed-history EXISTS query runs; the warning text is
    // carried into the successful result when the query establishes issuance.
    std::string pendingText_;
    std::string staleWarning_;
    bool staleCheckPending_ = false;
    std::shared_ptr<alice::engine::session::SessionStore> staleStore_;
    session::Submitted<session::SourceFingerprintOutcome> staleSubmission_;
    std::string staleOwner_;
};

//
// One registration describes every operation. An invocation claims its
// correlation identity for deferred settlement, admits one independent
// execution and returns: the terminal response arrives later from that
// execution, correlated to the identity that produced it. The capability
// performs no blocking work inside the invocation itself beyond its own
// bounded file work.
//
class NativeSourceEditCapability final : public protocol::CapabilityImplementation
{
public:
    NativeSourceEditCapability(StateMachineList& machines, SourceEditSettings settings);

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
    SourceEditSettings settings_;

    std::size_t invocationCount_ = 0;
    std::size_t spawnedExecutionCount_ = 0;
    std::size_t settledExecutionCount_ = 0;
    std::size_t refusedExecutionCount_ = 0;
    std::size_t deferredRefusalCount_ = 0;

    std::size_t inFlight_ = 0;
};
// ---------------------------------------------------------------------------
// The native file-search capability (Mission 4).
//
// Routine source discovery through grep, find, sed and shell pipelines is
// replaced by this native capability. It searches a single file or a directory
// recursively, with literal text or regular expressions, case sensitivity,
// filename glob filters and optional surrounding context lines. Directory
// traversal respects .gitignore rules by default. Results carry canonical
// file paths, line numbers and matching content as structured, directly
// queryable WAS evidence, presented to the model as readable plain text.
//
// No search database or indexing subsystem exists. Search performs real
// filesystem work only, progressed in bounded increments on one independent
// execution state machine per invocation, following the architecture
// established by FileReadWorker. Never does search invoke an external shell
// command.
// ---------------------------------------------------------------------------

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
    void appendContext(const std::string& canonicalPath, const std::vector<std::string>& lines,
                       long long firstLine, long long lastLine);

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

    std::regex expression_;       // compiled pattern when regex_

    // Directory traversal state.
    std::vector<std::filesystem::path> candidates_;   // files still to search
    // Compiled .gitignore rules of the directories traversed so far.
    std::vector<GitignoreRule> ignoreRules_;
    std::size_t candidateIndex_ = 0;
    std::vector<long long> afterLines_;               // per-file continuation cursors

    // Accumulated structured matches: canonical path, line number, content.
    std::vector<std::pair<std::string, long long>> matchLines_;
    std::vector<std::string> matchContents_;

    // Bounded increments of file work: the file currently being read.
    std::FILE* file_ = nullptr;
    std::string currentPath_;
    std::string accumulated_;   // bytes read of the current file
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
// by source editing stays compatible.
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
class NativeFileReadCapability final : public protocol::CapabilityImplementation
{
public:
    NativeFileReadCapability(StateMachineList& machines, FileReadSettings settings);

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