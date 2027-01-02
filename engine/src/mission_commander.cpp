//
// The Mission Commander (Mission 13.2).
//
// An independent registered state machine evaluating and establishing
// continuation obligations. See engine/include/alice/engine/mission_commander.h
// for the governing contract.
//

#include "alice/engine/mission_commander.h"

#include "alice/engine/agent_loop.h"

#include <chrono>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <unordered_map>

#include "alice/engine/json.h"

#include "alice/engine/tool_repetition.h"

namespace alice::engine::commander
{

bool MissionCommanderSettings::validate(std::string& message) const
{
    message.clear();

    if (observationInterval.count() <= 0)
    {
        message = "the commander observation interval must be positive";
        return false;
    }

    if (maximumUnsuccessfulAttempts == 0)
    {
        message = "the unsuccessful-attempt safety bound must be at least one";
        return false;
    }

    return true;
}

namespace
{

std::uint64_t currentMillis()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

// The superseded model-facing names and their valid replacements. The filesystem
// reader (filesystem_read / filesystem.read) and the source reader (source_read /
// source.read) were superseded by the one authoritative native file-reading
// capability offered as file_read / file.read. The superseded filesystem write,
// delete, list and stat operations (filesystem_write, filesystem.delete and their
// kin) and the superseded source editing operations (source_create, source.append,
// source.replace, source.edit and their kin) were consolidated into the file
// namespace's file_write, file_delete, file_list, file_stat, file_edit and
// file_append operations. No implementation exists under the superseded names, so
// a provider rejection of one of them is corrected by naming its replacement
// explicitly. This table is that statement; historical records keep their original
// names untouched.
std::string validReplacementForTool(std::string_view functionName)
{
    static const std::unordered_map<std::string, std::string> replacements = {
        { "filesystem_read", "file_read" },
        { "filesystem.read", "file_read" },
        { "source_read", "file_read" },
        { "source.read", "file_read" },
        { "filesystem_write", "file_write" },
        { "filesystem.write", "file_write" },
        { "filesystem_delete", "file_delete" },
        { "filesystem.delete", "file_delete" },
        { "filesystem_list", "file_list" },
        { "filesystem.list", "file_list" },
        { "filesystem_stat", "file_stat" },
        { "filesystem.stat", "file_stat" },
        { "source_create", "file_write" },
        { "source.create", "file_write" },
        { "source_replace", "file_write" },
        { "source.replace", "file_write" },
        { "source_append", "file_append" },
        { "source.append", "file_append" },
        { "source_edit", "file_edit" },
        { "source.edit", "file_edit" }
    };

    const auto found = replacements.find(std::string(functionName));

    return found == replacements.end() ? std::string() : found->second;
}

}

// ---------------------------------------------------------------------------
// MissionCommanderRegistry
// ---------------------------------------------------------------------------

void MissionCommanderRegistry::publish(const std::string& sessionId,
                                       std::shared_ptr<MissionCommander> commander)
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_[sessionId].commander = commander;
}

void MissionCommanderRegistry::removeSession(const std::string& sessionId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.erase(sessionId);
}

std::shared_ptr<MissionCommander> MissionCommanderRegistry::tryAcquire(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(mutex_);

    const auto found = entries_.find(sessionId);

    return found == entries_.end() ? nullptr : found->second.commander.lock();
}

std::size_t MissionCommanderRegistry::count() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::size_t count = 0;

    for (const auto& entry : entries_)
        if (entry.second.commander.lock() != nullptr)
            ++count;

    return count;
}

// Process-wide discriminator for commander instance identity tags.
std::atomic<std::uint64_t> MissionCommander::instanceCounter{ 0 };

MissionCommander::MissionCommander(std::string sessionId,
                                   std::shared_ptr<session::SessionStore> store,
                                   MissionCommanderSettings settings,
                                   std::shared_ptr<agent::AgentLoop> loop,
                                   queue::OutgoingInferenceQueue* outgoing,
                                   session::NowTracker* nowTracker,
                                   notifications::ChangeDispatcher* changeNotifications,
                                   std::function<void(const protocol::Value&)> notifier)
    : sessionId_(std::move(sessionId)),
      store_(std::move(store)),
      settings_(std::move(settings)),
      loop_(std::move(loop)),
      outgoing_(outgoing),
      nowTracker_(nowTracker),
      notifier_(std::move(notifier)),
      changeDispatcher_(changeNotifications)
{
    state = commander::OBSERVE;
    lastObserveAt_ = std::chrono::steady_clock::now();

    const std::uint64_t millis = static_cast<std::uint64_t>
        (std::chrono::duration_cast<std::chrono::milliseconds>
         (std::chrono::system_clock::now().time_since_epoch()).count());

    instanceTag_ = "commander-" + std::to_string(millis) + "-"
                 + std::to_string(instanceCounter.fetch_add(1) + 1);
}

MissionCommander::~MissionCommander()
{
    if (changeDispatcher_ != nullptr && taskSubscription_ != notifications::subscriptionIdNone)
        changeDispatcher_->unsubscribe(taskSubscription_);
}

std::string MissionCommander::implementationName() const
{
    return "mission-commander";
}

std::string MissionCommander::describeState(StateValue value) const
{
    switch (value)
    {
        case system::INITIALIZING:
            return "initializing";

        case commander::OBSERVE:
            return "observe: examining the persisted setting and the authoritative records for supervisory information";

        case commander::EVALUATE:
            return "evaluate: deciding the continuation obligation from observed settlement, execution and disposition state";

        case commander::ESTABLISH:
            return "establish: committing the supervisor continuation record through the existing session boundary";

        case commander::SHUTDOWN:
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

std::chrono::milliseconds MissionCommander::executionWait() const
{
    return settings_.observationInterval;
}

bool MissionCommander::setAutoContinue(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);

    // The setting is applied immediately, without an engine restart, and is
    // owned by the engine session.
    autoContinueEnabled_ = enabled;
    autoContinueSetByOperator_ = true;

    if (store_ == nullptr)
    {
        autoContinuePersisted_ = false;
        notify("auto-continue", [enabled] {
            protocol::Value detail = protocol::Value::object();
            detail.setMember("enabled", protocol::Value::boolean(enabled));
            return detail;
        }());
        return false;
    }

    persistOwner_ = "commander-persist-" + sessionId_ + "-"
                 + std::to_string(++persistSubmitCount_);

    persistSubmission_ = store_->setSessionMetadata(sessionId_, "auto_continue",
                                                   enabled ? "true" : "false", persistOwner_);

    persistSubmitted_ = persistSubmission_.submitted();
    autoContinuePersisted_ = persistSubmitted_;

    notify("auto-continue", [&] {
        protocol::Value detail = protocol::Value::object();
        detail.setMember("enabled", protocol::Value::boolean(enabled));
        detail.setMember("persisted", protocol::Value::boolean(autoContinuePersisted_));
        return detail;
    }());

    return persistSubmitted_;
}

bool MissionCommander::autoContinue() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return autoContinueEnabled_;
}

void MissionCommander::requestOperatorContinuation()
{
    operatorRequestPending_.store(true);
}

CommanderStatus MissionCommander::status() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    CommanderStatus status;

    status.sessionId = sessionId_;
    status.autoContinue = autoContinueEnabled_;
    status.autoContinuePersisted = autoContinuePersisted_;
    status.missionComplete = missionComplete_;
    status.awaitingOperator = awaitingOperator_;
    status.dispositionSupersedeSeq = dispositionSupersedeSeq_;
    status.dispositionSupersessionLoaded = dispositionSupersessionLoaded_;
    status.dispositionSupersessionPersisted = dispositionSupersessionPersisted_;
    status.dispositionSupersessionError = dispositionSupersessionError_;
    status.lastTerminationCondition = lastTerminationCondition_;
    status.lastDisposition = lastDisposition_;
    status.lastDecision = lastDecision_;
    status.lastProvenance = lastProvenance_;
    status.refusalReason = refusalReason_;
    status.unsuccessfulAttempts = unsuccessfulAttempts_;
    status.consecutiveNoNewEvidenceCount = consecutiveNoNewEvidenceCount_;
    status.interventionLevel = interventionLevel_;
    status.interventionRecoveries = interventionRecoveries_;
    status.outstandingObligationId = outstandingObligationId_;
    status.suspensionReason = suspensionReason_;
    status.outstandingTaskCount = outstandingTaskCount_;
    status.lastTaskTransition = lastTaskTransition_;
    status.records = records_;

    return status;
}

void MissionCommander::loadPersistedSetting()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if (store_ == nullptr)
    {
        // Absence stays absence: the setting takes its documented default.
        metadataLoaded_ = true;
        return;
    }

    if (!metadataSubmitted_)
    {
        metadataOwner_ = "commander-meta-" + sessionId_ + "-"
                     + std::to_string(++metadataSubmitCount_);

        metadataFetch_ = store_->getSessionMetadata(sessionId_, "auto_continue", metadataOwner_);
        metadataSubmitted_ = metadataFetch_.submitted();

        if (!metadataSubmitted_)
        {
            // The persisted setting could not be observed; absence stays
            // absence and the default stands. The failure is reported.
            metadataLoaded_ = true;
            refusalReason_ = "the persisted setting could not be observed: " +
                             metadataFetch_.failureMessage;
            return;
        }

        return;
    }

    database::CompletedOperation record;

    if (!store_->scope()->takeCompletedFor(metadataOwner_, record))
        return;

    metadataSubmitted_ = false;
    metadataLoaded_ = true;

    if (record.status != database::OperationStatus::Succeeded ||
        metadataFetch_.outcome == nullptr || !metadataFetch_.outcome->succeeded)
        return;

    // An operator setting applied while the load was in flight is never
    // overwritten by the persisted value.
    if (autoContinueSetByOperator_)
        return;

    if (metadataFetch_.outcome->found)
        autoContinueEnabled_ = metadataFetch_.outcome->value == "true";
}

void MissionCommander::observePersistCompletion()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if (!persistSubmitted_)
        return;

    database::CompletedOperation record;

    if (!store_->scope()->takeCompletedFor(persistOwner_, record))
        return;

    persistSubmitted_ = false;

    autoContinuePersisted_ = record.status == database::OperationStatus::Succeeded &&
                             persistSubmission_.outcome != nullptr &&
                             persistSubmission_.outcome->succeeded;
}

