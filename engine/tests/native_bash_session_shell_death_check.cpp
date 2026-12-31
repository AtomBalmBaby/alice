// Focused native verification for the Assignment 8 native capabilities —
// the Mission 7 shell-death recovery check.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{
// Regression (session-1798665620275-yenyfd): a session whose persistent shell has
// ended must not become a dead end. Its instance reaches the finished state when
// its shell is gone, so a command admitted into that instance would be queued into
// an instance whose execution thread has terminated and would never settle: the
// invocation stays outstanding until an operator kills it. The next command after
// the shell ends re-establishes the session and settles with its actual output.
// the shell ends re-establishes the session and settles with its actual output.
void checkBashSessionShellDeathRecovers()
{
    std::cout << "bash-session-shell-death-recovers\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(60000);

    NativeBashCapability capability(machines, settings);

    CollectingEmitter emitter;
    ProtocolError error;

    const std::string sessionId = "mission-7-shell-death";

    // `exit` ends the session's own persistent shell: the dispatch settles with
    // the shell's actual exit status, and no reuse boundary is established.
    InvocationRequest ending;
    ending.operation = "bash.run";
    ending.arguments = argumentsWith({ { "command", Value::text("exit") } });
    ending.correlationId = "tool-worker-death-1";
    ending.sessionId = sessionId;
    ending.emitter = &emitter;

    require(capability.invoke(ending, error).deferred,
            "the command that ends the shell was admitted");

    require(progressUntil(machines, [&emitter] {
        return settledFor("tool-worker-death-1", emitter) > 0;
    }, 4000), "the command that ended the shell settled");

    // Its instance reaches the finished state once its shell is gone.
    require(progressUntil(machines, [&capability, &sessionId] {
        InvocationRequest status;
        status.operation = "bash.session.status";
        status.receiver = sessionId;
        status.arguments = argumentsWith({ { "sessionId", Value::text(sessionId) } });

        ProtocolError statusError;
        InvocationOutcome outcome = capability.invoke(status, statusError);

        if (!outcome.succeeded)
            return false;

        const Value* state = outcome.result.member("state");

        if (state == nullptr || !state->isString())
            return false;

        std::string stateText;
        state->asString(stateText);

        // The instance names its own finished state: no execution thread runs on
        // it, so nothing queued there could ever settle.
        return stateText == "finished";
    }, 4000), "the session instance finished when its shell ended");

    // The command after the shell ends is admitted and settles through a
    // re-established session: it is never queued into a finished instance.
    InvocationRequest recovering;
    recovering.operation = "bash.run";
    recovering.arguments = argumentsWith({ { "command", Value::text("echo recovered") } });
    recovering.correlationId = "tool-worker-death-2";
    recovering.sessionId = sessionId;
    recovering.emitter = &emitter;

    require(capability.invoke(recovering, error).deferred,
            "the command after the shell ended was admitted");

    require(progressUntil(machines, [&emitter] {
        return settledFor("tool-worker-death-2", emitter) > 0;
    }, 8000), "the command after the shell ended settled rather than outstanding");

    InvocationOutcome recovered = settledOutcomeFor("tool-worker-death-2", emitter);

    require(recovered.succeeded, "the re-established session executed its command");

    std::string output;
    const Value* outputMember = recovered.result.member("output");

    require(outputMember != nullptr && outputMember->asString(output),
            "the re-established command reports its captured stdout");

    require(output.find("recovered") != std::string::npos,
            "the re-established command's actual output is reported");

    require(capability.sessionCount() == 1,
            "the session identity is one session, not a duplicate of a dead one");
}

} // namespace nativeCapabilityChecks
