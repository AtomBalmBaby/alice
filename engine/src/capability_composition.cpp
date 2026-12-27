//
// Universal capability composition (Mission 9).
//
// The output of one capability is used directly as the input of another without
// the model receiving, reproducing or retransmitting the intermediate content.
// The model determines the operation; the engine performs the mechanical data
// transfer.
//
// One authoritative composition lifecycle exists over the existing execution and
// state-machine infrastructure: an ordinary independent execution state machine
// admitted through the registered-collection processor. Each constituent
// resolves through the universal registry, retains its own unique correlation
// identity, executes through its ordinary capability contract and settles
// through the existing settlement mechanism. No independent scheduler, no
// blocking wait, no competing execution authority, no parallel lifecycle flags,
// and no capability-specific composition engines exist here.
//

#include "alice/engine/capability_composition.h"
#include "alice/engine/database.h"
#include "alice/engine/json.h"
#include "alice/engine/text_sanitize.h"

#include <algorithm>
#include <chrono>

namespace alice::engine::capabilities
{

namespace
{

protocol::ProtocolError compositionFailure(protocol::ProtocolFailure kind,
                                           const std::string& message,
                                           bool executed, bool retryable)
{
    protocol::ProtocolError error;

    error.failure = kind;
    error.message = message;
    error.executed = executed;
    error.retryable = retryable;

    return error;
}

// The concise summary bound: a step summary carries identity and metadata,
// never a payload. The clip never splits a UTF-8 character.
constexpr std::size_t summaryBound = 240;

std::string clipSummary(const std::string& summary)
{
    return summary.substr(0, text::truncateAtCharacterBoundary(summary, summaryBound));
}

// Whether one settled result explicitly reports incomplete content: a truthful
// `truncated` true or an explicitly `complete` false. Absence stays absence: a
// result stating no completeness claim is not treated as incomplete.
bool reportsIncompleteResult(const protocol::Value& result)
{
    if (!result.isObject())
        return false;

    const protocol::Value* truncated = result.member("truncated");

    if (truncated != nullptr && truncated->isBoolean())
    {
        bool value = false;

        if (truncated->asBoolean(value) && value)
            return true;
    }

    const protocol::Value* complete = result.member("complete");

    if (complete != nullptr && complete->isBoolean())
    {
        bool value = true;

        if (complete->asBoolean(value) && !value)
            return true;
    }

    return false;
}

protocol::ParameterDeclaration parameter(const std::string& name, const std::string& type,
                                         const std::string& description, bool required)
{
    protocol::ParameterDeclaration declaration;

    declaration.name = name;
    declaration.type = type;
    declaration.description = description;
    declaration.required = required;

    return declaration;
}

protocol::OperationDeclaration operation(const std::string& name, const std::string& description,
                                         const std::string& resultType,
                                         std::vector<protocol::ParameterDeclaration> parameters)
{
    protocol::OperationDeclaration declaration;

    declaration.name = name;
    declaration.description = description;
    declaration.resultType = resultType;
    declaration.parameters = std::move(parameters);
    declaration.streamed = false;
    declaration.receiverDependent = false;

    return declaration;
}

}

bool CompositionSettings::validate(std::string& message) const
{
    message.clear();

    if (registry == nullptr)
    {
        message = "the composition requires the universal capability registry";
        return false;
    }

    if (maximumSteps == 0 || maximumConcurrentExecutions == 0 || maximumEvidenceScanRecords == 0)
    {
        message = "the composition bounds must be positive";
        return false;
    }

    if (operationTimeout.count() <= 0)
    {
        message = "the composition operation timeout must be positive";
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// CompositionExecution
// ---------------------------------------------------------------------------

CompositionExecution::CompositionExecution(CompositionSettings settings,
                                           NativeCompositionCapability* owner,
                                           std::string sessionId,
                                           protocol::Value arguments,
                                           std::string correlationId,
                                           protocol::InvocationEmitter* emitter)
    : settings_(std::move(settings)),
      owner_(owner),
      sessionId_(std::move(sessionId)),
      arguments_(std::move(arguments)),
      correlationId_(std::move(correlationId)),
      emitter_(emitter)
{
    ownTimeout_ = settings_.operationTimeout;
    state = composition::VALIDATE;
}

CompositionExecution::~CompositionExecution() = default;

std::string CompositionExecution::implementationName() const
{
    return "native-composition-execution";
}

std::string CompositionExecution::describeState(StateValue value) const
{
    switch (value)
    {
        case system::INITIALIZING:
            return "initializing";
        case composition::VALIDATE:
            return "validate: parsing the declared steps and validating every reference statically";
        case composition::RECONCILE:
            return "reconcile: scanning this composition's committed evidence and reconciling it";
        case composition::STEP_BIND:
            return "step-bind: resolving the step's references and validating its bound arguments";
        case composition::STEP_INVOCATION_EVIDENCE:
            return "step-invocation-evidence: committing the step's invocation evidence";
        case composition::STEP_INVOKE:
            return "step-invoke: invoking the step through the universal registry";
        case composition::STEP_AWAIT_SETTLEMENT:
            return "step-await-settlement: observing the constituent's deferred settlement";
        case composition::STEP_RESULT_EVIDENCE:
            return "step-result-evidence: committing the step's result evidence";
        case composition::SETTLE:
            return "settle: accounting for the known outcome and reporting it";
        case system::SHUTDOWN:
            return "shutdown";
        case system::ERROR:
            return "error";
        case system::FINISHED:
            return "finished";
        default:
            return "unknown";
    }
}

void CompositionExecution::requestCancellation()
{
    // Cancellation is requested, not asserted: the request reaches the
    // constituent's own execution through the cancellation it supplied through
    // defer(); that execution reports what actually happened.
    cancellationRequested_.store(true);

    protocol::InvocationCancellation cancellation;

    {
        std::lock_guard<std::mutex> lock(cancellationsMutex_);

        const auto found = constituentCancellations_.find(currentCorrelationId_);

        if (found != constituentCancellations_.end())
            cancellation = found->second;
    }

    if (cancellation)
        cancellation();
}

bool CompositionExecution::cancellationRequested() const
{
    return cancellationRequested_.load();
}

bool CompositionExecution::settled() const
{
    return settled_;
}

void CompositionExecution::emit(std::string_view, std::string_view, protocol::StreamPhase,
                                const protocol::Value&)
{
    // The composition is not a stream producer for presentation: its coherent
    // result is published through the invoking worker's ordinary persistence
    // path, and constituent stream publication belongs to each constituent.
}

bool CompositionExecution::defer(std::string_view correlationId,
                                 const protocol::InvocationCancellation& cancellation)
{
    if (correlationId.empty())
        return false;

    std::lock_guard<std::mutex> lock(cancellationsMutex_);

    // The constituent claims its own unique correlation identity with a
    // cancellation request that reaches its own execution. A cancellation
    // already requested reaches it immediately.
    constituentCancellations_[std::string(correlationId)] = cancellation;

    if (cancellationRequested_.load() && cancellation)
        cancellation();

    return true;
}

void CompositionExecution::settle(std::string_view correlationId,
                                  const protocol::InvocationOutcome& outcome)
{
    // The settlement arrives from the constituent's own execution context and
    // establishes nothing about the outcome. A settlement that does not match
    // the current step's identity is not attributed to it.
    if (std::string(correlationId) != currentCorrelationId_)
        return;

    std::lock_guard<std::mutex> lock(settlementMutex_);

    if (settlementCaptured_)
        return;

    capturedOutcome_ = outcome;
    settlementCaptured_ = true;
}

void CompositionExecution::execute()
{
    switch (state)
    {
        case composition::VALIDATE:
        {
            validateSteps();

            if (!compositionError_.isNone())
                state = composition::SETTLE;
            else
            {
                startedAt_ = std::chrono::steady_clock::now();
                state = composition::RECONCILE;
            }
        }

        break;

        case composition::RECONCILE:
        {
            if (compositionError_.isNone() && !evidenceScanComplete_)
                reconcile();

            if (!compositionError_.isNone())
                state = composition::SETTLE;
            else if (evidenceScanComplete_)
                state = composition::STEP_BIND;
        }

        break;

        case composition::STEP_BIND:
        {
            // Reused steps are never re-executed: their settled results stand
            // as the committed evidence accounts for them.
            while (stepIndex_ < steps_.size() && steps_[stepIndex_].reused)
            {
                if (steps_[stepIndex_].status == "failed")
                {
                    refuseComposition(protocol::ProtocolFailure::Internal,
                                      "step " + std::to_string(stepIndex_ + 1) + " (" +
                                      steps_[stepIndex_].operation +
                                      ") settled failed in its committed evidence; the composition "
                                      "is not re-executed",
                                      stepsExecuted_ > 0);
                    break;
                }

                ++stepIndex_;
            }

            if (!compositionError_.isNone() || stepIndex_ >= steps_.size())
            {
                state = composition::SETTLE;
                break;
            }

            bindStep();

            state = compositionError_.isNone() ? composition::STEP_INVOCATION_EVIDENCE
                                               : composition::SETTLE;
        }

        break;

        case composition::STEP_INVOCATION_EVIDENCE:
        {
            if (compositionError_.isNone() && !invocationEvidenceDone_)
                commitInvocationEvidence();

            if (!compositionError_.isNone())
                state = composition::SETTLE;
            else if (invocationEvidenceDone_)
                state = composition::STEP_INVOKE;
        }

        break;

        case composition::STEP_INVOKE:
        {
            invokeStep();

            if (!compositionError_.isNone())
            {
                state = composition::SETTLE;
                break;
            }

            std::lock_guard<std::mutex> lock(settlementMutex_);

            state = settlementCaptured_ ? composition::STEP_RESULT_EVIDENCE
                                        : composition::STEP_AWAIT_SETTLEMENT;
        }

        break;

        case composition::STEP_AWAIT_SETTLEMENT:
        {
            if (timedOut())
            {
                requestCancellation();

                refuseComposition(protocol::ProtocolFailure::Internal,
                                  "the composition exceeded its own timeout of " +
                                  std::to_string(ownTimeout_.count()) + " ms",
                                  stepsExecuted_ > 0);

                state = composition::SETTLE;
                break;
            }

            protocol::InvocationOutcome outcome;
            bool captured = false;

            {
                std::lock_guard<std::mutex> lock(settlementMutex_);

                if (settlementCaptured_)
                {
                    outcome = capturedOutcome_;
                    captured = true;
                }
            }

            // No own work while waiting: the execution returns promptly and
            // the settlement arrives from the constituent's own execution
            // context. The settled outcome is accounted at the result-evidence
            // state, however it arrived.
            if (captured)
                state = composition::STEP_RESULT_EVIDENCE;
        }

        break;

        case composition::STEP_RESULT_EVIDENCE:
        {
            // The constituent's settled outcome is accounted exactly once here,
            // however it arrived: synchronously at invocation or from its own
            // execution context while awaiting.
            protocol::InvocationOutcome outcome;
            bool captured = false;

            {
                std::lock_guard<std::mutex> lock(settlementMutex_);

                if (settlementCaptured_)
                {
                    outcome = capturedOutcome_;
                    captured = true;
                }
            }

            if (captured)
                accountSettledStep(outcome);

            if (compositionError_.isNone() && !resultEvidenceDone_)
                commitResultEvidence();

            if (!compositionError_.isNone())
            {
                state = composition::SETTLE;
                break;
            }

            if (resultEvidenceDone_)
            {
                ++stepIndex_;

                // A requested cancellation stops the composition: the remaining
                // steps are reported not-executed and the settlement reports
                // what actually happened.
                state = cancellationRequested_.load() ? composition::SETTLE
                                                      : composition::STEP_BIND;
            }
        }

        break;

        case composition::SETTLE:
        {
            settleComposition();

            state = system::FINISHED;
        }

        break;

        case system::SHUTDOWN:
        {
            // Shutdown does not relieve the composition of settling its
            // responsibilities: the running constituent is cancelled and the
            // settlement reports what actually happened.
            requestCancellation();

            if (!settled_)
            {
                refuseComposition(protocol::ProtocolFailure::Internal,
                                  "the composition was shut down before it settled",
                                  stepsExecuted_ > 0);

                settleComposition();
            }

            state = system::FINISHED;
        }

        break;

        case system::ERROR:
        {
            requestCancellation();

            if (!settled_)
            {
                refuseComposition(protocol::ProtocolFailure::Internal,
                                  "the composition entered error handling",
                                  stepsExecuted_ > 0);

                settleComposition();
            }

            state = system::FINISHED;
        }

        break;

        default:
        {
            state = system::ERROR;
        }

        break;
    }
}

bool CompositionExecution::timedOut() const
{
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startedAt_).count();

    return elapsed >= ownTimeout_.count();
}

// ---------------------------------------------------------------------------
// Step validation and reference resolution
// ---------------------------------------------------------------------------

bool CompositionExecution::isReference(const protocol::Value& value)
{
    return value.isObject() && value.hasKey("ref");
}

void CompositionExecution::validateSteps()
{
    const protocol::Value* stepsValue = arguments_.member("steps");

    if (stepsValue == nullptr || !stepsValue->isArray())
    {
        compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                              "a composition requires a steps array",
                                              false, true);
        return;
    }

    const std::vector<protocol::Value>& elements = stepsValue->elements();

    if (elements.empty())
    {
        compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                              "a composition requires at least one step",
                                              false, true);
        return;
    }