// Establish the subscription to the existing committed-change notifications
// for the session's task records. The commander is an ordinary consumer:
// publication never waits for it, and no parallel task database or task
// manager exists.
void MissionCommander::establishTaskSubscription()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if (changeDispatcher_ == nullptr || taskSubscription_ != notifications::subscriptionIdNone)
        return;

    notifications::SubscriptionInterest interest;
    interest.scopeName = store_ != nullptr ? store_->scopeName() : std::string();
    interest.categories = { "session_todos" };

    std::string message;

    taskSubscription_ = changeDispatcher_->subscribe("mission-commander-" + sessionId_,
                                                    interest, 32, message);

    if (taskSubscription_ == notifications::subscriptionIdNone)
    {
        // The registration refusal is reported, never accommodated: the
        // authoritative task table remains discoverable through ordinary
        // database examination during recovery.
        refusalReason_ = "the task-change subscription could not be registered: " + message;
    }
}

// Observe task indications and refresh the view from the authoritative task
// table. An indication is a hint, never authoritative content; the refresh is
// submitted through the existing persistence boundary and never blocks. The
// initial authoritative examination happens once, so tasks committed before
// this instance exist are observed without any invented state.
void MissionCommander::observeTasks()
{
    if (store_ == nullptr || changeDispatcher_ == nullptr)
        return;

    std::lock_guard<std::mutex> lock(mutex_);

    if (taskSubscription_ == notifications::subscriptionIdNone)
        return;

    std::vector<notifications::ChangeNotification> indications;

    if (changeDispatcher_->takeNotifications(taskSubscription_, indications, 16))
    {
        taskRefreshNeeded_ = true;
        changeDispatcher_->clearRefreshRequired(taskSubscription_);
    }

    if (!taskRefreshNeeded_ && !taskInitialScanned_)
    {
        taskRefreshNeeded_ = true;
        taskInitialScanned_ = true;
    }

    if (!taskRefreshNeeded_)
        return;

    if (taskSubmitted_)
    {
        database::CompletedOperation record;

        if (!store_->scope()->takeCompletedFor(taskOwner_, record))
            return;

        taskSubmitted_ = false;
        taskRefreshNeeded_ = false;

        if (record.status != database::OperationStatus::Succeeded ||
            taskFetch_.outcome == nullptr || !taskFetch_.outcome->succeeded)
            return;

        processObservedTasks(taskFetch_.outcome->todos);
        taskFetch_.outcome = nullptr;
        return;
    }

    taskOwner_ = "commander-tasks-" + sessionId_ + "-"
              + std::to_string(++taskSubmitCount_);

    taskFetch_ = store_->listTodos(sessionId_, taskOwner_);
    taskSubmitted_ = taskFetch_.submitted();

    if (!taskSubmitted_)
        taskRefreshNeeded_ = false;
}

// Observed task state. Transitions are recorded as commander diagnostics;
// arbitrary task mutations alone are never demonstrated mission progress, so
// the supervisory non-progress counter is not reset here. Outstanding tasks
// inform whether further work stands outstanding; task state never decides
// mission completion.
void MissionCommander::processObservedTasks(const std::vector<session::TodoRecord>& todos)
{
    std::size_t outstanding = 0;

    for (const session::TodoRecord& todo : todos)
    {
        const bool settled = todo.status == "completed" || todo.status == "cancelled";

        if (!settled)
            ++outstanding;

        const auto found = taskStates_.find(todo.id);

        if (found != taskStates_.end() && found->second != todo.status)
        {
            lastTaskTransition_ = todo.id + ": " + found->second + " -> " + todo.status;

            CommanderRecord recordEntry;
            recordEntry.atMs = currentMillis();
            recordEntry.decision = "task transition observed";
            recordEntry.provenance = "session";
            recordEntry.reason = lastTaskTransition_;
            recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
            addRecord(recordEntry);
        }

        taskStates_[todo.id] = todo.status;
    }

    outstandingTaskCount_ = outstanding;
}

MissionCommander::HistoryObservation MissionCommander::observeHistory()
{
    if (store_ == nullptr)
        return HistoryObservation::Failed;

    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastObserveAt_);

    // An outstanding observation is checked for its completion on every
    // opportunity first; the polling interval only governs when a fresh
    // observation is submitted after the previous one settled.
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
                return HistoryObservation::Failed;

            processObservedRecords(history_.outcome->records);
            history_.outcome = nullptr;

            return HistoryObservation::Observed;
        }

        // A slow observation is awaited, never abandoned and resubmitted:
        // abandoning queued work under load multiplies it until no
        // observation completes for its submitter.
        if (outstanding)
            return HistoryObservation::Pending;

        if (elapsed < settings_.observationInterval)
            return HistoryObservation::Pending;
    }

    historyOwner_ = "commander-history-" + sessionId_ + "-"
                 + std::to_string(++historySubmitCount_);

    history_ = store_->fetchHistory(sessionId_, observedSeq_, std::string(), 256, historyOwner_);
    lastObserveAt_ = now;

    if (!history_.submitted())
        return HistoryObservation::Failed;

    return HistoryObservation::Pending;
}

// The non-progress correction's bounded recent-acquisition accounting.
// The helpers run under the commander's own mutex, held by
// processObservedRecords; nothing blocks and no information is invented.
MissionCommander::AcquisitionQuery MissionCommander::mostRecentAcquisitionFor(
    const std::string& identity) const
{
    AcquisitionQuery query;

    for (const ObservedAcquisition& acquisition : observedAcquisitions_)
    {
        if (acquisition.identity != identity)
            continue;

        if (!query.established || acquisition.seq > query.seq)
        {
            query.established = true;
            query.seq = acquisition.seq;
            query.content = acquisition.content;
        }
    }

    return query;
}

void MissionCommander::retainPendingAcquisition(const std::string& invocationId,
                                                std::int64_t seq, const std::string& identity)
{
    if (identity.empty())
        return;

    PendingAcquisitionStanding standing;
    standing.invocationId = invocationId;
    standing.seq = seq;
    standing.identity = identity;

    pendingAcquisitions_.push_back(standing);

    // Bounded accounting: the oldest entries are dropped when full.
    while (pendingAcquisitions_.size() > acquisitionAccountingCapacity)
        pendingAcquisitions_.erase(pendingAcquisitions_.begin());
}

void MissionCommander::retainObservedAcquisition(const std::string& identity,
                                                 std::int64_t seq, const std::string& content)
{
    ObservedAcquisition acquisition;
    acquisition.identity = identity;
    acquisition.seq = seq;
    acquisition.content = content;

    observedAcquisitions_.push_back(acquisition);

    while (observedAcquisitions_.size() > acquisitionAccountingCapacity)
        observedAcquisitions_.erase(observedAcquisitions_.begin());
}

void MissionCommander::decideAcquisitionStanding(const session::SessionRecord& record)
{
    // The correlated result of a pending complete acquisition decides its
    // standing: identical committed content to the most recent acquisition of
    // the same meaningful identity acquired no meaningful new evidence;
    // genuinely different content is demonstrated progress.
    for (auto position = pendingAcquisitions_.begin();
         position != pendingAcquisitions_.end(); ++position)
    {
        if (position->invocationId != record.parentId)
            continue;

        const std::string identity = position->identity;
        pendingAcquisitions_.erase(position);

        // A refusal that states nothing was executed commits no acquisition:
        // its standing is neither progress nor repetition. The intervention
        // marker is the authoritative fact.
        json::Document document;
        std::string parseMessage;

        if (json::Document::parse(record.payload, document, parseMessage))
        {
            const json::Node* data = document.root().member("data");

            if (data != nullptr)
            {
                const json::Node* intervention = data->member("intervention");

                if (intervention != nullptr)
                {
                    std::string marker;
                    intervention->asString(marker, parseMessage);

                    if (marker == "tool-repetition-refused")
                        return;
                }
            }
        }

        const AcquisitionQuery previous = mostRecentAcquisitionFor(identity);

        retainObservedAcquisition(identity, record.seq, record.content);

        if (previous.established && previous.content == record.content)
        {
            // A repeated acquisition that committed the same result: no
            // meaningful new evidence. The progress standing is not reset;
            // the run is accounted and recorded truthfully.
            ++consecutiveNoNewEvidenceCount_;

            CommanderRecord recordEntry;
            recordEntry.atMs = currentMillis();
            recordEntry.decision = "non-progress repetition observed";
            recordEntry.provenance = "session";
            recordEntry.reason =
                "a complete tool acquisition committed the same result as the most"
                " recent acquisition of its meaningful identity; successful execution"
                " is not demonstrated mission progress";
            recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
            addRecord(recordEntry);

            return;
        }

        // The acquisition genuinely acquired new information: demonstrated
        // progress. The non-progress counter is reset only here, on an explicit
        // disposition or on an operator direction — never merely because another
        // inference request completed.
        lastProgressSeq_ = record.seq;
        unsuccessfulAttempts_ = 0;
        suspensionReason_.clear();
        consecutiveNoNewEvidenceCount_ = 0;
        if (interventionLevel_ != InterventionLevel::None)
        {
            interventionRecoveries_.push_back(
                InterventionRecovery{interventionLevel_, true, record.seq});
            interventionLevel_ = InterventionLevel::None;
            repetitionInterventionCounts_.clear();
        }

        return;
    }
}

