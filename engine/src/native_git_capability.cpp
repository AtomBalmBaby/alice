//
// Read-only Git status capability and engine-side worktree change detection
// (Mission 11 source decomposition). Extracted unchanged from the consolidated
// native capability implementation. Only the `status` operation is declared:
// it returns machine-readable porcelain data and never depends on a connected
// VS Code participant. The GitChangeWatcher stats authoritative project
// directories and Git metadata, then publishes one coalesced notification per
// changed project; this avoids creating Git processes or polling from the
// browser. The bounded capture over fork/pipe/exec is reported truthfully when
// the bound expires; it is never waited on indefinitely.
//

#include "alice/engine/native_capabilities.h"
#include "alice/engine/native_capability_primitives.h"
#include "alice/engine/process_execution.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace alice::engine::capabilities
{

using namespace alice::engine::capabilities::internal;

// Minimal read-only Git status.
namespace
{
// The bound on one Git capture: a Git process that does not answer within it
// is killed and the non-answer is reported truthfully; it is never waited on
// indefinitely. Read-only status probes answer in milliseconds on any real
// repository, so the bound is generous headroom, not a tight limit.
constexpr std::int64_t gitCaptureBoundMs = 10000;

// One read-only Git capture over fork/pipe/exec, bounded by gitCaptureBoundMs.
// timedOut reports whether the bound expired before the child was exhausted.
bool runGitCapture(const std::string& workspace, const std::vector<std::string>& arguments,
                   std::string& stdoutText, std::string& stderrText, int& exitCode, bool& timedOut)
{
    timedOut = false;
    int outputPipe[2]; int errorPipe[2];
    if (::pipe(outputPipe) != 0 || ::pipe(errorPipe) != 0) { exitCode = -1; return false; }
    const pid_t child = ::fork();
    if (child < 0)
    {
        exitCode = -1; ::close(outputPipe[0]); ::close(outputPipe[1]);
        ::close(errorPipe[0]); ::close(errorPipe[1]); return false;
    }
    if (child == 0)
    {
        ::dup2(outputPipe[1], STDOUT_FILENO); ::dup2(errorPipe[1], STDERR_FILENO);
        ::close(outputPipe[0]); ::close(outputPipe[1]); ::close(errorPipe[0]); ::close(errorPipe[1]);
        // The child inherits only its explicitly required descriptors: every
        // descriptor it inherited from the engine beyond the standard streams
        // is closed before exec, so no engine resource can be held by the
        // Git process or its descendants.
        execution::closeInheritedDescriptors();
        // The child never inherits the engine's standard input: a Git process
        // that waits on input would hang the capture indefinitely.
        ::close(STDIN_FILENO);
        if (::chdir(workspace.c_str()) != 0) _exit(127);
        std::vector<char*> argv; argv.push_back(const_cast<char*>("git"));
        for (const std::string& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
        argv.push_back(nullptr); ::execvp("git", argv.data()); _exit(127);
    }
    ::close(outputPipe[1]); ::close(errorPipe[1]);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(gitCaptureBoundMs);
    char buffer[4096];
    bool outputExhausted = false;
    bool errorExhausted = false;

    while (!outputExhausted || !errorExhausted)
    {
        const auto remainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();

        if (remainingMs <= 0)
        {
            timedOut = true;
            break;
        }

        pollfd descriptors[2];
        descriptors[0] = { outputPipe[0], POLLIN, 0 };
        descriptors[1] = { errorPipe[0], POLLIN, 0 };

        const int ready = ::poll(descriptors, 2, static_cast<int>(remainingMs));

        if (ready <= 0)
        {
            // The bound expired, or the wait failed: the capture stays bounded
            // and the non-answer is reported, never accommodated.
            timedOut = true;
            break;
        }

        for (int index = 0; index < 2; ++index)
        {
            if ((descriptors[index].revents & (POLLIN | POLLHUP | POLLERR)) == 0)
                continue;

            std::string& sink = index == 0 ? stdoutText : stderrText;
            ssize_t bytes = 0;

            while ((bytes = ::read(descriptors[index].fd, buffer, sizeof(buffer))) > 0)
                sink.append(buffer, static_cast<std::size_t>(bytes));

            if (bytes == 0 || (descriptors[index].revents & (POLLHUP | POLLERR)) != 0)
            {
                if (index == 0) outputExhausted = true;
                else errorExhausted = true;
            }
        }
    }

    if (timedOut)
        ::kill(child, SIGKILL);

    // Drain whatever arrived, then retire the child.
    char drainBuffer[4096];
    ssize_t drained = 0;
    while ((drained = ::read(outputPipe[0], drainBuffer, sizeof(drainBuffer))) > 0)
        stdoutText.append(drainBuffer, static_cast<std::size_t>(drained));
    while ((drained = ::read(errorPipe[0], drainBuffer, sizeof(drainBuffer))) > 0)
        stderrText.append(drainBuffer, static_cast<std::size_t>(drained));
    ::close(outputPipe[0]); ::close(errorPipe[0]);

    int status = 0;
    ::waitpid(child, &status, 0);
    exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    return !timedOut && exitCode == 0;
}

std::string gitStatusIndicator(char x, char y)
{
    if (x == 'U' || y == 'U' || (x == 'D' && y == 'D')) return "conflicted";
    if (x == 'R' || y == 'R') return "renamed";
    if (x == 'A' || y == 'A') return "added";
    if (x == 'D' || y == 'D') return "deleted";
    if (x == '?' || y == '?') return "untracked";
    return "modified";
}
}

NativeGitStatusCapability::NativeGitStatusCapability(GitStatusSettings settings)
    : settings_(std::move(settings)) {}

const protocol::CapabilityDeclaration& NativeGitStatusCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;
        declaration.namespaceName = "git";
        declaration.description = "Read-only Git status for the originating session project workspace.";
        declaration.origin = nativeHostingOrigin;
        declaration.operations.push_back(operation("status",
            "Return branch, HEAD, repository and worktree roots, and staged and unstaged changed files.",
            "git_status",
            { parameter("sessionId", "string",
                "The originating session whose project workspace the status reads. The"
                "serving tool worker provides it for a model-facing invocation; a browser"
                "invocation carries the selected session's identity here.", false) },
            false));
        return declaration;
    }();
    return declared;
}