    if (elements.size() > settings_.maximumSteps)
    {
        compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                              "a composition declares more steps than the bound of " +
                                              std::to_string(settings_.maximumSteps),
                                              false, true);
        return;
    }

    for (std::size_t index = 0; index < elements.size(); ++index)
    {
        const protocol::Value& element = elements[index];

        if (!element.isObject())
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                                  "step " + std::to_string(index + 1) +
                                                  " must be an object", false, true);
            return;
        }

        Step step;

        step.status = "not-executed";

        const protocol::Value* operationValue = element.member("operation");

        if (operationValue == nullptr || !operationValue->isString() ||
            !operationValue->asString(step.operation) || step.operation.empty())
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                                  "step " + std::to_string(index + 1) +
                                                  " requires an operation string", false, true);
            return;
        }

        const protocol::Value* argumentsValue = element.member("arguments");

        if (argumentsValue != nullptr && !argumentsValue->isNull())
        {
            if (!argumentsValue->isObject())
            {
                compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                                      "step " + std::to_string(index + 1) +
                                                      " arguments must be an object", false, true);
                return;
            }

            step.arguments = *argumentsValue;
        }

        const protocol::Value* receiverValue = element.member("receiver");

        if (receiverValue != nullptr && !receiverValue->isNull())
        {
            if (!receiverValue->isString() || !receiverValue->asString(step.receiver))
            {
                compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                                      "step " + std::to_string(index + 1) +
                                                      " receiver must be a string", false, true);
                return;
            }
        }

        const protocol::Value* idValue = element.member("id");

        if (idValue != nullptr && !idValue->isNull())
        {
            if (!idValue->isString() || !idValue->asString(step.id) || step.id.empty())
            {
                compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                                      "step " + std::to_string(index + 1) +
                                                      " id must be a non-empty string", false, true);
                return;
            }
        }

        // An omitted id takes its positional name.
        if (step.id.empty())
            step.id = std::to_string(index + 1);

        // The operation must be available for the originating session: the
        // selection is the existing project-aware one, so unauthorized data
        // access is reported rather than routed through an unrelated project.
        bool local = false;
        protocol::ProtocolError availabilityError;

        if (!settings_.registry->hasOperationForSession(step.operation, sessionId_, local,
                                                        availabilityError))
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::UnknownOperation,
                                                  "step " + std::to_string(index + 1) +
                                                  " operation " + step.operation +
                                                  " is not available for this session: " +
                                                  availabilityError.describe(),
                                                  false, false);
            return;
        }

        // The receiving operation's declaration is resolved now: a statically
        // decidable type incompatibility is refused before anything executes.
        const protocol::OperationDeclaration* declared =
            settings_.registry->findOperation(step.operation, nullptr, nullptr);

        if (declared == nullptr)
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::UnknownOperation,
                                                  "step " + std::to_string(index + 1) + ": " +
                                                  step.operation + " is not registered",
                                                  false, false);
            return;
        }

        // Static reference validation across the whole argument tree.
        std::string message;

        if (!validateReferences(step.arguments, index, message))
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                                  "step " + std::to_string(index + 1) + ": " +
                                                  message, false, true);
            return;
        }

        // A range selection always produces textual content, so a top-level
        // range bound to a non-textual declared parameter is statically
        // incompatible and refused before anything executes.
        for (const std::string& key : step.arguments.keys())
        {
            const protocol::Value* member = step.arguments.member(key);

            if (member == nullptr || !isReference(*member))
                continue;

            const bool hasRange = (member->member("start_line") != nullptr &&
                                  !member->member("start_line")->isNull()) ||
                                  (member->member("end_line") != nullptr &&
                                   !member->member("end_line")->isNull());

            if (!hasRange)
                continue;

            for (const protocol::ParameterDeclaration& parameterDeclaration : declared->parameters)
            {
                if (parameterDeclaration.name != key)
                    continue;

                if (parameterDeclaration.type == "integer" || parameterDeclaration.type == "boolean" ||
                    parameterDeclaration.type == "number")
                {
                    compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                                          "reference at argument " + key +
                                                          " selects textual content but the receiving "
                                                          "parameter is declared " +
                                                          parameterDeclaration.type,
                                                          false, true);
                    return;
                }
            }
        }

        steps_.push_back(std::move(step));
    }
}