void MissionCommander::processObservedRecords(const std::vector<session::SessionRecord>& records)
{
    std::lock_guard<std::mutex> lock(mutex_);

    for (const session::SessionRecord& record : records)
    {
        if (record.seq > observedSeq_)
            observedSeq_ = record.seq;

        if (processedRecordIds_.count(record.id) != 0)
            continue;

        processedRecordIds_.insert(record.id);

        if (record.kind == session::recordUserMessage ||
            record.kind == session::recordMissionInstruction)
        {
            // A supervisor-committed obligation is this mechanism's own record.
            // It is never operator authorship and is never re-interpreted as a
            // genuine operator direction.
            if (record.id.rfind(obligationPrefix, 0) == 0)
                continue;

            // A user message committed by an inference request carries the
            // request identity; an operator direction carries none.

            // An operator direction is demonstrated progress and ends awaiting-
            // operator state: the operator has responded. A prior mission
            // disposition is superseded by new operator direction: completion
            // signifies the completion of an assignment, not of the session, so
            // the session remains reusable for further operator-directed work.
            // Explicit pause and stop are untouched here; they remain the
            // operator's own lifecycle controls and are never superseded.
            if (record.requestId.empty() && !record.content.empty())
            {
                lastProgressSeq_ = record.seq;
                unsuccessfulAttempts_ = 0;
                suspensionReason_.clear();
                consecutiveNoNewEvidenceCount_ = 0;

                // Genuine operator direction is durable supersession too: the
                // watermark advances so a later engine restart never re-establishes
                // the superseded standing state from a history replay. The advance is
                // monotonic: a direction replayed from an earlier position never lowers
                // a watermark established by a later authorized operator action, so
                // replay silently reverses nothing.
                const bool superseded = awaitingOperator_ || missionComplete_; 
                awaitingOperator_ = false;
                missionComplete_ = false;
                if (record.seq > dispositionSupersedeSeq_)
                    dispositionSupersedeSeq_ = record.seq;

                if (superseded)
                {
                    lastDisposition_.clear();
                    lastDecision_ = "operator direction supersedes the prior mission";
                    lastProvenance_ = "operator";

                    CommanderRecord recordEntry;
                    recordEntry.atMs = currentMillis();
                    recordEntry.decision = lastDecision_;
                    recordEntry.provenance = "operator";
                    recordEntry.reason =
                        "a prior mission completion or awaiting-operator disposition was"
                        " superseded by operator direction; the session remains reusable"
                        " for further operator-directed work";
                    recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
                    addRecord(recordEntry);
                }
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

            std::string operation;
            bool complete = false;

            if (const json::Node* node = root.member("operation"))
                node->asString(operation, parseMessage);
            if (const json::Node* node = root.member("complete"))
                node->asBoolean(complete, parseMessage);

            // The authoritative execution fact: this request carried tool
            // invocations. It decides the termination condition; response
            // phrases never do.
            if (!record.requestId.empty())
                requestsWithToolCalls_.insert(record.requestId);

            if (!complete)
                continue;

            if (operation == dispositionOperation)
                dispositionInvocations_.insert(record.id);

            // The non-progress correction: successful execution is not evidence
            // of mission progress. The invocation's meaningful acquisition
            // identity — incidental retrieval and presentation parameters
            // excluded, exactly as the repetition admission boundary
            // canonicalizes them — decides whether its standing is already
            // known. An identity with no recently observed committed result
            // stands as demonstrated progress at execution, exactly as before.
            // An identity whose most recent acquisition already stands a
            // committed result defers its standing to its correlated result's
            // actual committed content, so a superficial argument change never
            // resets detection of the same ongoing repetition.
            std::string identity;

            if (const json::Node* arguments = root.member("arguments"))
            {
                const std::string argumentsText = arguments->serialize();
                identity = workers::ToolRepetitionGuard::canonicalMeaningfulArgumentsJson(
                    argumentsText);
            }

            if (identity.empty() || !mostRecentAcquisitionFor(identity).established)
            {
                lastProgressSeq_ = record.seq;
                unsuccessfulAttempts_ = 0;
                suspensionReason_.clear();
            }

            retainPendingAcquisition(record.id, record.seq, identity);

            continue;
        }

        if (record.kind == session::recordToolResult && !record.parentId.empty())
        {
            // The non-progress correction: the correlated result decides the
            // acquisition's standing before any disposition interpretation.
            decideAcquisitionStanding(record);

            if (dispositionInvocations_.count(record.parentId) == 0)
                continue;

            // The committed disposition: the capability's result carries the
            // disposition the model was given. The commander interprets it.
            json::Document document;
            std::string parseMessage;

            std::string disposition;
            std::string reason;

            if (json::Document::parse(record.content, document, parseMessage))
            {
                const json::Node& root = document.root();

                if (const json::Node* node = root.member("disposition"))
                    node->asString(disposition, parseMessage);
                if (const json::Node* node = root.member("reason"))
                    node->asString(reason, parseMessage);
            }

            applyDisposition(disposition, reason, record.seq);
            continue;
        }

        if (record.kind == session::recordEvent)
        {
            json::Document document;
            std::string parseMessage;

            if (!json::Document::parse(record.payload, document, parseMessage))
                continue;

            const json::Node& root = document.root();

            bool succeeded = false;
            std::string finishReason;

            if (const json::Node* node = root.member("succeeded"))
                node->asBoolean(succeeded, parseMessage);
            if (const json::Node* node = root.member("finishReason"))
                node->asString(finishReason, parseMessage);

            // The outstanding obligation's inference request settled when a
            // newer authoritative settlement is observed. Its standing is
            // decided by demonstrated progress since establishment, never by
            // the settlement itself.
            if (!outstandingObligationId_.empty() && record.seq > obligationSeq_)
            {
                if (lastProgressSeq_ > obligationSeq_)
                {
                    // Meaningful progress was established; the counter already
                    // stands reset.
                }
                else
                {
                    ++unsuccessfulAttempts_;

                    if (unsuccessfulAttempts_ >= settings_.maximumUnsuccessfulAttempts)
                    {
                        suspensionReason_ = "supervisory continuation suspended: the safety bound of " +
                            std::to_string(settings_.maximumUnsuccessfulAttempts) +
                            " consecutive unsuccessful continuation attempts was reached without demonstrated progress";

                        CommanderRecord recordEntry;
                        recordEntry.atMs = currentMillis();
                        recordEntry.terminationCondition = lastTerminationCondition_;
                        recordEntry.decision = "automatic continuation suspended";
                        recordEntry.provenance = "automatic";
                        recordEntry.reason = suspensionReason_;
                        recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
                        recordEntry.suspensionReason = suspensionReason_;
                        addRecord(recordEntry);

                        notify("suspended", [&] {
                            protocol::Value detail = protocol::Value::object();
                            detail.setMember("reason", protocol::Value::text(suspensionReason_));
                            detail.setMember("unsuccessfulAttempts", protocol::Value::integer(
                                static_cast<std::int64_t>(unsuccessfulAttempts_)));
                            return detail;
                        }());
                    }
                }

                outstandingObligationId_.clear();
            }

            if (!succeeded)
                continue;

            // The corrective instruction stands outstanding until a newer
            // authoritative settlement carries it. A successful settlement
            // retires its outstanding standing; the occurrence identities
            // already observed keep it from ever being injected repeatedly.
            if (!outstandingCorrectiveObligationId_.empty() && record.seq > correctiveSeq_)
                outstandingCorrectiveObligationId_.clear();

            // An otherwise terminal response: a successful authoritative
            // settlement that carried no tool invocations. Particular phrases
            // in the response text never decide this; the settlement and the
            // execution records decide.
            if (requestsWithToolCalls_.count(record.requestId) == 0)
            {
                terminalObserved_ = true;
                terminalConsumed_ = false;
                lastTerminationCondition_ = "settled without tool invocations (finishReason: " +
                    (finishReason.empty() ? std::string("unreported") : finishReason) + ")";
            }
        }
    }
}

void MissionCommander::decide()
{
    if (operatorRequestPending_.load())
    {
        // A deferred request stands pending until progression resumes; a
        // refused request is cleared with its reported reason.
        const Establishment establishment =
            establishContinuation(Provenance::Operator, "operator continuation request");
        if (establishment != Establishment::Deferred)
            operatorRequestPending_.store(false);
        return;
    }

    if (!terminalObserved_ || terminalConsumed_)
        return;

    if (!autoContinueEnabled_)
    {
        // Disabling Auto-continue prevents unattended supervisory continuation;
        // ordinary tool execution and result delivery are untouched.
        terminalConsumed_ = true;
        refusalReason_ = "automatic continuation refused: auto-continue is disabled for this session";

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.terminationCondition = lastTerminationCondition_;
        recordEntry.decision = "continuation refused";
        recordEntry.provenance = "automatic";
        recordEntry.reason = refusalReason_;
        recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
        addRecord(recordEntry);
        return;
    }

    if (missionComplete_)
    {
        terminalConsumed_ = true;
        refusalReason_ = "automatic continuation refused: the mission is explicitly complete";

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.terminationCondition = lastTerminationCondition_;
        recordEntry.disposition = dispositionComplete;
        recordEntry.decision = "continuation refused";
        recordEntry.provenance = "automatic";
        recordEntry.reason = refusalReason_;
        recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
        addRecord(recordEntry);
        return;
    }

    if (awaitingOperator_)
    {
        terminalConsumed_ = true;
        refusalReason_ = "automatic continuation refused: the session awaits operator input"
            " (await_operator disposition committed at sequence "
            + std::to_string(dispositionSeq_) + ")";

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.terminationCondition = lastTerminationCondition_;
        recordEntry.disposition = dispositionAwaitOperator;
        recordEntry.decision = "continuation refused";
        recordEntry.provenance = "automatic";
        recordEntry.reason = refusalReason_;
        recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
        addRecord(recordEntry);
        return;
    }

    establishContinuation(Provenance::Automatic, lastTerminationCondition_);
}

MissionCommander::Establishment MissionCommander::establishContinuation(Provenance provenance, const std::string& cause)
{
    std::lock_guard<std::mutex> lock(mutex_);

    const agent::AgentStatus loopStatus = loop_ != nullptr ? loop_->status() : agent::AgentStatus();

    // Operator stop ends progression entirely; it is never continued around.
    if (loop_ != nullptr && loopStatus.stopped)
    {
        terminalConsumed_ = true;
        refusalReason_ = "continuation refused: the agent loop is stopped";

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.terminationCondition = lastTerminationCondition_;
        recordEntry.decision = "continuation refused";
        recordEntry.provenance = provenance == Provenance::Automatic ? "automatic" : "operator";
        recordEntry.reason = refusalReason_;
        recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
        addRecord(recordEntry);
        return Establishment::Refused;
    }

    // Operator pause defers establishment: the obligation stands pending and
    // is established when progression resumes. It is never delivered around
    // the operator's pause.
    if (loopStatus.paused)
        return Establishment::Deferred;

    // Outstanding tool invocations and result-delivery obligations gate
    // establishment: the loop's own execution settles them first.
    if (!loopStatus.pendingInvocationIds.empty() || !loopStatus.pendingResultIds.empty())
        return Establishment::Deferred;

    // Outstanding inference requests gate establishment: no simultaneous
    // inference request is established for the same autonomous agent loop.
    if (outgoing_ != nullptr && outgoing_->pendingCount() > 0)
        return Establishment::Deferred;

    if (nowTracker_ != nullptr)
    {
        const std::optional<session::SessionNow> now = nowTracker_->snapshot(sessionId_);

        if (now.has_value())
            for (const session::NowRequest& request : now->requests)
                if (!request.terminal)
                    return Establishment::Deferred;
    }

    // A duplicate continuation obligation is never established while one
    // stands outstanding.
    if (!outstandingObligationId_.empty())
    {
        terminalConsumed_ = true;
        refusalReason_ = "continuation refused: a continuation obligation is already outstanding";

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.terminationCondition = lastTerminationCondition_;
        recordEntry.decision = "continuation refused";
        recordEntry.provenance = provenance == Provenance::Automatic ? "automatic" : "operator";
        recordEntry.reason = refusalReason_;
        recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
        recordEntry.obligationId = outstandingObligationId_;
        addRecord(recordEntry);
        return Establishment::Refused;
    }

    // The configured safety bound: automatic continuation suspends with a
    // clear diagnostic reason when it is reached.
    if (unsuccessfulAttempts_ >= settings_.maximumUnsuccessfulAttempts)
    {
        terminalConsumed_ = true;

        if (suspensionReason_.empty())
            suspensionReason_ = "supervisory continuation suspended: the safety bound of " +
                std::to_string(settings_.maximumUnsuccessfulAttempts) +
                " consecutive unsuccessful continuation attempts was reached without demonstrated progress";

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.terminationCondition = lastTerminationCondition_;
        recordEntry.decision = "automatic continuation suspended";
        recordEntry.provenance = provenance == Provenance::Automatic ? "automatic" : "operator";
        recordEntry.reason = suspensionReason_;
        recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
        recordEntry.suspensionReason = suspensionReason_;
        addRecord(recordEntry);

        notify("suspended", [&] {
            protocol::Value detail = protocol::Value::object();
            detail.setMember("reason", protocol::Value::text(suspensionReason_));
            detail.setMember("unsuccessfulAttempts", protocol::Value::integer(
                static_cast<std::int64_t>(unsuccessfulAttempts_)));
            return detail;
        }());
        return Establishment::Refused;
    }

    // The obligation identity carries this instance's own tag, so an identity
    // is never reused across commander recreations.
    pendingObligationId_ = std::string(obligationPrefix) + sessionId_ + "-"
                        + instanceTag_ + "-" + std::to_string(++obligationSeqCounter_);

    pendingObligationProvenance_ = provenance == Provenance::Model ? "model"
                                 : provenance == Provenance::Automatic ? "automatic"
                                                                      : "operator";

    pendingObligationCause_ = cause;

    // The supervisor record is an existing mission instruction whose role is
    // "supervisor": it is distinguishable from genuine operator messages and
    // never fabricates user authorship. AgentLoop observes it as ordinary
    // eligible information and arranges its delivery through the one outgoing
    // inference queue, unaware of why the obligation was established.
    pendingObligationContent_ = provenance == Provenance::Operator
        ? "The operator explicitly requested "
          "continuation. Continue the outstanding mission work."
        : " Continue the outstanding "
          "work, or state an explicit mission disposition (continue, complete, await_operator) "
          "through the mission.disposition capability.";

    obligationPending_ = true;
    return Establishment::Established;
}

bool MissionCommander::settleObligation()
{
    std::lock_guard<std::mutex> lock(mutex_);

    if (!obligationPending_)
        return true;

    if (store_ == nullptr)
    {
        obligationPending_ = false;
        refusalReason_ = "the continuation obligation could not be committed: "
                         "the session store is unavailable";

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.decision = "continuation refused";
        recordEntry.provenance = "automatic";
        recordEntry.reason = refusalReason_;
        addRecord(recordEntry);
        return true;
    }

    if (!obligationSubmitted_)
    {
        obligationOwner_ = "commander-obligation-" + sessionId_ + "-"
                      + std::to_string(++obligationSubmitCount_);

        protocol::Value payload = protocol::Value::object();
        payload.setMember("provenance", protocol::Value::text(pendingObligationProvenance_));
        payload.setMember("cause", protocol::Value::text(pendingObligationCause_));
        payload.setMember("obligationId", protocol::Value::text(pendingObligationId_));

        obligationSubmission_ = store_->appendRecord(sessionId_, pendingObligationId_,
            session::recordMissionInstruction, supervisorRole, "", "",
            pendingObligationContent_, payload.serialize(), obligationOwner_);

        obligationSubmitted_ = obligationSubmission_.submitted();

        if (!obligationSubmitted_)
        {
            obligationPending_ = false;
            refusalReason_ = "the continuation obligation could not be committed: "
                          + obligationSubmission_.failureMessage;

            CommanderRecord recordEntry;
            recordEntry.atMs = currentMillis();
            recordEntry.decision = "continuation refused";
            recordEntry.provenance = pendingObligationProvenance_;
            recordEntry.reason = refusalReason_;
            addRecord(recordEntry);
            return true;
        }

        // The commitment is observed on a later opportunity.
        return false;
    }

    database::CompletedOperation record;

    if (!store_->scope()->takeCompletedFor(obligationOwner_, record))
        return false;

    obligationSubmitted_ = false;
    obligationPending_ = false;

    const bool succeeded = record.status == database::OperationStatus::Succeeded &&
                          obligationSubmission_.outcome != nullptr &&
                          obligationSubmission_.outcome->succeeded;

    if (!succeeded)
    {
        refusalReason_ = "the continuation obligation could not be committed: "
                      + (obligationSubmission_.outcome != nullptr &&
                         !obligationSubmission_.outcome->message.empty()
                            ? obligationSubmission_.outcome->message : record.message);

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.decision = "continuation refused";
        recordEntry.provenance = pendingObligationProvenance_;
        recordEntry.reason = refusalReason_;
        addRecord(recordEntry);
        return true;
    }

    outstandingObligationId_ = pendingObligationId_;
    obligationSeq_ = obligationSubmission_.outcome->seq;

    lastDecision_ = "continuation obligation established";
    lastProvenance_ = pendingObligationProvenance_;

    CommanderRecord recordEntry;
    recordEntry.atMs = currentMillis();
    recordEntry.terminationCondition = lastTerminationCondition_;
    recordEntry.decision = lastDecision_;
    recordEntry.provenance = lastProvenance_;
    recordEntry.reason = pendingObligationCause_;
    recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
    recordEntry.obligationId = outstandingObligationId_;
    addRecord(recordEntry);

    notify("continuation-established", [&] {
        protocol::Value detail = protocol::Value::object();
        detail.setMember("obligationId", protocol::Value::text(outstandingObligationId_));
        detail.setMember("provenance", protocol::Value::text(lastProvenance_));
        detail.setMember("cause", protocol::Value::text(pendingObligationCause_));
        return detail;
    }());

    // The terminal observation is consumed by this establishment.
    if (pendingObligationProvenance_ == "automatic")
        terminalConsumed_ = true;

    pendingObligationId_.clear();
    pendingObligationProvenance_.clear();
    pendingObligationCause_.clear();
    pendingObligationContent_.clear();

    return true;
}

void MissionCommander::observeOperatorResume()
{
    if (loop_ == nullptr)
        return;
    const agent::AgentStatus loopStatus = loop_->status();
    // One acquisition only. mutex_ is not recursive: acquiring it twice on one
    // thread blocks that thread permanently, and every other observer of this
    // commander then blocks forever. The observed count is read under this
    // acquisition and the supersession is applied under the same one through the
    // already-locked helper.
    std::lock_guard<std::mutex> lock(mutex_);

    // An explicit operator Resume is a discrete operator event, not a persistent
    // authorization to continue. It is applied exactly once, when the loop's count
    // actually advances. Every later observation cycle observes the same count and
    // supersedes nothing, so a previous Resume never reaches a disposition that was
    // established afterwards. Pause, stop and cancel never advance the count, and
    // neither notification delivery, history replay nor engine restoration advances
    // it: the count is this instance's own observation of the operator's action and
    // stands at zero for a newly established instance.
    const std::int64_t observedCount = loopStatus.operatorResumeCount;

    if (observedCount <= observedOperatorResumeCount_)
    {
        observedOperatorResumeCount_ = observedCount;
        return;
    }

    observedOperatorResumeCount_ = observedCount;

    // The supersession boundary is the superseded disposition's own committed
    // sequence — the boundary of the operator action — never this instance's
    // observation position, which can sit arbitrarily later than the action and
    // would wrongly supersede a disposition established between the action and its
    // observation. Only a standing awaiting-operator disposition is applicable:
    // a completed mission disposition is not superseded by a Resume.
    if (!awaitingOperator_ || dispositionSeq_ <= dispositionSupersedeSeq_)
        return;

    applyDispositionSupersession(dispositionSeq_);
}

// Loads the durable disposition supersession watermark through the existing
// persistence boundary. It never blocks, and absence is reported as absence.
void MissionCommander::loadDispositionSupersession()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (store_ == nullptr)
    {
        dispositionSupersessionLoaded_ = true;
        return;
    }
    if (!supersedeFetchSubmitted_)
    {
        supersedeFetchOwner_ = "commander-supersede-" + sessionId_ + "-"
                             + std::to_string(++supersedeFetchCount_);
        supersedeFetch_ = store_->getSessionMetadata(sessionId_, dispositionSupersessionKey,
                                                    supersedeFetchOwner_);
        supersedeFetchSubmitted_ = supersedeFetch_.submitted();
        if (!supersedeFetchSubmitted_)
        {
            dispositionSupersessionLoaded_ = true;
            dispositionSupersessionPersisted_ = false;
            dispositionSupersessionError_ = "the durable disposition supersession "
                "could not be observed: " + supersedeFetch_.failureMessage;
        }
        return;
    }
    database::CompletedOperation record;
    if (!store_->scope()->takeCompletedFor(supersedeFetchOwner_, record))
        return;
    supersedeFetchSubmitted_ = false;
    dispositionSupersessionLoaded_ = true;
    if (record.status != database::OperationStatus::Succeeded ||
        supersedeFetch_.outcome == nullptr || !supersedeFetch_.outcome->succeeded ||
        !supersedeFetch_.outcome->found)
        return;
    dispositionSupersedeSeq_ = std::atoll(supersedeFetch_.outcome->value.c_str());
    if (dispositionSupersedeSeq_ < 0)
        dispositionSupersedeSeq_ = 0;
}

