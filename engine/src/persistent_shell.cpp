//
// persistent_shell.cpp — the one persistent Bash session process
// (Mission 7, Stage 2).
//
// The operating-system work is here once: one long-lived shell child, dispatch
// lines written to its stdin in bounded increments, an independent control
// channel carrying DONE and READY for each dispatch, separately captured
// stdout and stderr descriptors, descendant cancellation that spares the shell
// wherever the command ends, self-enforced dispatch deadlines, bounded cleanup
// and reaping. No Moriarty TypeScript transport is reproduced; the equivalent
// behaviour is implemented in native C++ over the engine's established process
// lifecycle vocabulary.
//

#include "alice/engine/persistent_shell.h"

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/syscall.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace alice::engine::execution
{

// The size of one read increment. It bounds transferChunkBytes, which may ask
// for more than one read can carry.
constexpr std::size_t readBufferBytes = 64u * 1024u;

// The bound on the control-channel accumulation buffer. Control lines are
// small; exceeding the bound without a complete line is reported, not
// accommodated.
constexpr std::size_t controlBufferBound = 64u * 1024u;

// The shell fallback when the configured program is absent.
constexpr const char* fallbackShellPath = "/bin/bash";

// ---------------------------------------------------------------------------
// Base64: the dispatch line carries the command base64-encoded, so the command
// text is never re-quoted through the shell and ordinary output can never
// settle an execution.
// ---------------------------------------------------------------------------

namespace
{

const char* base64Alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64Encode(const std::string& data)
{
    std::string result;
    result.reserve((data.size() + 2) / 3 * 4);

    std::size_t i = 0;

    while (i < data.size())
    {
        const std::size_t remaining = data.size() - i;
        const std::size_t take = remaining < 3 ? remaining : 3;

        unsigned char buffer[3] = { 0, 0, 0 };

        for (std::size_t k = 0; k < take; ++k)
            buffer[k] = static_cast<unsigned char>(data[i + k]);

        result += base64Alphabet[buffer[0] >> 2];
        result += base64Alphabet[((buffer[0] & 0x03) << 4) | (buffer[1] >> 4)];
        result += (take >= 2)
                      ? base64Alphabet[((buffer[1] & 0x0F) << 2) | (buffer[2] >> 6)]
                      : '=';
        result += (take >= 3) ? base64Alphabet[buffer[2] & 0x3F] : '=';

        i += take;
    }

    return result;
}

int base64Value(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

std::string base64Decode(const std::string& text)
{
    std::string result;

    std::size_t i = 0;

    while (i + 1 < text.size())
    {
        const int high = base64Value(text[i]);
        const int low = base64Value(text[i + 1]);

        if (high < 0 || low < 0)
        {
            ++i;
            continue;
        }

        result += static_cast<char>((high << 2) | (low >> 4));

        if (i + 2 < text.size() && text[i + 2] != '=')
        {
            const int third = base64Value(text[i + 2]);

            if (third >= 0)
                result += static_cast<char>(((low & 0x0F) << 4) | (third >> 2));

            if (i + 3 < text.size() && text[i + 3] != '=')
            {
                const int fourth = base64Value(text[i + 3]);

                if (fourth >= 0)
                    result += static_cast<char>(((third & 0x03) << 6) | fourth);
            }
        }

        i += 4;
    }

    return result;
}

// Close every descriptor inherited from the engine at or above `lowest`,
// keeping the descriptors the shell was explicitly given. Descriptors 0–2 are
// the shell's own streams and 3–5 are its dispatch, output and error
// descriptors; every descriptor above them is closed, so no engine resource —
// a listening socket, a database handle — survives into the shell.
void closeInheritedDescriptorsAbove(int lowest)
{
#ifdef SYS_close_range
    ::syscall(SYS_close_range, static_cast<unsigned>(lowest),
              static_cast<unsigned>(-1), 0);
#else
    for (int descriptor = lowest; descriptor < 4096; ++descriptor)
        ::close(descriptor);
#endif
}

// Duplicate `source` onto `target`, closing the original when it differs from
// the target. When the source already is the target the duplication is a no-op
// and nothing is closed.
void duplicateAndCloseOriginal(int source, int target)
{
    ::dup2(source, target);

    if (source != target)
        ::close(source);
}

// Collect the process identities descended from `root` through /proc
// parentage, bounded. The command dispatched into the shell is a direct child;
// its own descendants are collected in the second pass.
std::vector<int> descendantsOf(int root)
{
    std::vector<int> children;
    std::vector<int> result;

    for (int candidate = 1; candidate <= 4096 && children.size() < 256; ++candidate)
    {
        std::ifstream stream("/proc/" + std::to_string(candidate) + "/stat");

        if (!stream)
            continue;

        std::string stat;
        std::getline(stream, stat);

        const std::size_t closing = stat.rfind(')');

        if (closing == std::string::npos)
            continue;

        std::istringstream after(stat.substr(closing + 1));
        std::string state;
        int parent = 0;

        if (!(after >> state >> parent))
            continue;

        if (parent == root)
            children.push_back(candidate);
    }

    result = children;

    for (int candidate = 1; candidate <= 4096 && result.size() < 256; ++candidate)
    {
        std::ifstream stream("/proc/" + std::to_string(candidate) + "/stat");

        if (!stream)
            continue;

        std::string stat;
        std::getline(stream, stat);

        const std::size_t closing = stat.rfind(')');

        if (closing == std::string::npos)
            continue;

        std::istringstream after(stat.substr(closing + 1));
        std::string state;
        int parent = 0;

        if (!(after >> state >> parent))
            continue;

        for (int child : children)
            if (parent == child)
            {
                result.push_back(candidate);
                break;
            }
    }

    return result;
}

}

bool ShellSessionSettings::validate(std::string& message) const
{
    if (transferChunkBytes == 0)
    {
        message = "the output transfer chunk must be positive";
        return false;
    }

    // Zero states unbounded retention explicitly and is a legitimate operator
    // choice; the bound is applied per stream and reported when it is reached.
    // A bound of zero is not an unusable configuration.

    if (dispatchDeadline.count() < 0)
    {
        message = "the dispatch deadline must not be negative; zero removes it";
        return false;
    }

    if (boundaryGrace.count() < 0)
    {
        message = "the boundary grace must not be negative";
        return false;
    }

    if (cancelGrace.count() < 0)
    {
        message = "the cancellation grace must not be negative";
        return false;
    }

    return true;
}

PersistentShellSession::PersistentShellSession(ShellSessionSettings settings,
                                              std::string workingDirectory)
    : settings_(std::move(settings)),
      workingDirectory_(std::move(workingDirectory))
{
}

PersistentShellSession::~PersistentShellSession()
{
    // Engine shutdown must not leave an owned shell running or unreaped.
    if (shellStarted_.load() && !shellReaped_.load())
        endShell();

    if (dispatchWriteFd_ != -1)
    {
        ::close(dispatchWriteFd_);
        dispatchWriteFd_ = -1;
    }

    if (controlReadFd_ != -1)
    {
        ::close(controlReadFd_);
        controlReadFd_ = -1;
    }

    if (stdoutReadFd_ != -1)
    {
        ::close(stdoutReadFd_);
        stdoutReadFd_ = -1;
    }

    if (stderrReadFd_ != -1)
    {
        ::close(stderrReadFd_);
        stderrReadFd_ = -1;
    }
}

bool PersistentShellSession::startShell(std::string& failureMessage)
{
    failureMessage.clear();

    if (shellStarted_.load())
    {
        failureMessage = "the persistent shell is already started";
        return false;
    }

    std::error_code directoryError;

    if (!workingDirectory_.empty() &&
        !std::filesystem::is_directory(workingDirectory_, directoryError))
    {
        failureMessage = "the session working directory does not name an existing"
                         " directory: " + workingDirectory_;
        return false;
    }

    // The configured shell program, with the documented fallback when it is
    // absent.
    std::string shell = settings_.shellPath;

    if (::access(shell.c_str(), F_OK) != 0)
        shell = fallbackShellPath;

    int dispatch[2];
    int control[2];
    int stdoutPipe[2];
    int stderrPipe[2];

    if (::pipe(dispatch) != 0 || ::pipe(control) != 0 ||
        ::pipe(stdoutPipe) != 0 || ::pipe(stderrPipe) != 0)
    {
        failureMessage = std::string("the shell session pipes could not be created: ")
                         + ::strerror(errno);
        return false;
    }

    for (int descriptor : { dispatch[0], dispatch[1], control[0], control[1],
                           stdoutPipe[0], stdoutPipe[1], stderrPipe[0], stderrPipe[1] })
        ::fcntl(descriptor, F_SETFD, FD_CLOEXEC);

    const pid_t child = ::fork();

    if (child < 0)
    {
        failureMessage = std::string("the persistent shell could not be started: ")
                         + ::strerror(errno);
        return false;
    }

    ::setpgid(child, child);

    if (child == 0)
    {
        // The child performs only async-signal-safe work until its exec.
        //
        // Descriptor 0 is the dispatch channel: the shell reads dispatch lines
        // from it. Descriptors 3, 4 and 5 are the control channel and the
        // command's stdout and stderr capture descriptors; the dispatch line's
        // own redirections point the command at them, so the command's streams
        // are captured independently of its completion.
        duplicateAndCloseOriginal(dispatch[0], STDIN_FILENO);

        // The shell's own standard streams are not the command's streams: its
        // diagnostics go to the null device and are never presented as command
        // output.
        const int nullDevice = ::open("/dev/null", O_RDWR);

        if (nullDevice != -1)
        {
            ::dup2(nullDevice, STDOUT_FILENO);
            ::dup2(nullDevice, STDERR_FILENO);
            ::close(nullDevice);
        }

        duplicateAndCloseOriginal(control[1], 3);
        duplicateAndCloseOriginal(stdoutPipe[1], 4);
        duplicateAndCloseOriginal(stderrPipe[1], 5);

        // Every inherited descriptor above the explicitly given ones is
        // closed, so no engine resource survives into the shell. Descriptors
        // 3–5 were each established by a duplication above, which closed
        // whatever the descriptor held before it.
        closeInheritedDescriptorsAbove(6);

        ::setpgid(0, 0);

        if (!workingDirectory_.empty() && ::chdir(workingDirectory_.c_str()) != 0)
            ::_exit(126);

        char* arguments[] = { const_cast<char*>(shell.c_str()),
                              const_cast<char*>("--noprofile"),
                              const_cast<char*>("--norc"),
                              const_cast<char*>("-s"),
                              nullptr };

        ::execv(shell.c_str(), arguments);
        ::_exit(127);
    }

    // The parent keeps the dispatch write end and the three read ends, the
    // reads non-blocking so bounded reads never obstruct the processing
    // context.
    ::close(dispatch[0]);
    ::close(control[1]);
    ::close(stdoutPipe[1]);
    ::close(stderrPipe[1]);

    for (int descriptor : { control[0], stdoutPipe[0], stderrPipe[0] })
    {
        const int flags = ::fcntl(descriptor, F_GETFL, 0);
        ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK);
    }

    dispatchWriteFd_ = dispatch[1];
    controlReadFd_ = control[0];
    stdoutReadFd_ = stdoutPipe[0];
    stderrReadFd_ = stderrPipe[0];

    shellPid_ = static_cast<int>(child);
    shellGroup_ = static_cast<int>(child);

    shellStarted_.store(true);
    shellFresh_ = true;

    outcome_ = DispatchOutcome();
    failure_.clear();

    return true;
}

bool PersistentShellSession::dispatch(const std::string& command,
                                      const std::string& cwdOverride,
                                      std::string& failureMessage)
{
    failureMessage.clear();

    if (!shellStarted_.load() || shellDied_.load())
    {
        failureMessage = "the persistent shell is no longer alive";
        return false;
    }

    if (dispatchStarted_ && !dispatchSettled_.load())
    {
        failureMessage = "the session already has an active dispatch";
        return false;
    }

    if (!shellFresh_ && !reuseEstablished_.load())
    {
        // The verified reuse boundary must be established before another
        // command is admitted.
        failureMessage = "the verified reuse boundary is not established;"
                         " another command cannot be admitted";
        return false;
    }

    if (command.empty())
    {
        failureMessage = "a non-empty command is required";
        return false;
    }

    // The previous dispatch's work item is settled; a new one begins here and
    // nothing of the previous command is carried into it.
    dispatchSettled_.store(false);
    reuseEstablished_.store(false);
    cancellationRequested_.store(false);
    dispatchStarted_ = false;
    doneReceived_ = false;
    readyReceived_ = false;
    timedOut_ = false;
    cancelledApplied_ = false;
    descendantsKilled_ = false;
    deadlineExpired_ = false;
    shellFresh_ = false;

    reportedExitStatus_ = 0;
    exitStatusKnown_ = false;
    capturePartialReported_ = false;

    outcome_ = DispatchOutcome();
    failure_.clear();

    const std::string commandB64 = base64Encode(command);
    pendingNonce_ = "d" + std::to_string(++dispatchSequence_);

    std::string line;

    if (!cwdOverride.empty())
    {
        // Explicit session working-directory control: the cd is engine-issued
        // shell syntax, not a model-authored command prefix, and a cd failure
        // is reported as the dispatch's own status.
        line = "__mi_st=0; "
               "__mi_cwd=$(printf %s '" + base64Encode(cwdOverride) + "' | base64 --decode); "
               "builtin cd -- \"$__mi_cwd\" || __mi_st=126; "
               "if [ \"$__mi_st\" -eq 0 ]; then "
               "__mi_cmd=$(printf %s '" + commandB64 + "' | base64 --decode); "
               "eval \"$__mi_cmd\" >&4 2>&5; __mi_st=$?; fi; "
               "__mi_cap=complete; if [ -n \"$(jobs -pr)\" ]; then __mi_cap=partial; fi; "
               "printf 'ALICE DONE %s %d %s %s\\n' '" + pendingNonce_ + "' \"$__mi_st\" "
               "\"$(printf %s \"$PWD\" | base64 -w0)\" \"$__mi_cap\" >&3; "
               "printf 'ALICE READY %s\\n' '" + pendingNonce_ + "' >&3\n";
    }
    else
    {
        line = "__mi_cmd=$(printf %s '" + commandB64 + "' | base64 --decode); "
               "eval \"$__mi_cmd\" >&4 2>&5; __mi_st=$?; "
               "__mi_cap=complete; if [ -n \"$(jobs -pr)\" ]; then __mi_cap=partial; fi; "
               "printf 'ALICE DONE %s %d %s %s\\n' '" + pendingNonce_ + "' \"$__mi_st\" "
               "\"$(printf %s \"$PWD\" | base64 -w0)\" \"$__mi_cap\" >&3; "
               "printf 'ALICE READY %s\\n' '" + pendingNonce_ + "' >&3\n";
    }

    pendingDispatch_ += line;

    dispatchStarted_ = true;
    dispatchStartedAt_ = std::chrono::steady_clock::now();

    outcome_.dispatched = true;

    flushDispatchWrite();

    return outcome_.dispatched;
}

void PersistentShellSession::setDispatchDeadline(std::chrono::milliseconds deadline)
{
    // The deadline is taken from the one authoritative deadline policy and is
    // applied before the dispatch starts. Zero removes the bound.
    settings_.dispatchDeadline = deadline;
}
bool PersistentShellSession::flushDispatchWrite()
{
    if (dispatchWriteFd_ == -1 || pendingDispatch_.empty())
        return true;

    const ssize_t written = ::write(dispatchWriteFd_, pendingDispatch_.data(),
                                    pendingDispatch_.size());

    if (written > 0)
    {
        pendingDispatch_.erase(0, static_cast<std::size_t>(written));
        return pendingDispatch_.empty();
    }

    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
    {
        // The remainder is retained and written at the next opportunity; the
        // write never blocks the processing context.
        return false;
    }

    if (written < 0 && errno == EPIPE)
    {
        // The shell is gone; its death is observed, not inferred.
        shellDied_.store(true);
        pendingDispatch_.clear();
        return false;
    }

    failure_ = std::string("the dispatch line could not be written: ") + ::strerror(errno);
    pendingDispatch_.clear();
    return false;
}

void PersistentShellSession::readStream(int descriptor, std::string& retained,
                                        std::size_t& bytesRead, std::size_t& discarded,
                                        bool& bounded, bool& drained)
{
    drained = false;

    if (descriptor == -1)
        return;

    char buffer[readBufferBytes];

    const std::size_t chunk = settings_.transferChunkBytes < readBufferBytes
                              ? settings_.transferChunkBytes : readBufferBytes;

    const ssize_t received = ::read(descriptor, buffer, chunk);

    if (received > 0)
    {
        bytesRead += static_cast<std::size_t>(received);
        ++outcome_.chunkCount;

        // Zero states unbounded retention: every byte read is retained.
        if (settings_.maximumOutputBytes == 0)
        {
            retained.append(buffer, static_cast<std::size_t>(received));
        }
        else if (retained.size() < settings_.maximumOutputBytes)
        {
            const std::size_t remaining = settings_.maximumOutputBytes - retained.size();
            const std::size_t take = static_cast<std::size_t>(received) < remaining
                                     ? static_cast<std::size_t>(received) : remaining;

            retained.append(buffer, take);

            if (retained.size() >= settings_.maximumOutputBytes)
                bounded = true;
        }
        else
        {
            // Output beyond the bound is drained so the command is never
            // obstructed; the discarded count is stated truthfully. Discarded
            // bytes are not retained and are never reported as retrievable.
            discarded += static_cast<std::size_t>(received);
            bounded = true;
        }

        return;
    }

    if (received == 0)
    {
        // The stream closed: the shell ended. Observed, never inferred.
        shellDied_.store(true);
        drained = true;
        return;
    }

    if (errno != EAGAIN && errno != EINTR)
    {
        failure_ = std::string("the command output could not be read: ") + ::strerror(errno);
        drained = true;
    }
    else
    {
        // Nothing now available: the stream is drained for this opportunity.
        drained = true;
    }
}

void PersistentShellSession::readControl()
{
    if (controlReadFd_ == -1)
        return;

    char buffer[readBufferBytes];

    const ssize_t received = ::read(controlReadFd_, buffer, sizeof(buffer));

    if (received > 0)
    {
        controlBuffer_.append(buffer, static_cast<std::size_t>(received));

        if (controlBuffer_.size() > controlBufferBound)
        {
            failure_ = "the control channel exceeded its bound";
            controlBuffer_.clear();
            return;
        }

        std::size_t start = 0;

        while (true)
        {
            const std::size_t newline = controlBuffer_.find('\n', start);

            if (newline == std::string::npos)
                break;

            parseControlLine(controlBuffer_.substr(start, newline - start));
            start = newline + 1;
        }

        controlBuffer_.erase(0, start);
        return;
    }

    if (received == 0)
    {
        // The control channel closed: the shell exited. Its death is observed,
        // never inferred, and no exit status is claimed for the dispatch.
        shellDied_.store(true);
        return;
    }

    if (errno != EAGAIN && errno != EINTR)
        failure_ = std::string("the control channel could not be read: ") + ::strerror(errno);
}

void PersistentShellSession::parseControlLine(const std::string& line)
{
    // A line whose nonce does not match the pending dispatch is ignored: it
    // cannot settle this execution. Ordinary command output travels on the
    // capture descriptors and never reaches this channel.
    if (line.rfind("ALICE DONE ", 0) == 0)
    {
        std::istringstream fields(line.substr(11));

        std::string nonce;
        std::string status;
        std::string cwdB64;
        std::string capture;

        if (!(fields >> nonce >> status >> cwdB64 >> capture))
            return;

        if (nonce != pendingNonce_)
            return;

        doneReceived_ = true;

        // The status is stored only when it is an actual integer; nothing is
        // invented where none was earned.
        bool entire = !status.empty();

        std::int64_t parsed = 0;

        for (char c : status)
        {
            if (c < '0' || c > '9')
            {
                entire = false;
                break;
            }

            parsed = parsed * 10 + (c - '0');
        }

        if (entire)
        {
            reportedExitStatus_ = static_cast<int>(parsed);
            exitStatusKnown_ = true;
        }

        if (!cwdB64.empty())
        {
            outcome_.cwd = base64Decode(cwdB64);
            currentCwd_ = outcome_.cwd;
        }

        capturePartialReported_ = (capture == "partial");
        return;
    }

    if (line.rfind("ALICE READY ", 0) == 0)
    {
        std::istringstream fields(line.substr(11));

        std::string nonce;

        if (!(fields >> nonce))
            return;

        if (nonce != pendingNonce_)
            return;

        readyReceived_ = true;
    }
}

void PersistentShellSession::requestCancellation()
{
    cancellationRequested_.store(true);
    cancelRequestedAt_ = std::chrono::steady_clock::now();
}

bool PersistentShellSession::cancellationRequested() const
{
    return cancellationRequested_.load();
}

void PersistentShellSession::applyCancellation()
{
    const std::vector<int> descendants = descendantsOf(shellPid_);

    if (!cancelledApplied_)
    {
        for (int descendant : descendants)
            ::kill(descendant, SIGTERM);

        cancelledApplied_ = true;
        cancelAppliedAt_ = std::chrono::steady_clock::now();
        return;
    }

    // SIGTERM was delivered; the bounded grace precedes the SIGKILL
    // escalation. A signal that could not be delivered is not a termination.
    const auto since = std::chrono::duration_cast<std::chrono::milliseconds>
        (std::chrono::steady_clock::now() - cancelAppliedAt_);

    if (since >= settings_.cancelGrace && !descendantsKilled_)
    {
        for (int descendant : descendants)
            ::kill(descendant, SIGKILL);

        descendantsKilled_ = true;
    }
}

bool PersistentShellSession::pump()
{
    if (dispatchSettled_.load())
        return true;

    if (!dispatchStarted_)
        return false;

    flushDispatchWrite();

    readControl();

    // The shell's death is observed before the dispatch disposition is
    // composed. A command that ended the shell itself (for example `exit`) is
    // the command's own outcome: the shell is reaped without blocking and,
    // where it exited normally, its actual exit status is earned and reported —
    // never discarded. Only a death without a normal exit is genuinely lost,
    // and it claims no exit status.
    if (shellDied_.load() && !dispatchSettled_.load())
    {
        int status = 0;
        bool normalExit = false;

        if (!shellReaped_.load() && shellPid_ > 0)
        {
            const pid_t reaped = ::waitpid(shellPid_, &status, WNOHANG);

            if (reaped == shellPid_)
            {
                shellReaped_.store(true);
                normalExit = WIFEXITED(status);
            }
        }

        // The streams the command produced before the shell ended are captured
        // truthfully rather than discarded with it.
        bool stdoutDrained = false;
        bool stderrDrained = false;

        readStream(stdoutReadFd_, outcome_.stdoutData, outcome_.stdoutBytesRead,
                   outcome_.stdoutDiscarded, outcome_.stdoutBounded, stdoutDrained);
        readStream(stderrReadFd_, outcome_.stderrData, outcome_.stderrBytesRead,
                   outcome_.stderrDiscarded, outcome_.stderrBounded, stderrDrained);

        dispatchSettled_.store(true);
        outcome_.settled = true;

        if (normalExit)
        {
            outcome_.disposition = DispatchDisposition::Exited;
            outcome_.exitStatusKnown = true;
            outcome_.exitStatus = WEXITSTATUS(status);
            outcome_.reuseEstablished = false;

            return true;
        }

        outcome_.disposition = DispatchDisposition::Lost;
        outcome_.exitStatusKnown = false;
        outcome_.reuseEstablished = false;

        if (failure_.empty())
            failure_ = "the persistent shell ended before the dispatch settled";

        return true;
    }

    bool stdoutDrained = false;
    bool stderrDrained = false;

    readStream(stdoutReadFd_, outcome_.stdoutData, outcome_.stdoutBytesRead,
               outcome_.stdoutDiscarded, outcome_.stdoutBounded, stdoutDrained);
    readStream(stderrReadFd_, outcome_.stderrData, outcome_.stderrBytesRead,
               outcome_.stderrDiscarded, outcome_.stderrBounded, stderrDrained);

    // Reap the shell without blocking: its exit is observed, never inferred.
    if (!shellReaped_.load() && shellPid_ > 0)
    {
        int status = 0;
        const pid_t reaped = ::waitpid(shellPid_, &status, WNOHANG);

        if (reaped == shellPid_)
        {
            shellReaped_.store(true);
            shellDied_.store(true);
        }
    }

    // A cancellation request reaches the command's descendants; the shell
    // itself survives wherever the command ends.
    if (cancellationRequested_.load() && !dispatchSettled_.load())
        applyCancellation();

    // The dispatch deadline ends the dispatch: descendants are terminated and
    // the deadline is reported truthfully rather than waiting indefinitely.
    if (!deadlineExpired_ && settings_.dispatchDeadline.count() > 0)
    {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>
            (std::chrono::steady_clock::now() - dispatchStartedAt_);

        if (elapsed >= settings_.dispatchDeadline)
        {
            deadlineExpired_ = true;
            timedOut_ = true;
            deadlineExpiredAt_ = std::chrono::steady_clock::now();
            cancellationRequested_.store(true);
        }
    }

    // The dispatch settles only after DONE and READY for its own nonce and
    // both output streams are drained: the verified reuse boundary.
    if (doneReceived_ && readyReceived_ && stdoutDrained && stderrDrained)
    {
        dispatchSettled_.store(true);
        outcome_.settled = true;

        if (timedOut_)
            outcome_.disposition = DispatchDisposition::TimedOut;
        else if (cancellationRequested_.load())
            outcome_.disposition = DispatchDisposition::Cancelled;
        else if (exitStatusKnown_)
            outcome_.disposition = DispatchDisposition::Exited;
        else
            outcome_.disposition = DispatchDisposition::Lost;

        // A cancellation, a timeout and a loss claim no exit status: none was
        // earned for them.
        outcome_.exitStatusKnown =
            exitStatusKnown_ && outcome_.disposition == DispatchDisposition::Exited;
        outcome_.exitStatus = outcome_.exitStatusKnown ? reportedExitStatus_ : 0;

        outcome_.capturePartial = capturePartialReported_;

        // The shell survives the dispatch wherever it ended, so the reuse
        // boundary is established and another command may be admitted.
        const bool shellSurvived = !shellDied_.load() && !shellReaped_.load();
        outcome_.reuseEstablished = shellSurvived;
        reuseEstablished_.store(shellSurvived);

        if (!shellSurvived)
            failure_ = "the persistent shell ended with the dispatch";

        return true;
    }

    // The bounded wait for the reuse boundary after a cancellation or an
    // expired deadline. If it is never reached, the shell is ended and the
    // dispatch is reported as what actually happened.
    if ((timedOut_ || cancellationRequested_.load()) && !dispatchSettled_.load())
    {
        const auto boundaryStart = timedOut_ ? deadlineExpiredAt_ : cancelRequestedAt_;

        const auto since = std::chrono::duration_cast<std::chrono::milliseconds>
            (std::chrono::steady_clock::now() - boundaryStart);

        if (since >= settings_.boundaryGrace)
        {
            endShell();

            dispatchSettled_.store(true);
            outcome_.settled = true;
            outcome_.disposition = timedOut_ ? DispatchDisposition::TimedOut
                                             : DispatchDisposition::Cancelled;
            outcome_.exitStatusKnown = false;
            outcome_.exitStatus = 0;
            outcome_.reuseEstablished = false;
            failure_ = "the persistent shell did not re-establish its reuse boundary"
                       " within the grace of "
                       + std::to_string(settings_.boundaryGrace.count()) + " ms;"
                       " the shell was ended";

            return true;
        }
    }

    return false;
}

bool PersistentShellSession::shellAlive() const
{
    return shellStarted_.load() && !shellDied_.load() && !shellReaped_.load();
}

bool PersistentShellSession::dispatchInFlight() const
{
    return dispatchStarted_ && !dispatchSettled_.load();
}

bool PersistentShellSession::settled() const
{
    return dispatchSettled_.load();
}

bool PersistentShellSession::reuseEstablished() const
{
    return reuseEstablished_.load();
}

DispatchOutcome PersistentShellSession::outcome() const
{
    return outcome_;
}

int PersistentShellSession::shellProcessId() const
{
    return shellAlive() ? shellPid_ : 0;
}

int PersistentShellSession::shellProcessGroup() const
{
    return shellAlive() ? shellGroup_ : 0;
}

std::string PersistentShellSession::workingDirectory() const
{
    return currentCwd_.empty() ? workingDirectory_ : currentCwd_;
}

std::int64_t PersistentShellSession::dispatchElapsedMillis() const
{
    if (!dispatchStarted_)
        return -1;

    return std::chrono::duration_cast<std::chrono::milliseconds>
        (std::chrono::steady_clock::now() - dispatchStartedAt_).count();
}

void PersistentShellSession::terminate()
{
    endShell();
}

void PersistentShellSession::endShell()
{
    // The shell's whole group is ended and the shell itself is signalled
    // directly, so a group signal that cannot be delivered still ends it
    // instead of waiting for it. These are requests; what actually happened
    // is reported through the dispatch settlement.
    if (shellPid_ > 0 && shellGroup_ > 0)
        ::kill(-shellGroup_, SIGKILL);

    if (shellPid_ > 0)
        ::kill(shellPid_, SIGKILL);

    if (shellPid_ > 0 && !shellReaped_.load())
    {
        int status = 0;
        const pid_t reaped = ::waitpid(shellPid_, &status, 0);

        if (reaped == shellPid_)
            shellReaped_.store(true);
    }

    shellDied_.store(true);

    // The streams are drained and released: no descendant can keep them open.
    for (int descriptor : { stdoutReadFd_, stderrReadFd_, controlReadFd_ })
    {
        if (descriptor != -1)
        {
            char buffer[readBufferBytes];

            for (;;)
            {
                const ssize_t received = ::read(descriptor, buffer, readBufferBytes);

                if (received <= 0)
                    break;
            }

            ::close(descriptor);
        }
    }

    stdoutReadFd_ = -1;
    stderrReadFd_ = -1;
    controlReadFd_ = -1;
}

}