//
// The native agentic loop (Mission 11.1).
//
// A simple information dispatcher running in its own independent execution
// thread. It observes the session database and NOW for newly available
// actionable information, requests tool worker creation, submits work to
// existing persistent workers and arranges delivery of eligible information
// to the outgoing inference queue. It executes no tools, communicates with no
// providers and assembles no inference streams.
//
// See engine/include/alice/engine/agent_loop.h for the governing contract.
//

#include "alice/engine/agent_loop.h"
#include "alice/engine/provider_configuration.h"

#include <chrono>
#include <algorithm>
#include <iterator>

#include "alice/engine/json.h"
#include "alice/engine/engine_instance.h"

namespace alice::engine::agent
{

bool AgentLoopSettings::validate(std::string& message) const
{
    if (pollingInterval.count() <= 0)
    {
        message = "the agent polling interval must be positive";
        return false;
    }

    return true;
}

namespace
{

protocol::Value jsonNodeToValue(const json::Node& node)
{
    if (node.isNull())
        return protocol::Value::null();

    if (node.isBoolean())
    {
        bool value = false;
        std::string message;
        node.asBoolean(value, message);
        return protocol::Value::boolean(value);
    }

    if (node.isNumber())
    {
        std::int64_t integer = 0;
        std::string message;
        if (node.asInteger(integer, message))
            return protocol::Value::integer(integer);

        double number = 0;
        if (node.asNumber(number, message))
            return protocol::Value::number(number);

        return protocol::Value::null();
    }

    if (node.isString())
    {
        std::string value;
        std::string message;
        node.asString(value, message);
        return protocol::Value::text(value);
    }

    if (node.isArray())
    {
        std::vector<protocol::Value> values;
        for (const json::Node& child : node.children())
            values.push_back(jsonNodeToValue(child));
        return protocol::Value::array(std::move(values));
    }

    if (node.isObject())
    {
        protocol::Value value = protocol::Value::object();
        for (const std::string& key : node.keys())
        {
            const json::Node* child = node.member(key);
            if (child != nullptr)
                value.setMember(key, jsonNodeToValue(*child));
        }
        return value;
    }

    return protocol::Value::null();
}

void readNodeString(const json::Node& node, std::string& output)
{
    std::string message;
    node.asString(output, message);
}

void readNodeBoolean(const json::Node& node, bool& output)
{
    std::string message;
    node.asBoolean(output, message);
}

}

// Process-wide discriminator for loop instance identity tags.
std::atomic<std::uint64_t> AgentLoop::instanceCounter{ 0 };

namespace
{

std::string heldRecoveryReason(std::size_t count)
{
    return std::to_string(count) + " outstanding tool invocation" +
           (count == 1 ? std::string() : std::string("s")) +
           " recovered from the committed records; held until the restored session runs";
}

}

AgentLoop::AgentLoop(ThreadedRegistry& workers,
                     AgentLoopSettings settings,
                     std::string sessionId,
                     std::shared_ptr<session::SessionStore> store,
                     protocol::CapabilityRegistry* registry,
                     queue::OutgoingInferenceQueue* outgoing,
                     session::NowTracker* nowTracker,
                      context::ContextManager* contextManager,
                      projects::WorkspaceResolver* workspaceResolver)
    : workers_(workers),
      settings_(std::move(settings)),
      sessionId_(std::move(sessionId)),
      store_(std::move(store)),
      registry_(registry),
      outgoing_(outgoing),
      nowTracker_(nowTracker),
      contextManager_(contextManager),
      workspaceResolver_(workspaceResolver)
{
    state = loop::WAIT;
    lastObserveAt_ = std::chrono::steady_clock::now();

    // Keep only the existing polling and observation normalization.
    if (settings_.pollingInterval.count() <= 0)
        settings_.pollingInterval = std::chrono::milliseconds(100);
    if (settings_.observationTimeout.count() <= 0)
        settings_.observationTimeout = std::chrono::milliseconds(60000);

    // This instance's own identity tag: when it was created, plus a
    // process-wide discriminator. Every operator record identity carries it,
    // so a recreated loop never emits an identity the authoritative history
    // already carries.
    const std::uint64_t millis = static_cast<std::uint64_t>
        (std::chrono::duration_cast<std::chrono::milliseconds>
         (std::chrono::system_clock::now().time_since_epoch()).count());

    instanceTag_ = "loop-" + std::to_string(millis) + "-"
                 + std::to_string(instanceCounter.fetch_add(1) + 1);
    establishedAtMillis_ = static_cast<std::int64_t>(millis);

    if (store_ == nullptr)
    {
        deliveryDispositionsLoaded_ = true;
    }
    else
    {
        dispositionLoadOwner_ = "agent-delivery-dispositions-" + sessionId_ + "-"
                               + std::to_string(instanceCounter.load());
        dispositionLoad_ = store_->getSessionMetadata(
            sessionId_, "agent_tool_result_delivery_dispositions", dispositionLoadOwner_);

        if (!dispositionLoad_.submitted())
        {
            deliveryDispositionsLoaded_ = true;
            deliveryDispositionsPersisted_ = false;
            deliveryDispositionPersistenceError_ =
                "the durable delivery dispositions could not be observed: "
                + dispositionLoad_.failureMessage;
            blockingReason_ = deliveryDispositionPersistenceError_;
        }
    }

    // Engine-owned restoration: the durable lifecycle state, the provider
    // selection and any restart continuation authorization are read back
    // before this loop arranges any delivery.
    if (store_ == nullptr)
    {
        restorationSettled_.store(true);
        restoration_.phase = "settled";
        restoration_.appliedState = lifecycleRunning;
        restoration_.reason = "no session store: nothing is restored";
        lifecycleLoad_.done = selectionLoad_.done = authorizationLoad_.done = true;
    }
    else
    {
        submitMetadataLoad(lifecycleLoad_, lifecycleMetadataKey);
        submitMetadataLoad(selectionLoad_, providerSelectionMetadataKey);
        submitMetadataLoad(authorizationLoad_, restartAuthorizationMetadataKey);
    }
}

AgentLoop::~AgentLoop() = default;

std::string AgentLoop::implementationName() const
{
    return "native-agent-loop";
}

std::string AgentLoop::describeState(StateValue value) const
{
    switch (value)
    {
        case system::INITIALIZING:
            return "initializing";

        case loop::WAIT:
            return "wait: examining the session database and NOW for actionable information";

        case loop::DISPATCH:
            return "dispatch: requesting tool worker creation or submitting persistent work";

        case loop::ARRANGE_DELIVERY:
            return "arrange-delivery: arranging eligible information into the outgoing inference queue";

        case loop::SHUTDOWN:
            return "shutdown: settling outstanding obligations";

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

void AgentLoop::pause()
{
    paused_.store(true);
    operatorLifecycleOverride_.store(true);
    lifecycleDirty_.store(true);
}

void AgentLoop::resume()
{
    paused_.store(false);
    operatorLifecycleOverride_.store(true);
    lifecycleDirty_.store(true);
    operatorResumeCount_.fetch_add(1);
    // An explicit operator Resume is a lifecycle action only. It commits no chat
    // message and fabricates no operator direction; it is observed as a count so a
    // supervisory consumer can supersede a standing disposition durably without
    // inventing conversation content. Pause, stop and cancel are untouched here
    // and remain the operator's own lifecycle controls.
}

void AgentLoop::stop()
{
    stopped_.store(true);
}

bool AgentLoop::initialScanComplete() const
{
    return initialScanDone_.load();
}

bool AgentLoop::restorationComplete() const
{
    return restorationSettled_.load();
}

void AgentLoop::setToolRepetitionGuard(workers::ToolRepetitionGuard* guard)
{
    repetitionGuard_ = guard;
}


// The session's reasoning token budget setting (Mission 13.3). The value is
// validated against the established ladder; a value off the ladder is refused
// with its reason, never coerced and never substituted with a different budget.
// The setting is applied immediately: every request arranged from now on
// carries it, and no engine restart is required.
bool AgentLoop::setReasoningBudgetTokens(std::int64_t tokens, std::string& refusalMessage)
{
    refusalMessage.clear();

    const std::optional<std::int64_t> rung = provider::normalizeReasoningBudgetTokens(tokens);

    if (!rung.has_value())
    {
        refusalMessage = "the requested reasoning budget " + std::to_string(tokens) +
            " is not one of the established ladder rungs (2048, 4096, 6144, 8192, 65536)";
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    reasoningBudgetTokens_ = *rung;

    return true;
}

std::optional<std::int64_t> AgentLoop::reasoningBudgetTokens() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return reasoningBudgetTokens_;
}

void AgentLoop::requestCancellation()
{
    // Cancellation is directed to the appropriate executing subsystem: the
    // workers this loop requested. It requests cancellation; it does not
    // assert it, and those subsystems report what actually happened.
    std::vector<std::shared_ptr<workers::ToolWorker>> live;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const std::weak_ptr<workers::ToolWorker>& weak : spawnedWorkers_)
            if (std::shared_ptr<workers::ToolWorker> worker = weak.lock())
                live.push_back(std::move(worker));
    }

    for (const std::shared_ptr<workers::ToolWorker>& worker : live)
        worker->requestCancellation();
}

void AgentLoop::applyConfiguredDefault()
{
   if (settings_.defaultProviderSelection.empty())
       return;

   std::lock_guard<std::mutex> lock(mutex_);
   if (!selectedProvider_.empty())
       return;

   selectedProvider_ = settings_.defaultProviderSelection;
   if (!settings_.defaultModelSelection.empty())
       selectedModel_ = settings_.defaultModelSelection;
   selectionSource_ = "configured-default";
   selectionDirty_ = true;
}

bool AgentLoop::submitUserMessage(const std::string& content,
                                  const std::string& provider,
                                  const std::string& model,
                                  std::string& failureMessage)
{
    failureMessage.clear();

    if (content.empty())
    {
        failureMessage = "a non-empty user message is required";
        return false;
    }

    std::string recordId;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (provider.empty() && selectedProvider_.empty())
        {
            failureMessage = "no provider is selected for this session; select a provider explicitly";
            return false;
        }

        // An operator selection is the session's selection from now on; it is
        // persisted so restoration never needs the operator to reselect it.
        if ((!provider.empty() && provider != selectedProvider_) ||
            (!model.empty() && model != selectedModel_))
        {
            if (!provider.empty())
                selectedProvider_ = provider;
            if (!model.empty())
                selectedModel_ = model;

            selectionSource_ = "operator";
            selectionDirty_ = true;
        }

        // The identity carries this instance's own tag, so a recreated loop
        // never re-emits an operator record identity the authoritative history
        // already carries. Commit-once therefore never suppresses an accepted
        // instruction as a duplicate of one an earlier instance committed.
        recordId = "operator-" + sessionId_ + "-" + instanceTag_ + "-"
                 + std::to_string(++operatorSeq_);
    }

    if (store_ == nullptr)
    {
        failureMessage = "the session store is unavailable; the direction cannot be committed";
        requestInterruption(failureMessage);
        return false;
    }