// Validate every reference in one argument tree statically: shape, ambiguity,
// resolution to a preceding step and range syntax.
bool CompositionExecution::validateReferences(const protocol::Value& value, std::size_t stepIndex,
                                              std::string& message)
{
    if (isReference(value))
    {
        std::string ref;

        const protocol::Value* refValue = value.member("ref");

        if (refValue == nullptr || !refValue->isString() || !refValue->asString(ref) || ref.empty())
        {
            message = "a reference requires a non-empty ref naming a preceding step";
            return false;
        }

        // A reference object carrying any other member is an ambiguous binding.
        for (const std::string& key : value.keys())
        {
            if (key == "ref" || key == "member" || key == "start_line" || key == "end_line")
                continue;

            message = "reference " + ref + " carries the unrecognized member " + key +
                      "; a reference binding is unambiguous";
            return false;
        }

        // The reference must resolve to a preceding step: steps execute in
        // declared order and a dependent operation never executes against a
        // result that does not yet exist.
        bool resolved = false;

        for (std::size_t index = 0; index < stepIndex; ++index)
        {
            if (steps_[index].id == ref)
            {
                resolved = true;
                break;
            }
        }

        if (!resolved)
        {
            message = "reference " + ref + " does not resolve to a preceding step";
            return false;
        }

        const protocol::Value* memberValue = value.member("member");

        if (memberValue != nullptr && !memberValue->isNull())
        {
            std::string member;

            if (!memberValue->isString() || !memberValue->asString(member) || member.empty())
            {
                message = "reference " + ref + " member must be a non-empty string";
                return false;
            }
        }

        long long startLine = 1;
        bool hasStart = false;
        long long endLine = -1;
        bool hasEnd = false;

        const protocol::Value* startValue = value.member("start_line");

        if (startValue != nullptr && !startValue->isNull())
        {
            std::int64_t integer = 0;

            if (!startValue->isInteger() || !startValue->asInteger(integer))
            {
                message = "reference " + ref + " start_line must be an integer";
                return false;
            }

            if (integer < 1)
            {
                message = "reference " + ref + " start_line must be at least 1";
                return false;
            }

            startLine = integer;
            hasStart = true;
        }

        const protocol::Value* endValue = value.member("end_line");

        if (endValue != nullptr && !endValue->isNull())
        {
            std::int64_t integer = 0;

            if (!endValue->isInteger() || !endValue->asInteger(integer))
            {
                message = "reference " + ref + " end_line must be an integer";
                return false;
            }

            endLine = integer;
            hasEnd = true;
        }

        if (hasStart && hasEnd && endLine < startLine)
        {
            message = "reference " + ref + " names an invalid inclusive range";
            return false;
        }

        return true;
    }

    if (value.isObject())
    {
        for (const std::string& key : value.keys())
        {
            const protocol::Value* member = value.member(key);

            if (member != nullptr && !validateReferences(*member, stepIndex, message))
                return false;
        }

        return true;
    }

    if (value.isArray())
    {
        for (const protocol::Value& element : value.elements())
        {
            if (!validateReferences(element, stepIndex, message))
                return false;
        }

        return true;
    }

    return true;
}

