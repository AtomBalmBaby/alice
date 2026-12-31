// Focused native verification for the Assignment 8 native capabilities —
// the bash-policy and session checks.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{

// Mission 7, Stage 3: the one authoritative structural classification. Quoted
// literal characters are never mistaken for shell operators; prohibited
// structures are refused; high-confidence native equivalents are refused with
// the registered capability and its usable arguments; refusals state that
// nothing was executed.
void checkBashPolicyRefusals()
{

    // Classifier level: quoted literal characters are never shell operators.
    require(policy::evaluateCommand("echo \"a && b\"").allowed,
            "a quoted literal && is one word, not chaining");
    require(policy::evaluateCommand("printf '%s' '>'").allowed,
            "a quoted literal > is not redirection");
    require(policy::evaluateCommand("echo $?").allowed,
            "printing the exit status is not a prohibited structure");
    require(policy::evaluateCommand("ls -l /tmp").allowed,
            "an ordinary command is allowed");

    require(!policy::evaluateCommand("a && b").allowed, "chaining is refused");
    require(!policy::evaluateCommand("a; b").allowed, "semicolon chaining is refused");
    require(!policy::evaluateCommand("a || b").allowed, "alternative chaining is refused");
    require(!policy::evaluateCommand("a | b").allowed, "pipelines are refused");
    require(!policy::evaluateCommand("cmd > out.txt").allowed, "redirection is refused");
    require(!policy::evaluateCommand("cmd 2>&1").allowed, "stream merging is refused");
    require(!policy::evaluateCommand("sleep 5").allowed, "sleep is refused");
    require(!policy::evaluateCommand("cmd &").allowed, "unmanaged background is refused");
    require(!policy::evaluateCommand("nohup cmd").allowed, "nohup is unmanaged background");
    require(!policy::evaluateCommand("bash -c 'cmd'").allowed, "shell wrappers are refused");
    require(!policy::evaluateCommand("eval something").allowed, "eval is refused");

    // Native equivalents: actionable refusals naming the registered capability.
    const policy::CommandDecision cat = policy::evaluateCommand("cat notes.txt");
    require(!cat.allowed, "cat is a native file-reading equivalent");
    require(cat.operation == "file.read", "the refusal names the registered file.read capability");
    require(cat.arguments.member("path") != nullptr, "the refusal carries usable arguments");

    const policy::CommandDecision grep = policy::evaluateCommand("grep TODO engine/src");
    require(!grep.allowed, "grep is a native file-searching equivalent");
    require(grep.operation == "file.search", "the refusal names the registered file.search capability");
    require(grep.arguments.member("pattern") != nullptr && grep.arguments.member("path") != nullptr,
            "the refusal carries usable arguments");

    const policy::CommandDecision head = policy::evaluateCommand("head -n 5 notes.txt");
    require(!head.allowed && head.operation == "file.read", "head -n is a ranged native read");
    require(head.arguments.member("end_line") != nullptr, "the refusal carries the range argument");

    const policy::CommandDecision tail = policy::evaluateCommand("tail -n 5 notes.txt");
    require(!tail.allowed && tail.operation == "file.read", "tail -n is a ranged native read");
    require(tail.arguments.member("start_line") != nullptr, "the refusal carries the range argument");

    const policy::CommandDecision sed = policy::evaluateCommand("sed -n '1,10p' notes.txt");
    require(!sed.allowed && sed.operation == "file.read", "sed print ranges are native reads");
    require(sed.arguments.member("start_line") != nullptr && sed.arguments.member("end_line") != nullptr,
            "the refusal carries the range arguments");

    // Mission 12, Stage 4 supersedes this disposition. Recursive cross-file
    // searching is now directly served by the improved native search capability,
    // so a recursive grep has a semantically adequate native equivalent and is
    // redirected with the recommended capability and its equivalent arguments.
    // This is the one existing assertion this mission changes: it is not weakened,
    // and every shape the native capability does not serve — inversion, context
    // flags and multiple targets — stays usable under every disposition.
    const policy::CommandDecision recursiveGrep =
        policy::evaluateCommand("grep -r TODO engine/src");

    require(!recursiveGrep.allowed && recursiveGrep.operation == "file.search",
            "recursive cross-file searching is claimed equivalent to the native"
            " capability");

    // Capability level: the refusal is recorded with executed:false and nothing
    // runs. Nothing is fabricated about an outcome that never began.
    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(5000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    InvocationRequest request;
    request.operation = "bash.run";
    request.arguments = argumentsWith({ { "command", Value::text("a && b") } });
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.emitter = &emitter;

    InvocationOutcome outcome = capability.invoke(request, error);

    require(!outcome.deferred && !outcome.succeeded, "the chained command is refused without execution");
    require(outcome.error.failure == ProtocolFailure::InvalidArgument,
            "the refusal is reported as an invalid argument");
    require(!outcome.error.executed, "the refusal states that nothing was executed");
    require(outcome.error.message.find("chained") != std::string::npos,
            "the refusal names the restriction");

    InvocationRequest nativeRequest;
    nativeRequest.operation = "bash.run";
    nativeRequest.arguments = argumentsWith({ { "command", Value::text("cat notes.txt") } });
    nativeRequest.correlationId = "verifier:" + std::to_string(++sequence);
    nativeRequest.emitter = &emitter;

    InvocationOutcome nativeOutcome = capability.invoke(nativeRequest, error);

    require(!nativeOutcome.deferred && !nativeOutcome.succeeded,
            "the native-equivalent command is refused without execution");
    require(nativeOutcome.error.message.find("file.read") != std::string::npos,
            "the refusal names the registered native alternative");

    require(emitter.settled().empty(), "no execution settled for a refused command");
    require(capability.refusedExecutionCount() == 2, "the two refusals are accounted");
}

// Mission 11 Stage 4: the operator-configurable native-capability preference policy.
// Bash is the universal fallback for operations the enabled native capabilities do
// not adequately serve, and it is never the default mechanism for ordinary file
// inspection. Equivalent source reads receive one disposition regardless of the
// target filename; quoted and escaped arguments are read as shell syntax, so a
// quoted pipe is not a pipeline while an actual pipeline stays refused; a native
// capability that is not enabled is never offered; a legitimate shell-only operation
// stays usable in every disposition; and a redirect refusal executes nothing.
void checkBashNativePreferencePolicy()
{
    std::cout << "bash-native-preference-policy\n";

    const policy::NativePreferencePolicy redirect;   // the compiled default

    require(redirect.modeName() == "redirect", "the compiled default disposition is Redirect");

    // One disposition regardless of the target filename: a single-line read and a
    // multi-line read of two different files are equally unambiguous equivalents.
    const policy::CommandDecision cmakeRead =
        policy::evaluateCommand("sed -n '41p' engine/CMakeLists.txt", redirect);
    const policy::CommandDecision testRead =
        policy::evaluateCommand("sed -n '41p' engine/tests/native_capabilities_test.cpp", redirect);
    const policy::CommandDecision rangedRead =
        policy::evaluateCommand("sed -n '40,62p' engine/CMakeLists.txt", redirect);

    require(!cmakeRead.allowed && !testRead.allowed && !rangedRead.allowed,
            "equivalent sed source reads are refused consistently regardless of the target"
            " filename");
    require(cmakeRead.operation == "file.read" && testRead.operation == "file.read",
            "the refusal names the registered file.read capability");
    require(cmakeRead.arguments.member("start_line") != nullptr &&
            cmakeRead.arguments.member("end_line") != nullptr,
            "a single-line source read carries both of its range bounds");
    require(rangedRead.arguments.member("start_line") != nullptr &&
            rangedRead.arguments.member("end_line") != nullptr,
            "a multi-line source read carries its actually requested range");

    // A quoted regular-expression alternative is one literal character, not a shell
    // pipeline: crude character or substring matching would refuse it wrongly.
    const policy::CommandDecision quotedSearch =
        policy::evaluateCommand("grep \"TODO|FIXME\" engine/src", redirect);

    require(!quotedSearch.allowed && quotedSearch.operation == "file.search",
            "a quoted regular-expression alternative is not a pipeline");
    require(quotedSearch.arguments.member("pattern") != nullptr &&
            quotedSearch.arguments.member("path") != nullptr,
            "the search refusal carries its usable arguments");

    // An actual pipeline remains refused under every configured disposition.
    require(!policy::evaluateCommand("grep TODO engine/src | grep -v TODO", redirect).allowed,
            "an actual pipeline remains refused under Redirect");

    policy::NativePreferencePolicy off;
    off.mode = policy::NativePreferenceMode::Off;

    require(off.modeName() == "off", "the Off disposition is reported");
    require(!policy::evaluateCommand("grep TODO engine/src | grep -v TODO", off).allowed,
            "an actual pipeline remains refused under Off");
    require(policy::evaluateCommand("sed -n '41p' engine/CMakeLists.txt", off).allowed,
            "the Off disposition admits the equivalent command with no intervention");

    policy::NativePreferencePolicy advisory;
    advisory.mode = policy::NativePreferenceMode::Advisory;

    require(advisory.modeName() == "advisory", "the Advisory disposition is reported");

    const policy::CommandDecision advised =
        policy::evaluateCommand("sed -n '41p' engine/CMakeLists.txt", advisory);

    require(advised.allowed, "the Advisory disposition admits the command for execution");
    require(advised.operation == "file.read",
            "the Advisory disposition still establishes the native equivalent");
    require(advised.guidance.find("file.read") != std::string::npos,
            "the Advisory guidance names the recommended enabled native capability");
    require(advised.guidance.find("arguments") != std::string::npos,
            "the Advisory guidance carries the equivalent arguments");

    // A native capability that is not enabled is never offered as the alternative,
    // so the command stays usable rather than being redirected to something absent.
    policy::NativePreferencePolicy unavailable;
    unavailable.mode = policy::NativePreferenceMode::Redirect;
    unavailable.fileReadEnabled = false;

    require(policy::evaluateCommand("sed -n '41p' engine/CMakeLists.txt", unavailable).allowed,
            "an unavailable native reading capability is never claimed as equivalent");

    // A legitimate shell-specific operation stays usable in every disposition, and no
    // command is prohibited merely because its text names a native-equivalent utility.
    require(policy::evaluateCommand("ls -l /tmp", redirect).allowed,
            "a directory listing remains usable under Redirect");
    require(policy::evaluateCommand("git status", off).allowed,
            "a shell-only operation remains usable under Off");
    require(policy::evaluateCommand("printf 'cat notes.txt'", redirect).allowed,
            "a command whose text names a native-equivalent utility is not prohibited");

    // Capability level: no command execution follows a redirect refusal.
    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(5000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    InvocationRequest request;
    request.operation = "bash.run";
    request.arguments = argumentsWith(
        { { "command", Value::text("sed -n '41p' engine/CMakeLists.txt") } });
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.emitter = &emitter;

    InvocationOutcome outcome = capability.invoke(request, error);

    require(!outcome.deferred && !outcome.succeeded,
            "no command execution follows a redirect refusal");
    require(!outcome.error.executed, "the refusal states that no command was executed");
    require(outcome.error.message.find("file.read") != std::string::npos,
            "the refusal names the recommended enabled native capability");
    require(emitter.settled().empty(), "nothing settled for a command that never ran");
    require(capability.refusedExecutionCount() == 1, "the redirect refusal is accounted");

    // Capability level: the Advisory disposition executes the command and its
    // corrective guidance reaches the model-facing presentation alongside the real
    // output. Nothing is translated or substituted.
    NativeBashSettings advisorySettings;
    advisorySettings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(5000);
    advisorySettings.nativePreference = advisory;

    StateMachineList advisoryMachines;
    NativeBashCapability advisoryCapability(advisoryMachines, advisorySettings);

    CollectingEmitter advisoryEmitter;
    ProtocolError advisoryError;

    InvocationRequest advisoryRequest;
    advisoryRequest.operation = "bash.run";
    advisoryRequest.arguments = argumentsWith(
        { { "command", Value::text("sed -n '41p' nonexistent-alice-native-probe.txt") } });
    advisoryRequest.correlationId = "verifier:" + std::to_string(++sequence);
    advisoryRequest.emitter = &advisoryEmitter;

    InvocationOutcome advisoryOutcome = advisoryCapability.invoke(advisoryRequest, advisoryError);

    require(advisoryOutcome.deferred, "the Advisory disposition admitted the command");

    require(progressUntil(advisoryMachines, [&advisoryEmitter, &advisoryRequest] {
                return settledFor(advisoryRequest.correlationId, advisoryEmitter) > 0;
            }, 10000),
            "the Advisory command was actually executed and settled");

    const InvocationOutcome settled =
        settledOutcomeFor(advisoryRequest.correlationId, advisoryEmitter);

    require(settled.succeeded, "the executed command settled as a real execution");
    require(settled.presentation.find("file.read") != std::string::npos,
            "the corrective native-capability guidance reaches the model-facing result");
    require(advisoryCapability.refusedExecutionCount() == 0,
            "the Advisory disposition refused nothing");
}

// Mission 7, Stage 2: the genuine persistent shell session. Working directory,
// environment and shell state persist between invocations; stdout and stderr
// are captured independently; the actual exit status is reported; and no
// cross-command output contamination exists. These are the observed Moriarty
// behaviours, exercised through Alice's native architecture.
void checkBashSessionPersistentState()
{
    std::cout << "bash-session-persistent-state\n";

    const std::string root = isolatedRoot();
    require(!root.empty(), "an isolated storage root was created");

    if (root.empty())
        return;

    std::filesystem::create_directories(root + "/docs");

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(10000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string sessionId = "mission-7-persistent-state";

    // Run one command in the session and drive until it settles.
    auto runCommand = [&](const std::string& command, const std::string& cwd,
                          const std::string& correlationId) -> InvocationOutcome
    {
        InvocationRequest request;
        request.operation = "bash.run";
        request.arguments = cwd.empty()
            ? argumentsWith({ { "command", Value::text(command) } })
            : argumentsWith({ { "command", Value::text(command) },
                             { "cwd", Value::text(cwd) } });
        request.correlationId = correlationId;
        request.sessionId = sessionId;
        request.emitter = &emitter;

        InvocationOutcome outcome = capability.invoke(request, error);

        if (outcome.deferred)
            progressUntil(machines, [&emitter, &correlationId] {
                return settledFor(correlationId, emitter) > 0;
            }, 4000);

        return settledOutcomeFor(correlationId, emitter);
    };

    auto outputOf = [](const InvocationOutcome& outcome) -> std::string
    {
        const Value* output = outcome.result.member("output");

        if (output == nullptr || !output->isString())
            return std::string();

        std::string text;
        output->asString(text);
        return text;
    };

    // Explicit session working-directory control establishes the session cwd;
    // it is never a model-authored cd prefix.
    InvocationOutcome first = runCommand("pwd", root, "persist:1");

    require(first.succeeded, "the first command succeeded");
    require(outputOf(first) == root + "\n",
            "the session runs in the explicitly controlled working directory");

    // Shell state persists: cd, then pwd reports the new directory.
    runCommand("cd docs", "", "persist:2");

    InvocationOutcome pwd = runCommand("pwd", "", "persist:3");

    require(pwd.succeeded, "the directory change persisted");
    require(outputOf(pwd) == root + "/docs\n",
            "the working directory persisted across invocations");

    runCommand("cd ..", "", "persist:4");

    // Environment persists: export, then the variable is read by a later command.
    runCommand("export MI_ALICE7_PROBE=retained", "", "persist:5");

    InvocationOutcome probe = runCommand("printf %s $MI_ALICE7_PROBE", "", "persist:6");

    require(probe.succeeded, "the environment probe succeeded");
    require(outputOf(probe) == "retained",
            "the environment persisted across invocations");

    runCommand("unset MI_ALICE7_PROBE", "", "persist:7");

    // Independent streams and the actual exit code, with no cross-command
    // output contamination. A nonzero process exit is the command's own outcome,
    // never a failure of the capability to execute it: the execution settled as
    // successful and carries its actual exit status and separately captured stderr.
    InvocationOutcome failing = runCommand("ls /nonexistent-alice7-probe-path", "", "persist:8");

    require(failing.succeeded, "the nonzero-exit command settled as a successful execution");

    std::int64_t failingExitStatus = -1;
    const Value* failingExit = failing.result.member("exitStatus");

    require(failingExit != nullptr && failingExit->isInteger()
                && failingExit->asInteger(failingExitStatus),
            "the settlement reports the command's actual exit status");
    require(failingExitStatus == 2, "the actual exit status 2 is preserved, never discarded");

    const Value* failingStderr = failing.result.member("stderr");

    require(failingStderr != nullptr && failingStderr->isString(),
            "the nonzero-exit command's stderr is preserved separately from stdout");

    InvocationOutcome succeeding = runCommand("echo stream-probe", "", "persist:9");

    require(succeeding.succeeded, "the succeeding command settled as succeeded");
    require(outputOf(succeeding) == "stream-probe\n",
            "stdout is captured exactly");

    const Value* stderrMember = succeeding.result.member("stderr");

    require(stderrMember != nullptr && stderrMember->isString(),
            "stderr is reported independently of stdout");

    std::string stderrText;
    stderrMember->asString(stderrText);
    require(stderrText.empty(),
            "a succeeding command's stderr is empty, not merged with stdout");

    std::filesystem::remove_all(root);
}

// Mission 7, Stage 2: independent concurrent sessions. Each session owns its
// own persistent shell; their outputs never contaminate one another.
void checkBashSessionConcurrentIndependent()
{
    std::cout << "bash-session-concurrent-independent\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(10000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string correlationA = "verifier:" + std::to_string(++sequence);
    const std::string correlationB = "verifier:" + std::to_string(++sequence);

    InvocationRequest requestA;
    requestA.operation = "bash.run";
    requestA.arguments = argumentsWith({ { "command", Value::text("echo session-a") } });
    requestA.correlationId = correlationA;
    requestA.sessionId = "concurrent-a";
    requestA.emitter = &emitter;

    InvocationRequest requestB;
    requestB.operation = "bash.run";
    requestB.arguments = argumentsWith({ { "command", Value::text("echo session-b") } });
    requestB.correlationId = correlationB;
    requestB.sessionId = "concurrent-b";
    requestB.emitter = &emitter;

    require(capability.invoke(requestA, error).deferred, "session A's command was admitted");
    require(capability.invoke(requestB, error).deferred, "session B's command was admitted");

    require(capability.sessionCount() == 2, "two independent sessions are held");

    require(progressUntil(machines, [&emitter, &correlationA, &correlationB] {
        return settledFor(correlationA, emitter) > 0 && settledFor(correlationB, emitter) > 0;
    }, 4000), "both sessions' commands settled");

    InvocationOutcome settledA = settledOutcomeFor(correlationA, emitter);
    InvocationOutcome settledB = settledOutcomeFor(correlationB, emitter);

    require(settledA.succeeded && settledB.succeeded, "both commands succeeded");

    std::string outputA;
    std::string outputB;

    settledA.result.member("output")->asString(outputA);
    settledB.result.member("output")->asString(outputB);

    require(outputA == "session-a\n", "session A's output is its own");
    require(outputB == "session-b\n", "session B's output is its own");
    require(outputA != outputB, "no cross-session output contamination");
}

// Mission 7, Stage 5 (T7): the queued-command deadline defect. A command still
// queued behind a running command is settled truthfully before it executes:
// its deferred identity receives exactly one settlement stating it never ran,
// and it is never later executed against a settlement that already committed.
void checkBashQueuedCommandCancel()
{
    std::cout << "bash-queued-command-cancel\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string sessionId = "mission-7-queued-cancel";
    const std::string firstCorrelation = "tool-worker-q-1";
    const std::string secondCorrelation = "tool-worker-q-2";

    InvocationRequest first;
    first.operation = "bash.run";
    first.arguments = argumentsWith({ { "command", Value::text("yes") } });
    first.correlationId = firstCorrelation;
    first.sessionId = sessionId;
    first.emitter = &emitter;

    require(capability.invoke(first, error).deferred, "the first command was admitted");

    // Drive until the first command is actually executing.
    require(progressUntil(machines, [&capability, &sessionId] {
        InvocationRequest status;
        status.operation = "bash.session.status";
        status.receiver = sessionId;
        status.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

        ProtocolError statusError;
        InvocationOutcome outcome = capability.invoke(status, statusError);

        if (!outcome.succeeded)
            return false;

        const Value* running = outcome.result.member("runningInvocationId");

        if (running == nullptr || !running->isString())
            return false;

        std::string runningId;
        running->asString(runningId);

        return runningId == "q-1";
    }, 4000), "the first command is executing");

    InvocationRequest second;
    second.operation = "bash.run";
    second.arguments = argumentsWith({ { "command", Value::text("echo second") } });
    second.correlationId = secondCorrelation;
    second.sessionId = sessionId;
    second.emitter = &emitter;

    require(capability.invoke(second, error).deferred, "the second command was queued behind the first");

    // Cancel the queued command: it is settled truthfully before it executes,
    // never later executed against a settlement that already committed.
    InvocationRequest cancel;
    cancel.operation = "bash.execution.cancel";
    cancel.receiver = "q-2";
    cancel.arguments = argumentsWith({ { "executionId", Value::text("q-2") } });

    InvocationOutcome cancelOutcome = capability.invoke(cancel, error);

    require(cancelOutcome.succeeded, "the queued command was cancelled before execution");

    // Its deferred identity received exactly one truthful settlement stating
    // that the command never executed.
    require(settledFor(secondCorrelation, emitter) == 1, "the queued command settled exactly once");

    InvocationOutcome cancelled = settledOutcomeFor(secondCorrelation, emitter);

    require(!cancelled.succeeded, "the queued command settled as not succeeded");
    require(!cancelled.error.executed, "the settlement states the command never executed");

    // Close the session: the running command is settled truthfully too.
    InvocationRequest close;
    close.operation = "bash.session.close";
    close.receiver = sessionId;
    close.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

    require(capability.invoke(close, error).succeeded, "the session was closed");

    require(progressUntil(machines, [&emitter, &firstCorrelation] {
        return settledFor(firstCorrelation, emitter) > 0;
    }, 4000), "the running command settled through the session close");

    require(settledFor(firstCorrelation, emitter) == 1, "the running command settled exactly once");
    require(settledFor(secondCorrelation, emitter) == 1, "no duplicate settlement for the queued command");

    // The queued command was never executed: only the first command ran.
    InvocationRequest status;
    status.operation = "bash.session.status";
    status.receiver = sessionId;
    status.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

    ProtocolError statusError;
    InvocationOutcome statusOutcome = capability.invoke(status, statusError);

    require(statusOutcome.succeeded, "the session status is reportable");

    std::int64_t executed = 0;
    const Value* executedMember = statusOutcome.result.member("commandsExecuted");

    require(executedMember != nullptr && executedMember->asInteger(executed),
            "the session reports its executed command count");
    require(executed == 1, "the queued command was never executed");
}

// Mission 7, Stage 5: session close settles active and queued work truthfully.
// Nothing is orphaned silently and no invented settlement is committed.
void checkBashSessionCloseSettlesQueued()
{
    std::cout << "bash-session-close-settles-queued\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string sessionId = "mission-7-close-queued";
    const std::string runningCorrelation = "tool-worker-r-1";
    const std::string queuedCorrelation = "tool-worker-r-2";

    InvocationRequest running;
    running.operation = "bash.run";
    running.arguments = argumentsWith({ { "command", Value::text("yes") } });
    running.correlationId = runningCorrelation;
    running.sessionId = sessionId;
    running.emitter = &emitter;

    require(capability.invoke(running, error).deferred, "the running command was admitted");

    require(progressUntil(machines, [&capability, &sessionId] {
        InvocationRequest status;
        status.operation = "bash.session.status";
        status.receiver = sessionId;
        status.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

        ProtocolError statusError;
        InvocationOutcome outcome = capability.invoke(status, statusError);

        if (!outcome.succeeded)
            return false;

        const Value* runningId = outcome.result.member("runningInvocationId");

        if (runningId == nullptr || !runningId->isString())
            return false;

        std::string identifier;
        runningId->asString(identifier);

        return identifier == "r-1";
    }, 4000), "the first command is executing");

    InvocationRequest queued;
    queued.operation = "bash.run";
    queued.arguments = argumentsWith({ { "command", Value::text("echo queued") } });
    queued.correlationId = queuedCorrelation;
    queued.sessionId = sessionId;
    queued.emitter = &emitter;

    require(capability.invoke(queued, error).deferred, "the queued command was admitted");

    InvocationRequest close;
    close.operation = "bash.session.close";
    close.receiver = sessionId;
    close.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

    require(capability.invoke(close, error).succeeded, "the session was closed");

    require(progressUntil(machines, [&emitter, &runningCorrelation, &queuedCorrelation] {
        return settledFor(runningCorrelation, emitter) > 0 &&
               settledFor(queuedCorrelation, emitter) > 0;
    }, 4000), "both commands settled truthfully through the session close");

    require(settledFor(runningCorrelation, emitter) == 1, "the running command settled exactly once");
    require(settledFor(queuedCorrelation, emitter) == 1, "the queued command settled exactly once");

    InvocationOutcome queuedOutcome = settledOutcomeFor(queuedCorrelation, emitter);

    require(!queuedOutcome.succeeded, "the queued command settled as not succeeded");
    require(!queuedOutcome.error.executed, "the queued command never executed");

    InvocationOutcome runningOutcome = settledOutcomeFor(runningCorrelation, emitter);

    require(!runningOutcome.succeeded, "the running command settled as not succeeded");
    require(runningOutcome.error.executed, "the running command had been executed");
}

// Mission 7, Stage 3 and Stage 5: the provider-facing tool declarations inform
// the model of the execution policy and the native alternatives before it
// attempts prohibited operations, and the session and execution resources are
// offered with their receivers.
void checkModelCatalogPolicyGuidance()
{
    std::cout << "model-catalog-policy-guidance\n";

    StateMachineList machines;

    NativeBashSettings settings;
    NativeBashCapability capability(machines, settings);

    CapabilityRegistry registry;
    ProtocolError error;

    require(registry.registerLocal("native-engine", capability.declaration(),
                                  &capability, error),
            "the bash capability registers");

    inference::ModelToolAdapter adapter;
    std::vector<Value> tools;
    std::string message;

    require(adapter.encodeCatalog(registry.catalog(), tools, message) > 0,
            "the catalog encodes to provider-facing tools");

    bool runOffered = false;
    bool policyCarried = false;
    bool alternativesCarried = false;
    bool sessionRunOffered = false;
    bool executionReadOffered = false;

    for (const Value& tool : tools)
    {
        const Value* function = tool.member("function");

        if (function == nullptr)
            continue;

        const Value* name = function->member("name");

        if (name == nullptr || !name->isString())
            continue;

        std::string functionName;
        name->asString(functionName);

        if (functionName == "bash_run")
        {
            runOffered = true;

            const Value* description = function->member("description");

            if (description != nullptr && description->isString())
            {
                std::string text;
                description->asString(text);

                policyCarried = text.find("chaining") != std::string::npos &&
                                text.find("pipelines") != std::string::npos &&
                                text.find("redirection") != std::string::npos &&
                                text.find("sleep") != std::string::npos;

                alternativesCarried = text.find("file.read") != std::string::npos &&
                                      text.find("file.search") != std::string::npos;
            }
        }

        if (functionName == "bash_session_run")
            sessionRunOffered = true;

        if (functionName == "bash_execution_output_read")
            executionReadOffered = true;
    }

    require(runOffered, "the provider-facing catalog offers bash_run");
    require(policyCarried, "the declaration states the execution policy");
    require(alternativesCarried, "the declaration names the native alternatives");
    require(sessionRunOffered, "the session resource's run operation is offered");
    require(executionReadOffered, "the execution resource's output reading is offered");
}

// Mission 7, Stage 4 (T12): a running command publishes bounded live output
// increments to NOW, keyed by its invocation identity. The settled record is
// unaffected by live consumers, and live consumers never govern production
// speed.
void checkNowLiveOutputIncrements()
{
    std::cout << "bash-now-live-output-increments\n";

    StateMachineList machines;

    ::alice::engine::session::NowTracker tracker;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);
    settings.nowTracker = &tracker;

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    InvocationRequest request;
    request.operation = "bash.run";
    request.arguments = argumentsWith({ { "command", Value::text("yes") } });
    request.correlationId = "tool-worker-live-1";
    request.sessionId = "live-output-test";
    request.emitter = &emitter;

    require(capability.invoke(request, error).deferred, "the command was admitted");

    // Drive while the command runs: it publishes bounded live output increments
    // to NOW, keyed by its invocation identity.
    bool observedLive = false;

    for (int pass = 0; pass < 300 && !observedLive; ++pass)
    {
        machines.processOnce();
        std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));

        const std::optional<::alice::engine::session::SessionNow> snapshot = tracker.snapshot("live-output-test");

        if (snapshot.has_value())
            for (const ::alice::engine::session::NowCommandOutput& entry : snapshot->commandOutputs)
                if (entry.invocationId == "live-1" && !entry.stdout.empty())
                    observedLive = true;
    }

    require(observedLive, "the running command publishes bounded live output increments to NOW");

    // The settled record is unaffected by live consumers: the session close
    // settles the command truthfully through its own deferred identity.
    InvocationRequest close;
    close.operation = "bash.session.close";
    close.receiver = "live-output-test";
    close.arguments = argumentsWith({ { "sessionId", Value::text("live-output-test") } });

    require(capability.invoke(close, error).succeeded, "the session was closed");

    require(progressUntil(machines, [&emitter] {
        return settledFor("tool-worker-live-1", emitter) > 0;
    }, 4000), "the command settled through the session close");
}

