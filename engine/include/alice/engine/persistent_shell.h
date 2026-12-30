#ifndef ALICE_ENGINE_PERSISTENT_SHELL_H
#define ALICE_ENGINE_PERSISTENT_SHELL_H

//
// persistent_shell.h — the one persistent Bash session process (Mission 7,
// Stage 2).
//
// This is a genuine persistent shell process, not a persistent worker object
// launching a disposable shell per command: one long-lived shell child is
// spawned once and every command is dispatched into it. Shell state, the
// working directory and the environment survive between invocations, so a
// command's `cd`, `export` and variables are retained for the session.
//
// Command completion and the actual exit status arrive through an independent
// control channel (descriptor 3), never through spoofable command output: the
// command's stdout and stderr are captured on their own descriptors (4 and 5)
// and are never presented as the completion signal. A dispatch settles only
// after its DONE and READY control lines are observed for its own nonce —
// the verified reuse boundary — and only then is another command admitted.
//
// The operating-system work follows the engine's established process
// lifecycle: an isolated process group, non-blocking bounded reads, self-
// enforced dispatch deadline, cancellation that reaches the command's
// descendants without destroying the shell where possible, bounded cleanup
// and reaping. The dispatch line carries the command base64-encoded, so the
// command text is never re-quoted through the shell and ordinary output can
// never settle an execution.
//
// This component owns only the shell process, its dispatches, its output and
// its timing. Each owning state machine keeps its own lifecycle, validation
// and settlement responsibilities; nothing here decides an invocation's
// disposition beyond reporting what actually happened.
//

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>

namespace alice::engine::execution
{

// Explicit resource boundaries of one persistent shell session.
struct ShellSessionSettings
{
    // Bounded increment of output read per pumping opportunity, per stream.
    std::size_t transferChunkBytes = 64u * 1024u;

    // Bound on each stream's retained output per dispatch, applied
    // independently to stdout and stderr. Output beyond it is drained so the
    // command is never obstructed, but it is not retained, and the outcome
    // states the discarded byte count truthfully: discarded bytes are not
    // retained and are never claimed as retrievable. Zero states unbounded
    // retention: every byte read is retained.
    //
    // This durable retention bound is a boundary of its own. The model-facing
    // presentation bound is applied independently by the session worker, so
    // increasing durable retention never increases the size of what reaches the
    // inference context.
    std::size_t maximumOutputBytes = 1u * 1024u * 1024u;
    // The dispatch deadline, set per dispatch from the one authoritative
    // deadline policy. Zero removes it.
    std::chrono::milliseconds dispatchDeadline{ 0 };

    // The bounded wait for the verified reuse boundary after a cancellation
    // or an expired deadline. If the boundary is never reached within it, the
    // shell is ended and the dispatch is reported as what actually happened.
    std::chrono::milliseconds boundaryGrace{ 2000 };

    // After a cancellation request, descendants receive SIGTERM; this bounded
    // grace precedes their SIGKILL escalation.
    std::chrono::milliseconds cancelGrace{ 1000 };

    // The persistent shell program. Falls back to /bin/bash when absent.
    std::string shellPath{ "/bin/bash" };

    bool validate(std::string& message) const;
};

// What actually happened to one dispatch. Every member states an observed
// fact; nothing is estimated and nothing is inferred from absence.
enum class DispatchDisposition
{
    // Nothing was dispatched.
    None,

    // The command completed and its exit status was reported by the shell.
    Exited,

    // Cancellation was requested and applied to the command.
    Cancelled,

    // The dispatch deadline expired.
    TimedOut,

    // The shell died or its control channel was lost; no exit status is
    // claimed for the dispatch.
    Lost,

    // The shell could not be started.
    LaunchFailure
};

struct DispatchOutcome
{
    // Whether a dispatch was actually admitted into the shell.
    bool dispatched = false;

    // Whether the dispatch settled: DONE and READY observed and both output
    // streams drained.
    bool settled = false;

    // Whether the verified reuse boundary was established, so another command
    // may be admitted.
    bool reuseEstablished = false;

    DispatchDisposition disposition = DispatchDisposition::None;

    // The exit status the shell reported. Known only for a completed command:
    // a cancellation, a timeout and a loss claim no exit status, because none
    // was earned.
    int exitStatus = 0;
    bool exitStatusKnown = false;

    // The command's actual stdout and stderr, captured independently from the
    // dispatch. Raw bytes are preserved; the retained bound is stated.
    std::string stdoutData;
    std::string stderrData;
    std::size_t stdoutBytesRead = 0;
    std::size_t stderrBytesRead = 0;
    std::size_t stdoutDiscarded = 0;
    std::size_t stderrDiscarded = 0;
    bool stdoutBounded = false;
    bool stderrBounded = false;

    // The number of output chunks actually read for this dispatch.
    std::uint64_t chunkCount = 0;

    // The working directory the shell reported after the dispatch. Empty when
    // it was never reported.
    std::string cwd;