    // The direction becomes a durable user message. The loop observes it in
    // the authoritative records and arranges its delivery through the one
    // outgoing inference queue. Its originating timestamp is the acceptance
    // time, captured when the information is created.
    const auto submitted = store_->appendRecord(sessionId_, recordId, session::recordUserMessage,
                                                "user", "", "", content, "{}",
                                                "agent-operator-" + recordId);

    if (!submitted.submitted())
    {
        failureMessage = "the operator direction could not be committed: " +
                         submitted.failureMessage;
        requestInterruption(failureMessage);
        return false;
    }

    // Database submission is asynchronous. Keep the record identity as
    // outstanding; delivery becomes actionable only when the authoritative
    // history observation includes this committed record.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        outstandingUserRecordIds_.insert(recordId);
    }

    return true;
}

bool AgentLoop::submitUserMessage(const std::string& content,
                                  const std::string& provider,
                                  const std::string& model)
{
    std::string failureMessage;
    return submitUserMessage(content, provider, model, failureMessage);
}

bool AgentLoop::sendPendingResult(const std::string& invocationId)
{
    std::lock_guard<std::mutex> lock(mutex_);

    const bool known = knownResultInvocations_.count(invocationId) != 0 ||
                       pendingDispositions_.count(invocationId) != 0;

    if (!known)
        return false;

    pendingDispositions_[invocationId] = PendingDisposition::Send;

    const auto callId = invocationCallIds_.find(invocationId);
    if (callId != invocationCallIds_.end() && !callId->second.empty())
        excludedCallIds_.erase(callId->second);

    if (knownResultInvocations_.count(invocationId) != 0 &&
        deliveredResults_.count(invocationId) == 0)
        deliveryNeeded_ = true;

    deliveryDispositionSetByOperator_ = true;
    persistDeliveryDispositions();

    return true;
}

bool AgentLoop::withholdPendingResult(const std::string& invocationId)
{
    std::lock_guard<std::mutex> lock(mutex_);

    // A disposition applies only to an invocation this engine actually knows.
    // An already-delivered result cannot be retroactively withheld, and an
    // identity the engine does not know is refused rather than silently
    // accommodated: an impossible delivery obligation is never created.
    const bool known = knownResultInvocations_.count(invocationId) != 0 ||
                       pendingDispositions_.count(invocationId) != 0;

    if (!known || deliveredResults_.count(invocationId) != 0)
        return false;

    pendingDispositions_[invocationId] = PendingDisposition::Withhold;

    const auto callId = invocationCallIds_.find(invocationId);
    if (callId != invocationCallIds_.end() && !callId->second.empty())
        excludedCallIds_.insert(callId->second);

    deliveryDispositionSetByOperator_ = true;
    persistDeliveryDispositions();

    return true;
}

bool AgentLoop::deletePendingResult(const std::string& invocationId)
{
    std::lock_guard<std::mutex> lock(mutex_);

    // A disposition applies only to an invocation this engine actually knows;
    // an unknown identity is refused rather than silently accommodated, so no
    // impossible delivery obligation is created.
    const bool known = knownResultInvocations_.count(invocationId) != 0 ||
                       pendingDispositions_.count(invocationId) != 0;

    if (!known)
        return false;

    // The delivery obligation is removed; the truthful historical record
    // remains committed and is never erased.
    pendingDispositions_[invocationId] = PendingDisposition::Delete;
    deliveredResults_.insert(invocationId);

    const auto callId = invocationCallIds_.find(invocationId);
    if (callId != invocationCallIds_.end() && !callId->second.empty())
        excludedCallIds_.insert(callId->second);

    bool remainingEligibleResult = false;
    for (const std::string& resultId : knownResultInvocations_)
    {
        if (deliveredResults_.count(resultId) != 0)
            continue;

        const auto disposition = pendingDispositions_.find(resultId);
        if (disposition == pendingDispositions_.end() ||
            disposition->second == PendingDisposition::Send)
        {
            remainingEligibleResult = true;
            break;
        }
    }

    if (!remainingEligibleResult)
        deliveryNeeded_ = false;

    deliveryDispositionSetByOperator_ = true;
    persistDeliveryDispositions();

    return true;
}

void AgentLoop::deleteAllPendingResults()
{
    std::lock_guard<std::mutex> lock(mutex_);

    for (const std::string& invocationId : knownResultInvocations_)
    {
        if (deliveredResults_.count(invocationId) != 0)
            continue;

        pendingDispositions_[invocationId] = PendingDisposition::Delete;
        deliveredResults_.insert(invocationId);

        const auto callId = invocationCallIds_.find(invocationId);
        if (callId != invocationCallIds_.end() && !callId->second.empty())
            excludedCallIds_.insert(callId->second);
    }

    deliveryNeeded_ = false;
    deliveryDispositionSetByOperator_ = true;
    persistDeliveryDispositions();
}

void AgentLoop::observeDeliveryDispositionMetadata()
{
    if (store_ == nullptr)
        return;

    std::lock_guard<std::mutex> lock(mutex_);

    if (dispositionLoad_.submitted())
    {
        database::CompletedOperation completion;

        if (store_->scope()->takeCompletedFor(dispositionLoadOwner_, completion))
        {
            if (completion.status != database::OperationStatus::Succeeded ||
                dispositionLoad_.outcome == nullptr || !dispositionLoad_.outcome->succeeded)
            {
                deliveryDispositionsLoaded_ = true;
                deliveryDispositionsPersisted_ = false;
                deliveryDispositionPersistenceError_ =
                    "the durable delivery dispositions could not be observed: "
                    + (dispositionLoad_.outcome != nullptr &&
                       !dispositionLoad_.outcome->message.empty()
                           ? dispositionLoad_.outcome->message
                           : completion.message);
                blockingReason_ = deliveryDispositionPersistenceError_;
            }
            else
            {
                std::unordered_map<std::string, PendingDisposition> restored;
                json::Document document;
                std::string parseMessage;

                if (dispositionLoad_.outcome->found &&
                    !json::Document::parse(dispositionLoad_.outcome->value,
                                           document, parseMessage))
                {
                    deliveryDispositionsPersisted_ = false;
                    deliveryDispositionPersistenceError_ =
                        "the durable delivery dispositions are malformed: " + parseMessage;
                    blockingReason_ = deliveryDispositionPersistenceError_;
                }
                else if (dispositionLoad_.outcome->found)
                {
                    for (const std::string& key : document.root().keys())
                    {
                        std::string value;
                        const json::Node* member = document.root().member(key);

                        if (member == nullptr || !member->asString(value, parseMessage))
                            continue;

                        if (value == "send")
                            restored[key] = PendingDisposition::Send;
                        else if (value == "withhold")
                            restored[key] = PendingDisposition::Withhold;
                        else if (value == "delete")
                            restored[key] = PendingDisposition::Delete;
                    }
                }

                for (const auto& entry : pendingDispositions_)
                    restored[entry.first] = entry.second;

                pendingDispositions_ = std::move(restored);
                deliveryDispositionsLoaded_ = true;
            }

            dispositionLoad_ = session::Submitted<session::SessionMetadataOutcome>{};

            for (const auto& entry : pendingDispositions_)
            {
                const auto call = invocationCallIds_.find(entry.first);
                if (call == invocationCallIds_.end() || call->second.empty())
                    continue;

                if (entry.second == PendingDisposition::Withhold ||
                    entry.second == PendingDisposition::Delete)
                    excludedCallIds_.insert(call->second);
                else
                    excludedCallIds_.erase(call->second);

                if (entry.second == PendingDisposition::Delete &&
                    knownResultInvocations_.count(entry.first) != 0)
                    deliveredResults_.insert(entry.first);
            }

            if (deliveryDispositionSetByOperator_)
            {
                dispositionPersistenceDirty_ = true;
                if (!dispositionPersistence_.submitted())
                    persistDeliveryDispositions();
            }
        }
    }

    if (!dispositionPersistence_.submitted())
        return;

    database::CompletedOperation completion;

    if (!store_->scope()->takeCompletedFor(dispositionPersistenceOwner_, completion))
        return;

    const bool persisted =
        completion.status == database::OperationStatus::Succeeded &&
        dispositionPersistence_.outcome != nullptr &&
        dispositionPersistence_.outcome->succeeded;

    dispositionPersistence_ = session::Submitted<session::SessionMetadataOutcome>{};
    deliveryDispositionsPersisted_ = persisted;

    if (!persisted)
    {
        deliveryDispositionPersistenceError_ =
            "the operator delivery disposition could not be persisted: "
            + (dispositionPersistence_.outcome != nullptr &&
               !dispositionPersistence_.outcome->message.empty()
                   ? dispositionPersistence_.outcome->message
                   : completion.message);
        blockingReason_ = deliveryDispositionPersistenceError_;
    }
    else
    {
        deliveryDispositionPersistenceError_.clear();
    }

    if (dispositionPersistenceDirty_)
    {
        dispositionPersistenceDirty_ = false;
        persistDeliveryDispositions();
    }
}

void AgentLoop::persistDeliveryDispositions()
{
    // The caller holds mutex_: the durable snapshot and the in-memory operator
    // decision are changed atomically with respect to status readers.
    if (store_ == nullptr || !deliveryDispositionsLoaded_)
        return;

    if (dispositionPersistence_.submitted())
    {
        dispositionPersistenceDirty_ = true;
        return;
    }

    protocol::Value value = protocol::Value::object();

    for (const auto& entry : pendingDispositions_)
    {
        const char* name = nullptr;
        switch (entry.second)
        {
            case PendingDisposition::Send:
                name = "send";
                break;
            case PendingDisposition::Withhold:
                name = "withhold";
                break;
            case PendingDisposition::Delete:
                name = "delete";
                break;
            case PendingDisposition::Undecided:
                break;
        }

        if (name != nullptr)
            value.setMember(entry.first, protocol::Value::text(name));
    }

    dispositionPersistenceOwner_ = "agent-delivery-persist-" + sessionId_ + "-"
                                 + std::to_string(++dispositionPersistenceSubmitCount_);
    dispositionPersistence_ = store_->setSessionMetadata(
        sessionId_, "agent_tool_result_delivery_dispositions",
        value.serialize(), dispositionPersistenceOwner_);

    if (!dispositionPersistence_.submitted())
    {
        deliveryDispositionsPersisted_ = false;
        deliveryDispositionPersistenceError_ =
            "the operator delivery disposition could not be persisted: "
            + dispositionPersistence_.failureMessage;
        blockingReason_ = deliveryDispositionPersistenceError_;
    }
}