// Resolve one reference against the settled results of the preceding steps.
bool CompositionExecution::resolveReference(const protocol::Value& reference,
                                            std::size_t boundToStep,
                                            protocol::Value& bound, std::string& message)
{
    std::string ref;

    reference.member("ref")->asString(ref);

    // The referenced step must have settled successfully: a dependent operation
    // never executes against a result that does not exist.
    long long resolved = -1;

    for (std::size_t index = 0; index < boundToStep; ++index)
    {
        if (steps_[static_cast<std::size_t>(index)].id == ref)
        {
            resolved = static_cast<long long>(index);
            break;
        }
    }

    if (resolved < 0)
    {
        message = "reference " + ref + " does not resolve to a settled preceding step";
        return false;
    }

    const Step& source = steps_[static_cast<std::size_t>(resolved)];

    if (!source.settled || source.status != "succeeded")
    {
        message = "reference " + ref + " names step " + std::to_string(resolved + 1) +
                  " which has not settled successfully";
        return false;
    }

    // The source's explicit completeness state, established before any binding:
    // composition never consumes incomplete content as though it were complete.
    const bool sourceIncomplete = reportsIncompleteResult(source.result);

    protocol::Value selected = source.result;

    // Selection of a structured result member.
    const protocol::Value* memberValue = reference.member("member");

    if (memberValue != nullptr && !memberValue->isNull())
    {
        std::string memberName;
        memberValue->asString(memberName);

        if (!selected.isObject())
        {
            message = "reference " + ref + " member selection requires an object result";
            return false;
        }

        const protocol::Value* selectedMember = selected.member(memberName);

        if (selectedMember == nullptr || selectedMember->isNull())
        {
            message = "reference " + ref + " names the missing result member " + memberName;
            return false;
        }

        selected = *selectedMember;
    }

    // Selection of an inclusive one-based line range from textual content.
    const protocol::Value* startValue = reference.member("start_line");
    const protocol::Value* endValue = reference.member("end_line");

    const bool hasRange = (startValue != nullptr && !startValue->isNull()) ||
                          (endValue != nullptr && !endValue->isNull());

    if (hasRange)
    {
        if (!selected.isString())
        {
            message = "reference " + ref + " range selection requires textual content";
            return false;
        }

        std::string text;
        selected.asString(text);

        std::int64_t startLine = 1;
        std::int64_t endLine = -1;

        if (startValue != nullptr && !startValue->isNull())
            startValue->asInteger(startLine);

        if (endValue != nullptr && !endValue->isNull())
            endValue->asInteger(endLine);

        std::string rangeMessage;
        std::string rangeSelected;

        if (!selectLineRange(text, startLine, endLine, rangeSelected, rangeMessage))
        {
            message = "reference " + ref + ": " + rangeMessage;
            return false;
        }

        selected = protocol::Value::text(std::move(rangeSelected));
    }

    // Textual content from an explicitly incomplete source is refused rather
    // than silently bound as though it were complete.
    if (sourceIncomplete && selected.isString())
    {
        message = "reference " + ref + " names step " + std::to_string(resolved + 1) +
                  " whose content is explicitly incomplete (truncated); composition "
                  "never consumes incomplete content as though it were complete — "
                  "read the complete range or narrow it before composing";
        return false;
    }
    bound = std::move(selected);

    return true;
}

// Bind every reference in one step's arguments, recursively. The bound value
// replaces the reference object at exactly the position where it appeared, so
// the receiving capability receives an ordinary argument value.
bool CompositionExecution::bindArguments(const protocol::Value& arguments, std::size_t stepIndex,
                                         protocol::Value& bound, std::string& message)
{
    if (isReference(arguments))
        return resolveReference(arguments, stepIndex, bound, message);

    if (arguments.isObject())
    {
        protocol::Value object = protocol::Value::object();

        for (const std::string& key : arguments.keys())
        {
            const protocol::Value* member = arguments.member(key);

            if (member == nullptr)
                continue;

            protocol::Value boundMember;

            if (!bindArguments(*member, stepIndex, boundMember, message))
                return false;

            object.setMember(key, std::move(boundMember));
        }

        bound = std::move(object);

        return true;
    }

    if (arguments.isArray())
    {
        std::vector<protocol::Value> elements;

        for (const protocol::Value& element : arguments.elements())
        {
            protocol::Value boundElement;

            if (!bindArguments(element, stepIndex, boundElement, message))
                return false;

            elements.push_back(std::move(boundElement));
        }

        bound = protocol::Value::array(std::move(elements));

        return true;
    }

    bound = arguments;

    return true;
}

// Select an inclusive one-based line range from textual content exactly. The
// selection is the exact source bytes from the first selected line's start
// through the last selected line's end, including each line's terminator where
// present, so whitespace, indentation, line endings and the final-newline state
// are preserved. A terminal newline is not an extra source line.
bool CompositionExecution::selectLineRange(const std::string& text, long long startLine,
                                           long long endLine, std::string& selected,
                                           std::string& message)
{
    std::vector<std::size_t> starts;
    std::vector<std::size_t> ends;

    std::size_t position = 0;

    while (position < text.size())
    {
        const std::size_t newline = text.find('\n', position);
        const std::size_t carriage = text.find('\r', position);

        if (newline == std::string::npos && carriage == std::string::npos)
        {
            starts.push_back(position);
            ends.push_back(text.size());
            break;
        }

        const std::size_t terminator = (newline == std::string::npos) ? carriage
                                      : (carriage == std::string::npos) ? newline
                                      : std::min(newline, carriage);

        starts.push_back(position);

        const std::size_t terminatorLength =
            (text[terminator] == '\r' && terminator + 1 < text.size() &&
             text[terminator + 1] == '\n') ? 2 : 1;

        ends.push_back(terminator + terminatorLength);

        position = terminator + terminatorLength;
    }

    const long long lineCount = static_cast<long long>(starts.size());

    if (startLine < 1 || endLine < startLine)
    {
        message = "the range must name a valid inclusive range starting at 1";
        return false;
    }

    if (startLine > lineCount)
    {
        message = "the range starts beyond the available content (" + std::to_string(lineCount) +
                  " lines)";
        return false;
    }

    if (endLine > lineCount)
    {
        message = "the range ends beyond the available content (" + std::to_string(lineCount) +
                  " lines)";
        return false;
    }

    const std::size_t first = static_cast<std::size_t>(startLine) - 1;
    const std::size_t last = static_cast<std::size_t>(endLine) - 1;

    selected = text.substr(starts[first], ends[last] - starts[first]);

    return true;
}