    // Whether the shell reported the capture as partial (outstanding jobs).
    bool capturePartial = false;

    // An infrastructure failure in words a consumer can report. Empty when
    // there was none.
    std::string failure;
};

// One persistent Bash shell session. It owns its own process, dispatches,
// output, timing and cleanup.
class PersistentShellSession final
{
public:
    PersistentShellSession(ShellSessionSettings settings, std::string workingDirectory);

    ~PersistentShellSession();

    PersistentShellSession(const PersistentShellSession&) = delete;
    PersistentShellSession& operator=(const PersistentShellSession&) = delete;

    // Spawn the persistent shell. Returns promptly after submission; a launch
    // failure is reported truthfully and leaves nothing running.
    bool startShell(std::string& failureMessage);

    // Admit one command into the shell. The verified reuse boundary must be
    // established (or the shell freshly started). Non-blocking: the dispatch
    // line is written in bounded increments. A dispatch that cannot be
    // admitted is refused with its real reason.
    bool dispatch(const std::string& command, const std::string& cwdOverride,
                  std::string& failureMessage);

    // The deadline this dispatch is given, taken from the one authoritative
    // deadline policy. Applied before dispatching; zero removes it.
    void setDispatchDeadline(std::chrono::milliseconds deadline);

    // One bounded, non-blocking pumping opportunity: it reads the control
    // channel and both output streams now available, applies a cancellation
    // request and enforces the dispatch deadline. Returns whether the current
    // dispatch is now settled.
    bool pump();

    // Request termination of the dispatched command's descendants. It requests
    // termination; it does not assert it, and the shell's own completion is
    // reported through the control channel. The shell itself survives wherever
    // the command ends.
    void requestCancellation();

    bool cancellationRequested() const;

    // Whether the shell process is alive and unreaped.
    bool shellAlive() const;

    // Whether a dispatch is in flight and has not settled.
    bool dispatchInFlight() const;

    // Whether the current dispatch settled and its outcome is known.
    bool settled() const;

    // Whether the verified reuse boundary is established.
    bool reuseEstablished() const;

    DispatchOutcome outcome() const;

    // The shell's process identity. Zero when none is running.
    int shellProcessId() const;
    int shellProcessGroup() const;

    // The session's current working directory: the directory the shell most
    // recently reported, or the spawn directory when nothing was reported.
    std::string workingDirectory() const;

    // How long the current dispatch has been in flight, in milliseconds.
    // Negative when none is.
    std::int64_t dispatchElapsedMillis() const;

    // End the shell, reap it and drain the streams. Idempotent. This is what
    // a session close and an unrecoverable loss apply.
    void terminate();

private:
    // One bounded read of one stream's output now available. `drained` states
    // whether nothing is now available on that stream for this opportunity.
    void readStream(int descriptor, std::string& retained, std::size_t& bytesRead,
                    std::size_t& discarded, bool& bounded, bool& drained);

    // One bounded read of the control channel, parsing complete lines.
    void readControl();

    // Parse one control line against the pending dispatch nonce.
    void parseControlLine(const std::string& line);

    // Flush pending dispatch bytes in bounded increments.
    bool flushDispatchWrite();

    // Terminate the command's descendants; escalate to SIGKILL after the
    // cancel grace.
    void applyCancellation();

    // End the shell and reap it.
    void endShell();


    ShellSessionSettings settings_;
    std::string workingDirectory_;
    std::string currentCwd_;

    int shellPid_ = 0;
    int shellGroup_ = 0;

    int dispatchWriteFd_ = -1;
    int controlReadFd_ = -1;
    int stdoutReadFd_ = -1;
    int stderrReadFd_ = -1;

    std::string pendingDispatch_;
    std::string controlBuffer_;
    std::string pendingNonce_;

    std::atomic<bool> shellStarted_{ false };
    std::atomic<bool> shellDied_{ false };
    std::atomic<bool> shellReaped_{ false };
    std::atomic<bool> dispatchSettled_{ false };
    std::atomic<bool> reuseEstablished_{ false };
    std::atomic<bool> cancellationRequested_{ false };

    bool dispatchStarted_ = false;
    bool doneReceived_ = false;
    bool readyReceived_ = false;
    bool timedOut_ = false;
    bool cancelledApplied_ = false;
    bool capturePartialReported_ = false;
    bool descendantsKilled_ = false;
    bool shellFresh_ = false;

    int reportedExitStatus_ = 0;
    bool exitStatusKnown_ = false;

    std::chrono::steady_clock::time_point dispatchStartedAt_{};
    std::chrono::steady_clock::time_point cancelRequestedAt_{};
    std::chrono::steady_clock::time_point deadlineExpiredAt_{};
    std::chrono::steady_clock::time_point cancelAppliedAt_{};
    bool deadlineExpired_ = false;

    std::uint64_t dispatchSequence_ = 0;

    DispatchOutcome outcome_;
    std::string failure_;
};

}

#endif // ALICE_ENGINE_PERSISTENT_SHELL_H