AgentStatus AgentLoop::status() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    AgentStatus status;
    status.sessionId = sessionId_;
    status.state = static_cast<StateValue>(state);
    status.paused = paused_.load();
    status.stopped = stopped_.load();
    status.operatorResumeCount = operatorResumeCount_.load();
    status.interventionReason = interventionReason_;
    status.blockingReason = blockingReason_;
    status.restoration = restoration_;
    status.restoration.lifecyclePersisted = lifecycleWrite_.lastSucceeded;
    if (!lifecycleWrite_.lastSucceeded && !lifecycleWrite_.error.empty())
        status.restoration.error = "the lifecycle state could not be persisted: " +
                                   lifecycleWrite_.error;
    status.providerSelection.provider = selectedProvider_;
    status.providerSelection.model = selectedModel_;
    status.providerSelection.source = selectionSource_;
    status.providerSelection.loaded = selectionLoad_.done;
    status.providerSelection.persisted = selectionWrite_.lastSucceeded;
    status.providerSelection.error = !selectionWrite_.lastSucceeded
        ? "the provider selection could not be persisted: " + selectionWrite_.error
        : selectionLoad_.error;
    status.contextLifecycle = contextLifecycle_;
    status.blockingContextFailure = blockingContextFailure_;
    status.observedSeq = blockingObservedSeq_;
    status.coveredSeq = blockingCoveredSeq_;
    status.activeContextRevision = blockingContextRevision_;
    status.blockedDeliveryIds = blockedDeliveryIds_;
    status.deliveryDispositionsLoaded = deliveryDispositionsLoaded_;
    status.deliveryDispositionsPersisted = deliveryDispositionsPersisted_;
    status.deliveryDispositionPersistenceError =
        deliveryDispositionPersistenceError_;
    status.deliveredRequestCount = deliveredRequestIds_.size();
    status.lastDeliveredContextRevision = lastDeliveredContextRevision_;
    if (!arrangedRequestIds_.empty())
        status.outstandingRequestId = *arrangedRequestIds_.begin();
    // The identities the outstanding request includes while its outcome has
    // not yet settled: inclusion and acceptance, not delivery.
    status.includedDeliveryIds.assign(includedDeliveryIds_.begin(),
                                    includedDeliveryIds_.end());
    status.reasoningBudgetTokens = reasoningBudgetTokens_;

    // The wall-clock time outstanding ages are measured against: a durable
    // comparison against a committed record's own originating time. The
    // execution's own elapsed measurement uses the monotonic clock it owns.
    const std::int64_t nowMillis = execution::wallClockMillis();

    for (const std::string& invocationId : dispatchedInvocationIds_)
    {
        if (knownResultInvocations_.count(invocationId) != 0)
            continue;

        PendingInvocation pending;
        pending.id = invocationId;

        const auto operation = invocationOperations_.find(invocationId);

        if (operation != invocationOperations_.end())
            pending.operation = operation->second;

        const auto origin = invocationOutstandingAtMillis_.find(invocationId);

        // The origin, the age and the policy's deadline for this operation are
        // reported only when the origin was actually captured. Absence stays
        // absence: nothing is estimated in its place.
        if (origin != invocationOutstandingAtMillis_.end() && origin->second > 0)
        {
            pending.outstandingAtMillis = origin->second;
            pending.ageMillis = nowMillis - origin->second;
            pending.deadlineMillis =
                settings_.deadlinePolicy.deadlineFor(pending.operation).count();
        }

        status.pendingInvocations.push_back(std::move(pending));
        status.pendingInvocationIds.push_back(invocationId);
    }

    for (const std::string& invocationId : knownResultInvocations_)
        if (deliveredResults_.count(invocationId) == 0)
            status.pendingResultIds.push_back(invocationId);

    for (const auto& entry : pendingDispositions_)
        if (entry.second == PendingDisposition::Withhold &&
            knownResultInvocations_.count(entry.first) != 0)
            ++status.pendingResultCount;

    return status;
}

bool AgentLoop::cancelInvocation(const std::string& invocationId, std::string& report)
{
    report.clear();

    {
        std::lock_guard<std::mutex> lock(mutex_);

        // The identity must be one this engine actually dispatched, and its
        // result must not already be committed. An unknown identity is refused
        // rather than silently accommodated, so nothing impossible is reported as
        // terminated.
        if (dispatchedInvocationIds_.count(invocationId) == 0 ||
            knownResultInvocations_.count(invocationId) != 0)
        {
            report = "this engine holds no outstanding tool invocation with that identity";
            return false;
        }
    }


    // The invocation's work may belong to a one-shot tool worker instead. The
    // same request is directed there, and that subsystem reports what actually
    // happened.
    std::vector<std::shared_ptr<workers::ToolWorker>> live;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        for (const std::weak_ptr<workers::ToolWorker>& weak : spawnedWorkers_)
            if (std::shared_ptr<workers::ToolWorker> worker = weak.lock())
                live.push_back(std::move(worker));
    }

    for (const std::shared_ptr<workers::ToolWorker>& worker : live)
        if (worker->invocationRecordId() == invocationId)
        {
            worker->requestCancellation();
            report = "cancellation requested for the execution of " + invocationId;
            return true;
        }

    if (report.empty())
        report = "no running execution answers that invocation";

    return false;
}

bool AgentLoop::settleOrphanedInvocation(const std::string& invocationId,
                                         const std::string& disposition,
                                         const std::string& content,
                                         std::string& report)
{
    report.clear();

    {
        std::lock_guard<std::mutex> lock(mutex_);

        // The identity must be one this engine dispatched and its result must
        // not already be committed. An identity that is not unsettled is refused
        // rather than settled a second time, so no invented result is committed
        // against an invocation that already settled.
        if (dispatchedInvocationIds_.count(invocationId) == 0 ||
            knownResultInvocations_.count(invocationId) != 0)
        {
            report = "this engine holds no unsettled tool invocation with that identity";
            return false;
        }
    }

    if (store_ == nullptr)
    {
        report = "the session store is unavailable; the settlement cannot be committed";
        return false;
    }

    // The terminal settlement is committed through the ordinary persistence
    // boundary as the tool result this invocation answers. What it states is only
    // what is actually known, and the disposition distinguishes a confirmed
    // cancellation whose result never committed from an execution whose outcome
    // is unknown. Nothing about an execution the engine never saw is asserted.
    protocol::Value metadata = protocol::Value::object();
    metadata.setMember("executionOrigin", protocol::Value::text("native-engine"));
    metadata.setMember("terminalSettlement", protocol::Value::text(disposition));

    const auto submitted = store_->recordToolResult(sessionId_, invocationId, "failed",
                                                   content, metadata.serialize(),
                                                   "orphan-settlement-" + invocationId);

    if (!submitted.submitted())
    {
        report = "the terminal settlement could not be committed: "
                 + submitted.failureMessage;
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);

        // The invocation's outstanding information is retired. The loop observes
        // the committed result and arranges its delivery through the ordinary
        // path; no delivery gate is bypassed here.
        invocationOperations_.erase(invocationId);
        invocationOutstandingAtMillis_.erase(invocationId);
    }

    report = "a truthful terminal settlement was committed for " + invocationId;

    return true;
}