// The concise bounded metadata summary of one settled result. It carries
// identity and metadata members only; never a text, content or output payload.
std::string CompositionExecution::summarizeResult(const protocol::Value& result)
{
    static const char* const summaryMembers[] = {
        "path", "destination", "bytes", "exitStatus", "content_hash",
        "total_lines", "start_line", "end_line", "truncated", "complete", "state"
    };

    std::string summary;

    for (const char* name : summaryMembers)
    {
        const protocol::Value* member = result.member(name);

        if (member == nullptr || member->isNull())
            continue;

        if (!summary.empty())
            summary += "; ";

        summary += name;
        summary += "=";

        std::int64_t integer = 0;
        bool flag = false;
        std::string text;

        if (member->isInteger() && member->asInteger(integer))
            summary += std::to_string(integer);
        else if (member->isBoolean() && member->asBoolean(flag))
            summary += flag ? "true" : "false";
        else if (member->isString() && member->asString(text))
            summary += text;
    }

    return clipSummary(summary);
}

// ---------------------------------------------------------------------------
// Reconciliation over the committed evidence
// ---------------------------------------------------------------------------

void CompositionExecution::reconcile()
{
    if (store_ == nullptr)
    {
        store_ = settings_.sessionStoreResolver != nullptr
                 ? settings_.sessionStoreResolver(sessionId_)
                 : nullptr;

        if (store_ == nullptr)
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                                  "no published session store for this session; the "
                                                  "composition cannot commit or reconcile evidence",
                                                  false, false);
            return;
        }
    }

    if (!evidenceScan_.submitted())
    {
        evidenceScanOwner_ = "compose-evidence-scan-" + correlationId_ + "-" +
                            std::to_string(++evidenceScanSubmitCount_);

        evidenceScan_ = store_->fetchHistoryWindow(sessionId_, session::recordEvidence, 0,
                                                  scanOffset_, 64, evidenceScanOwner_);

        if (!evidenceScan_.submitted())
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                                  "the evidence scan could not be submitted: " +
                                                  evidenceScan_.failureMessage,
                                                  false, false);
            return;
        }
    }

    database::CompletedOperation record;

    if (!store_->scope()->takeCompletedFor(evidenceScanOwner_, record))
        return;

    const bool observed = record.status == database::OperationStatus::Succeeded &&
                          evidenceScan_.outcome != nullptr && evidenceScan_.outcome->succeeded;

    const auto outcome = evidenceScan_.outcome;

    evidenceScan_ = session::Submitted<session::HistoryWindowOutcome>{};

    if (!observed || outcome == nullptr)
    {
        compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                              "the committed-evidence scan failed; reconciliation "
                                              "cannot be established",
                                              false, false);
        return;
    }

    scannedRecords_ += outcome->records.size();

    // Index this composition's own evidence records by their stable identities.
    for (const session::SessionRecord& entry : outcome->records)
    {
        if (entry.id.find(correlationId_ + "-") != 0)
            continue;

        evidenceById_[entry.id] = entry;
    }

    if (!outcome->complete)
    {
        if (outcome->total > static_cast<std::int64_t>(settings_.maximumEvidenceScanRecords) ||
            scannedRecords_ >= settings_.maximumEvidenceScanRecords)
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                                  "the committed-evidence scan reached its bounded "
                                                  "limit of " +
                                                  std::to_string(settings_.maximumEvidenceScanRecords) +
                                                  " records before completing; reconciliation cannot "
                                                  "be established",
                                                  false, false);
            return;
        }

        // Continue with the next bounded window at the reported offset.
        scanOffset_ = outcome->nextOffset;

        return;
    }

    evidenceScanComplete_ = true;

    // Reconcile every step against its committed evidence.
    for (std::size_t index = 0; index < steps_.size(); ++index)
    {
        const std::string stepNumber = std::to_string(index + 1);
        Step& step = steps_[index];

        const auto resultFound = evidenceById_.find(correlationId_ + "-result-" + stepNumber);
        const auto invocationFound = evidenceById_.find(correlationId_ + "-invocation-" + stepNumber);

        if (resultFound != evidenceById_.end())
        {
            // A settled step is reused from its committed evidence and is never
            // automatically re-executed.
            std::string parseMessage;
            json::Document document;

            if (!json::Document::parse(resultFound->second.payload, document, parseMessage) ||
                !document.valid())
            {
                compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                                      "step " + stepNumber + " has committed result "
                                                      "evidence that cannot be read; the dependent "
                                                      "operation is refused",
                                                      false, false);
                return;
            }

            std::string status;
            bool succeeded = false;

            const json::Node* statusNode = document.root().member("status");
            const json::Node* succeededNode = document.root().member("succeeded");

            if (statusNode != nullptr)
                statusNode->asString(status, parseMessage);

            if (succeededNode != nullptr)
                succeededNode->asBoolean(succeeded, parseMessage);

            step.reused = true;
            step.executed = true;
            step.settled = true;
            step.correlationId = correlationId_ + "-step-" + stepNumber;
            ++stepsExecuted_;

            if (succeeded)
            {
                const json::Node* resultNode = document.root().member("result");

                std::string resultText;

                if (resultNode == nullptr || !resultNode->isString() ||
                    !resultNode->asString(resultText, parseMessage))
                {
                    compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                                          "step " + stepNumber + " has committed result "
                                                          "evidence without its retained content; the "
                                                          "dependent operation is refused",
                                                          false, false);
                    return;
                }

                json::Document resultDocument;

                if (!json::Document::parse(resultText, resultDocument, parseMessage) ||
                    !resultDocument.valid())
                {
                    compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                                          "step " + stepNumber + " has committed result "
                                                          "evidence whose retained content cannot be "
                                                          "read; the dependent operation is refused",
                                                          false, false);
                    return;
                }

                step.status = "succeeded";
                step.result = protocol::valueFromJson(resultDocument.root());

                const json::Node* resultTypeNode = document.root().member("resultType");

                if (resultTypeNode != nullptr)
                    resultTypeNode->asString(step.resultType, parseMessage);
            }
            else
            {
                step.status = "failed";

                std::string errorMessage;
                const json::Node* errorMessageNode = document.root().member("errorMessage");

                if (errorMessageNode != nullptr)
                    errorMessageNode->asString(errorMessage, parseMessage);

                step.error = compositionFailure(protocol::ProtocolFailure::Internal,
                                              errorMessage.empty()
                                                  ? "the step settled failed in its committed evidence"
                                                  : errorMessage,
                                              true, false);
            }

            continue;
        }

        if (invocationFound != evidenceById_.end())
        {
            // An interrupted step has an unknown outcome: its side effects may
            // have occurred, so it is never automatically re-executed.
            compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                                  "step " + stepNumber + " (" + step.operation +
                                                  ") was interrupted with an unrecorded outcome; it "
                                                  "is never re-executed automatically",
                                                  stepsExecuted_ > 0, false);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Step execution
// ---------------------------------------------------------------------------