std::size_t NativeGitStatusCapability::invocationCount() const { return invocationCount_; }

protocol::InvocationOutcome NativeGitStatusCapability::invoke(const protocol::InvocationRequest& request,
                                                                protocol::ProtocolError& error)
{
    ++invocationCount_;
    protocol::InvocationOutcome outcome;

    // The originating session identity: the serving tool worker provides it for a
    // model-facing invocation; a browser invocation carries the selected session's
    // identity in its arguments. It is never inferred from anything else.
    std::string sessionId = request.sessionId;

    if (sessionId.empty())
        sessionId = stringArgument(request.arguments, "sessionId", std::string());

    if (settings_.workspaceResolver == nullptr || sessionId.empty())
    {
        outcome.succeeded = false;
        outcome.error = failure(protocol::ProtocolFailure::InvalidMessage, "git.status requires an originating session with a resolved project workspace", false, false);
        error = protocol::ProtocolError(protocol::ProtocolFailure::InvalidMessage, outcome.error.message, false);
        return outcome;
    }
    const projects::WorkspaceResolution resolution = settings_.workspaceResolver->resolve(sessionId);
    if (!resolution.resolved)
    {
        outcome.succeeded = false;
        outcome.error = failure(protocol::ProtocolFailure::NotFound, "the session has no authoritative project workspace", false, false);
        error = protocol::ProtocolError(protocol::ProtocolFailure::NotFound, outcome.error.message, false);
        return outcome;
    }