AgentLoop::HistoryObservation AgentLoop::observeHistory()
{
    std::string failureMessage;
    observeDeliveryDispositionMetadata();

    if (store_ == nullptr)
    {
        failureMessage = "the session store is unavailable";
        requestInterruption("the authoritative history could not be observed: " + failureMessage);
        return HistoryObservation::Failed;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastObserveAt_);

    // An outstanding observation is checked for its completion on every
    // opportunity first: the completion is consumed by this instance alone,
    // and the polling interval only governs when a fresh observation is
    // submitted after the previous one settled.
    if (history_.submitted())
    {
        database::CompletedOperation record;

        // Outstanding is established before the completion is taken: an
        // operation that is neither outstanding nor retained afterwards
        // had its completion dropped at the retained-record bound.
        const bool outstanding = store_->scope()->isOutstanding(history_.handle);

        if (store_->scope()->takeCompletedFor(historyOwner_, record))
        {
            if (record.status != database::OperationStatus::Succeeded ||
                history_.outcome == nullptr || !history_.outcome->succeeded)
            {
                failureMessage = history_.outcome != nullptr && !history_.outcome->message.empty()
                    ? history_.outcome->message : record.message;
                return HistoryObservation::Failed;
            }

            const bool finalInitialPage =
                !initialScanDone_.load() && history_.outcome->records.size() < 256;

            processObservedRecords(history_.outcome->records);
            history_.outcome = nullptr;

            // The initial scan covers the complete bounded fetch sequence.
            // Recovery candidates are not executable until a short final page
            // proves that no immediately adjacent result page remains.
            if (finalInitialPage)
            {
                initialScanDone_.store(true);

                if (settings_.establishedByRestoration)
                    holdRecoveredInvocations();
                else
                    admitRecoveredInvocations();
            }

            return HistoryObservation::Observed;
        }

        // A slow observation is awaited, never abandoned and resubmitted:
        // abandoning queued work under load multiplies it until no
        // observation completes for its submitter.
        if (outstanding)
            return HistoryObservation::Pending;

        if (elapsed < settings_.pollingInterval)
            return HistoryObservation::Pending;
    }

    historyOwner_ = "agent-history-" + sessionId_ + "-" + std::to_string(++historySubmitCount_);
    history_ = store_->fetchHistory(sessionId_, observedSeq_, std::string(), 256, historyOwner_);
    lastObserveAt_ = now;

    if (!history_.submitted())
    {
        failureMessage = history_.failureMessage;
        return HistoryObservation::Failed;
    }

    return HistoryObservation::Pending;
}
// Whether one authoritative record was committed after this loop instance was
// established. The record's own captured origin decides it, so this is durable
// information read from the record, never an inference from record sequence
// position. An origin that was never captured stays zero and reports false:
// absence is absence and never accommodated by guessing.
bool AgentLoop::committedAfterEstablishment(const session::SessionRecord& record,
                                            std::int64_t establishedAtMillis)
{
    if (establishedAtMillis <= 0 || record.originAtMs == 0)
        return false;
    return static_cast<std::int64_t>(record.originAtMs) > establishedAtMillis;
}
void AgentLoop::processObservedRecords(const std::vector<session::SessionRecord>& records)
{
    // The bookkeeping is updated under the loop mutex so status() readers
    // observe it safely from other contexts; the observation itself runs on
    // the loop's own execution thread.
    std::lock_guard<std::mutex> lock(mutex_);

    // Outstanding obligations are recovered from the authoritative records and
    // admitted after the whole observation: an invocation whose result is not
    // committed, and a result that no settled request has carried yet.
    std::vector<InvocationCandidate> outstandingInvocations;

    for (const session::SessionRecord& record : records)
    {
        if (record.seq > observedSeq_)
            observedSeq_ = record.seq;

        if (processedRecordIds_.count(record.id) != 0)
            continue;

        processedRecordIds_.insert(record.id);

        // History this loop instance did not itself commit establishes that
        // the session existed before the loop: a restoration, not a new session.
        if (record.id.find(instanceTag_) == std::string::npos)
            priorHistory_ = true;

        // The newest model-input position: what context construction and
        // automatic evaluation actually depend on.
        if (record.kind != session::recordThinking && record.kind != session::recordEvent &&
            record.seq > contextInputSeq_)
            contextInputSeq_ = record.seq;
        // The manager's invalidation signal is decided here, from the record's own
        // kind and this session's own sequence: thinking, outcome events and
        // evidence records are never transmitted to the provider, so their commits
        // cannot make a candidate wrong and must not invalidate it.
        if (record.kind != session::recordThinking && record.kind != session::recordEvent &&
            record.kind != session::recordEvidence && contextManager_ != nullptr)
            contextManager_->noteModelInputCommitted(sessionId_, record.seq);

        if (record.kind == session::recordUserMessage ||
            record.kind == session::recordMissionInstruction)
        {
            // A user message committed by an inference request this loop
            // already arranged is not newly available information.
            if (!record.requestId.empty() &&
                deliveredRequestIds_.count(record.requestId) != 0)
                continue;

            if (consumedUserRecords_.count(record.id) != 0)
                continue;

            consumedUserRecords_.insert(record.id);

            if (!record.content.empty())
            {
                lastUserContent_ = record.content;

                // Pre-existing directions are not re-delivered after restart.
                // A direction submitted while this loop existed becomes actionable
                // only when its committed record is observed. A supervisor
                // obligation committed by this engine instance's commander during
                // the initial scan is likewise deliverable: its own captured origin
                // establishes it as newly committed information, so an obligation
                // established inside the initial-scan window is never silently lost.
                const bool outstanding = outstandingUserRecordIds_.erase(record.id) != 0;
                const bool newlyCommitted = committedAfterEstablishment(record, establishedAtMillis_);
                if (outstanding || newlyCommitted || initialScanDone_)
                    deliveryNeeded_ = true;
            }

            continue;
        }

        if (record.kind == session::recordToolInvocation)
        {
            json::Document document;
            std::string parseMessage;

            if (!json::Document::parse(record.payload, document, parseMessage))
                continue;

            const json::Node& root = document.root();

            std::string callId;
            std::string functionName;
            std::string operation;
            bool complete = false;
            std::string receiver;

            if (const json::Node* callIdNode = root.member("callId"))
                readNodeString(*callIdNode, callId);
            if (const json::Node* functionNameNode = root.member("functionName"))
                readNodeString(*functionNameNode, functionName);
            if (const json::Node* operationNode = root.member("operation"))
                readNodeString(*operationNode, operation);
            if (const json::Node* completeNode = root.member("complete"))
                readNodeBoolean(*completeNode, complete);
            if (const json::Node* receiverNode = root.member("receiver"))
                readNodeString(*receiverNode, receiver);

            if (!callId.empty())
            {
                invocationCallIds_[record.id] = callId;
                toolCallInvocationIds_[callId] = record.id;
            }

            // An incomplete call is recorded as incomplete with its problem
            // and is never an executable invocation. Only complete, coherent
            // calls are consumed here.
            if (!complete || operation.empty())
                continue;

            InvocationCandidate candidate;
            candidate.recordId = record.id;
            candidate.operation = operation;
            candidate.functionName = functionName;
            candidate.callId = callId;
            candidate.receiver = receiver;

            if (const json::Node* argumentsNode = root.member("arguments"))
                candidate.arguments = jsonNodeToValue(*argumentsNode);

            if (dispatchedInvocationIds_.count(record.id) != 0)
                continue;

            dispatchedInvocationIds_.insert(record.id);

            // The invocation's own operation address and its own originating time
            // from its committed record: durable information read from authoritative
            // records, never estimated. An origin that was never captured stays
            // zero, so no age is invented for it.
            invocationOperations_[record.id] = operation;
            invocationOutstandingAtMillis_[record.id] =
                record.originAtMs > 0 ? static_cast<std::int64_t>(record.originAtMs) : 0;

            // Retain the candidate until the complete initial historical scan
            // is known. A result in the next bounded fetch page must retire it
            // before it can become executable recovery work.
            recoveryCandidates_[record.id] = candidate;

            if (initialScanDone_)
                outstandingInvocations.push_back(candidate);
        }
        else if (record.kind == session::recordToolResult && !record.parentId.empty())
        {
            knownResultInvocations_.insert(record.parentId);
            recoveryCandidates_.erase(record.parentId);

            const std::size_t heldBefore = heldRecoveryCandidates_.size();

            if (heldRecoveryCandidates_.erase(record.parentId) != 0)
            {
                restoration_.heldRecoveredInvocations = heldRecoveryCandidates_.size();

                // The held report follows the invocations still held; once a
                // committed result settles the last one, nothing is held.
                if (interventionReason_ == heldRecoveryReason(heldBefore))
                    interventionReason_ = heldRecoveryCandidates_.empty()
                        ? std::string() : heldRecoveryReason(heldRecoveryCandidates_.size());
            }

            // Its result is committed: the outstanding information is retired, so
            // nothing stale is reported about an invocation that has settled.
            invocationOperations_.erase(record.parentId);
            invocationOutstandingAtMillis_.erase(record.parentId);

            PendingDisposition disposition = PendingDisposition::Undecided;
            const auto found = pendingDispositions_.find(record.parentId);
            if (found != pendingDispositions_.end())
                disposition = found->second;

            const auto callId = invocationCallIds_.find(record.parentId);
            const std::string toolCallId =
                callId != invocationCallIds_.end() ? callId->second : std::string();

            std::string status = "succeeded";
            if (record.payload.find("\"status\":\"failed\"") != std::string::npos)
                status = "failed";
            else if (record.payload.find("\"status\":\"refused\"") != std::string::npos)
                status = "refused";

            if (nowTracker_ != nullptr)
                nowTracker_->toolResult(sessionId_, toolCallId, status, record.content);

            // Withheld results await the operator's decision and deleted
            // results are excluded permanently; both are excluded from every
            // delivered request while the truthful record remains committed.
            if (disposition == PendingDisposition::Withhold ||
                disposition == PendingDisposition::Delete)
            {
                if (!toolCallId.empty())
                    excludedCallIds_.insert(toolCallId);

                if (disposition == PendingDisposition::Delete)
                    deliveredResults_.insert(record.parentId);

                continue;
            }

            if (settledDeliveredResultIds_.count(record.parentId) != 0 ||
                deliveredResults_.count(record.parentId) != 0)
            {
                deliveredResults_.insert(record.parentId);
                continue;
            }

            // This result was not named by any settled request that carried it.
            // Delivery obligation reconciliation mirrors the direction rule: a
            // result replayed from pre-existing history — committed before this
            // loop instance was established and not dispatched by it — does not
            // create a delivery obligation. Without this guard a restart replay
            // re-delivers the pre-existing direction, and an earlier instance's
            // outstanding results manufacture a request the operator never asked
            // for. Only newly committed information, or a result of an invocation
            // this instance dispatched, obliges delivery.
            const bool newlyCommitted = committedAfterEstablishment(record, establishedAtMillis_);
            const bool dispatchedByThisInstance =
                dispatchedInvocationIds_.count(record.parentId) != 0;
            if (newlyCommitted || dispatchedByThisInstance)
                deliveryNeeded_ = true;
        }
        else if (record.kind == session::recordEvent)
        {
            // The committed outcome settles this request's outstanding
            // delivery standing: the identity stops gating the next request
            // construction. Whether its tool-result obligations were actually
            // delivered is accounted separately below, from the outcome's own
            // delivery evidence. A failed outcome retires only the request
            // standing; it never settles the obligations it carried.
            arrangedRequestIds_.erase(record.requestId);
            json::Document payloadDocument;
            std::string parseMessage;
            bool succeeded = false;

            if (json::Document::parse(record.payload, payloadDocument, parseMessage))
            {
                const json::Node& root = payloadDocument.root();

                if (const json::Node* success = root.member("succeeded"))
                    readNodeBoolean(*success, succeeded);

                // Inclusion in a constructed request and acceptance into the
                // outgoing queue are not delivery. Only a succeeded outcome's
                // own delivery evidence settles the obligations that request
                // carried; a failed outcome retires the request standing and
                // leaves every obligation it carried outstanding for the next
                // eligible delivery boundary.
                if (const json::Node* measurement = root.member("measurement");
                    succeeded && measurement != nullptr)
                    recordMeasurement(record, *measurement);

                const json::Node* delivered = root.member("deliveredToolResultIds");

                if (succeeded && delivered != nullptr && delivered->isArray())
                {
                    for (const json::Node& entry : delivered->children())
                    {
                        std::string invocationId;
                        if (!entry.asString(invocationId, parseMessage))
                            continue;

                        settledDeliveredResultIds_.insert(invocationId);

                        if (knownResultInvocations_.count(invocationId) == 0)
                            continue;

                        const auto disposition = pendingDispositions_.find(invocationId);
                        if (disposition != pendingDispositions_.end() &&
                            (disposition->second == PendingDisposition::Withhold ||
                             disposition->second == PendingDisposition::Delete))
                            continue;

                        deliveredResults_.insert(invocationId);
                    }
                }
            }

            // At most one request stands outstanding per session, so retiring
            // it also retires the identities it included: inclusion accounting
            // is never retained for a request that has settled.
            if (arrangedRequestIds_.empty())
                includedDeliveryIds_.clear();

        }
    }

    if (initialScanDone_)
        for (const InvocationCandidate& candidate : outstandingInvocations)
            if (knownResultInvocations_.count(candidate.recordId) == 0)
                pendingInvocations_.push_back(candidate);
}

void AgentLoop::admitRecoveredInvocations()
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t recoveredCount = 0;

    for (const auto& entry : recoveryCandidates_)
        if (knownResultInvocations_.count(entry.first) == 0)
        {
            pendingInvocations_.push_back(entry.second);
            ++recoveredCount;
        }

    recoveryCandidates_.clear();

    if (recoveredCount > 0)
        interventionReason_ = std::to_string(recoveredCount) +
            " outstanding tool invocation"
            + (recoveredCount == 1 ? std::string() : std::string("s"))
            + " recovered from the committed records";
    else
        interventionReason_.clear();
}

// A loop established by engine startup restoration does not execute
// recovered invocations before its restoration decides that it runs: a
// session restored paused awaits the operator, and nothing it left
// outstanding is re-executed without them.
void AgentLoop::holdRecoveredInvocations()
{
    std::lock_guard<std::mutex> lock(mutex_);

    heldRecoveryCandidates_ = std::move(recoveryCandidates_);
    recoveryCandidates_.clear();
    recoveryHeld_ = !heldRecoveryCandidates_.empty();
    restoration_.heldRecoveredInvocations = heldRecoveryCandidates_.size();

    if (recoveryHeld_)
        interventionReason_ = heldRecoveryReason(heldRecoveryCandidates_.size());
}

void AgentLoop::releaseHeldRecoveredInvocations()
{
    if (!recoveryHeld_ || !restorationSettled_.load() || paused_.load())
        return;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (interventionReason_ == heldRecoveryReason(heldRecoveryCandidates_.size()))
            interventionReason_.clear();

        recoveryHeld_ = false;
        restoration_.heldRecoveredInvocations = 0;
        recoveryCandidates_ = std::move(heldRecoveryCandidates_);
        heldRecoveryCandidates_.clear();
    }

    admitRecoveredInvocations();
}