void CompositionExecution::bindStep()
{
    // A dependent step does not execute until its predecessors have settled
    // successfully and their required data is available.
    for (std::size_t index = 0; index < stepIndex_; ++index)
    {
        const Step& predecessor = steps_[index];

        if (!predecessor.settled || predecessor.status != "succeeded")
        {
            refuseComposition(protocol::ProtocolFailure::Internal,
                              "step " + std::to_string(index + 1) + " (" + predecessor.operation +
                              ") did not settle successfully" +
                              (predecessor.error.isNone() ? std::string()
                                                   : ": " + predecessor.error.message) +
                              "; the dependent step is not executed",
                              stepsExecuted_ > 0);
            return;
        }
    }

    Step& step = steps_[stepIndex_];
    // Per-step observation state is reset for each step: a settlement, an
    // evidence commitment or an accounted step from a predecessor must never
    // leak into the next step.
    settlementCaptured_ = false;
    capturedOutcome_ = {};
    invocationEvidenceDone_ = false;
    resultEvidenceDone_ = false;

    step.correlationId = correlationId_ + "-step-" + std::to_string(stepIndex_ + 1);
    currentCorrelationId_ = step.correlationId;

    std::string message;

    if (!bindArguments(step.arguments, stepIndex_, boundArguments_, message))
    {
        compositionError_ = compositionFailure(protocol::ProtocolFailure::InvalidArgument,
                                              "step " + std::to_string(stepIndex_ + 1) + " (" +
                                              step.operation + "): " + message,
                                              stepsExecuted_ > 0, true);
        return;
    }

    // The receiving capability receives an ordinary, validated argument of its
    // declared type: the bound arguments are validated against the receiving
    // operation's own declaration before it is invoked.
    const protocol::OperationDeclaration* declared =
        settings_.registry->findOperation(step.operation, nullptr, nullptr);

    if (declared == nullptr)
    {
        compositionError_ = compositionFailure(protocol::ProtocolFailure::UnknownOperation,
                                              "step " + std::to_string(stepIndex_ + 1) + ": " +
                                              step.operation + " is not registered",
                                              stepsExecuted_ > 0, false);
        return;
    }

    protocol::ProtocolError validationError;

    if (!protocol::validateArguments(*declared, boundArguments_, validationError))
    {
        validationError.executed = stepsExecuted_ > 0;
        compositionError_ = validationError;
    }
}

void CompositionExecution::commitInvocationEvidence()
{
    const Step& step = steps_[stepIndex_];
    const std::string stepNumber = std::to_string(stepIndex_ + 1);
    const std::string recordId = correlationId_ + "-invocation-" + stepNumber;

    if (!evidenceSubmission_.submitted())
    {
        evidenceOwner_ = "compose-invocation-evidence-" + correlationId_ + "-" + stepNumber + "-" +
                         std::to_string(++evidenceSubmitCount_);

        protocol::Value payload = protocol::Value::object();

        payload.setMember("compositionId", protocol::Value::text(correlationId_));
        payload.setMember("step", protocol::Value::integer(static_cast<std::int64_t>(stepIndex_ + 1)));
        payload.setMember("stepId", protocol::Value::text(step.id));
        payload.setMember("operation", protocol::Value::text(step.operation));
        payload.setMember("receiver", protocol::Value::text(step.receiver));
        payload.setMember("sessionId", protocol::Value::text(sessionId_));
        payload.setMember("correlationId", protocol::Value::text(step.correlationId));
        payload.setMember("arguments", protocol::Value::text(step.arguments.serialize()));

        evidenceSubmission_ = store_->appendRecord(sessionId_, recordId, session::recordEvidence,
                                                  "engine", correlationId_, std::string(),
                                                  "compose step " + stepNumber + " (" + step.operation +
                                                  ") invoked",
                                                  payload.serialize(), evidenceOwner_);

        if (!evidenceSubmission_.submitted())
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                                  "the step invocation evidence could not be "
                                                  "submitted: " + evidenceSubmission_.failureMessage,
                                                  stepsExecuted_ > 0, false);
            return;
        }
    }

    database::CompletedOperation record;

    if (!store_->scope()->takeCompletedFor(evidenceOwner_, record))
        return;

    const bool succeeded = record.status == database::OperationStatus::Succeeded &&
                          evidenceSubmission_.outcome != nullptr &&
                          evidenceSubmission_.outcome->succeeded;

    const bool duplicate = evidenceSubmission_.outcome != nullptr &&
                          evidenceSubmission_.outcome->duplicate;

    evidenceSubmission_ = session::Submitted<session::AppendRecordOutcome>{};

    // A repeated commitment of the same stable identity is already-committed
    // evidence, not a failure; anything else is reported truthfully.
    if (duplicate || succeeded)
    {
        invocationEvidenceDone_ = true;
        return;
    }

    compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                          "the step invocation evidence could not be committed; the "
                                          "step is not executed",
                                          stepsExecuted_ > 0, false);
}

void CompositionExecution::invokeStep()
{
    Step& step = steps_[stepIndex_];

    protocol::InvocationRequest request;

    request.operation = step.operation;
    request.receiver = step.receiver;
    request.arguments = boundArguments_;
    request.correlationId = step.correlationId;
    request.sessionId = sessionId_;
    request.emitter = this;

    protocol::InvocationOutcome outcome;
    protocol::ProtocolError error;

    // The constituent resolves through the universal registry and executes
    // through its ordinary capability contract with its existing resource
    // validation.
    if (!settings_.registry->invoke(request, outcome, error))
    {
        step.status = "refused";
        step.error = error;
        compositionError_ = error;

        return;
    }

    if (outcome.deferred)
        return; // the settlement arrives from the constituent's own execution context

    std::lock_guard<std::mutex> lock(settlementMutex_);

    capturedOutcome_ = outcome;
    settlementCaptured_ = true;
}

void CompositionExecution::accountSettledStep(const protocol::InvocationOutcome& outcome)
{
    Step& step = steps_[stepIndex_];

    // Accounted exactly once per step, however its settlement arrived.
    if (step.settled)
        return;

    step.settled = true;
    step.executed = true;
    ++stepsExecuted_;

    if (outcome.succeeded)
    {
        step.status = "succeeded";
        step.result = outcome.result;
        step.resultType = outcome.resultType;
    }
    else
    {
        step.status = "failed";
        step.error = outcome.error;
    }
}