// Observes the persisted watermark's completion and reports its failure truthfully.
void MissionCommander::observeDispositionSupersessionCompletion()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!supersedePersistSubmitted_)
        return;
    database::CompletedOperation record;
    if (!store_->scope()->takeCompletedFor(supersedePersistOwner_, record))
        return;
    supersedePersistSubmitted_ = false;
    dispositionSupersessionPersisted_ =
        record.status == database::OperationStatus::Succeeded &&
        supersedePersist_.outcome != nullptr && supersedePersist_.outcome->succeeded;
    if (!dispositionSupersessionPersisted_)
        dispositionSupersessionError_ =
            "the durable disposition supersession could not be persisted; "
            "the supersession stands in this instance only";
}

// Applies the durable supersession watermark immediately and persists it. The
// authoritative history is untouched: no chat message is committed and no
// operator direction is fabricated.
//
// This entry point acquires mutex_ itself. Callers that already hold it use
// applyDispositionSupersession(); acquiring a non-recursive std::mutex twice on
// one thread blocks permanently rather than recursing.
void MissionCommander::commitDispositionSupersession(std::int64_t seq)
{
    std::lock_guard<std::mutex> lock(mutex_);
    applyDispositionSupersession(seq);
}

// The same supersession applied under an acquisition the caller already holds.
// Requires mutex_ held.
void MissionCommander::applyDispositionSupersession(std::int64_t seq)
{
    if (seq <= dispositionSupersedeSeq_)
        return;
    dispositionSupersedeSeq_ = seq;
    // The superseded awaiting-operator standing ends. A completed mission
    // disposition is deliberately not superseded here: completion signifies the
    // completion of an assignment and stands until the operator gives genuine
    // new direction.
    const bool supersededAwaiting = awaitingOperator_;
    if (supersededAwaiting)
    {
        awaitingOperator_ = false;
        terminalConsumed_ = false;
        refusalReason_.clear();
    }
    CommanderRecord recordEntry;
    recordEntry.atMs = currentMillis();
    recordEntry.decision = supersededAwaiting
        ? "explicit operator resume supersedes the awaiting-operator disposition"
        : "explicit operator resume recorded durably";
    recordEntry.provenance = "operator";
    recordEntry.reason = "the operator explicitly resumed progression, superseding the"
        " disposition committed at its own sequence "
        + std::to_string(seq) + ". No chat message was committed and no operator "
        "direction was fabricated. A completed mission disposition is not "
        "superseded by a resume.";
    recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
    addRecord(recordEntry);
    notify("disposition-superseded", [&] {
        protocol::Value detail = protocol::Value::object();
        detail.setMember("supersedeSeq", protocol::Value::integer(seq));
        detail.setMember("supersededAwaitingOperator",
                         protocol::Value::boolean(supersededAwaiting));
        detail.setMember("persisted", protocol::Value::boolean(false));
        return detail;
    }());
    if (store_ == nullptr)
    {
        dispositionSupersessionPersisted_ = false;
        dispositionSupersessionError_ =
            "no session store: the supersession cannot be made durable";
        return;
    }
    supersedePersistOwner_ = "commander-supersede-write-" + sessionId_ + "-"
                           + std::to_string(++supersedePersistCount_);
    supersedePersist_ = store_->setSessionMetadata(sessionId_, dispositionSupersessionKey,
                                                  std::to_string(seq), supersedePersistOwner_);
    supersedePersistSubmitted_ = supersedePersist_.submitted();
    if (!supersedePersistSubmitted_)
    {
        dispositionSupersessionPersisted_ = false;
        dispositionSupersessionError_ =
            "the durable disposition supersession could not be submitted: "
            + supersedePersist_.failureMessage;
    }
}
void MissionCommander::applyDisposition(const std::string& disposition, const std::string& reason,
                                        std::int64_t seq)
{
    // An unusable disposition is reported as absence, never coerced into a
    // decision.
    if (disposition != dispositionContinue && disposition != dispositionComplete &&
        disposition != dispositionAwaitOperator)
        return;
    dispositionSeq_ = seq;
    // An explicit operator Resume durably supersedes a standing disposition at or
    // below its watermark. A history replay after an engine restart must never
    // re-establish superseded awaiting-operator state; a disposition committed
    // after the watermark is honoured exactly as before.
    if (seq <= dispositionSupersedeSeq_)
    {
        // The disposition is reported as superseded history. It never re-establishes
        // standing awaiting-operator state, and its authoritative record remains
        // untouched.
        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.disposition = disposition;
        recordEntry.provenance = "model";
        recordEntry.decision =
            "committed disposition superseded by an explicit operator resume";
        recordEntry.reason = "the disposition was committed at sequence "
            + std::to_string(seq) + ", at or below the durable operator-resume watermark "
            + std::to_string(dispositionSupersedeSeq_) + "; it is superseded history "
            "and never re-establishes standing disposition state";
        recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;
        addRecord(recordEntry);
        return;
    }

    lastDisposition_ = disposition;

    CommanderRecord recordEntry;
    recordEntry.atMs = currentMillis();
    recordEntry.disposition = disposition;
    recordEntry.provenance = "model";
    recordEntry.unsuccessfulAttempts = unsuccessfulAttempts_;

    if (!reason.empty())
        recordEntry.reason = reason;

    if (disposition == dispositionContinue)
    {
        // The request is fulfilled through the ordinary delivery path: the
        // disposition tool result is ordinary eligible information the loop
        // arranges into the one outgoing queue. No separate continuation
        // execution path exists, inference is never invoked directly, and no
        // duplicate obligation is established.
        lastProgressSeq_ = observedSeq_;
        unsuccessfulAttempts_ = 0;
        suspensionReason_.clear();
        lastDecision_ = "model-requested continuation fulfilled through the ordinary delivery path";
        recordEntry.decision = lastDecision_;
    }
    else if (disposition == dispositionComplete)
    {
        missionComplete_ = true;
        awaitingOperator_ = false;
        lastProgressSeq_ = observedSeq_;
        unsuccessfulAttempts_ = 0;
        suspensionReason_.clear();
        lastDecision_ = "explicit mission completion recorded; automatic continuation will not be established";
        recordEntry.decision = lastDecision_;
    }
    else
    {
        awaitingOperator_ = true;
        missionComplete_ = false;
        lastDecision_ = "operator input required; automatic continuation will not be established";
        recordEntry.decision = lastDecision_;
    }

    lastProvenance_ = "model";
    addRecord(recordEntry);

    notify("disposition", [&] {
        protocol::Value detail = protocol::Value::object();
        detail.setMember("disposition", protocol::Value::text(disposition));
        return detail;
    }());
}