void AgentLoop::dispatchNext()
{
    InvocationCandidate candidate = pendingInvocations_.front();
    pendingInvocations_.erase(pendingInvocations_.begin());


    // A simple or complicated tool: request creation of a worker through the
    // threaded registry. The worker independently executes its assigned work;
    // the loop requires no additional functionality to accommodate it.
    auto worker = std::make_shared<workers::ToolWorker>(
        sessionId_, candidate.recordId, candidate.operation, candidate.functionName,
        candidate.callId, std::move(candidate.arguments), registry_, store_,
        repetitionGuard_, std::move(candidate.receiver));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        spawnedWorkers_.push_back(worker);
        dispatchedForExecution_.insert(candidate.recordId);
    }

    workers_.registerThread("tool-worker-" + candidate.recordId, worker);
}


bool AgentLoop::deliveryReady() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    if (!deliveryDispositionsLoaded_ ||
        !deliveryDispositionPersistenceError_.empty())
        return false;

    // The Context Manager's projection covers the whole committed history, but
    // the exclusions of withheld and deleted results are known only for the
    // records this loop has observed. No request is arranged before the
    // initial authoritative scan completes.
    if (!initialScanDone_.load())
        return false;

    // Nothing is delivered before the restored lifecycle and provider
    // selection are established: a restored session never runs on a default
    // the operator did not choose.
    if (!restorationSettled_.load())
        return false;

    // One outstanding inference request per session: while an arranged request
    // is queued, executing or settling, no further request is constructed.
    // The next request waits for that settlement, and every eligible
    // information committed in the meantime — operator directions, completed
    // tool results and supervisory instructions — is collected and delivered
    // together through the ordinary path at the next eligible delivery
    // boundary.
    if (!arrangedRequestIds_.empty())
        return false;

    // A dispatched invocation whose result is not yet committed must not be
    // followed by a request before its necessary tool result is available.
    for (const std::string& invocationId : dispatchedForExecution_)
        if (knownResultInvocations_.count(invocationId) == 0)
            return false;

    // Withheld committed results gate automatic delivery until the operator's
    // decision. Deleted results are excluded permanently and never gate; an
    // undecided result is the information this arrangement delivers.
    for (const auto& entry : pendingDispositions_)
        if (entry.second == PendingDisposition::Withhold &&
            knownResultInvocations_.count(entry.first) != 0 &&
            deliveredResults_.count(entry.first) == 0)
            return false;

    return true;
}

std::string AgentLoop::deliveryReconstructionSignature(
    const std::shared_ptr<context::InferenceContext>& active,
    const std::vector<std::string>& missingResultIds) const
{
    std::string signature = "observed=" + std::to_string(observedSeq_)
        + ";covered=" + std::to_string(active == nullptr ? 0 : active->coveredSeq())
        + ";revision=" + std::to_string(active == nullptr ? 0 : active->revision())
        + ";missing=";

    for (const std::string& id : missingResultIds)
        signature += "|" + id;

    return signature;
}

std::vector<std::string> AgentLoop::eligibleUndeliveredResultIds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> ids;

    for (const std::string& invocationId : knownResultInvocations_)
    {
        if (deliveredResults_.count(invocationId) != 0)
            continue;

        const auto disposition = pendingDispositions_.find(invocationId);
        if (disposition != pendingDispositions_.end() &&
            (disposition->second == PendingDisposition::Withhold ||
             disposition->second == PendingDisposition::Delete))
            continue;

        ids.push_back(invocationId);
    }

    std::sort(ids.begin(), ids.end());
    return ids;
}

void AgentLoop::publishDeliveryBlock(
    const std::string& reason,
    const std::vector<std::string>& missingResultIds,
    const std::shared_ptr<context::InferenceContext>& active)
{
    std::string contextFailure;
    const context::SessionContextState* contextState =
        contextManager_ != nullptr ? contextManager_->sessionState(sessionId_) : nullptr;
    if (contextState != nullptr)
        contextFailure = contextState->lastConstructionFailure;

    const std::string signature =
        deliveryReconstructionSignature(active, missingResultIds);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        blockingReason_ = reason;
        blockingContextFailure_ = contextFailure;
        blockingObservedSeq_ = observedSeq_;
        blockingCoveredSeq_ = active == nullptr ? 0 : active->coveredSeq();
        blockingContextRevision_ = active == nullptr ? 0 : active->revision();
        blockedDeliveryIds_ = missingResultIds;
        blockedSignature_ = signature;
        interventionReason_ = reason;
    }

    if (nowTracker_ != nullptr)
    {
        protocol::Value payload = protocol::Value::object();
        payload.setMember("reason", protocol::Value::text(reason));
        payload.setMember("observedSeq", protocol::Value::integer(observedSeq_));
        payload.setMember("coveredSeq",
                          protocol::Value::integer(active == nullptr ? 0 : active->coveredSeq()));
        payload.setMember("contextRevision",
                          protocol::Value::integer(active == nullptr ? 0 : active->revision()));
        payload.setMember("contextFailure", protocol::Value::text(contextFailure));

        protocol::Value ids = protocol::Value::array(std::vector<protocol::Value>());
        for (const std::string& id : missingResultIds)
            ids.push(protocol::Value::text(id));
        payload.setMember("blockedDeliveryIds", std::move(ids));

        nowTracker_->observeIntervention(
            sessionId_, "agent-delivery-block-" + sessionId_,
            "delivery-blocked", "engine", reason, payload.serialize());
    }
}

void AgentLoop::clearDeliveryBlock()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!blockingReason_.empty())
        interventionReason_.clear();
    blockingReason_.clear();
    blockingContextFailure_.clear();
    blockingObservedSeq_ = 0;
    blockingCoveredSeq_ = 0;
    blockingContextRevision_ = 0;
    blockedDeliveryIds_.clear();
    blockedSignature_.clear();
    attemptedDeliveryReconstruction_.clear();
}