void CompositionExecution::commitResultEvidence()
{
    const Step& step = steps_[stepIndex_];
    const std::string stepNumber = std::to_string(stepIndex_ + 1);
    const std::string recordId = correlationId_ + "-result-" + stepNumber;

    if (!evidenceSubmission_.submitted())
    {
        evidenceOwner_ = "compose-result-evidence-" + correlationId_ + "-" + stepNumber + "-" +
                         std::to_string(++evidenceSubmitCount_);

        protocol::Value payload = protocol::Value::object();

        payload.setMember("compositionId", protocol::Value::text(correlationId_));
        payload.setMember("step", protocol::Value::integer(static_cast<std::int64_t>(stepIndex_ + 1)));
        payload.setMember("operation", protocol::Value::text(step.operation));
        payload.setMember("correlationId", protocol::Value::text(step.correlationId));
        payload.setMember("status", protocol::Value::text(step.status));
        payload.setMember("succeeded", protocol::Value::boolean(step.status == "succeeded"));

        if (step.status == "succeeded")
        {
            payload.setMember("resultType", protocol::Value::text(step.resultType));

            // The authoritative settled result is retained through the existing
            // WAS infrastructure: recovery re-binds it exactly, without ever
            // re-executing the constituent.
            payload.setMember("result", protocol::Value::text(step.result.serialize()));
        }
        else
        {
            payload.setMember("errorCode", protocol::Value::text(step.error.code()));
            payload.setMember("errorMessage", protocol::Value::text(step.error.message));
            payload.setMember("errorExecuted", protocol::Value::boolean(step.error.executed));
        }

        evidenceSubmission_ = store_->appendRecord(sessionId_, recordId, session::recordEvidence,
                                                  "engine", correlationId_, std::string(),
                                                  "compose step " + stepNumber + " (" + step.operation +
                                                  ") settled " + step.status,
                                                  payload.serialize(), evidenceOwner_);

        if (!evidenceSubmission_.submitted())
        {
            compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                                  "the step result evidence could not be submitted: " +
                                                  evidenceSubmission_.failureMessage,
                                                  stepsExecuted_ > 0, false);
            return;
        }
    }

    database::CompletedOperation record;

    if (!store_->scope()->takeCompletedFor(evidenceOwner_, record))
        return;

    const bool succeeded = record.status == database::OperationStatus::Succeeded &&
                          evidenceSubmission_.outcome != nullptr &&
                          evidenceSubmission_.outcome->succeeded;

    const bool duplicate = evidenceSubmission_.outcome != nullptr &&
                          evidenceSubmission_.outcome->duplicate;

    evidenceSubmission_ = session::Submitted<session::AppendRecordOutcome>{};

    if (duplicate || succeeded)
    {
        resultEvidenceDone_ = true;
        return;
    }

    // The constituent actually settled; its evidence could not be committed.
    // Truthful accounting: the execution happened, the retention did not.
    compositionError_ = compositionFailure(protocol::ProtocolFailure::Internal,
                                          "step " + stepNumber + " (" + step.operation + ") settled " +
                                          step.status + " but its result evidence could not be "
                                          "committed; recovery accounting is unavailable",
                                          stepsExecuted_ > 0, false);
}

// ---------------------------------------------------------------------------
// Settlement
// ---------------------------------------------------------------------------

void CompositionExecution::refuseComposition(protocol::ProtocolFailure kind,
                                             const std::string& message, bool executed)
{
    if (!compositionError_.isNone())
        return;

    compositionError_ = compositionFailure(kind, message, executed, false);
}

void CompositionExecution::settleComposition()
{
    if (settled_)
        return;

    settled_ = true;

    protocol::Value result = protocol::Value::object();

    result.setMember("compositionId", protocol::Value::text(correlationId_));
    result.setMember("sessionId", protocol::Value::text(sessionId_));

    // Concise per-step execution outcomes, identities and relevant metadata.
    // Intermediate payloads are never part of it, and nothing is truncated
    // silently: the summaries are bounded metadata, not transferred content.
    protocol::Value stepEntries = protocol::Value::array(std::vector<protocol::Value>{});

    for (std::size_t index = 0; index < steps_.size(); ++index)
    {
        const Step& step = steps_[index];

        protocol::Value entry = protocol::Value::object();

        entry.setMember("step", protocol::Value::integer(static_cast<std::int64_t>(index + 1)));
        entry.setMember("id", protocol::Value::text(step.id));
        entry.setMember("operation", protocol::Value::text(step.operation));
        entry.setMember("status",
                        protocol::Value::text(step.status.empty() ? "not-executed" : step.status));
        entry.setMember("correlationId", protocol::Value::text(step.correlationId));

        if (step.status == "succeeded")
            entry.setMember("summary", protocol::Value::text(summarizeResult(step.result)));
        else if (!step.error.isNone())
            entry.setMember("summary",
                            protocol::Value::text(clipSummary(step.error.code() + ": " +
                                                              step.error.message)));

        stepEntries.push(std::move(entry));
    }

    result.setMember("stepCount", protocol::Value::integer(static_cast<std::int64_t>(steps_.size())));
    result.setMember("stepsExecuted",
                     protocol::Value::integer(static_cast<std::int64_t>(stepsExecuted_)));
    result.setMember("steps", std::move(stepEntries));

    protocol::InvocationOutcome outcome;

    const bool cancelled = cancellationRequested_.load();

    if (compositionError_.isNone() && !cancelled && stepsExecuted_ == steps_.size())
    {
        outcome.succeeded = true;
        outcome.resultType = "compose_result";
        result.setMember("succeeded", protocol::Value::boolean(true));
        outcome.result = std::move(result);
    }
    else
    {
        outcome.succeeded = false;

        if (cancelled && compositionError_.isNone())
            outcome.error = compositionFailure(protocol::ProtocolFailure::Cancelled,
                                              "the composition was cancelled",
                                              stepsExecuted_ > 0, false);
        else
            outcome.error = compositionError_;

        // Truthful execution accounting: an already successful upstream
        // operation is never reported as unexecuted because a downstream
        // operation failed, and atomicity across independent operations is
        // never claimed.
        outcome.error.executed = stepsExecuted_ > 0;
        outcome.error.retryable = false;

        std::string accounting;

        for (std::size_t index = 0; index < steps_.size(); ++index)
        {
            const Step& step = steps_[index];

            accounting += "step " + std::to_string(index + 1) + " (" + step.operation + "): " +
                         (step.status.empty() ? "not-executed" : step.status);

            if (index + 1 < steps_.size())
                accounting += "; ";
        }

        outcome.error.message += ". Step accounting: " + accounting;
    }

    // The coherent result settles the correlated identity through the existing
    // settlement mechanism: the invoking worker publishes it through the
    // ordinary persistence path.
    if (emitter_ != nullptr && !correlationId_.empty())
        emitter_->settle(correlationId_, outcome);

    if (owner_ != nullptr)
        owner_->recordExecutionSettled();
}

// ---------------------------------------------------------------------------
// The universal composition capability
// ---------------------------------------------------------------------------

NativeCompositionCapability::NativeCompositionCapability(StateMachineList& machines,
                                                          CompositionSettings settings)
    : machines_(machines), settings_(std::move(settings))
{
}

NativeCompositionCapability::~NativeCompositionCapability() = default;