    std::string root, statusOutput, head, stderrText; int exitCode = 0; bool timedOut = false;
    if (!runGitCapture(resolution.workspaceRoot, {"rev-parse", "--show-toplevel"}, root, stderrText, exitCode, timedOut))
    {
        outcome.succeeded = false;
        outcome.error = failure(timedOut ? protocol::ProtocolFailure::Internal : protocol::ProtocolFailure::NotFound,
                                timedOut ? "Git did not answer the workspace probe within the bounded capture window"
                                         : "the project workspace is not a Git worktree: " + stderrText,
                                false, timedOut);
        error = protocol::ProtocolError(timedOut ? protocol::ProtocolFailure::Internal : protocol::ProtocolFailure::NotFound,
                                        outcome.error.message, timedOut);
        return outcome;
    }
    root.erase(root.find_last_not_of("\r\n") + 1);
    stderrText.clear();
    if (!runGitCapture(resolution.workspaceRoot, {"status", "--porcelain=v1", "-z", "--branch"}, statusOutput, stderrText, exitCode, timedOut))
    {
        outcome.succeeded = false;
        outcome.error = failure(protocol::ProtocolFailure::Internal,
                                timedOut ? "Git did not answer the status capture within the bounded capture window"
                                         : "Git status failed: " + stderrText,
                                true, timedOut);
        error = protocol::ProtocolError(protocol::ProtocolFailure::Internal, outcome.error.message, timedOut);
        return outcome;
    }
    stderrText.clear();
    runGitCapture(resolution.workspaceRoot, {"rev-parse", "--short=7", "HEAD"}, head, stderrText, exitCode, timedOut);
    head.erase(head.find_last_not_of("\r\n") + 1);

    std::string branch; bool detached = false;
    std::size_t headerEnd = statusOutput.find('\0');
    if (headerEnd == std::string::npos) headerEnd = statusOutput.size();
    std::string header = statusOutput.substr(0, headerEnd);
    if (header.rfind("## ", 0) == 0)
    {
        std::string value = header.substr(3);
        if (value.find("HEAD (no branch)") == 0 || value.find("(detached") == 0) detached = true;
        else
        {
            const std::size_t separator = value.find("...");
            branch = separator == std::string::npos ? value : value.substr(0, separator);
        }
    }

    protocol::Value staged = protocol::Value::array(std::vector<protocol::Value>());
    protocol::Value unstaged = protocol::Value::array(std::vector<protocol::Value>());
    protocol::Value changed = protocol::Value::array(std::vector<protocol::Value>());
    std::size_t position = headerEnd == statusOutput.size() ? statusOutput.size() : headerEnd + 1;
    while (position < statusOutput.size())
    {
        const std::size_t end = statusOutput.find('\0', position);
        std::string record = statusOutput.substr(position, end == std::string::npos ? std::string::npos : end - position);
        if (record.size() < 4) break;
        const char x = record[0]; const char y = record[1];
        const std::string path = record.substr(3);
        const std::string directory = path.find('/') == std::string::npos ? "" : path.substr(0, path.rfind('/'));
        const std::string filename = path.find('/') == std::string::npos ? path : path.substr(path.rfind('/') + 1);
        protocol::Value item = protocol::Value::object();
        item.setMember("path", protocol::Value::text(path));
        item.setMember("filename", protocol::Value::text(filename));
        item.setMember("directory", protocol::Value::text(directory));
        item.setMember("status", protocol::Value::text(gitStatusIndicator(x, y)));
        item.setMember("stagedStatus", protocol::Value::text(x == ' ' || x == '?' ? "" : std::string(1, x)));
        item.setMember("unstagedStatus", protocol::Value::text(y == ' ' || y == '?' ? "" : std::string(1, y)));
        changed.push(std::move(item));
        if (x != ' ' && x != '?')
        {
            protocol::Value stagedItem = protocol::Value::object();
            stagedItem.setMember("path", protocol::Value::text(path));
            stagedItem.setMember("filename", protocol::Value::text(filename));
            stagedItem.setMember("directory", protocol::Value::text(directory));
            stagedItem.setMember("status", protocol::Value::text(gitStatusIndicator(x, ' ')));
            staged.push(std::move(stagedItem));
        }
        if (y != ' ' && y != '?')
        {
            protocol::Value unstagedItem = protocol::Value::object();
            unstagedItem.setMember("path", protocol::Value::text(path));
            unstagedItem.setMember("filename", protocol::Value::text(filename));
            unstagedItem.setMember("directory", protocol::Value::text(directory));
            unstagedItem.setMember("status", protocol::Value::text(gitStatusIndicator(' ', y)));
            unstaged.push(std::move(unstagedItem));
        }
        if (end == std::string::npos) break;
        position = end + 1;
    }