void AgentLoop::arrangeDelivery()
{
    if (outgoing_ == nullptr)
    {
        requestInterruption("the outgoing inference queue is not established");
        deliveryNeeded_ = false;
        return;
    }

    // The context manager is the sole authority for session context
    // construction. The loop obtains the request's messages and its immutable
    // revision from it; it never assembles an inference context itself.
    if (contextManager_ == nullptr)
    {
        requestInterruption("the context manager is not established; a session-backed "
                            "request cannot obtain its context");
        deliveryNeeded_ = false;
        return;
    }

    std::shared_ptr<context::InferenceContext> active = contextManager_->activeContext(sessionId_);
    std::vector<std::string> requiredResultIds = eligibleUndeliveredResultIds();
    contextManager_->requireDeliveryResults(sessionId_, requiredResultIds);

    if (active == nullptr)
    {
        // Establish the active context automatically through the context
        // manager, including the first request of a newly created session. The
        // delivery remains needed until the construction settles.
        const context::ContextBudget budget = contextManager_->budgetFor(sessionId_, selectedProvider_, selectedModel_);

        const std::string signature =
            deliveryReconstructionSignature(active, requiredResultIds);
        const context::SessionContextState* state = contextManager_->sessionState(sessionId_);

        if (state != nullptr && !state->lastConstructionFailure.empty() &&
            attemptedDeliveryReconstruction_ == signature)
        {
            publishDeliveryBlock(
                "delivery is blocked because the active context cannot be reconstructed",
                requiredResultIds, active);
            return;
        }

        if (!contextManager_->constructionPending(sessionId_))
        {
            attemptedDeliveryReconstruction_ = signature;
            contextManager_->requestConstruction(sessionId_, budget, true, nullptr, "");
        }

        return;
    }

    if (active->coveredSeq() < observedSeq_)
    {
        // Incremental maintenance: reconcile the active context with the
        // authoritative records committed since its covered sequence. The
        // existing prefix and stable ordering are preserved for cache
        // retention; the entire context is not reconstructed on every
        // inference request.
        const context::ContextBudget budget = contextManager_->budgetFor(sessionId_, selectedProvider_, selectedModel_);

        const std::string base =
            deliveryReconstructionSignature(active, requiredResultIds);
        const std::string reconcileSignature = base + ";mode=reconcile";
        const std::string candidateSignature = base + ";mode=candidate";
        const context::SessionContextState* state = contextManager_->sessionState(sessionId_);
        const bool failed = state != nullptr && !state->lastConstructionFailure.empty();

        if (contextManager_->constructionPending(sessionId_))
            return;

        if (failed && attemptedDeliveryReconstruction_ == reconcileSignature)
        {
            attemptedDeliveryReconstruction_ = candidateSignature;
            contextManager_->requestConstruction(sessionId_, budget, false, nullptr, "");
            return;
        }

        if (failed && attemptedDeliveryReconstruction_ == candidateSignature)
        {
            publishDeliveryBlock(
                "delivery is blocked because authoritative information since the active "
                "context cannot be reconciled or reconstructed within the admission budget",
                requiredResultIds, active);
            return;
        }

        attemptedDeliveryReconstruction_ = reconcileSignature;
        contextManager_->requestReconciliation(sessionId_, budget, nullptr, "");

        return;
    }

    // Ceiling pressure: construct a candidate independently; its promotion is
    // evaluated and occurs at this arrangement boundary, affecting the actual
    // subsequent request.
    const std::int64_t ceiling = active->budget().effectiveInputCeiling();

    if (ceiling > 0 && active->remainingHeadroom() <= 0 &&
        contextManager_->candidateContext(sessionId_) == nullptr)
    {
        const context::ContextBudget budget = contextManager_->budgetFor(sessionId_, selectedProvider_, selectedModel_);
        const std::string signature =
            deliveryReconstructionSignature(active, requiredResultIds)
            + ";mode=ceiling-pressure";
        const context::SessionContextState* state =
            contextManager_->sessionState(sessionId_);

        if (!contextManager_->constructionPending(sessionId_))
        {
            if (state != nullptr && !state->lastConstructionFailure.empty() &&
                attemptedDeliveryReconstruction_ == signature)
            {
                publishDeliveryBlock(
                    "delivery is blocked because context pressure requires reconstruction "
                    "and the identical reconstruction already failed",
                    requiredResultIds, active);
                return;
            }

            attemptedDeliveryReconstruction_ = signature;
            contextManager_->requestConstruction(
                sessionId_, budget, false, nullptr, "");
        }
    }

    const context::SessionContextState* contextState = contextManager_->sessionState(sessionId_);

    if (contextState != nullptr && contextState->candidate != nullptr &&
        !contextState->candidateStale)
    {
        const context::CompactionDecision decision = contextManager_->evaluateCompaction(sessionId_);

        if (decision.promote)
        {
            std::string message;

            if (contextManager_->promoteCandidate(sessionId_, message))
                active = contextManager_->activeContext(sessionId_);
        }
    }

    if (active == nullptr)
        return;

    if (active->coveredSeq() < observedSeq_)
    {
        // The reconciled or promoted context still trails the committed
        // position; reconciliation continues on the next opportunity.
        const context::ContextBudget budget = contextManager_->budgetFor(sessionId_, selectedProvider_, selectedModel_);

        const std::string signature =
            deliveryReconstructionSignature(active, requiredResultIds)
            + ";mode=post-promotion-reconcile";
        const context::SessionContextState* state =
            contextManager_->sessionState(sessionId_);

        if (contextManager_->constructionPending(sessionId_))
            return;

        if (state != nullptr && !state->lastConstructionFailure.empty() &&
            attemptedDeliveryReconstruction_ == signature)
        {
            publishDeliveryBlock(
                "delivery is blocked because the promoted context cannot be reconciled "
                "with the latest authoritative records", requiredResultIds, active);
            return;
        }

        attemptedDeliveryReconstruction_ = signature;
        contextManager_->requestReconciliation(sessionId_, budget, nullptr, "");

        return;
    }

    // A new user message and an eligible completed tool result cause an
    // ordinary request through the one queue. There is no separate, special
    // continuation implementation for tool results. Withheld and deleted
    // results are excluded from the delivered projection while the truthful
    // record remains committed.
    queue::OutgoingInferenceRequest request;
    std::string requestId;
    std::vector<std::string> missingResultIds;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        std::vector<inference::CanonicalMessage> messages;
        request.deliveredToolResultIds.clear();

        for (const inference::CanonicalMessage& message : active->canonicalMessages())
        {
            if (message.role == inference::MessageRole::Tool &&
                !message.toolCallId.empty() &&
                excludedCallIds_.count(message.toolCallId) != 0)
                continue;

            messages.push_back(message);

            if (message.role == inference::MessageRole::Tool &&
                !message.toolCallId.empty())
            {
                const auto found = toolCallInvocationIds_.find(message.toolCallId);
                if (found != toolCallInvocationIds_.end() &&
                    deliveredResults_.count(found->second) == 0)
                    request.deliveredToolResultIds.push_back(found->second);
            }
        }

        std::sort(request.deliveredToolResultIds.begin(),
                  request.deliveredToolResultIds.end());
        request.deliveredToolResultIds.erase(
            std::unique(request.deliveredToolResultIds.begin(),
                        request.deliveredToolResultIds.end()),
            request.deliveredToolResultIds.end());

        std::set_difference(requiredResultIds.begin(), requiredResultIds.end(),
                            request.deliveredToolResultIds.begin(),
                            request.deliveredToolResultIds.end(),
                            std::back_inserter(missingResultIds));

        // Request identities continue from the session's committed position. A
        // recreated instance therefore never reuses an identity history already
        // carries, and commit-once never suppresses its records as duplicates.
        if (static_cast<std::int64_t>(requestSeq_) < observedSeq_)
            requestSeq_ = static_cast<std::uint64_t>(observedSeq_);
        requestId = "infer-" + sessionId_ + "-" + std::to_string(++requestSeq_);

        request.requestId = requestId;
        request.sessionId = sessionId_;
        request.provider = selectedProvider_;
        request.model = selectedModel_;
        request.prompt = lastUserContent_;
        request.messages = std::move(messages);
        request.contextRevision = active->revision();
        request.contextLineage = active->lineage();
        request.estimatedContextTokens = active->consumedEstimatedTokens();
        request.estimatedPromptTokens = request.estimatedContextTokens +
            contextManager_->estimatedRequestOverheadTokens(sessionId_);
        request.includeTools = true;
        // The session's reasoning budget setting travels with the request it
        // was held when the request was arranged. The provider connection
        // honours it only for an entry that actually takes a count.
        request.sampling.reasoningBudgetTokens = reasoningBudgetTokens_;
        request.createdAt = std::chrono::steady_clock::now();

    }

    if (!missingResultIds.empty())
    {
        const context::ContextBudget budget =
            contextManager_->budgetFor(sessionId_, selectedProvider_, selectedModel_);
        const std::string base =
            deliveryReconstructionSignature(active, missingResultIds);
        const std::string candidateSignature = base + ";mode=candidate";
        const std::shared_ptr<context::InferenceContext> candidate =
            contextManager_->candidateContext(sessionId_);
        const context::SessionContextState* state =
            contextManager_->sessionState(sessionId_);

        if (candidate != nullptr && state != nullptr && !state->candidateStale)
        {
            std::unordered_set<std::string> candidateIds;
            for (const inference::CanonicalMessage& message : candidate->canonicalMessages())
            {
                if (message.role != inference::MessageRole::Tool ||
                    message.toolCallId.empty())
                    continue;

                const auto found = toolCallInvocationIds_.find(message.toolCallId);
                if (found != toolCallInvocationIds_.end())
                    candidateIds.insert(found->second);
            }

            bool complete = true;
            for (const std::string& id : requiredResultIds)
                if (candidateIds.count(id) == 0)
                {
                    complete = false;
                    break;
                }

            if (complete)
            {
                std::string message;
                if (contextManager_->promoteCandidate(sessionId_, message))
                    clearDeliveryBlock();
                else
                    publishDeliveryBlock(
                        "the delivery-complete candidate context cannot be promoted: "
                        + message, missingResultIds, active);
                return;
            }

            publishDeliveryBlock(
                "delivery is blocked because the candidate projection omits one or more "
                "eligible undelivered tool results", missingResultIds, active);
            return;
        }

        if (contextManager_->constructionPending(sessionId_))
            return;

        if (attemptedDeliveryReconstruction_ == candidateSignature)
        {
            publishDeliveryBlock(
                "delivery is blocked because no valid projection includes every eligible "
                "undelivered tool result", missingResultIds, active);
            return;
        }

        attemptedDeliveryReconstruction_ = candidateSignature;
        contextManager_->requestConstruction(sessionId_, budget, false, nullptr, "");
        return;
    }

    clearDeliveryBlock();

    std::vector<std::string> deliveredResultIds = request.deliveredToolResultIds;
    const queue::QueueSubmission submission = outgoing_->submit(std::move(request));

    if (submission == queue::QueueSubmission::Accepted)
    {
        if (nowTracker_ != nullptr)
            nowTracker_->queueRequest(sessionId_, requestId, selectedProvider_, selectedModel_);

        std::lock_guard<std::mutex> lock(mutex_);

        deliveredRequestIds_.insert(requestId);
        // The request is accepted into the outgoing queue: it stands outstanding
        // until its committed outcome event retires it, so no further request
        // is constructed for this session before that settlement is observed.
        arrangedRequestIds_.insert(requestId);
        // Acceptance into the outgoing queue records inclusion, not delivery:
        // these identities are the information this request carries while it
        // stands outstanding. Their delivery obligations are settled only by
        // that request's committed outcome evidence, so a request that fails or
        // is refused never falsely settles what it carried.
        includedDeliveryIds_.clear();
        includedDeliveryIds_.insert(deliveredResultIds.begin(),
                                    deliveredResultIds.end());
        lastDeliveredContextRevision_ = active->revision();

    }
    else if (submission == queue::QueueSubmission::Refused)
    {
        requestInterruption("the outgoing inference queue refused the request");
    }

    deliveryNeeded_ = false;
}

namespace
{

std::int64_t epochMillis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

}

void AgentLoop::submitMetadataLoad(MetadataLoad& load, const char* key)
{
    load.owner = std::string("agent-metadata-load-") + key + "-" + sessionId_ + "-" + instanceTag_;
    load.operation = store_->getSessionMetadata(sessionId_, key, load.owner);

    if (!load.operation.submitted())
    {
        load.done = true;
        load.error = std::string("the durable ") + key + " could not be observed: " +
                     load.operation.failureMessage;
    }
}

bool AgentLoop::pollMetadataLoad(MetadataLoad& load)
{
    if (load.done || store_ == nullptr)
        return false;

    database::CompletedOperation completion;

    if (!store_->scope()->takeCompletedFor(load.owner, completion))
        return false;

    load.done = true;

    if (completion.status != database::OperationStatus::Succeeded ||
        load.operation.outcome == nullptr || !load.operation.outcome->succeeded)
        load.error = load.operation.outcome != nullptr && !load.operation.outcome->message.empty()
            ? load.operation.outcome->message
            : completion.message;
    else
    {
        load.found = load.operation.outcome->found;
        load.value = load.operation.outcome->value;
    }

    load.operation = session::Submitted<session::SessionMetadataOutcome>{};

    return true;
}

void AgentLoop::writeMetadata(MetadataWrite& write, const char* key, const std::string& value)
{
    if (store_ == nullptr)
        return;

    // One write in flight per key; the latest value is written next.
    if (write.operation.submitted())
    {
        write.pending = true;
        write.pendingValue = value;
        return;
    }

    write.conditional = false;
    write.owner = std::string("agent-metadata-write-") + key + "-" + sessionId_ + "-" +
                  instanceTag_ + "-" + std::to_string(++metadataSubmitCount_);
    write.operation = store_->setSessionMetadata(sessionId_, key, value, write.owner);

    if (!write.operation.submitted())
    {
        write.lastSucceeded = false;
        write.error = write.operation.failureMessage;
    }
}

void AgentLoop::writeMetadataIf(MetadataWrite& write, const char* key, const std::string& expected,
                                const std::string& value)
{
    write.conditional = true;
    write.expected = expected;
    write.owner = std::string("agent-metadata-cas-") + key + "-" + sessionId_ + "-" +
                  instanceTag_ + "-" + std::to_string(++metadataSubmitCount_);
    write.operation = store_->replaceSessionMetadataIf(sessionId_, key, expected, value, write.owner);

    if (!write.operation.submitted())
    {
        write.lastSucceeded = false;
        write.lastApplied = false;
        write.settledOnce = true;
        write.error = write.operation.failureMessage;
    }
}

bool AgentLoop::pollMetadataWrite(MetadataWrite& write, const char* key)
{
    if (store_ == nullptr || !write.operation.submitted())
        return false;

    database::CompletedOperation completion;

    if (!store_->scope()->takeCompletedFor(write.owner, completion))
        return false;

    write.lastSucceeded = completion.status == database::OperationStatus::Succeeded &&
                          write.operation.outcome != nullptr && write.operation.outcome->succeeded;
    // A conditional write applies only when the stored value matched.
    write.lastApplied = write.lastSucceeded &&
                        (!write.conditional || write.operation.outcome->found);
    write.settledOnce = true;

    if (!write.lastSucceeded)
        write.error = write.operation.outcome != nullptr && !write.operation.outcome->message.empty()
            ? write.operation.outcome->message
            : completion.message;
    else
        write.error.clear();

    write.operation = session::Submitted<session::SessionMetadataOutcome>{};

    if (write.pending)
    {
        write.pending = false;
        writeMetadata(write, key, write.pendingValue);
    }

    return true;
}

void AgentLoop::persistLifecycle(const char* lifecycleState)
{
    if (store_ == nullptr || persistedLifecycleState_ == lifecycleState)
        return;

    persistedLifecycleState_ = lifecycleState;

    LifecycleRecord record;
    record.state = lifecycleState;
    record.engineInstance = engineInstanceIdentity();
    record.updatedAtMillis = epochMillis();

    writeMetadata(lifecycleWrite_, lifecycleMetadataKey, serializeLifecycleRecord(record));
}

