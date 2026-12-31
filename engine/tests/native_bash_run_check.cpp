// Focused native verification for the Assignment 8 native capabilities —
// the bash run check.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{

// The native bash capability executes a real command and reports its output and exit
// status truthfully, refuses an empty command and an unregistered operation without
// executing, and accounts for its refusals.
void checkBashRun()
{
    std::cout << "native-bash-run\n";

    StateMachineList machines;

    NativeBashSettings settings;
    settings.transferChunkBytes = 64;
    settings.deadlinePolicy.defaultDeadline = std::chrono::milliseconds(5000);

    NativeBashCapability capability(machines, settings);

    CapabilityRegistry registry;
    ProtocolError registrationError;

    require(registry.registerLocal("native-engine", capability.declaration(), &capability, registrationError),
            "the bash capability registers");

    CollectingEmitter emitter;

    // A successful command: its output and exit status are reported exactly.
    InvocationRequest request;
    request.operation = "bash.run";
    request.arguments = argumentsWith({ { "command", Value::text("echo bash-ok") } });
    request.correlationId = "verifier:" + std::to_string(++sequence);
    request.emitter = &emitter;

    InvocationOutcome outcome = capability.invoke(request, registrationError);

    require(outcome.deferred, "the successful invocation is admitted for deferred settlement");

    require(progressUntil(machines, [&] { return settledFor(request.correlationId, emitter) > 0; }, 2000),
            "the successful invocation settled");

    InvocationOutcome settled = settledOutcomeFor(request.correlationId, emitter);

    require(settled.succeeded, "the successful command settled as succeeded");
    require(settled.resultType == "bash_run", "the settlement names its result type");

    std::int64_t exitStatus = -1;
    const Value* exitValue = settled.result.member("exitStatus");

    require(exitValue != nullptr && exitValue->isInteger() && exitValue->asInteger(exitStatus),
            "the settlement reports the command's exit status");
    require(exitStatus == 0, "a successful command exits with status 0");

    std::string output;
    const Value* outputValue = settled.result.member("output");

    require(outputValue != nullptr && outputValue->isString() && outputValue->asString(output),
            "the settlement reports the command's output");
    require(output == "bash-ok\n", "the command's output is carried exactly");

    // A nonzero process exit is the command's own outcome, never a failure of
    // the capability to execute it: the command settled as a successful execution
    // carrying its actual exit status. The streams are preserved separately.
    InvocationRequest failureRequest;
    failureRequest.operation = "bash.run";
    failureRequest.arguments = argumentsWith({ { "command", Value::text("exit 3") } });
    failureRequest.correlationId = "verifier:" + std::to_string(++sequence);
    failureRequest.emitter = &emitter;

    InvocationOutcome failureOutcome = capability.invoke(failureRequest, registrationError);

    require(failureOutcome.deferred, "the nonzero-exit invocation is admitted for deferred settlement");

    require(progressUntil(machines, [&] { return settledFor(failureRequest.correlationId, emitter) > 0; }, 2000),
            "the nonzero-exit invocation settled");

    InvocationOutcome failureSettled = settledOutcomeFor(failureRequest.correlationId, emitter);

    require(failureSettled.succeeded, "the nonzero-exit command settled as a successful execution");
    require(failureSettled.resultType == "bash_run", "the settlement names its result type");

    std::int64_t failureExitStatus = -1;
    const Value* failureExitValue = failureSettled.result.member("exitStatus");

    require(failureExitValue != nullptr && failureExitValue->isInteger()
                && failureExitValue->asInteger(failureExitStatus),
            "the settlement reports the command's actual exit status");
    require(failureExitStatus == 3, "the actual exit status 3 is preserved, never discarded");

    // An empty command is refused without execution.
    InvocationRequest emptyRequest;
    emptyRequest.operation = "bash.run";
    emptyRequest.arguments = argumentsWith({ { "command", Value::text("") } });
    emptyRequest.correlationId = "verifier:" + std::to_string(++sequence);
    emptyRequest.emitter = &emitter;

    InvocationOutcome emptyOutcome = capability.invoke(emptyRequest, registrationError);

    require(!emptyOutcome.deferred && !emptyOutcome.succeeded, "the empty command invocation is refused");
    require(emptyOutcome.error.failure == ProtocolFailure::InvalidArgument,
            "the empty command is refused as an invalid argument");
    require(!emptyOutcome.error.executed, "the refusal states that nothing was executed");

    // An unregistered operation is refused without execution.
    InvocationRequest unknownRequest;
    unknownRequest.operation = "bash.status";
    unknownRequest.arguments = Value::object();
    unknownRequest.correlationId = "verifier:" + std::to_string(++sequence);
    unknownRequest.emitter = &emitter;

    InvocationOutcome unknownOutcome = capability.invoke(unknownRequest, registrationError);

    require(!unknownOutcome.deferred && !unknownOutcome.succeeded, "the unregistered operation is refused");
    require(unknownOutcome.error.failure == ProtocolFailure::UnknownOperation,
            "the unregistered operation is refused as unknown");

    require(capability.refusedExecutionCount() == 2, "the two refusals are accounted");
}

} // namespace nativeCapabilityChecks