// Mission 7, Stage 5 (T14): the session concurrency bound and the queue bound
// are reported explicitly, never silently exceeded. A session or a command
// beyond a bound is refused with the capacity condition and nothing is
// fabricated about an execution that never began.
void checkBashSessionConcurrencyBound()
{
    std::cout << "bash-session-concurrency-bound\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.maximumConcurrentSessions = 3;
    settings.maximumQueueDepth = 1;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    // Two independent sessions are admitted.
    InvocationRequest first;
    first.operation = "bash.run";
    first.arguments = argumentsWith({ { "command", Value::text("yes") } });
    first.correlationId = "tool-worker-bound-a";
    first.sessionId = "bound-a";
    first.emitter = &emitter;
    require(capability.invoke(first, error).deferred, "the first session was admitted");

    InvocationRequest second;
    second.operation = "bash.run";
    second.arguments = argumentsWith({ { "command", Value::text("yes") } });
    second.correlationId = "tool-worker-bound-b";
    second.sessionId = "bound-b";
    second.emitter = &emitter;
    require(capability.invoke(second, error).deferred, "the second session was admitted");

    require(capability.sessionCount() == 2, "two independent sessions are held");

    // The third session is admitted at the bound; its queue holds one command.
    InvocationRequest thirdRunning;
    thirdRunning.operation = "bash.run";
    thirdRunning.arguments = argumentsWith({ { "command", Value::text("yes") } });
    thirdRunning.correlationId = "tool-worker-bound-c1";
    thirdRunning.sessionId = "bound-c";
    thirdRunning.emitter = &emitter;
    require(capability.invoke(thirdRunning, error).deferred, "the third session was admitted");

    require(capability.sessionCount() == 3, "three sessions are held at the bound");

    // Drive until the third session's first command is executing so its queue
    // is observable and stays occupied.
    require(progressUntil(machines, [&capability] {
        InvocationRequest status;
        status.operation = "bash.session.status";
        status.receiver = "bound-c";
        status.arguments = argumentsWith({ { "sessionId", Value::text("bound-c") } });

        ProtocolError statusError;
        InvocationOutcome outcome = capability.invoke(status, statusError);

        if (!outcome.succeeded)
            return false;

        const Value* running = outcome.result.member("runningInvocationId");

        if (running == nullptr || !running->isString())
            return false;

        std::string runningId;
        running->asString(runningId);

        return runningId == "bound-c1";
    }, 4000), "the third session's first command is executing");

    InvocationRequest queued;
    queued.operation = "bash.run";
    queued.arguments = argumentsWith({ { "command", Value::text("echo queued") } });
    queued.correlationId = "tool-worker-bound-c2";
    queued.sessionId = "bound-c";
    queued.emitter = &emitter;
    require(capability.invoke(queued, error).deferred, "the queued command was admitted");

    // A command beyond the queue bound is refused explicitly: the bound is
    // reported, never silently exceeded, and nothing is fabricated about an
    // execution that never began.
    InvocationRequest beyond;
    beyond.operation = "bash.run";
    beyond.arguments = argumentsWith({ { "command", Value::text("echo beyond") } });
    beyond.correlationId = "tool-worker-bound-c3";
    beyond.sessionId = "bound-c";
    beyond.emitter = &emitter;

    InvocationOutcome beyondOutcome = capability.invoke(beyond, error);

    require(!beyondOutcome.deferred && !beyondOutcome.succeeded,
            "the command beyond the queue bound is refused");
    require(beyondOutcome.error.failure == ProtocolFailure::CapacityExhausted,
            "the refusal names the capacity condition");
    require(!beyondOutcome.error.executed, "the refusal states nothing was executed");

    // A session beyond the concurrency bound is refused explicitly.
    InvocationRequest fourth;
    fourth.operation = "bash.run";
    fourth.arguments = argumentsWith({ { "command", Value::text("yes") } });
    fourth.correlationId = "tool-worker-bound-d";
    fourth.sessionId = "bound-d";
    fourth.emitter = &emitter;

    InvocationOutcome fourthOutcome = capability.invoke(fourth, error);

    require(!fourthOutcome.deferred && !fourthOutcome.succeeded,
            "the session beyond the concurrency bound is refused");
    require(fourthOutcome.error.failure == ProtocolFailure::CapacityExhausted,
            "the refusal names the capacity condition");
    require(!fourthOutcome.error.executed, "the refusal states nothing was executed");

    require(capability.sessionCount() == 3, "the refused session was not held");
}

} // namespace nativeCapabilityChecks