void AgentLoop::settleRestoration(bool run, const std::string& reason)
{
    const bool overridden = operatorLifecycleOverride_.load();

    if (!overridden)
        paused_.store(!run);

    {
        std::lock_guard<std::mutex> lock(mutex_);

        restoration_.phase = "settled";
        restoration_.appliedState = paused_.load() ? lifecyclePaused : lifecycleRunning;
        restoration_.reason = overridden
            ? reason + "; the operator's explicit Pause/Resume during restoration stands"
            : reason;
    }

    persistLifecycle(paused_.load() ? lifecyclePaused : lifecycleRunning);
    lifecycleDirty_.store(false);
    restorationSettled_.store(true);
}

void AgentLoop::observeRestoration()
{
    if (store_ == nullptr)
        return;

    // The persisted provider selection is restored as soon as it is read; an
    // operator selection made in the meantime stands.
    if (pollMetadataLoad(selectionLoad_))
    {
        std::lock_guard<std::mutex> lock(mutex_);

        ProviderSelectionRecord record;
        std::string message;

        if (!selectionLoad_.error.empty())
            restoration_.error = "the persisted provider selection could not be read: " +
                                 selectionLoad_.error;
        else if (selectionLoad_.found &&
                 !parseProviderSelectionRecord(selectionLoad_.value, record, message))
            restoration_.error = "the persisted provider selection is malformed: " + message;
        else if (selectionLoad_.found && selectedProvider_.empty() && selectedModel_.empty())
        {
            selectedProvider_ = record.provider;
            selectedModel_ = record.model;
            selectionSource_ = "persisted";
        }
    }

    pollMetadataLoad(lifecycleLoad_);
    pollMetadataLoad(authorizationLoad_);

    if (restorationSettled_.load())
    {
        pollMetadataWrite(lifecycleWrite_, lifecycleMetadataKey);
        pollMetadataWrite(selectionWrite_, providerSelectionMetadataKey);

        if (lifecycleDirty_.exchange(false))
            persistLifecycle(paused_.load() ? lifecyclePaused : lifecycleRunning);
    }

    // Selection persistence follows its restoration, so a stale read never
    // overwrites the operator's choice.
    std::string provider;
    std::string model;
    bool selectionChanged = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (selectionLoad_.done && selectionDirty_)
        {
            selectionDirty_ = false;
            writeMetadata(selectionWrite_, providerSelectionMetadataKey,
                          serializeProviderSelectionRecord(
                              ProviderSelectionRecord{ selectedProvider_, selectedModel_ }));
        }

        // Notified whenever the effective selection is first known or changes,
        // so the engine resolves the selected provider's readiness itself.
        const std::string notified = selectedProvider_ + "|" + selectedModel_;

        if (selectionLoad_.done && !selectedProvider_.empty() && notified != notifiedSelection_)
        {
            notifiedSelection_ = notified;
            selectionChanged = true;
        }

        provider = selectedProvider_;
        model = selectedModel_;
    }

    if (selectionChanged && settings_.providerSelectionObserver)
        settings_.providerSelectionObserver(sessionId_, provider, model);

    if (restorationSettled_.load())
        return;

    if (!lifecycleLoad_.done || !selectionLoad_.done || !authorizationLoad_.done ||
        !initialScanDone_.load())
        return;

    if (!restorationDecided_)
    {
        restorationDecided_ = true;

        RestorationInputs inputs;
        std::string message;

        if (!lifecycleLoad_.error.empty())
        {
            // An unreadable lifecycle is restored paused: nothing is assumed.
            inputs.lifecycleFound = true;
            inputs.lifecycle.state = "unknown";
            std::lock_guard<std::mutex> lock(mutex_);
            restoration_.error = "the persisted lifecycle could not be read: " + lifecycleLoad_.error;
        }
        else if (lifecycleLoad_.found)
        {
            inputs.lifecycleFound = true;

            if (!parseLifecycleRecord(lifecycleLoad_.value, inputs.lifecycle, message))
            {
                inputs.lifecycle = LifecycleRecord{};
                inputs.lifecycle.state = "unknown";
                std::lock_guard<std::mutex> lock(mutex_);
                restoration_.error = "the persisted lifecycle is malformed: " + message;
            }
        }

        RestartAuthorization authorization;

        if (authorizationLoad_.found &&
            parseRestartAuthorization(authorizationLoad_.value, authorization, message) &&
            authorization.state == authorizationAuthorized &&
            authorization.authorizedByInstance != engineInstanceIdentity())
            inputs.authorizationAvailable = true;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            inputs.priorHistory = priorHistory_;
        }

        inputs.resumeOnEngineRestart = settings_.resumeOnEngineRestart;
        inputs.operatorEstablished = !settings_.establishedByRestoration;
        inputs.currentInstance = engineInstanceIdentity();

        restorationDecision_ = decideRestoration(inputs);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            restoration_.restoration = restorationDecision_.restoration;
            restoration_.previousState = restorationDecision_.previousState;
        }

        if (restorationDecision_.consumeAuthorization)
        {
            // Consumed exactly once: the compare-and-set applies only while
            // the stored authorization is still the one read here.
            authorization.state = authorizationConsumed;
            authorization.consumedByInstance = engineInstanceIdentity();
            authorization.consumedAtMillis = epochMillis();
            authorization.applied = restorationDecision_.run;
            authorization.outcome = restorationDecision_.reason;

            writeMetadataIf(authorizationWrite_, restartAuthorizationMetadataKey,
                            authorizationLoad_.value, serializeRestartAuthorization(authorization));
            awaitingAuthorization_ = true;
            return;
        }

        settleRestoration(restorationDecision_.run, restorationDecision_.reason);
        return;
    }

    if (awaitingAuthorization_)
    {
        pollMetadataWrite(authorizationWrite_, restartAuthorizationMetadataKey);

        if (!authorizationWrite_.settledOnce)
            return;

        awaitingAuthorization_ = false;

        const bool consumed = authorizationWrite_.lastApplied;
        bool run = restorationDecision_.run;
        std::string reason = restorationDecision_.reason;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            restoration_.authorizationConsumed = consumed;

            if (!consumed)
                restoration_.error = authorizationWrite_.lastSucceeded
                    ? "the restart continuation authorization was consumed by another restoration"
                    : "the restart continuation authorization could not be consumed: " +
                          authorizationWrite_.error;
        }

        if (!consumed && restorationDecision_.runRequiresAuthorization)
        {
            run = false;
            reason = "the session was running, but its restart continuation authorization "
                     "could not be consumed; restored paused, awaiting the operator";
        }

        settleRestoration(run, reason);
    }
}

void AgentLoop::recordMeasurement(const session::SessionRecord& record,
                                  const json::Node& measurement)
{
    // The caller holds mutex_.
    if (contextManager_ == nullptr)
        return;

    bool usageReported = false;
    context::MeasuredRequestUsage usage;
    usage.requestId = record.requestId;

    std::string message;

    if (const json::Node* node = measurement.member("usageReported"))
        readNodeBoolean(*node, usageReported);

    const auto integer = [&measurement, &message](const char* name, std::int64_t& output)
    {
        if (const json::Node* node = measurement.member(name))
            node->asInteger(output, message);
    };

    integer("promptTokens", usage.promptTokens);
    integer("cachedTokens", usage.cachedTokens);
    integer("contextRevision", usage.contextRevision);
    integer("estimatedContextTokens", usage.estimatedContextTokens);
    integer("estimatedPromptTokens", usage.estimatedPromptTokens);

    if (const json::Node* node = measurement.member("contextLineage"))
        readNodeString(*node, usage.lineage);
    if (const json::Node* node = measurement.member("provider"))
        readNodeString(*node, usage.provider);

    if (const json::Node* node = measurement.member("model"))
        readNodeString(*node, usage.model);

    if (usageReported && usage.promptTokens > 0)
        contextManager_->recordMeasuredUsage(sessionId_, usage);
}

void AgentLoop::maintainContext()
{
    if (contextManager_ == nullptr || !restorationSettled_.load() || !initialScanDone_.load())
        return;

    std::string provider;
    std::string model;
    std::int64_t inputSeq = 0;
    std::string blockingReason;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        provider = selectedProvider_;
        model = selectedModel_;
        inputSeq = contextInputSeq_;
        blockingReason = blockingReason_;
    }
    // The context manager decides calibration validity against the session's
    // current provider/model selection; the loop notes it as it holds it.
    contextManager_->noteProviderSelection(sessionId_, provider, model);

    const std::shared_ptr<context::InferenceContext> active =
        contextManager_->activeContext(sessionId_);

    const auto setPhase = [this](const std::string& phase, const std::string& reason)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        contextLifecycle_.phase = phase;
        contextLifecycle_.reason = reason;
    };

    if (active != nullptr)
    {
        setPhase("established", "the active context is established at revision " +
                                    std::to_string(active->revision()));
        evaluateCandidateAutomatically(active);
        return;
    }

    if (contextManager_->constructionPending(sessionId_))
    {
        setPhase("constructing", "the active context is being constructed");
        return;
    }

    if (inputSeq == 0)
    {
        setPhase("awaiting-input", "the session has no model input; the context is "
                                   "established with its first input");
        return;
    }

    // Delivery constructs its own context; establishment never competes with
    // it, and a delivery block's failed construction is not retried here.
    if (!blockingReason.empty())
    {
        setPhase("failed", blockingReason);
        return;
    }

    if (deliveryNeeded_.load() && !paused_.load())
    {
        setPhase("constructing", "the active context is established by the pending delivery");
        return;
    }

    // The context is established against the resolved provider/model capacity;
    // a capacity still being discovered is waited for, never guessed.
    if (!provider.empty() && settings_.capacityResolutionSettled &&
        !settings_.capacityResolutionSettled(provider, model))
    {
        setPhase("awaiting-capacity", "model discovery for provider " + provider +
                                          " has not settled; the context is established "
                                          "once its capacity is resolved");
        return;
    }

    const context::ContextBudget budget = contextManager_->budgetFor(sessionId_, provider, model);
    const std::string signature =
        provider + "|" + model + "|" +
        (budget.capacityTokens.has_value() ? std::to_string(*budget.capacityTokens) : "-") + "|" +
        std::to_string(inputSeq);

    // Unchanged inputs are never constructed twice; a failure stands until an
    // input changes or the operator explicitly reconstructs.
    if (signature == establishSignature_)
    {
        const context::SessionContextState* state = contextManager_->sessionState(sessionId_);

        if (state != nullptr && !state->lastConstructionFailure.empty())
            setPhase("failed", state->lastConstructionFailure);

        return;
    }

    establishSignature_ = signature;

    if (contextManager_->requestConstruction(sessionId_, budget, true, nullptr, ""))
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++contextLifecycle_.automaticConstructionCount;
        contextLifecycle_.phase = "constructing";
        contextLifecycle_.reason = "the active context is being established automatically";
    }
    else
        setPhase("failed", "the automatic context construction could not be requested");
}