void MissionCommander::addRecord(const CommanderRecord& record)
{
    records_.push_back(record);

    if (records_.size() > maximumRecords)
        records_.erase(records_.begin());
}

void MissionCommander::notify(const std::string& kind, const protocol::Value& detail) const
{
    if (!notifier_)
        return;

    protocol::Value content = protocol::Value::object();

    content.setMember("sessionId", protocol::Value::text(sessionId_));
    content.setMember("kind", protocol::Value::text(kind));

    for (const std::string& key : detail.keys())
        if (const protocol::Value* member = detail.member(key))
            content.setMember(key, *member);

    notifier_(content);
}

// Mission 21: observation of a provider-rejected tool invocation. The
// provider connection preserved the rejection evidence in WAS and notified
// this occurrence here. The commander records the occurrence in its bounded
// diagnostic records, publishes it through the existing notification
// infrastructure, and establishes a corrective supervisor instruction through
// the existing mission_instruction delivery mechanism: the instruction
// identifies the rejected tool and directs the model to retry using a valid
// declared capability. Duplicate notifications of the same rejection event
// are coalesced and never generate a second corrective instruction. Nothing
// is automatically executed or translated: the rejected call is evidence and
// a recovery direction. The recovery is independent of the Auto-continue
// setting and establishes no continuation obligation, no suspension and no
// separate inference request — the existing obligation delivery path carries
// the instruction alongside the settled outcome.
void MissionCommander::observeRejectedToolCall(const protocol::Value& occurrence)
{
    std::string eventId;
    std::string callId;
    std::string functionName;
    std::string reason;
    std::string arguments;
    std::int64_t occurredAtMs = 0;

    if (const protocol::Value* member = occurrence.member("eventId"))
        member->asString(eventId);

    if (const protocol::Value* member = occurrence.member("callId"))
        member->asString(callId);

    if (const protocol::Value* member = occurrence.member("functionName"))
        member->asString(functionName);

    if (const protocol::Value* member = occurrence.member("reason"))
        member->asString(reason);

    if (const protocol::Value* member = occurrence.member("arguments"))
        member->asString(arguments);

    if (const protocol::Value* member = occurrence.member("occurredAtMs"))
        member->asInteger(occurredAtMs);

    // The rejection event identity comes from the provider connection's own
    // derivation (the provider's call identity when supplied, otherwise the
    // function name with its reported index). Without it, the function name
    // stands as the occurrence identity and absence is reported rather than
    // invented.
    std::string identity = eventId.empty()
        ? (functionName.empty() ? "rejected|" + std::to_string(occurredAtMs) : functionName)
        : eventId;

    std::uint64_t atMs = occurredAtMs > 0
        ? static_cast<std::uint64_t>(occurredAtMs)
        : static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch()).count());

    CommanderRecord record;

    record.atMs = atMs;
    record.provenance = "provider-connection";
    record.reason = reason;
    record.obligationId = callId;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (observedRejectionIds_.count(identity) != 0)
        {
            // The rejection event was already observed: the duplicate
            // notification is recorded and published, but it never generates
            // a second corrective instruction.
            record.decision = "rejected-tool-call-coalesced";
        }
        else
        {
            observedRejectionIds_.insert(identity);
            record.decision = "rejected-tool-call-observed";

            // The corrective supervisor instruction is queued for commitment
            // through the existing session boundary on the commander's next
            // opportunity. The obligation identity carries this instance's
            // own tag, so an identity is never reused across commander
            // recreations.
            PendingCorrective corrective;
            corrective.id = std::string(obligationPrefix) + sessionId_ + "-"
                        + instanceTag_ + "-" + std::to_string(++obligationSeqCounter_);
            corrective.kind = PendingCorrective::Kind::RejectedToolCall;
            corrective.reason = reason;
            corrective.eventId = identity;
            corrective.callId = callId;
            corrective.functionName = functionName;
            corrective.arguments = arguments;
            pendingCorrectives_.push_back(corrective);
        }

        addRecord(record);
    }

    // The occurrence is published through the existing notification
    // infrastructure.
    notify("rejected-tool-call", occurrence);
}
InterventionLevel MissionCommander::observeRepetitionIntervention(const protocol::Value& occurrence)
{
    std::string reason;
    std::string invocationId;
    std::string operation;
    std::int64_t repetitionCount = 0;
    std::int64_t occurredAtMs = 0;

    if (const protocol::Value* member = occurrence.member("reason"))
        member->asString(reason);

    if (const protocol::Value* member = occurrence.member("invocationId"))
        member->asString(invocationId);

    if (const protocol::Value* member = occurrence.member("operation"))
        member->asString(operation);

    if (const protocol::Value* member = occurrence.member("repetitionCount"))
        member->asInteger(repetitionCount);

    if (const protocol::Value* member = occurrence.member("occurredAtMs"))
        member->asInteger(occurredAtMs);

    std::uint64_t atMs = occurredAtMs > 0
        ? static_cast<std::uint64_t>(occurredAtMs)
        : static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    // The intervention evidence identity: the operation together with the
    // preceding equivalent invocation identities in their committed order.
    std::string evidenceIdentity;

    std::vector<std::string> precedingIds;

    if (const protocol::Value* preceding = occurrence.member("precedingInvocationIds"))
        for (const protocol::Value& element : preceding->elements())
        {
            std::string id;
            element.asString(id);
            precedingIds.push_back(id);
        }

    if (!precedingIds.empty())
    {
        evidenceIdentity = operation;

        for (const std::string& id : precedingIds)
            evidenceIdentity += "|" + id;
    }
    else
        evidenceIdentity = invocationId.empty()
            ? operation + "|" + std::to_string(occurredAtMs)
            : invocationId;

    // The occurrence identity includes the invocation identity so continued
    // repetition is distinguished while the evidence identity is preserved.
    std::string identity = evidenceIdentity;
    if (!invocationId.empty())
        identity += "|" + invocationId;

    CommanderRecord record;

    record.atMs = atMs;
    record.provenance = "tool-dispatcher";
    record.reason = reason;
    record.obligationId = invocationId;
    record.unsuccessfulAttempts = repetitionCount > 0
        ? static_cast<std::size_t>(repetitionCount) : 0;

    InterventionLevel level = InterventionLevel::None;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (observedInterventionIds_.count(identity) != 0)
        {
            // The occurrence identity was already observed: the duplicate
            // notification is recorded and published, but it never generates
            // a second corrective instruction.
            record.decision = "repetition-intervention-coalesced";
        }
        else
        {
            observedInterventionIds_.insert(identity);
            record.decision = "repetition-intervention-observed";

            const std::size_t interventions =
                ++repetitionInterventionCounts_[evidenceIdentity];
            level = interventions == 1 ? InterventionLevel::Warning
                    : interventions == 2 ? InterventionLevel::Direct
                    : InterventionLevel::Corrective;
            interventionLevel_ = level;

            // The corrective supervisor instruction is queued for
            // commitment through the existing session boundary on the
            // commander's next opportunity. The obligation identity carries
            // this instance's own tag, so an identity is never reused across
            // commander recreations. The repeated operation and its count are
            // carried into the queued corrective so the committed instruction
            // identifies them explicitly. Absence stays absence.
            PendingCorrective corrective;
            corrective.id = std::string(obligationPrefix) + sessionId_ + "-"
                        + instanceTag_ + "-" + std::to_string(++obligationSeqCounter_);
            corrective.kind = PendingCorrective::Kind::Repetition;
            corrective.reason = reason;
            corrective.operation = operation;
            corrective.repetitionCount = repetitionCount;
            corrective.level = level;
            pendingCorrectives_.push_back(corrective);
        }

        addRecord(record);
    }

    // The occurrence is published through the existing notification
    // infrastructure. The intervention is independent of the Auto-continue
    // setting, establishes no continuation obligation, no suspension and no
    // separate inference request: the existing obligation delivery path
    // carries the corrective instruction alongside the settled tool result.
    notify("repetition-intervention", occurrence);

    return level;
}