const protocol::CapabilityDeclaration& NativeCompositionCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;

        declaration.namespaceName = composeNamespace;
        declaration.description =
            "Universal capability composition: the output of one capability is used directly as "
            "the input of another without the model receiving, reproducing or retransmitting the "
            "intermediate content. Declare the steps in order; each step names a registered "
            "capability operation, and any argument may be a typed reference "
            "{\"ref\": step, \"member\": resultMember, \"start_line\": n, \"end_line\": n} "
            "selecting the complete result, a structured result member, or an inclusive one-based "
            "line range of textual content, bound to that argument. The engine performs the "
            "mechanical data transfer; the model determines the operation. No implicit "
            "substitution, no scripting, and no composed variants of individual tools.";
        declaration.origin = composeHostingOrigin;

        declaration.operations.push_back(operation(
            "execute",
            "Execute a composed capability invocation: every step runs through its ordinary "
            "capability contract in declared order, each retaining its own correlation identity, "
            "and each commits truthful invocation and result evidence. A dependent step executes "
            "only after its predecessor settled successfully and its required data is available. "
            "Copy a source range into a new file: {\"steps\":[{\"id\":\"src\",\"operation\":"
            "\"file.read\",\"arguments\":{\"path\":\"src/app.cpp\",\"start_line\":10,\"end_line"
            "\":30}},{\"operation\":\"file.write\",\"arguments\":{\"path\":\"out/fragment.cpp\","
            "\"content\":{\"ref\":\"src\",\"member\":\"content\"}}}]}. Insert a source range into "
            "an existing file: {\"steps\":[{\"id\":\"src\",\"operation\":\"file.read\","
            "\"arguments\":{\"path\":\"src/app.cpp\"}},{\"operation\":\"file.edit\","
            "\"arguments\":{\"path\":\"src/app.cpp\",\"expected_hash\":{\"ref\":\"src\","
            "\"member\":\"content_hash\"},\"edits\":[{\"operation\":\"insert_after\",\"line\":2,"
            "\"content\":{\"ref\":\"src\",\"member\":\"content\",\"start_line\":3,\"end_line"
            "\":5}}]}]}. Transfer a structured result member between unrelated capabilities: "
            "{\"steps\":[{\"id\":\"cmd\",\"operation\":\"bash.run\",\"arguments\":{\"command"
            "\":\"pwd\"}},{\"operation\":\"file.write\",\"arguments\":{\"path\":\"out/where.txt\","
            "\"content\":{\"ref\":\"cmd\",\"member\":\"output\"}}}]}. Invalid ranges, incompatible "
            "types and unresolved references are refused without executing the receiving "
            "capability; an upstream failure prevents downstream execution and the result reports "
            "truthful per-step accounting.",
            "compose_result",
            {
                parameter("steps", "array", "The composed steps in execution order. Each is an "
                          "object: operation (required canonical dotted address), arguments "
                          "(optional ordinary arguments; any member may be a typed reference), "
                          "receiver (optional discriminator) and id (optional unique reference "
                          "name; an omitted id takes its positional name).", true)
            }));

        return declaration;
    }();

    return declared;
}

protocol::InvocationOutcome NativeCompositionCapability::refusal(protocol::ProtocolError& error,
                                                                 protocol::ProtocolFailure kind,
                                                                 const std::string& message,
                                                                 bool executed, bool retryable)
{
    error = compositionFailure(kind, message, executed, retryable);

    protocol::InvocationOutcome outcome;

    outcome.succeeded = false;
    outcome.error = error;

    return outcome;
}

protocol::InvocationOutcome NativeCompositionCapability::invoke(const protocol::InvocationRequest& request,
                                                                protocol::ProtocolError& error)
{
    error = protocol::ProtocolError();

    ++invocationCount_;

    std::string message;

    if (!settings_.validate(message))
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal, message, false, false);
    }

    if (request.operation != composeExecuteOperation)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::UnknownOperation,
                       "the composition capability does not provide " + request.operation,
                       false, false);
    }

    // The explicit concurrency boundary: an execution beyond it is refused
    // explicitly rather than accommodated.
    if (inFlight_ >= settings_.maximumConcurrentExecutions)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                       "the concurrent composition execution bound of " +
                       std::to_string(settings_.maximumConcurrentExecutions) + " is exhausted",
                       false, true);
    }

    if (request.emitter == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                       "this invocation provides no emitter to settle its outcome", false, false);
    }

    if (request.correlationId.empty())
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::InvalidMessage,
                       "this invocation carries no correlation identity to settle", false, false);
    }

    // The session store is resolved at admission: composition without a
    // published store cannot commit or reconcile evidence, so its absence is
    // reported per invocation rather than accommodated.
    const std::shared_ptr<session::SessionStore> store =
        settings_.sessionStoreResolver != nullptr
            ? settings_.sessionStoreResolver(request.sessionId)
            : nullptr;

    if (store == nullptr)
    {
        ++refusedExecutionCount_;

        return refusal(error, protocol::ProtocolFailure::Internal,
                       "no published session store for this session; the composition cannot commit "
                       "or reconcile evidence",
                       false, false);
    }

    // The identity is claimed before any execution is admitted, with a
    // cancellation request that reaches the composition's own execution.
    auto executionReference = std::make_shared<std::weak_ptr<CompositionExecution>>();

    if (!request.emitter->defer(request.correlationId, [executionReference] {
            const std::shared_ptr<CompositionExecution> execution = executionReference->lock();

            if (execution != nullptr)
                execution->requestCancellation();
        }))
    {
        ++deferredRefusalCount_;

        return refusal(error, protocol::ProtocolFailure::CapacityExhausted,
                       "the deferred settlement capacity is exhausted", false, true);
    }

    // One independent execution per invocation. It owns its own progression,
    // timing, result and cleanup, and it settles this identity when it finishes.
    const std::shared_ptr<CompositionExecution> execution = machines_.create<CompositionExecution>(
        settings_, this, request.sessionId, request.arguments, request.correlationId,
        request.emitter);
    // The cancellation request supplied at defer reaches this execution.
    *executionReference = execution;

    lastExecution_ = execution;

    ++spawnedExecutionCount_;
    ++inFlight_;

    protocol::InvocationOutcome outcome;

    outcome.deferred = true;
    outcome.executionOrigin = composeHostingOrigin;

    return outcome;
}

std::size_t NativeCompositionCapability::invocationCount() const
{
    return invocationCount_;
}

std::size_t NativeCompositionCapability::spawnedExecutionCount() const
{
    return spawnedExecutionCount_;
}

std::size_t NativeCompositionCapability::settledExecutionCount() const
{
    return settledExecutionCount_;
}

std::size_t NativeCompositionCapability::refusedExecutionCount() const
{
    return refusedExecutionCount_;
}

std::size_t NativeCompositionCapability::deferredRefusalCount() const
{
    return deferredRefusalCount_;
}

std::size_t NativeCompositionCapability::maximumConcurrentExecutions() const
{
    return settings_.maximumConcurrentExecutions;
}

std::shared_ptr<CompositionExecution> NativeCompositionCapability::lastExecution() const
{
    return lastExecution_.lock();
}

void NativeCompositionCapability::recordExecutionSettled()
{
    if (inFlight_ > 0)
        --inFlight_;

    ++settledExecutionCount_;
}

}