void AgentLoop::evaluateCandidateAutomatically(
    const std::shared_ptr<context::InferenceContext>& active)
{
    const context::CandidateEvaluationPolicy policy = contextManager_->candidateEvaluationPolicy();
    context::CandidateEvaluationState evaluation = contextManager_->candidateEvaluation(sessionId_);
    const context::CandidateEvaluationState before = evaluation;

    std::int64_t inputSeq = 0;
    bool requestOutstanding = false;
    bool deliveryBlocked = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        inputSeq = contextInputSeq_;
        requestOutstanding = !arrangedRequestIds_.empty();
        deliveryBlocked = !blockingReason_.empty();
    }

    evaluation.thresholdPercent = policy.evaluationThresholdPercent;
    evaluation.activeRevision = active->revision();
    evaluation.inputSeq = inputSeq;

    const auto record = [this, &before](const context::CandidateEvaluationState& next)
    {
        if (next.state != before.state || next.reason != before.reason ||
            next.evaluationCount != before.evaluationCount ||
            next.activeRevision != before.activeRevision ||
            next.thresholdPercent != before.thresholdPercent ||
            static_cast<std::int64_t>(next.utilizationPercent * 10) !=
                static_cast<std::int64_t>(before.utilizationPercent * 10))
            contextManager_->recordCandidateEvaluation(sessionId_, next);
    };

    if (evaluationAwaitingCandidate_)
    {
        if (contextManager_->constructionPending(sessionId_))
            return;

        evaluationAwaitingCandidate_ = false;

        const std::shared_ptr<context::InferenceContext> candidate =
            contextManager_->candidateContext(sessionId_);

        if (candidate != nullptr && candidate->revision() > evaluationCandidateBaseline_)
        {
            // The manager re-evaluates the decision engine-side when the
            // candidate lands; the loop evaluates only when the decision has
            // not already been evaluated against this candidate revision, so
            // an evaluation is never double-counted.
            if (evaluation.evaluatedCandidateRevision != candidate->revision())
            {
                // The decision is recorded for the operator; evaluation never
                // promotes. Promotion stays at the existing safe boundaries.
                const context::CompactionDecision decision =
                    contextManager_->evaluateCompaction(sessionId_);

                evaluation.state = "evaluated";
                ++evaluation.evaluationCount;
                evaluation.evaluatedCandidateRevision = candidate->revision();
                // Evaluation and promotion are distinct decisions: the candidate is
                // computed and reported independently of whether promotion is
                // advantageous. Preserving the provider's existing prompt cache is a
                // valid reason not to promote a candidate; it is not a valid reason
                // not to calculate one.
                evaluation.reason = "candidate revision " + std::to_string(candidate->revision()) +
                                    " evaluated; promotion is a distinct decision and is not automatic";

                if (!decision.reasoning.empty())
                    evaluation.reason += " — promotion: " + decision.reasoning;
            }
        }
        else
        {
            const context::SessionContextState* state = contextManager_->sessionState(sessionId_);
            evaluation.state = "failed";
            evaluation.reason = state != nullptr && !state->lastConstructionFailure.empty()
                ? state->lastConstructionFailure
                : (candidate == nullptr
                       ? std::string("the candidate construction settled without a candidate")
                       : "the candidate construction settled without a new candidate (candidate "
                         "revision " + std::to_string(candidate->revision()) + ", baseline " +
                         std::to_string(evaluationCandidateBaseline_) + ")");
        }

        record(evaluation);
        return;
    }

    if (!policy.enabled)
    {
        evaluation.state = "disabled";
        evaluation.reason = "automatic candidate evaluation is disabled "
                            "(context.candidateEvaluation.enabled)";
        record(evaluation);
        return;
    }

    const context::ContextAccounting accounting = contextManager_->accounting(sessionId_, false);

    if (!accounting.capacityEstablished || accounting.capacityTokens <= 0)
    {
        evaluation.state = "awaiting-capacity";
        evaluation.reason = "the provider/model capacity is not established";
        record(evaluation);
        return;
    }

    evaluation.utilizationPercent = static_cast<double>(accounting.projectedTokens) * 100.0 /
                                    static_cast<double>(accounting.capacityTokens);

    if (evaluation.utilizationPercent < static_cast<double>(policy.evaluationThresholdPercent))
    {
        evaluation.state = "below-threshold";
        evaluation.reason = "utilization is below the evaluation threshold; the candidate "
                            "mirrors the active context";
        record(evaluation);
        return;
    }

    // Re-evaluation on staleness: notification-driven staleness does not change the
    // revision or input signature, so a stale candidate would never be re-armed.
    // The staleness epoch counts transitions into staleness, so each transition is
    // one re-arm and a construction that makes the candidate fresh does not
    // re-arm it again: a construction cycle never oscillates into repeated
    // evaluation. The last valid candidate is preserved by construction: a failed
    // reconstruction reports its failure and never replaces or discards it.
    const context::SessionContextState* contextState = contextManager_->sessionState(sessionId_);
    const std::int64_t stalenessEpoch = contextState != nullptr ? contextState->candidateStalenessEpoch : 0;
    const std::string signature = std::to_string(active->revision()) + "|" + std::to_string(inputSeq) + "|" + std::to_string(accounting.capacityTokens) + "|" + std::to_string(active->excluded().size()) + "|" + std::to_string(policy.evaluationThresholdPercent) + "|staleness=" + std::to_string(stalenessEpoch);

    // Unchanged inputs are never evaluated twice.
    if (signature == evaluationSignature_)
        return;

    // Candidate construction is independent of inference: it retrieves through the
    // database scope boundary only and lands as the independently constructed
    // candidate. Deferring it until inference is idle meant a candidate was
    // essentially never fresh during active work, which is exactly the reported
    // behaviour. Evaluation therefore proceeds while requests are outstanding;
    // the evaluation result recording stays idle-safe and promotion remains strictly
    // at the existing safe inference boundary. Only a construction already in
    // progress defers this one.

    evaluationSignature_ = signature;

    std::int64_t baseline = active->revision();
    if (const std::shared_ptr<context::InferenceContext> existing =
            contextManager_->candidateContext(sessionId_))
        baseline = std::max(baseline, existing->revision());
    evaluationCandidateBaseline_ = baseline;

    const context::ContextBudget budget = active->budget();

    if (contextManager_->requestConstruction(sessionId_, budget, false, nullptr, ""))
    {
        evaluationAwaitingCandidate_ = true;
        evaluation.state = "evaluating";
        evaluation.reason = "utilization is at or above the evaluation threshold; a candidate "
                            "is being constructed";
        // Construction is independent of inference, so an outstanding request does
        // not defer it. That fact is reported rather than left unexplained.
        if (requestOutstanding)
            evaluation.reason += " while one inference request stands outstanding;"
            " construction retrieves through the database boundary only and lands"
            " as the candidate, never as the in-flight request's context";
        else if (deliveryBlocked)
            evaluation.reason += " while delivery is blocked on the context itself";

        std::lock_guard<std::mutex> lock(mutex_);
        ++contextLifecycle_.automaticEvaluationCount;
    }
    else
    {
        evaluation.state = "failed";
        evaluation.reason = "the candidate construction could not be requested";
    }

    record(evaluation);
}

void AgentLoop::notifyLifecycle()
{
    if (!settings_.lifecycleObserver)
        return;

    std::string summary;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        summary = restoration_.phase + "|" + restoration_.appliedState + "|" + restoration_.error +
                  "|" + selectedProvider_ + "|" + selectedModel_ + "|" + selectionSource_ + "|" +
                  contextLifecycle_.phase + "|" + (paused_.load() ? "p" : "r");
    }

    if (contextManager_ != nullptr)
    {
        const context::CandidateEvaluationState evaluation =
            contextManager_->candidateEvaluation(sessionId_);
        summary += "|" + evaluation.state + "|" + std::to_string(evaluation.evaluationCount);
    }

    if (summary == lastNotifiedLifecycle_)
        return;

    lastNotifiedLifecycle_ = summary;
    settings_.lifecycleObserver(sessionId_);
}

void AgentLoop::requestInterruption(const std::string& reason)
{
    std::lock_guard<std::mutex> lock(mutex_);
    interventionReason_ = reason;
}

void AgentLoop::execute()
{
    switch (state)
    {
        case loop::WAIT:
        {
            if (stopped_)
            {
                state = loop::SHUTDOWN;
                break;
            }

            const auto observation = observeHistory();

            observeRestoration();
            releaseHeldRecoveredInvocations();
            maintainContext();
            notifyLifecycle();

            if (observation == HistoryObservation::Failed)
            {
                // The failure is reported truthfully; the loop returns to
                // waiting and examines again on its next opportunity.
            }
            else if (!pendingInvocations_.empty())
            {
                state = loop::DISPATCH;
            }
            else if (deliveryNeeded_ && deliveryReady())
            {
                state = loop::ARRANGE_DELIVERY;
            }
        }

        break;

        case loop::DISPATCH:
        {
            if (stopped_)
            {
                state = loop::SHUTDOWN;
                break;
            }

            if (!pendingInvocations_.empty())
                dispatchNext();

            state = loop::WAIT;
        }

        break;

        case loop::ARRANGE_DELIVERY:
        {
            if (stopped_)
            {
                state = loop::SHUTDOWN;
                break;
            }

            // Pause gates automatic inference delivery. It does not stop other
            // independently executing state machines; tool workers may complete
            // their operations while paused. The arrangement re-checks readiness
            // when it executes, so information withheld after the transition is
            // not delivered.
            if (!paused_ && deliveryReady())
                arrangeDelivery();

            state = loop::WAIT;
        }

        break;

        case loop::SHUTDOWN:
        {
            // Stop settles active and queued work truthfully: cancellation is
            // requested of every dispatched worker. For a bash command the
            // request reaches the session's own execution through the deferred
            // cancellation, so the running command is terminated and a still-
            // queued command is settled truthfully before it executes. The loop
            // does not assert that termination succeeded; those subsystems
            // report what actually happened.
            if (!stopPersistenceSubmitted_)
            {
                std::vector<std::shared_ptr<workers::ToolWorker>> live;

                {
                    std::lock_guard<std::mutex> lock(mutex_);

                    for (const std::weak_ptr<workers::ToolWorker>& weak : spawnedWorkers_)
                        if (std::shared_ptr<workers::ToolWorker> worker = weak.lock())
                            live.push_back(std::move(worker));
                }

                for (const std::shared_ptr<workers::ToolWorker>& worker : live)
                    worker->requestCancellation();

                // The operator's Stop is durable: a stopped session is never
                // resumed by a later engine restart. Engine shutdown does not
                // pass through here and leaves the last lifecycle state as is.
                stopPersistenceSubmitted_ = true;
                shutdownStartedAt_ = std::chrono::steady_clock::now();

                if (store_ != nullptr)
                    persistLifecycle(lifecycleStopped);
            }

            if (store_ != nullptr)
                pollMetadataWrite(lifecycleWrite_, lifecycleMetadataKey);

            const bool lifecycleSettled = store_ == nullptr ||
                (!lifecycleWrite_.operation.submitted() && !lifecycleWrite_.pending);

            // Bounded: an unavailable store never holds the loop open.
            if (lifecycleSettled ||
                std::chrono::steady_clock::now() - shutdownStartedAt_ > std::chrono::seconds(2))
                state = system::FINISHED;
        }

        break;

        case system::SHUTDOWN:
        {
            state = system::FINISHED;
        }

        break;

        case system::ERROR:
        {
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

}