// Observation of a fragmented file-read detection occurrence (HOTFIX —
// Fragmented File Read Detection). The commander records the occurrence in its
// bounded diagnostic records, publishes it through the existing notification
// infrastructure, and establishes a corrective supervisor instruction through
// the existing mission_instruction delivery mechanism. The detection is
// advisory: it never refuses, discards or expands a read and imposes no
// minimum read size. The actual detection evidence — the read-request count,
// the canonical path and the combined line span — is carried into the queued
// corrective so the committed instruction states it explicitly.
void MissionCommander::observeReadFragmentation(const protocol::Value& occurrence)
{
    std::string reason;
    std::string invocationId;
    std::string operation;
    std::string path;
    std::int64_t callCount = 0;
    std::int64_t lineSpan = 0;
    std::int64_t occurredAtMs = 0;

    if (const protocol::Value* member = occurrence.member("reason"))
        member->asString(reason);

    if (const protocol::Value* member = occurrence.member("invocationId"))
        member->asString(invocationId);

    if (const protocol::Value* member = occurrence.member("operation"))
        member->asString(operation);

    if (const protocol::Value* member = occurrence.member("path"))
        member->asString(path);

    if (const protocol::Value* member = occurrence.member("callCount"))
        member->asInteger(callCount);

    if (const protocol::Value* member = occurrence.member("lineSpan"))
        member->asInteger(lineSpan);

    if (const protocol::Value* member = occurrence.member("occurredAtMs"))
        member->asInteger(occurredAtMs);

    std::uint64_t atMs = occurredAtMs > 0
        ? static_cast<std::uint64_t>(occurredAtMs)
        : static_cast<std::uint64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch()).count());

    // The intervention evidence identity: the canonical path together with the
    // preceding equivalent invocation identities in their committed order. The
    // detection is advisory and the reads still execute, so repeated detections
    // of the same fragmented-read pattern carry the same evidence identity:
    // duplicate notifications are coalesced and a single detection never
    // generates multiple corrective instructions. Without preceding references,
    // the intercepted invocation identity stands as the occurrence identity.
    std::string identity;

    std::vector<std::string> precedingIds;

    if (const protocol::Value* preceding = occurrence.member("precedingInvocationIds"))
        for (const protocol::Value& element : preceding->elements())
        {
            std::string id;
            element.asString(id);
            precedingIds.push_back(id);
        }

    if (!precedingIds.empty())
    {
        identity = path;

        for (const std::string& id : precedingIds)
            identity += "|" + id;
    }
    else
        identity = invocationId.empty()
            ? path + "|" + std::to_string(occurredAtMs)
            : invocationId;

    CommanderRecord record;

    record.atMs = atMs;
    record.provenance = "tool-dispatcher";
    record.reason = reason;
    record.obligationId = invocationId;
    record.unsuccessfulAttempts = callCount > 0
        ? static_cast<std::size_t>(callCount) : 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (observedInterventionIds_.count(identity) != 0)
        {
            // The occurrence identity was already observed: the duplicate
            // notification is recorded and published, but it never generates
            // a second corrective instruction.
            record.decision = "read-fragmentation-coalesced";
        }
        else
        {
            observedInterventionIds_.insert(identity);
            record.decision = "read-fragmentation-observed";

            // The corrective supervisor instruction is queued for commitment
            // through the existing session boundary on the commander's next
            // opportunity. The obligation identity carries this instance's own
            // tag, so an identity is never reused across commander recreations.
            // The actual detection evidence is carried into the queued
            // corrective so the committed instruction states it explicitly.
            // Absence stays absence.
            PendingCorrective corrective;
            corrective.id = std::string(obligationPrefix) + sessionId_ + "-"
                        + instanceTag_ + "-" + std::to_string(++obligationSeqCounter_);
            corrective.kind = PendingCorrective::Kind::ReadFragmentation;
            corrective.reason = reason;
            corrective.readPath = path;
            corrective.readCallCount = callCount;
            corrective.readLineSpan = lineSpan;
            pendingCorrectives_.push_back(corrective);
        }

        addRecord(record);
    }

    // The occurrence is published through the existing notification
    // infrastructure. The detection is independent of the Auto-continue setting,
    // establishes no continuation obligation, no suspension and no separate
    // inference request: the existing obligation delivery path carries the
    // corrective instruction alongside the ordinary read results.
    notify("read-fragmentation", occurrence);
}