    protocol::Value result = protocol::Value::object();
    result.setMember("projectName", protocol::Value::text(resolution.projectName));
    result.setMember("repositoryRoot", protocol::Value::text(root));
    result.setMember("worktreeRoot", protocol::Value::text(resolution.workspaceRoot));
    result.setMember("branch", protocol::Value::text(branch));
    result.setMember("detachedHead", protocol::Value::boolean(detached));
    result.setMember("head", protocol::Value::text(head));
    result.setMember("changedCount", protocol::Value::integer(static_cast<std::int64_t>(changed.size())));
    result.setMember("changed", std::move(changed));
    result.setMember("staged", std::move(staged));
    result.setMember("unstaged", std::move(unstaged));
    outcome.succeeded = true; outcome.resultType = "git_status"; outcome.result = std::move(result);
    return outcome;
}

std::string gitProjectSnapshot(const std::string& root)
{
    std::string snapshot;
    std::vector<std::filesystem::path> pending{ std::filesystem::path(root) };
    const std::filesystem::path gitDirectory = std::filesystem::path(root) / ".git";
    if (std::filesystem::is_directory(gitDirectory)) pending.push_back(gitDirectory);
    std::size_t visited = 0;
    for (std::size_t index = 0; index < pending.size() && visited < 5000; ++index)
    {
        const std::filesystem::path& directory = pending[index];
        std::error_code error;
        for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(directory, error))
        {
            if (error) break;
            const std::string name = entry.path().filename().string();
            if (name == ".alice") continue;
            const bool gitMetadata = name == ".git" || entry.path().string().find("/.git/") != std::string::npos;
            if (name == ".git" && entry.is_regular_file())
            {
                std::ifstream gitFile(entry.path());
                std::string gitDirLine; std::getline(gitFile, gitDirLine);
                if (gitDirLine.rfind("gitdir:", 0) == 0)
                {
                    std::string gitDir = gitDirLine.substr(8);
                    while (!gitDir.empty() && (gitDir.front() == ' ' || gitDir.front() == '\t')) gitDir.erase(gitDir.begin());
                    pending.push_back(std::filesystem::path(gitDir));
                }
            }
            if (name == ".git" || (entry.path().parent_path().filename() == ".git" && name != "HEAD" && name != "index"))
                continue;
            if (!gitMetadata && name == ".git") continue;
            std::error_code statError;
            const auto written = std::filesystem::last_write_time(entry.path(), statError);
            if (!statError)
            {
                snapshot += entry.path().lexically_relative(root).string();
                snapshot += ":" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(written.time_since_epoch()).count()) + ":";
                if (entry.is_regular_file())
                    snapshot += std::to_string(std::filesystem::file_size(entry.path(), statError));
                snapshot += ";";
            }
            if (entry.is_directory() && !gitMetadata) pending.push_back(entry.path());
            if (++visited >= 5000) break;
        }
    }
    return snapshot;
}

GitChangeWatcher::GitChangeWatcher(projects::ProjectRegistry& registry, GitChangeSink sink,
                                   std::chrono::milliseconds cadence)
    : StateMachine(system::INITIALIZING), registry_(registry), sink_(std::move(sink)),
      cadence_(cadence), lastObserveAt_(std::chrono::steady_clock::time_point()) {}

std::string GitChangeWatcher::implementationName() const { return "git-change-watcher"; }

std::string GitChangeWatcher::describeState(StateValue value) const
{
    if (static_cast<StateValue>(value) == GitChangeWatcher::OBSERVE) return "git-change-watcher:OBSERVE";
    return StateMachine::describeState(value);
}

void GitChangeWatcher::execute()
{
    if (state == system::INITIALIZING) { state = GitChangeWatcher::OBSERVE; return; }
    if (state != GitChangeWatcher::OBSERVE) return;
    const auto now = std::chrono::steady_clock::now();
    if (lastObserveAt_.time_since_epoch().count() != 0 &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - lastObserveAt_) < cadence_) return;
    lastObserveAt_ = now;
    for (const projects::ProjectInfo& project : registry_.list())
    {
        const std::string snapshot = gitProjectSnapshot(project.workspaceRoot);
        const auto existing = snapshots_.find(project.id);
        if (existing == snapshots_.end()) { snapshots_[project.id] = snapshot; continue; }
        if (existing->second != snapshot)
        {
            existing->second = snapshot;
            if (sink_) sink_(project);
        }
    }
}


}