// Commit a queued corrective supervisor instruction through the existing
// session boundary and observe its commitment. The corrective intervention
// is independent of the continuation obligation: it never gates on the
// Auto-continue setting, on a terminal observation or on the loop's
// establishment conditions, and it creates no separate inference request —
// AgentLoop observes the committed instruction as ordinary eligible
// information and arranges its delivery through the one outgoing queue.
void MissionCommander::settleCorrectiveInstructions()
{
    std::lock_guard<std::mutex> lock(mutex_);

    // The provenance naming this corrective's own intervention: a
    // provider-rejected tool invocation, a tool repetition loop and a
    // fragmented file-read detection are distinct occurrences, so a corrective
    // is never reported under another's name.
    const auto provenanceFor = [](PendingCorrective::Kind kind)
    {
        switch (kind)
        {
            case PendingCorrective::Kind::RejectedToolCall:
                return "rejected-tool-call";
            case PendingCorrective::Kind::ReadFragmentation:
                return "read-fragmentation";
            default:
                return "repetition-intervention";
        }
    };

    // An in-flight commitment is checked for its completion first.
    if (correctiveSubmitted_)
    {
        database::CompletedOperation record;

        if (!store_->scope()->takeCompletedFor(correctiveOwner_, record))
            return;

        correctiveSubmitted_ = false;

        const bool succeeded = record.status == database::OperationStatus::Succeeded &&
                              correctiveSubmission_.outcome != nullptr &&
                              correctiveSubmission_.outcome->succeeded;

        if (!succeeded)
        {
            refusalReason_ = "the corrective instruction could not be committed: "
                          + (correctiveSubmission_.outcome != nullptr &&
                             !correctiveSubmission_.outcome->message.empty()
                               ? correctiveSubmission_.outcome->message : record.message);

            CommanderRecord recordEntry;
            recordEntry.atMs = currentMillis();
            recordEntry.decision = "corrective instruction refused";
            recordEntry.provenance = provenanceFor(correctiveKind_);
            recordEntry.reason = refusalReason_;
            recordEntry.obligationId = correctiveId_;
            addRecord(recordEntry);

            correctiveId_.clear();
            correctiveReason_.clear();
            correctiveText_.clear();
            correctivePayload_.clear();

            return;
        }

        outstandingCorrectiveObligationId_ = correctiveId_;
        correctiveSeq_ = correctiveSubmission_.outcome->seq;

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.decision = "corrective instruction established";
                recordEntry.provenance = provenanceFor(correctiveKind_);
        recordEntry.reason = correctiveReason_;
        recordEntry.obligationId = outstandingCorrectiveObligationId_;
        addRecord(recordEntry);

        // This hotfix: the established intervention is published into NOW
        // through the existing observation boundary, so the repetition and
        // read-fragmentation interventions are visible in NOW and conversation
        // history as an explicit supervisory instruction carrying its intended
        // role and attribution — never a warning embedded in a tool result.
        // Runtime observation only; absence stays absence and is never invented.
        if (nowTracker_ != nullptr &&
            (correctiveKind_ == PendingCorrective::Kind::Repetition ||
             correctiveKind_ == PendingCorrective::Kind::ReadFragmentation))
            nowTracker_->observeIntervention(sessionId_, correctiveId_,
                                              provenanceFor(correctiveKind_), supervisorRole,
                                              correctiveText_, correctivePayload_);

        notify("corrective-instruction-established", [&] {
            protocol::Value detail = protocol::Value::object();
            detail.setMember("obligationId", protocol::Value::text(outstandingCorrectiveObligationId_));
            detail.setMember("provenance", protocol::Value::text(provenanceFor(correctiveKind_)));
            return detail;
        }());

        correctiveId_.clear();
        correctiveReason_.clear();
        correctiveText_.clear();
        correctivePayload_.clear();

        return;
    }

    if (pendingCorrectives_.empty())
        return;

    if (store_ == nullptr)
    {
        // Absence stays absence: the queued instructions are refused
        // truthfully with their reason, never accommodated.
        refusalReason_ = "the corrective instruction could not be committed: "
                         "the session store is unavailable";

        for (const PendingCorrective& corrective : pendingCorrectives_)
        {
            CommanderRecord recordEntry;
            recordEntry.atMs = currentMillis();
            recordEntry.decision = "corrective instruction refused";
            recordEntry.provenance = provenanceFor(corrective.kind);
            recordEntry.reason = refusalReason_;
            recordEntry.obligationId = corrective.id;
            addRecord(recordEntry);
        }

        pendingCorrectives_.clear();
        return;
    }

    PendingCorrective corrective = pendingCorrectives_.front();
    pendingCorrectives_.erase(pendingCorrectives_.begin());

    correctiveId_ = corrective.id;
    correctiveReason_ = corrective.reason;
    correctiveKind_ = corrective.kind;
    correctiveEventId_ = corrective.eventId;
    correctiveCallId_ = corrective.callId;
    correctiveFunctionName_ = corrective.functionName;
    correctiveArguments_ = corrective.arguments;
    // This hotfix: the repetition corrective's own facts, carried into the
    // committed instruction so it identifies the repeated operation and its
    // repetition count explicitly.
    correctiveOperation_ = corrective.operation;
    correctiveRepetitionCount_ = corrective.repetitionCount;
    correctiveLevel_ = corrective.level;
    // This hotfix: the read-fragmentation corrective's own facts, carried into
    // the committed instruction so it states the read-request count, the
    // canonical path and the combined line span explicitly.
    correctiveReadPath_ = corrective.readPath;
    correctiveReadCallCount_ = corrective.readCallCount;
    correctiveReadLineSpan_ = corrective.readLineSpan;
    correctiveOwner_ = "commander-corrective-" + sessionId_ + "-"
                    + std::to_string(++correctiveSubmitCount_);

    // The supervisor record is an existing mission instruction whose role is
    // "supervisor": it is distinguishable from genuine operator messages and
    // never fabricates user authorship. AgentLoop observes it as ordinary
    // eligible information and arranges its delivery through the one outgoing
    // inference queue alongside the settled tool result. The rejected-tool-call
    // corrective carries the rejected tool's own reported facts in its payload,
    // so the instruction identifies the rejected tool to the model.
    const bool rejectedTool = correctiveKind_ == PendingCorrective::Kind::RejectedToolCall;
    const bool readFragmentation = correctiveKind_ == PendingCorrective::Kind::ReadFragmentation;

    protocol::Value payload = protocol::Value::object();
    payload.setMember("provenance", protocol::Value::text(provenanceFor(correctiveKind_)));
    payload.setMember("cause", protocol::Value::text(correctiveReason_));
    payload.setMember("obligationId", protocol::Value::text(correctiveId_));

    // A superseded rejected name names its valid replacement explicitly, so
    // the committed evidence and instruction carry the replacement direction
    // rather than only the rejection fact.
    const std::string replacement = rejectedTool
        ? validReplacementForTool(correctiveFunctionName_)
        : std::string();

    if (rejectedTool)
    {
        payload.setMember("eventId", protocol::Value::text(correctiveEventId_));
        payload.setMember("callId", protocol::Value::text(correctiveCallId_));
        payload.setMember("functionName", protocol::Value::text(correctiveFunctionName_));

        if (!correctiveArguments_.empty())
            payload.setMember("arguments", protocol::Value::text(correctiveArguments_));

        if (!replacement.empty())
            payload.setMember("validReplacement", protocol::Value::text(replacement));
    }
    else if (readFragmentation)
    {
        // This hotfix: the read-fragmentation corrective carries the actual
        // detection evidence — the read-request count, the canonical path and
        // the combined line span — in the committed payload, so the evidence
        // and the instruction identify the fragmented reads explicitly.
        // Absence stays absence and is never invented.
        if (!correctiveReadPath_.empty())
            payload.setMember("path", protocol::Value::text(correctiveReadPath_));

        if (correctiveReadCallCount_ > 0)
            payload.setMember("callCount", protocol::Value::integer(correctiveReadCallCount_));

        if (correctiveReadLineSpan_ > 0)
            payload.setMember("lineSpan", protocol::Value::integer(correctiveReadLineSpan_));
    }
    else
    {
        // This hotfix: the repetition corrective carries the repeated operation
        // and its repetition count in the committed payload, so the evidence
        // and the instruction identify the repeated operation explicitly.
        // Absence stays absence and is never invented.
        if (!correctiveOperation_.empty())
            payload.setMember("operation", protocol::Value::text(correctiveOperation_));

        if (correctiveRepetitionCount_ > 0)
            payload.setMember("repetitionCount", protocol::Value::integer(correctiveRepetitionCount_));
        if (correctiveLevel_ != InterventionLevel::None)
            payload.setMember("interventionLevel",
                               protocol::Value::integer(
                                   static_cast<std::int64_t>(correctiveLevel_)));
    }

    // The committed instruction text. A superseded rejected name extends the
    // generic recovery direction with its explicit valid replacement and the
    // advertised preferred source-inspection capabilities, so the model
    // receives the replacement instead of only the rejection fact. This
    // hotfix: the repetition corrective names the repeated operation, its
    // repetition count within the lookback window and the required corrective
    // action explicitly, so the intervention is an identifiable supervisory
    // instruction rather than a warning embedded in a tool result. The
    // read-fragmentation corrective states the read-request count, the
    // canonical path and the combined line span and directs the model to read
    // more lines per call, retrieving a coherent source region in one
    // invocation. Absence stays absence and is never invented.
    std::string correctiveText;

    if (rejectedTool)
        correctiveText = std::string(rejectedToolCorrectiveInstruction);
    else if (readFragmentation)
        correctiveText = std::string(readFragmentationCorrectiveInstruction);
    else if (correctiveLevel_ == InterventionLevel::Corrective)
        correctiveText = std::string(repetitionCorrectivePresentation);
    else if (correctiveLevel_ == InterventionLevel::Direct)
    {
        if (correctiveOperation_ == "file.read")
            correctiveText = std::string(repeatedFileReadDirectInstruction);
        else if (correctiveOperation_ == "file.search")
            correctiveText = std::string(repeatedSearchDirectInstruction);
        else if (correctiveOperation_.rfind("bash.", 0) == 0)
            correctiveText = std::string(repeatedSearchDirectInstruction);
        else
            correctiveText = std::string(repetitionCorrectiveInstruction);
    }
    else
        correctiveText = std::string(repetitionCorrectiveInstruction);

    if (!replacement.empty())
        correctiveText += " The rejected tool \"" + correctiveFunctionName_
            + "\" is a superseded name with no implementation. Its valid replacement is \""
            + replacement + "\", declared in the current tool list. Native file reading and "
              "searching are the preferred mechanisms for source inspection: file_read reads "
              "files and file_search searches them.";
    else if (readFragmentation)
    {
        if (correctiveReadCallCount_ > 0)
            correctiveText += std::to_string(correctiveReadCallCount_) + " read requests";

        if (!correctiveReadPath_.empty())
            correctiveText += " against " + correctiveReadPath_;

        if (correctiveReadLineSpan_ > 0)
            correctiveText += " spanning only " + std::to_string(correctiveReadLineSpan_) + " lines.";

        correctiveText += " Read more lines per call. Retrieve a coherent source region in one "
                          "invocation rather than repeatedly reading small ranges.";
    }
    else if (correctiveKind_ == PendingCorrective::Kind::Repetition)
    {
        if (!correctiveOperation_.empty())
            correctiveText += " The repeated operation is \"" + correctiveOperation_ + "\".";

        if (correctiveRepetitionCount_ > 0)
            correctiveText += " It was performed " + std::to_string(correctiveRepetitionCount_)
                + " times within the repetition lookback window and the results have not changed.";

        correctiveText += " The redundant invocation was not executed. Required corrective "
                          "action: stop repeating this operation and proceed with a different "
                          "approach using the information already obtained.";
    }

    correctiveSubmission_ = store_->appendRecord(sessionId_, correctiveId_,
        session::recordMissionInstruction, supervisorRole, "", "",
        correctiveText, payload.serialize(), correctiveOwner_);

    // This hotfix: the committed instruction text and payload are persisted so
    // the established intervention can be published into NOW with its intended
    // role and attribution. They are held only while this commitment is in
    // flight and are cleared with the corrective identity when settled.
    correctiveText_ = correctiveText;
    correctivePayload_ = payload.serialize();

    correctiveSubmitted_ = correctiveSubmission_.submitted();

    if (!correctiveSubmitted_)
    {
        refusalReason_ = "the corrective instruction could not be committed: "
                      + correctiveSubmission_.failureMessage;

        CommanderRecord recordEntry;
        recordEntry.atMs = currentMillis();
        recordEntry.decision = "corrective instruction refused";
                recordEntry.provenance = provenanceFor(correctiveKind_);
        recordEntry.reason = refusalReason_;
        recordEntry.obligationId = correctiveId_;
        addRecord(recordEntry);

        correctiveId_.clear();
        correctiveReason_.clear();
        correctiveText_.clear();
        correctivePayload_.clear();
    }
}

void MissionCommander::reportExecutionFailure(const protocol::Value& occurrence)
{
    std::string reason;
    std::string invocationId;
    std::string operation;
    std::int64_t ageMillis = 0;
    std::int64_t occurredAtMs = 0;

    if (const protocol::Value* member = occurrence.member("reason"))
        member->asString(reason);

    if (const protocol::Value* member = occurrence.member("invocationId"))
        member->asString(invocationId);

    if (const protocol::Value* member = occurrence.member("operation"))
        member->asString(operation);

    if (const protocol::Value* member = occurrence.member("ageMillis"))
        member->asInteger(ageMillis);

    if (const protocol::Value* member = occurrence.member("occurredAtMs"))
        member->asInteger(occurredAtMs);

    std::uint64_t atMs = occurredAtMs > 0
        ? static_cast<std::uint64_t>(occurredAtMs)
        : static_cast<std::uint64_t>(execution::wallClockMillis());

    CommanderRecord record;

    record.atMs = atMs;
    record.decision = "unresolved-execution-reported";
    record.provenance = "deadline-monitor";
    record.reason = reason;
    record.obligationId = invocationId;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        addRecord(record);
    }

    // The occurrence is published through the existing notification
    // infrastructure. Establishment stays gated by the existing obligation
    // conditions, so no corrective instruction is fabricated while an invocation
    // is still outstanding.

    notify("execution-failure", occurrence);
}

void MissionCommander::execute()
{
    switch (state)
    {
        case commander::OBSERVE:
        {
            // The persisted setting is observed on its own opportunity; the
            // load never blocks progression.
            if (!metadataLoaded_)
                loadPersistedSetting();

            observePersistCompletion();
            loadDispositionSupersession();
            observeDispositionSupersessionCompletion();
            observeOperatorResume();

            // Event-driven task observation: indications refresh the view from
            // the authoritative task table; the refresh never blocks.
            establishTaskSubscription();
            observeTasks();
            // Mission 15 corrective intervention: a queued corrective
            // supervisor instruction is committed through the existing
            // session boundary and its commitment observed. Independent of
            // the continuation obligation: it never gates on the
            // Auto-continue setting and creates no separate inference
            // request — the existing obligation delivery path carries it.
            settleCorrectiveInstructions();

            const auto observation = observeHistory();

            if (observation == HistoryObservation::Observed)
                state = commander::EVALUATE;
        }

        break;

        case commander::EVALUATE:
        {
            decide();

            bool pending = false;

            {
                std::lock_guard<std::mutex> lock(mutex_);
                pending = obligationPending_;
            }

            state = pending ? commander::ESTABLISH : commander::OBSERVE;
        }

        break;

        case commander::ESTABLISH:
        {
            if (settleObligation())
                state = commander::OBSERVE;
        }

        break;

        case commander::SHUTDOWN:
        {
            state = system::FINISHED;
        }

        break;

        case system::SHUTDOWN:
        {
            state = commander::SHUTDOWN;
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

// ---------------------------------------------------------------------------
// The model-facing mission capability.
// ---------------------------------------------------------------------------

namespace alice::engine::capabilities
{

NativeMissionCapability::NativeMissionCapability(commander::MissionCommanderRegistry* commanders)
    : commanders_(commanders)
{
}

NativeMissionCapability::~NativeMissionCapability() = default;

const protocol::CapabilityDeclaration& NativeMissionCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;

        declaration.namespaceName = missionNamespace;
        declaration.description =
            "The model's explicit mission disposition. The model states, through one compact "
            "operation, whether it has further work to perform (continue), whether the mission "
            "is explicitly complete (complete), or whether operator input is required "
            "(await_operator). The Mission Commander interprets and fulfills the request through "
            "the existing session and execution infrastructure; the capability never invokes "
            "inference directly and never establishes a separate execution path.";
        declaration.origin = missionHostingOrigin;

        protocol::OperationDeclaration operation;
        operation.name = "disposition";
        operation.description =
            "State the mission disposition: \"continue\" when further work remains without "
            "operator input, \"complete\" when the mission is explicitly finished, or "
            "\"await_operator\" when operator input is required. An optional reason states "
            "why.";
        operation.resultType = "mission_disposition";

        protocol::ParameterDeclaration disposition;
        disposition.name = "disposition";
        disposition.type = "string";
        disposition.description =
            "One of: continue, complete, await_operator.";
        disposition.required = true;

        protocol::ParameterDeclaration reason;
        reason.name = "reason";
        reason.type = "string";
        reason.description = "An optional reason for the disposition.";
        reason.required = false;

        operation.parameters.push_back(std::move(disposition));
        operation.parameters.push_back(std::move(reason));

        declaration.operations.push_back(std::move(operation));

        return declaration;
    }();

    return declared;
}

protocol::InvocationOutcome NativeMissionCapability::invoke(const protocol::InvocationRequest& request,
                                                             protocol::ProtocolError& error)
{
    error = protocol::ProtocolError();

    ++invocationCount_;

    std::string sessionId;
    std::string disposition;
    std::string reason;

    // The development session this invocation originated from, provided by
    // the serving tool worker. It is never inferred from anything else.
    sessionId = request.sessionId;

    if (sessionId.empty())
        if (const protocol::Value* member = request.arguments.member("sessionId"))
            member->asString(sessionId);
    if (const protocol::Value* member = request.arguments.member("disposition"))
        member->asString(disposition);
    if (const protocol::Value* member = request.arguments.member("reason"))
        member->asString(reason);

    const bool valid = disposition == commander::dispositionContinue ||
                        disposition == commander::dispositionComplete ||
                        disposition == commander::dispositionAwaitOperator;

    if (!valid)
    {
        ++refusedInvocationCount_;

        error.failure = protocol::ProtocolFailure::InvalidArgument;
        error.message = "the disposition must be one of: continue, complete, await_operator";
        error.executed = false;

        protocol::InvocationOutcome outcome;
        outcome.succeeded = false;
        outcome.error = error;
        return outcome;
    }

    if (sessionId.empty())
    {
        ++refusedInvocationCount_;

        error.failure = protocol::ProtocolFailure::InvalidArgument;
        error.message = "a session identity is required";
        error.executed = false;

        protocol::InvocationOutcome outcome;
        outcome.succeeded = false;
        outcome.error = error;
        return outcome;
    }

    // The commander for the originating session interprets the disposition.
    // Absence is reported truthfully; it is never accommodated.
    if (commanders_ == nullptr || commanders_->tryAcquire(sessionId) == nullptr)
    {
        ++refusedInvocationCount_;

        error.failure = protocol::ProtocolFailure::NotFound;
        error.message = "no mission commander is established for this session; "
                        "the disposition cannot be interpreted";
        error.executed = false;
        error.retryable = true;

        protocol::InvocationOutcome outcome;
        outcome.succeeded = false;
        outcome.error = error;
        return outcome;
    }

    protocol::InvocationOutcome outcome;

    outcome.succeeded = true;
    outcome.resultType = "mission_disposition";

    outcome.result = protocol::Value::object();
    outcome.result.setMember("sessionId", protocol::Value::text(sessionId));
    outcome.result.setMember("disposition", protocol::Value::text(disposition));
    outcome.result.setMember("accepted", protocol::Value::boolean(true));

    if (!reason.empty())
        outcome.result.setMember("reason", protocol::Value::text(reason));

    return outcome;
}

std::size_t NativeMissionCapability::invocationCount() const
{
    return invocationCount_;
}

std::size_t NativeMissionCapability::refusedInvocationCount() const
{
    return refusedInvocationCount_;
}

}