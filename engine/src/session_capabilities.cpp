//
// Native session and context capability implementation.
//
// Every database-backed operation claims its correlation identity for deferred
// settlement and admits one independent state machine execution. No blocking
// work occurs inside an invocation. The existing capability registry serves
// continuity-report requests; no second dispatch path exists.
//

#include "alice/engine/session_capabilities.h"
#include "alice/engine/agent_restoration.h"
#include "alice/engine/engine_instance.h"

#include <atomic>
#include <chrono>
#include <map>
#include <sstream>

namespace alice::engine::capabilities
{

namespace
{

// One history window is a transport page over the existing retrieval contract,
// never a limit on history: a consumer advances the offset until the window reports
// completion, so the whole committed history is still retrieved. The serialized
// response stays below the native protocol frame bound with a margin that covers the
// envelope members a window response carries beside its records, so one window
// always frames into exactly one protocol frame.
constexpr std::size_t historyWindowSerializedBudget =
    protocol::defaultMaximumFrameBytes - (64u * 1024u);

// The number of records one window asks the store for. Larger histories are reached
// by successive windows, not by a bigger single response.
constexpr std::int64_t historyWindowRecords = 256;
std::int64_t currentEpochMillis()
{
    return static_cast<std::int64_t>
        (std::chrono::duration_cast<std::chrono::milliseconds>
          (std::chrono::system_clock::now().time_since_epoch()).count());
}

std::atomic<std::int64_t> generatedIdentityCounter{ 0 };

std::string generatedIdentity(const std::string& prefix)
{
    std::ostringstream identity;

    identity << prefix << "-"
             << std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count()
             << "-" << generatedIdentityCounter.fetch_add(1) + 1;

    return identity.str();
}

protocol::ParameterDeclaration parameter(const std::string& name, const std::string& type,
                                         const std::string& description, bool required,
                                         bool hasDefault = false, protocol::Value defaultValue = protocol::Value())
{
    protocol::ParameterDeclaration declaration;

    declaration.name = name;
    declaration.type = type;
    declaration.description = description;
    declaration.required = required;
    declaration.hasDefault = hasDefault;

    if (hasDefault)
        declaration.defaultValue = std::move(defaultValue);

    return declaration;
}

protocol::OperationDeclaration operation(const std::string& name, const std::string& description,
                                         const std::string& resultType,
                                         std::vector<protocol::ParameterDeclaration> parameters,
                                         bool streamed = false)
{
    protocol::OperationDeclaration declaration;

    declaration.name = name;
    declaration.description = description;
    declaration.resultType = resultType;
    declaration.parameters = std::move(parameters);
    declaration.streamed = streamed;
    declaration.receiverDependent = false;

    return declaration;
}

// The concise supervisory state of one session's Mission Commander, rendered
// through the existing value representation. It is operator diagnostics; it is
// never model-facing conversation content.
protocol::Value buildCommanderValue(const commander::CommanderStatus& status)
{
    protocol::Value value = protocol::Value::object();

    value.setMember("sessionId", protocol::Value::text(status.sessionId));
    value.setMember("autoContinue", protocol::Value::boolean(status.autoContinue));
    value.setMember("autoContinuePersisted", protocol::Value::boolean(status.autoContinuePersisted));
    value.setMember("missionComplete", protocol::Value::boolean(status.missionComplete));
    value.setMember("awaitingOperator", protocol::Value::boolean(status.awaitingOperator));
    value.setMember("dispositionSupersedeSeq", protocol::Value::integer(status.dispositionSupersedeSeq));
    value.setMember("dispositionSupersessionLoaded", protocol::Value::boolean(status.dispositionSupersessionLoaded));
    value.setMember("dispositionSupersessionPersisted", protocol::Value::boolean(status.dispositionSupersessionPersisted));
    if (!status.dispositionSupersessionError.empty())
        value.setMember("dispositionSupersessionError", protocol::Value::text(status.dispositionSupersessionError));
    value.setMember("lastTerminationCondition", protocol::Value::text(status.lastTerminationCondition));
    value.setMember("lastDisposition", protocol::Value::text(status.lastDisposition));
    value.setMember("lastDecision", protocol::Value::text(status.lastDecision));
    value.setMember("lastProvenance", protocol::Value::text(status.lastProvenance));
    value.setMember("refusalReason", protocol::Value::text(status.refusalReason));
    value.setMember("unsuccessfulAttempts", protocol::Value::integer(
        static_cast<std::int64_t>(status.unsuccessfulAttempts)));
    value.setMember("outstandingObligationId", protocol::Value::text(status.outstandingObligationId));
    value.setMember("suspensionReason", protocol::Value::text(status.suspensionReason));
    value.setMember("outstandingTaskCount", protocol::Value::integer(
        static_cast<std::int64_t>(status.outstandingTaskCount)));
    value.setMember("lastTaskTransition", protocol::Value::text(status.lastTaskTransition));

    protocol::Value records = protocol::Value::array(std::vector<protocol::Value>());

    for (const commander::CommanderRecord& record : status.records)
    {
        protocol::Value entry = protocol::Value::object();

        entry.setMember("atMs", protocol::Value::integer(
            static_cast<std::int64_t>(record.atMs)));
        entry.setMember("terminationCondition", protocol::Value::text(record.terminationCondition));
        entry.setMember("disposition", protocol::Value::text(record.disposition));
        entry.setMember("decision", protocol::Value::text(record.decision));
        entry.setMember("provenance", protocol::Value::text(record.provenance));
        entry.setMember("reason", protocol::Value::text(record.reason));
        entry.setMember("unsuccessfulAttempts", protocol::Value::integer(
            static_cast<std::int64_t>(record.unsuccessfulAttempts)));
        entry.setMember("obligationId", protocol::Value::text(record.obligationId));
        entry.setMember("suspensionReason", protocol::Value::text(record.suspensionReason));

        records.push(std::move(entry));
    }

    value.setMember("records", std::move(records));

    return value;
}

// Per-strategy exclusion accounting rendered for the operator interface. Each
// strategy's excluded records and estimated token savings are reported separately,
// so a combination of strategies is never double-counted. Savings are estimates,
// never measured, and that is stated.
protocol::Value exclusionStatisticsValue(const std::vector<context::ExclusionStatistics>& exclusions)
{
    protocol::Value array = protocol::Value::array(std::vector<protocol::Value>());
    for (const context::ExclusionStatistics& statistics : exclusions)
    {
        protocol::Value entry = protocol::Value::object();
        entry.setMember("strategy", protocol::Value::text(statistics.strategy));
        entry.setMember("applied", protocol::Value::boolean(statistics.applied));
        entry.setMember("excludedRecords", protocol::Value::integer(statistics.excludedRecords));
        entry.setMember("savedEstimatedTokens", protocol::Value::integer(statistics.excludedEstimatedTokens));
        entry.setMember("measured", protocol::Value::boolean(false));
        array.push(std::move(entry));
    }
    return array;
}

// The measured construction cost with its phases kept separate. A phase that did
// not occur is reported as unmeasured, never estimated in its place. Absence of a
// projection is reported as absence, and a projection whose cost was never
// measured is reported as unmeasured rather than as an established measurement.
protocol::Value constructionCostValue(const std::shared_ptr<const context::InferenceContext> projection)
{
    protocol::Value value = protocol::Value::object();
    if (projection == nullptr)
    {
        value.setMember("established", protocol::Value::boolean(false));
        return value;
    }
    const context::ConstructionCost& cost = projection->constructionCost();
    // "established" reports that a cost was actually measured, not merely that a
    // projection exists: an unmeasured cost is never presented as a measurement.
    value.setMember("established", protocol::Value::boolean(cost.totalMeasured));
    value.setMember("scheduleMeasured", protocol::Value::boolean(cost.scheduleMeasured));
    value.setMember("scheduleMs", protocol::Value::integer(cost.scheduleMs));
    value.setMember("retrievalMeasured", protocol::Value::boolean(cost.retrievalMeasured));
    value.setMember("retrievalMs", protocol::Value::integer(cost.retrievalMs));
    value.setMember("buildMeasured", protocol::Value::boolean(cost.buildMeasured));
    value.setMember("buildMs", protocol::Value::integer(cost.buildMs));
    value.setMember("persistenceMeasured", protocol::Value::boolean(cost.persistenceMeasured));
    value.setMember("persistenceMs", protocol::Value::integer(cost.persistenceMs));
    value.setMember("totalMeasured", protocol::Value::boolean(cost.totalMeasured));
    value.setMember("totalMs", protocol::Value::integer(cost.totalMs));
    value.setMember("compactionMs", protocol::Value::integer(cost.compactionMs()));
    return value;
}

std::string stringArgument(const protocol::Value& arguments, const std::string& name, const std::string& fallback)
{
    const protocol::Value* value = arguments.member(name);

    if (value == nullptr || value->isNull())
        return fallback;

    std::string text;

    if (value->isString() && value->asString(text))
        return text;

    return fallback;
}

std::optional<std::int64_t> integerArgument(const protocol::Value& arguments, const std::string& name)
{
    const protocol::Value* value = arguments.member(name);

    if (value == nullptr || value->isNull())
        return std::nullopt;

    std::int64_t integer = 0;

    if (value->isInteger() && value->asInteger(integer))
        return integer;

    if (value->isNumber())
    {
        double number = 0;

        if (value->asNumber(number))
            return static_cast<std::int64_t>(number);
    }

    return std::nullopt;
}

bool booleanArgument(const protocol::Value& arguments, const std::string& name, bool fallback)
{
    const protocol::Value* value = arguments.member(name);

    if (value == nullptr || value->isNull())
        return fallback;

    bool boolean = false;

    if (value->isBoolean() && value->asBoolean(boolean))
        return boolean;

    return fallback;
}


// The session's reasoning budget setting value as reported: one rung of the
// established ladder, or null for Auto. Absence stays absence and is never
// invented as a figure.
protocol::Value reasoningBudgetValue(std::optional<std::int64_t> tokens)
{
    return tokens.has_value() ? protocol::Value::integer(*tokens) : protocol::Value::null();
}

// The metadata key the session's reasoning budget setting is persisted under.
// One owned setting per session and key: a repeated write replaces the stored
// value, so switching sessions, reconnecting and restarting the engine all
// restore what the operator last selected.
constexpr const char* reasoningBudgetMetadataKey = "reasoning_budget_tokens";

// A whole stored token count, or absence for any text that is not one.
std::optional<std::int64_t> parseStoredInteger(const std::string& text)
{
    if (text.empty())
        return std::nullopt;

    std::int64_t value = 0;
    std::size_t consumed = 0;

    try
    {
        value = std::stoll(text, &consumed);
    }
    catch (const std::exception&)
    {
        return std::nullopt;
    }

    return consumed == text.size() ? std::optional<std::int64_t>(value) : std::nullopt;
}


protocol::Value sessionInfoValue(const session::SessionInfo& info)
{
    protocol::Value value = protocol::Value::object();

    value.setMember("id", protocol::Value::text(info.id));
    value.setMember("projectScope", protocol::Value::text(info.projectScope));
    value.setMember("title", protocol::Value::text(info.title));
    value.setMember("status", protocol::Value::text(info.status));
    value.setMember("mission", protocol::Value::text(info.mission));
    value.setMember("createdAt", protocol::Value::text(info.createdAt));
    value.setMember("updatedAt", protocol::Value::text(info.updatedAt));

    return value;
}

protocol::Value recordValue(const session::SessionRecord& record)
{
    protocol::Value value = protocol::Value::object();

    value.setMember("id", protocol::Value::text(record.id));
    value.setMember("seq", protocol::Value::integer(record.seq));
    value.setMember("kind", protocol::Value::text(record.kind));
    value.setMember("role", protocol::Value::text(record.role));
    value.setMember("requestId", protocol::Value::text(record.requestId));
    value.setMember("parentId", protocol::Value::text(record.parentId));
    value.setMember("content", protocol::Value::text(record.content));
    value.setMember("payload", protocol::Value::text(record.payload));
    value.setMember("recordedAt", protocol::Value::text(record.recordedAt));
    if (record.originAtMs != 0)
        value.setMember("originAtMs", protocol::Value::integer(static_cast<std::int64_t>(record.originAtMs)));
    if (record.originSeq != 0)
        value.setMember("originSeq", protocol::Value::integer(record.originSeq));

    return value;
    return value;
}

protocol::Value todoValue(const session::TodoRecord& todo)
{
    protocol::Value value = protocol::Value::object();

    value.setMember("id", protocol::Value::text(todo.id));
    value.setMember("seq", protocol::Value::integer(todo.seq));
    value.setMember("title", protocol::Value::text(todo.title));
    value.setMember("status", protocol::Value::text(todo.status));
    value.setMember("details", protocol::Value::text(todo.details));
    value.setMember("createdAt", protocol::Value::text(todo.createdAt));
    value.setMember("updatedAt", protocol::Value::text(todo.updatedAt));

    return value;
}

protocol::Value handoffValue(const session::HandoffRecord& handoff)
{
    protocol::Value value = protocol::Value::object();

    value.setMember("id", protocol::Value::text(handoff.id));
    value.setMember("sessionId", protocol::Value::text(handoff.sessionId));
    value.setMember("status", protocol::Value::text(handoff.status));
    value.setMember("provider", protocol::Value::text(handoff.provider));
    value.setMember("model", protocol::Value::text(handoff.model));
    value.setMember("contextId", protocol::Value::text(handoff.contextId));
    value.setMember("reportChars", protocol::Value::integer(static_cast<std::int64_t>(handoff.report.size())));
    value.setMember("createdAt", protocol::Value::text(handoff.createdAt));
    value.setMember("activatedAt", protocol::Value::text(handoff.activatedAt));

    return value;
}

// Report one originating timestamp. Absence stays absence: an item whose
// origin was never captured reports no timestamp rather than a substituted one.
void setOriginMillis(protocol::Value& value, const char* name, std::uint64_t millis)
{
    if (millis > 0)
        value.setMember(name, protocol::Value::integer(static_cast<std::int64_t>(millis)));
}

protocol::Value accountingValue(const context::ContextAccounting& accounting)
{
    protocol::Value value = protocol::Value::object();

    value.setMember("capacityEstablished", protocol::Value::boolean(accounting.capacityEstablished));
    value.setMember("capacityTokens", accounting.capacityEstablished
        ? protocol::Value::integer(accounting.capacityTokens) : protocol::Value::null());
    value.setMember("occupiedTokens", protocol::Value::integer(accounting.occupiedTokens));
    value.setMember("contextTokens", protocol::Value::integer(accounting.contextTokens));
    value.setMember("toolDefinitionTokens", protocol::Value::integer(accounting.toolDefinitionTokens));
    value.setMember("commonInstructionTokens", protocol::Value::integer(accounting.commonInstructionTokens));
    value.setMember("toolDefinitionsReported", protocol::Value::boolean(accounting.toolDefinitionsReported));
    value.setMember("commonInstructionsReported", protocol::Value::boolean(accounting.commonInstructionsReported));
    value.setMember("generationReserveTokens", protocol::Value::integer(accounting.generationReserveTokens));
    value.setMember("estimateMarginTokens", protocol::Value::integer(accounting.estimateMarginTokens));
    value.setMember("remainingCapacityTokens", protocol::Value::integer(accounting.remainingCapacityTokens));
    value.setMember("remainingCapacityTokens", protocol::Value::integer(accounting.remainingCapacityTokens));
    // The effective admission budget: the ceiling information may actually reach,
    // which is distinct from the occupied tokens and from the provider's physical
    // context capacity. All three are reported as their own quantities and are
    // never conflated. Zero means nothing was established, which is reported.
    value.setMember("effectiveAdmissionTokens", protocol::Value::integer(accounting.effectiveAdmissionTokens));
    value.setMember("countingIsEstimate", protocol::Value::boolean(accounting.countingIsEstimate));

    // Measured versus estimated: the provider-reported prompt tokens of the
    // last completed request are authoritative for that request's projection;
    // growth since is estimated and reported as such.
    value.setMember("basis", protocol::Value::text(accounting.basis));
    value.setMember("projectedTokens", protocol::Value::integer(accounting.projectedTokens));
    value.setMember("measurementAvailable", protocol::Value::boolean(accounting.measurementAvailable));
    value.setMember("measurementApplies", protocol::Value::boolean(accounting.measurementApplies));
    // Provider-calibrated presentation: the displayed occupancy and category
    // breakdown are proportionally normalized to the provider measurement of
    // the same provider and model. The raw estimates above are preserved for
    // diagnostics and forensic analysis; the calibrated counts are estimates
    // of the distribution and are never claimed as provider measurements.
    value.setMember("calibrationEstablished", protocol::Value::boolean(accounting.calibrationEstablished));
    value.setMember("calibrationScale", protocol::Value::number(accounting.calibrationScale));
    value.setMember("calibrationProvider", protocol::Value::text(accounting.calibrationProvider));
    value.setMember("calibrationModel", protocol::Value::text(accounting.calibrationModel));
    value.setMember("calibratedDeltaTokens", protocol::Value::integer(accounting.calibratedDeltaTokens));

    if (accounting.measurementAvailable)
    {
        protocol::Value measured = protocol::Value::object();
        measured.setMember("requestId", protocol::Value::text(accounting.measuredRequestId));
        measured.setMember("contextRevision", protocol::Value::integer(accounting.measuredContextRevision));
        measured.setMember("promptTokens", protocol::Value::integer(accounting.measuredPromptTokens));
        measured.setMember("provider", protocol::Value::text(accounting.measuredProvider));
        measured.setMember("model", protocol::Value::text(accounting.measuredModel));
        measured.setMember("cachedTokens", accounting.measuredCachedTokens >= 0
            ? protocol::Value::integer(accounting.measuredCachedTokens) : protocol::Value::null());
        measured.setMember("estimatedPromptTokens",
                           protocol::Value::integer(accounting.estimatedAtMeasurementTokens));
        measured.setMember("estimatedDeltaTokens", protocol::Value::integer(accounting.estimatedDeltaTokens));
        value.setMember("measurement", std::move(measured));
    }

    protocol::Value categories = protocol::Value::array(std::vector<protocol::Value>());

    for (const context::ContextCategoryAccounting& category : accounting.categories)
    {
        protocol::Value entry = protocol::Value::object();

        entry.setMember("category", protocol::Value::text(category.category));
        entry.setMember("tokens", protocol::Value::integer(category.tokens));
        entry.setMember("records", protocol::Value::integer(category.records));
        entry.setMember("percentage", protocol::Value::number(category.percentage));

        categories.push(std::move(entry));
    }

    value.setMember("categoryBreakdown", std::move(categories));

    protocol::Value calibrated = protocol::Value::array(std::vector<protocol::Value>());

    for (const context::ContextCategoryAccounting& category : accounting.calibratedCategories)
    {
        protocol::Value entry = protocol::Value::object();

        entry.setMember("category", protocol::Value::text(category.category));
        entry.setMember("tokens", protocol::Value::integer(category.tokens));
        entry.setMember("records", protocol::Value::integer(category.records));
        entry.setMember("percentage", protocol::Value::number(category.percentage));

        calibrated.push(std::move(entry));
    }

    value.setMember("calibratedCategoryBreakdown", std::move(calibrated));

    return value;
}

protocol::Value contextSummaryValue(const std::shared_ptr<context::InferenceContext>& context,
                                    const context::ContextManager* manager, bool candidate)
{
    if (context == nullptr)
        return protocol::Value::null();

    protocol::Value value = protocol::Value::object();

    value.setMember("sessionId", protocol::Value::text(context->sessionId()));
    value.setMember("revision", protocol::Value::integer(context->revision()));
    value.setMember("kind", protocol::Value::text(context->kind()));
    value.setMember("consumedEstimatedTokens", protocol::Value::integer(context->consumedEstimatedTokens()));
    value.setMember("tokenEstimated", protocol::Value::boolean(context->tokenEstimated()));
    value.setMember("remainingHeadroom", protocol::Value::integer(context->remainingHeadroom()));
    if (context->budget().capacityTokens.has_value())
        value.setMember("capacityTokens", protocol::Value::integer(*context->budget().capacityTokens));
    else
        value.setMember("capacityTokens", protocol::Value::null());
    value.setMember("generationReserveTokens", protocol::Value::integer(context->budget().generationReserveTokens));
    value.setMember("estimateMarginTokens", protocol::Value::integer(context->budget().estimateMarginTokens));
    value.setMember("itemCount", protocol::Value::integer(static_cast<std::int64_t>(context->items().size())));
    value.setMember("excludedCount", protocol::Value::integer(static_cast<std::int64_t>(context->excluded().size())));
    value.setMember("coveredSeq", protocol::Value::integer(context->coveredSeq()));
    value.setMember("coveredSeq", protocol::Value::integer(context->coveredSeq()));
    // The effective admission budget of this projection, distinct from its
    // occupied tokens and from the physical context capacity.
    value.setMember("effectiveAdmissionTokens",
                   protocol::Value::integer(context->budget().effectiveInputCeiling()));

    // Truthful accounting from the context manager: total capacity, occupied
    // tokens, generation reserve, estimation margin, remaining capacity and
    // per-category token and record counts, including model-facing tool
    // definitions and the common instruction. Estimates are distinguished from
    // measured values; unavailable information is reported as unavailable.
    if (manager != nullptr)
        value.setMember("accounting",
            accountingValue(manager->accounting(context->sessionId(), candidate)));

    protocol::Value categories = protocol::Value::array(std::vector<protocol::Value>());

    for (const std::string& category : context->excludedCategories())
        categories.push(protocol::Value::text(category));

    value.setMember("excludedCategories", std::move(categories));

    return value;
}

protocol::Value decisionValue(const context::CompactionDecision& decision)
{
    protocol::Value value = protocol::Value::object();

    value.setMember("promote", protocol::Value::boolean(decision.promote));
    value.setMember("reasoning", protocol::Value::text(decision.reasoning));

    protocol::Value factors = protocol::Value::array(std::vector<protocol::Value>());

    for (const context::CompactionFactor& factor : decision.factors)
    {
        protocol::Value entry = protocol::Value::object();

        entry.setMember("name", protocol::Value::text(factor.name));
        entry.setMember("value", protocol::Value::text(factor.value));
        entry.setMember("measured", protocol::Value::boolean(factor.measured));

        factors.push(std::move(entry));
    }

    value.setMember("factors", std::move(factors));

    return value;
}

context::ContextBudget budgetFromArguments(const protocol::Value& arguments)
{
    context::ContextBudget budget;

    budget.configuredBudgetTokens = integerArgument(arguments, "budgetTokens").value_or(0);
    budget.generationReserveTokens = integerArgument(arguments, "reserveTokens").value_or(4096);

    const std::optional<std::int64_t> capacity = integerArgument(arguments, "capacityTokens");

    if (capacity.has_value())
        budget.capacityTokens = capacity;

    return budget;
}

// ---------------------------------------------------------------------------
// The engine-owned CSV context log: every reported fact about one session's
// context, especially the information the current candidate decision uses.
// The engine owns the log; the interface only delivers it. Every figure is the
// engine's own report; absence is reported as absence and nothing is computed
// that the engine does not report.
// ---------------------------------------------------------------------------

// One CSV field: quoted, with inner quotes doubled. Absence is an empty field.
std::string csvField(const std::string& value)
{
    std::string quoted = "\"";

    for (char character : value)
    {
        if (character == '"')
            quoted += "\"";
        quoted += character;
    }

    return quoted + "\"";
}

void pushCsvRow(std::vector<std::string>& rows, const std::string& section,
                const std::string& key, const std::string& value)
{
    rows.push_back(csvField(section) + "," + csvField(key) + "," + csvField(value));
}

std::string csvInteger(std::int64_t value)
{
    return std::to_string(value);
}

std::string csvBoolean(bool value)
{
    return value ? "true" : "false";
}

std::string csvNumber(double value)
{
    std::ostringstream rendered;
    rendered << value;
    return rendered.str();
}

// The log's accounting section: basis, measurement, calibration and the
// category breakdown the charts present. Calibrated counts are distribution
// estimates and are labelled as such; they are never claimed as measurements.
void pushAccountingCsvRows(std::vector<std::string>& rows, const std::string& section,
                          const context::ContextAccounting& accounting)
{
    pushCsvRow(rows, section, "basis", accounting.basis);
    pushCsvRow(rows, section, "projected_tokens", csvInteger(accounting.projectedTokens));
    pushCsvRow(rows, section, "occupied_tokens", csvInteger(accounting.occupiedTokens));
    pushCsvRow(rows, section, "capacity_tokens", accounting.capacityEstablished
               ? csvInteger(accounting.capacityTokens) : "");
    pushCsvRow(rows, section, "effective_admission_tokens", csvInteger(accounting.effectiveAdmissionTokens));
    pushCsvRow(rows, section, "counting_is_estimate", csvBoolean(accounting.countingIsEstimate));
    pushCsvRow(rows, section, "measurement_available", csvBoolean(accounting.measurementAvailable));
    pushCsvRow(rows, section, "measurement_applies", csvBoolean(accounting.measurementApplies));
    pushCsvRow(rows, section, "calibration_established", csvBoolean(accounting.calibrationEstablished));
    pushCsvRow(rows, section, "calibration_scale", csvNumber(accounting.calibrationScale));
    pushCsvRow(rows, section, "calibration_provider", accounting.calibrationProvider);
    pushCsvRow(rows, section, "calibration_model", accounting.calibrationModel);
    pushCsvRow(rows, section, "calibrated_delta_tokens", csvInteger(accounting.calibratedDeltaTokens));

    if (accounting.measurementAvailable)
    {
        pushCsvRow(rows, section + ".measurement", "request_id", accounting.measuredRequestId);
        pushCsvRow(rows, section + ".measurement", "context_revision",
                   csvInteger(accounting.measuredContextRevision));
        pushCsvRow(rows, section + ".measurement", "prompt_tokens",
                   csvInteger(accounting.measuredPromptTokens));
        pushCsvRow(rows, section + ".measurement", "cached_tokens",
                   accounting.measuredCachedTokens >= 0
                   ? csvInteger(accounting.measuredCachedTokens) : "");
        pushCsvRow(rows, section + ".measurement", "provider", accounting.measuredProvider);
        pushCsvRow(rows, section + ".measurement", "model", accounting.measuredModel);
        pushCsvRow(rows, section + ".measurement", "estimated_prompt_tokens",
                   csvInteger(accounting.estimatedAtMeasurementTokens));
        pushCsvRow(rows, section + ".measurement", "estimated_delta_tokens",
                   csvInteger(accounting.estimatedDeltaTokens));
    }

    const std::vector<context::ContextCategoryAccounting>& categories =
        accounting.calibrationEstablished && !accounting.calibratedCategories.empty()
            ? accounting.calibratedCategories : accounting.categories;

    for (const context::ContextCategoryAccounting& category : categories)
        pushCsvRow(rows, "category." + section, category.category,
                   "tokens=" + csvInteger(category.tokens) + "; records="
                   + csvInteger(category.records) + "; percentage="
                   + csvNumber(category.percentage)
                   + (accounting.calibrationEstablished ? "; calibrated estimate" : ""));
}

// The log's policy section: the configured and candidate policies exactly as the
// engine holds them, so the log carries the decision's policy truthfully.
void pushPolicyCsvRows(std::vector<std::string>& rows, const std::string& sessionId,
                       const context::ContextManager& manager)
{
    const context::ContextSelectionPolicy configured = manager.policyForConstruction();
    const context::ContextSelectionPolicy candidatePolicy =
        manager.candidateSelectionPolicy(sessionId);

    pushCsvRow(rows, "policy", "configured_policy_identity", configured.identity());
    pushCsvRow(rows, "policy", "candidate_policy_identity", candidatePolicy.identity());
    pushCsvRow(rows, "policy", "experimental_candidate_policy_established",
               csvBoolean(manager.candidateSelectionPolicyEstablished(sessionId)));
    pushCsvRow(rows, "policy", "source_retention_mode", configured.sourceRetentionMode);
    pushCsvRow(rows, "policy.candidate", "source_retention_mode",
               candidatePolicy.sourceRetentionMode);
    pushCsvRow(rows, "policy", "recent_interaction_records",
               csvInteger(configured.recentInteractionRecords));
    pushCsvRow(rows, "policy", "promotion_pressure_percent",
               csvInteger(configured.promotionPressurePercent));
    pushCsvRow(rows, "policy", "promotion_churn_bound",
               csvInteger(configured.promotionChurnBound));

    struct PolicyFlag { bool context::ContextSelectionPolicy::* member; const char* name; };

    static const PolicyFlag flags[] =
    {
        { &context::ContextSelectionPolicy::excludeSupersededFileReads, "exclude_superseded_file_reads" },
        { &context::ContextSelectionPolicy::excludeRedundantToolResults, "exclude_redundant_tool_results" },
        { &context::ContextSelectionPolicy::excludeRepeatedDirectoryListings, "exclude_repeated_directory_listings" },
        { &context::ContextSelectionPolicy::excludeObsoleteDiagnostics, "exclude_obsolete_diagnostics" },
        { &context::ContextSelectionPolicy::excludeSettledHistoricalReasoning, "exclude_settled_historical_reasoning" },
        { &context::ContextSelectionPolicy::excludeHistoricalSourceSnapshots, "exclude_historical_source_snapshots" },
        { &context::ContextSelectionPolicy::excludeConsolidatedSourceRanges, "exclude_consolidated_source_ranges" }
    };

    for (const PolicyFlag& flag : flags)
    {
        pushCsvRow(rows, "policy", flag.name, csvBoolean(configured.*flag.member));
        pushCsvRow(rows, "policy.candidate", flag.name,
                   csvBoolean(candidatePolicy.*flag.member));
    }
}

// The log's construction-cost section: the measured phases kept separate. A
// phase that did not occur is reported as unmeasured, never estimated.
void pushConstructionCsvRows(std::vector<std::string>& rows, const std::string& section,
                             const std::shared_ptr<const context::InferenceContext>& projection)
{
    if (projection == nullptr)
    {
        pushCsvRow(rows, section, "established", "false");
        return;
    }

    const context::ConstructionCost& cost = projection->constructionCost();

    pushCsvRow(rows, section, "established", csvBoolean(cost.totalMeasured));

    const auto phase = [&rows, section](const std::string& name, bool measured, std::int64_t millis)
    {
        pushCsvRow(rows, section, name, measured ? csvInteger(millis) : "unmeasured");
    };

    phase("scheduling", cost.scheduleMeasured, cost.scheduleMs);
    phase("retrieval", cost.retrievalMeasured, cost.retrievalMs);
    phase("construction", cost.buildMeasured, cost.buildMs);
    phase("persistence", cost.persistenceMeasured, cost.persistenceMs);
    phase("total", cost.totalMeasured, cost.totalMs);
    pushCsvRow(rows, section, "compaction_ms", csvInteger(cost.compactionMs()));
}

// One wide CSV row: every field quoted and comma-joined. The item-level audit
// carries many columns per row rather than the log's section,key,value shape.
void pushWideCsvRow(std::vector<std::string>& rows, const std::vector<std::string>& fields)
{
    std::string row;

    for (std::size_t position = 0; position < fields.size(); ++position)
    {
        if (position != 0)
            row += ",";
        row += csvField(fields[position]);
    }

    rows.push_back(row);
}

// The engine-owned item-level audit of the two constructed projections. It reads
// the FINAL built active and candidate contexts exactly as constructed — their
// retained and excluded items — never a reconstruction of what the selection
// algorithm should have produced. Per item it reports record identity, the
// existing correlation identities, resource identity, the observed fingerprint,
// the covered line range, the estimated token cost, the inclusion status and the
// applicable selection strategy. Per-resource retained token totals are
// established for both projections. Absence stays absence; nothing is invented.
std::string contextItemsCsv(const context::ContextManager& manager,
                            const std::string& sessionId)
{
    std::vector<std::string> rows;

    pushWideCsvRow(rows, {
        "row_type", "projection", "inclusion_status", "recordId", "seq",
        "kind", "role", "parentId", "requestId", "sourcePath",
        "sourceFingerprint", "rangeEstablished", "rangeStartLine",
        "rangeEndLine", "estimatedTokens", "exclusionCategory",
        "exclusionReason", "retainedItemCount"});

    const auto projectionAudit = [&rows]
        (const std::string& projection,
         const std::shared_ptr<context::InferenceContext>& ctx)
    {
        if (ctx == nullptr)
            return;

        std::map<std::string, std::pair<std::int64_t, std::int64_t>> retainedByResource;

        for (const context::ContextItem& item : ctx->items())
        {
            pushWideCsvRow(rows, {
                "item", projection, "retained", item.recordId, csvInteger(item.seq),
                item.kind, item.role, item.parentId, item.requestId, item.sourcePath,
                item.sourceFingerprint,
                item.sourceRangeEstablished ? "true" : "false",
                item.sourceRangeEstablished ? csvInteger(item.sourceRangeStartLine) : "",
                item.sourceRangeEstablished ? csvInteger(item.sourceRangeEndLine) : "",
                csvInteger(item.estimatedTokens), "", "", ""});

            if (!item.sourcePath.empty())
            {
                std::pair<std::int64_t, std::int64_t>& totals = retainedByResource[item.sourcePath];
                totals.first += item.estimatedTokens;
                totals.second += 1;
            }
        }

        for (const context::ContextItem& item : ctx->excluded())
        {
            pushWideCsvRow(rows, {
                "item", projection, "excluded", item.recordId, csvInteger(item.seq),
                item.kind, item.role, item.parentId, item.requestId, item.sourcePath,
                item.sourceFingerprint,
                item.sourceRangeEstablished ? "true" : "false",
                item.sourceRangeEstablished ? csvInteger(item.sourceRangeStartLine) : "",
                item.sourceRangeEstablished ? csvInteger(item.sourceRangeEndLine) : "",
                csvInteger(item.estimatedTokens), item.exclusionCategory,
                item.exclusionReason, ""});
        }

        for (const auto& entry : retainedByResource)
        {
            pushWideCsvRow(rows, {
                "resource", projection, "retained-total", "", "", "", "", "", "",
                entry.first, "", "", "", "",
                csvInteger(entry.second.first), "", "",
                csvInteger(entry.second.second)});
        }
    };

    projectionAudit("active", manager.activeContext(sessionId));
    projectionAudit("candidate", manager.candidateContext(sessionId));

    std::string csv;

    for (const std::string& row : rows)
    {
        if (!csv.empty())
            csv += "\n";
        csv += row;
    }

    return csv;
}

// The engine-owned CSV context log for one session: one section,key,value row
// per reported fact, covering the projections, accounting, evaluation, policy,
// exclusions, construction cost, lifecycle, provider selection and counts —
// especially the information the current candidate decision uses.
std::string contextLogCsv(const context::ContextManager& manager,
                          const std::string& sessionId,
                          const agent::AgentStatus* status)
{
    std::vector<std::string> rows;
    rows.push_back("section,key,value");

    pushCsvRow(rows, "log", "generated_at", csvInteger(currentEpochMillis()));
    pushCsvRow(rows, "log", "session", sessionId);

    const std::shared_ptr<context::InferenceContext> active =
        manager.activeContext(sessionId);
    const std::shared_ptr<context::InferenceContext> candidate =
        manager.candidateContext(sessionId);
    const context::ContextAccounting activeAccounting = manager.accounting(sessionId, false);
    const context::ContextAccounting candidateAccounting = manager.accounting(sessionId, true);
    const context::SessionContextState* contextState = manager.sessionState(sessionId);

    pushCsvRow(rows, "log", "context_state",
               active != nullptr ? "loaded" : "not loaded");

    // The two projections: the quantities the candidate decision uses.
    const auto projectionRows = [&rows]
        (const std::string& section,
         const std::shared_ptr<context::InferenceContext>& projection,
         const context::ContextAccounting& accounting)
    {
        pushCsvRow(rows, section, "present", projection != nullptr ? "yes" : "no");

        if (projection == nullptr)
            return;

        pushCsvRow(rows, section, "revision", csvInteger(projection->revision()));
        pushCsvRow(rows, section, "kind", projection->kind());
        pushCsvRow(rows, section, "consumed_tokens",
                   csvInteger(projection->consumedEstimatedTokens()));
        pushCsvRow(rows, section, "capacity_tokens", accounting.capacityEstablished
                   ? csvInteger(accounting.capacityTokens) : "");
        pushCsvRow(rows, section, "admission_budget",
                   csvInteger(projection->budget().effectiveInputCeiling()));
        pushCsvRow(rows, section, "remaining_capacity_tokens",
                   csvInteger(accounting.remainingCapacityTokens));
        pushCsvRow(rows, section, "generation_reserve_tokens",
                   csvInteger(accounting.generationReserveTokens));
        pushCsvRow(rows, section, "estimate_margin_tokens",
                   csvInteger(accounting.estimateMarginTokens));
        pushCsvRow(rows, section, "item_count",
                   csvInteger(static_cast<std::int64_t>(projection->items().size())));
        pushCsvRow(rows, section, "excluded_count",
                   csvInteger(static_cast<std::int64_t>(projection->excluded().size())));
        pushCsvRow(rows, section, "token_estimated",
                   csvBoolean(projection->tokenEstimated()));
        pushCsvRow(rows, section, "covered_seq", csvInteger(projection->coveredSeq()));
        pushCsvRow(rows, section, "policy_identity", projection->policyIdentity());
        pushCsvRow(rows, section, "constructed_at_ms",
                   projection->builtAt() == std::chrono::system_clock::time_point{} ? ""
                   : csvInteger(static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>
                       (projection->builtAt().time_since_epoch()).count())));
    };

    projectionRows("projection.active", active, activeAccounting);
    projectionRows("projection.candidate", candidate, candidateAccounting);

    if (contextState != nullptr)
    {
        pushCsvRow(rows, "log", "candidate_stale", csvBoolean(contextState->candidateStale));
        pushCsvRow(rows, "counts", "promotion_count", csvInteger(contextState->promotionCount));
        pushCsvRow(rows, "counts", "rebuild_count", csvInteger(contextState->rebuildCount));
        pushCsvRow(rows, "failure", "last_construction_failure",
                   contextState->lastConstructionFailure);
        pushCsvRow(rows, "failure", "last_projection_failure",
                   contextState->lastProjectionFailure);

        if (contextState->hasLastDecision)
        {
            pushCsvRow(rows, "decision", "promote",
                       csvBoolean(contextState->lastDecision.promote));
            pushCsvRow(rows, "decision", "reasoning",
                       contextState->lastDecision.reasoning);

            for (const context::CompactionFactor& factor : contextState->lastDecision.factors)
                pushCsvRow(rows, "decision.factor", factor.name, factor.value);
        }
    }

    // The candidate evaluation: the state the current decision rests on.
    const context::CandidateEvaluationPolicy evaluationPolicy =
        manager.candidateEvaluationPolicy();
    const context::CandidateEvaluationState evaluation = manager.candidateEvaluation(sessionId);

    pushCsvRow(rows, "evaluation", "enabled", csvBoolean(evaluationPolicy.enabled));
    pushCsvRow(rows, "evaluation", "threshold_percent",
               csvInteger(evaluationPolicy.evaluationThresholdPercent));
    pushCsvRow(rows, "evaluation", "state", evaluation.state);
    pushCsvRow(rows, "evaluation", "reason", evaluation.reason);
    pushCsvRow(rows, "evaluation", "utilization_percent",
               csvNumber(evaluation.utilizationPercent));
    pushCsvRow(rows, "evaluation", "evaluation_count",
               csvInteger(evaluation.evaluationCount));
    pushCsvRow(rows, "evaluation", "active_revision",
               csvInteger(evaluation.activeRevision));
    pushCsvRow(rows, "evaluation", "promotion_automatic", "false");

    // The potential reduction is the engine's own difference of the two
    // displayed occupancies, computed exactly as the reported evaluation is.
    const bool candidatePresent = candidate != nullptr && active != nullptr;
    const bool belowThreshold = evaluation.state == "below-threshold";
    const bool evaluatedCandidate = candidatePresent && !belowThreshold;

    pushCsvRow(rows, "evaluation", "candidate_mirrors_active",
               csvBoolean(!evaluatedCandidate));

    std::int64_t reductionTokens = 0;

    if (evaluatedCandidate)
        reductionTokens = activeAccounting.calibrationEstablished
            && candidateAccounting.calibrationEstablished
            ? activeAccounting.projectedTokens - candidateAccounting.projectedTokens
            : active->consumedEstimatedTokens() - candidate->consumedEstimatedTokens();

    pushCsvRow(rows, "evaluation", "potential_reduction_tokens",
               csvInteger(reductionTokens));

    // The accounting the charts and accounting sections present.
    pushAccountingCsvRows(rows, "accounting", activeAccounting);

    // The selection policy the decision rests on.
    pushPolicyCsvRows(rows, sessionId, manager);

    // Per-strategy exclusion accounting of both projections.
    for (const context::ExclusionStatistics& statistics : activeAccounting.exclusions)
        pushCsvRow(rows, "exclusion.active", statistics.strategy,
                   "excluded_records=" + csvInteger(statistics.excludedRecords)
                   + "; saved_estimated_tokens=" + csvInteger(statistics.excludedEstimatedTokens)
                   + "; applied=" + csvBoolean(statistics.applied));

    for (const context::ExclusionStatistics& statistics : candidateAccounting.exclusions)
        pushCsvRow(rows, "exclusion.candidate", statistics.strategy,
                   "excluded_records=" + csvInteger(statistics.excludedRecords)
                   + "; saved_estimated_tokens=" + csvInteger(statistics.excludedEstimatedTokens)
                   + "; applied=" + csvBoolean(statistics.applied));

    // The measured construction cost of both projections.
    pushConstructionCsvRows(rows, "construction.active", active);
    pushConstructionCsvRows(rows, "construction.candidate", candidate);

    // The session's automatic lifecycle and provider selection, when its loop
    // is established. Absence stays absence.
    if (status != nullptr)
    {
        pushCsvRow(rows, "lifecycle", "phase", status->contextLifecycle.phase);
        pushCsvRow(rows, "lifecycle", "reason", status->contextLifecycle.reason);
        pushCsvRow(rows, "lifecycle", "automatic_construction_count",
                   csvInteger(status->contextLifecycle.automaticConstructionCount));
        pushCsvRow(rows, "lifecycle", "automatic_evaluation_count",
                   csvInteger(status->contextLifecycle.automaticEvaluationCount));
        pushCsvRow(rows, "lifecycle", "restoration_phase", status->restoration.phase);
        pushCsvRow(rows, "provider_selection", "provider", status->providerSelection.provider);
        pushCsvRow(rows, "provider_selection", "model", status->providerSelection.model);
    }

    std::string csv;

    for (const std::string& row : rows)
    {
        if (!csv.empty())
            csv += "\n";
        csv += row;
    }

    return csv;
}

}

bool SessionCapabilitySettings::validate(std::string& message) const
{
    message.clear();

    if (operationTimeout.count() <= 0 || maximumConcurrentOperations == 0)
    {
        message = "the timeout bound and the concurrency bound must be positive";
        return false;
    }

    return true;
}

// ---------------------------------------------------------------------------
// SessionOperationExecution
// ---------------------------------------------------------------------------

SessionOperationExecution::SessionOperationExecution(StateMachineList& machines,
                                                     std::shared_ptr<session::SessionStore> store,
                                                     std::string owner,
                                                     std::string correlationId,
                                                     protocol::InvocationEmitter* emitter,
                                                     std::string resultType,
                                                     SubmitWork submitWork,
                                                     BuildResult buildResult)
    : machines_(machines),
      store_(std::move(store)),
      owner_(std::move(owner)),
      correlationId_(std::move(correlationId)),
      emitter_(emitter),
      resultType_(std::move(resultType)),
      submitWork_(std::move(submitWork)),
      buildResult_(std::move(buildResult)),
      startedAt_(std::chrono::steady_clock::now())
{
    state = sessionOperation::SUBMIT;
}

SessionOperationExecution::~SessionOperationExecution() = default;

std::string SessionOperationExecution::implementationName() const
{
    return "session-operation";
}

std::string SessionOperationExecution::describeState(StateValue value) const
{
    switch (static_cast<StateValue>(value))
    {
        case sessionOperation::SUBMIT:
            return "session:SUBMIT";

        case sessionOperation::AWAIT:
            return "session:AWAIT";

        case sessionOperation::SETTLE:
            return "session:SETTLE";

        default:
            return StateMachine::describeState(value);
    }
}

bool SessionOperationExecution::settled() const
{
    return settled_;
}

void SessionOperationExecution::execute()
{
    switch (state)
    {
        case sessionOperation::SUBMIT:
        {
            // Submit through the existing scope boundary. Never blocks.
            const bool submitted = submitWork_(failureMessage_);

            state = submitted ? sessionOperation::AWAIT : sessionOperation::SETTLE;
        }

        break;

        case sessionOperation::AWAIT:
        {
            // Own waiting and own timeout. The completion is observed, never
            // called back.
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startedAt_);

            if (elapsed >= ownTimeout_)
            {
                failureMessage_ = "the session operation did not complete within this "
                                  "execution's own bound";
                state = sessionOperation::SETTLE;
                return;
            }

            database::CompletedOperation record;

            if (!store_->scope()->takeCompletedFor(owner_, record))
                return;

            if (record.status != database::OperationStatus::Succeeded)
            {
                failureMessage_ = record.message;
                state = sessionOperation::SETTLE;
                return;
            }

            state = sessionOperation::SETTLE;
        }

        break;

        case sessionOperation::SETTLE:
        {
            settled_ = true;

            if (emitter_ != nullptr && !correlationId_.empty())
            {
                protocol::InvocationOutcome outcome;

                if (failureMessage_.empty())
                {
                    outcome.succeeded = true;
                    outcome.resultType = resultType_;
                    outcome.result = buildResult_();
                }
                else
                {
                    outcome.succeeded = false;

                    outcome.error.failure = protocol::ProtocolFailure::Internal;
                    outcome.error.message = failureMessage_;
                    outcome.error.executed = false;
                    outcome.error.retryable = false;
                }

                emitter_->settle(correlationId_, outcome);
            }

            // An emitter-less execution still reports its coherent result: the
            // result builder is invoked so a consumer observing the execution
            // applies what the load actually reported. The result itself is
            // not published anywhere; the execution owns its observation.
            if (emitter_ == nullptr && failureMessage_.empty())
                buildResult_();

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

// ---------------------------------------------------------------------------
// HandoffReportCapture
// ---------------------------------------------------------------------------

void HandoffReportCapture::emit(std::string_view, std::string_view, protocol::StreamPhase,
                                const protocol::Value&)
{
    // Streamed report increments are not presented here; the coherent settled
    // report is what the handoff persists.
}

bool HandoffReportCapture::defer(std::string_view, const protocol::InvocationCancellation&)
{
    // The single capture claims its correlation identity; the bounded capacity
    // of the serving session is not exhausted by one capture.
    return true;
}

void HandoffReportCapture::settle(std::string_view, const protocol::InvocationOutcome& outcome)
{
    succeeded_ = outcome.succeeded;

    if (outcome.succeeded)
    {
        std::string text;

        if (outcome.result.isObject() && outcome.result.member("text") != nullptr &&
            outcome.result.member("text")->isString() &&
            outcome.result.member("text")->asString(text))
            text_ = text;
    }
    else
        errorMessage_ = outcome.error.describe();

    ready_.store(true);
}

bool HandoffReportCapture::ready() const
{
    return ready_.load();
}

bool HandoffReportCapture::succeeded() const
{
    return succeeded_;
}

std::string HandoffReportCapture::text() const
{
    return text_;
}

std::string HandoffReportCapture::errorMessage() const
{
    return errorMessage_;
}

// ---------------------------------------------------------------------------
// HandoffPrepareExecution
// ---------------------------------------------------------------------------

HandoffPrepareExecution::HandoffPrepareExecution(StateMachineList& machines,
                                                 NativeSessionCapability* owner,
                                                 std::string sessionId,
                                                 std::string handoffId,
                                                 std::string report,
                                                 std::string provider,
                                                 std::string model,
                                                 bool requestReport,
                                                 std::string correlationId,
                                                 protocol::InvocationEmitter* emitter)
    : machines_(machines),
      owner_(owner),
      sessionId_(std::move(sessionId)),
      handoffId_(std::move(handoffId)),
      report_(std::move(report)),
      provider_(std::move(provider)),
      model_(std::move(model)),
      requestReport_(requestReport),
      correlationId_(std::move(correlationId)),
      emitter_(emitter),
      startedAt_(std::chrono::steady_clock::now())
{
    state = handoffPrepare::RESOLVE;
}

HandoffPrepareExecution::~HandoffPrepareExecution() = default;

std::string HandoffPrepareExecution::implementationName() const
{
    return "handoff-prepare";
}

std::string HandoffPrepareExecution::describeState(StateValue value) const
{
    switch (static_cast<StateValue>(value))
    {
        case handoffPrepare::RESOLVE:
            return "session:RESOLVE";

        case handoffPrepare::AWAIT_PERSIST:
            return "session:AWAIT_PERSIST";

        case handoffPrepare::AWAIT_REPORT:
            return "session:AWAIT_REPORT";

        case handoffPrepare::PERSIST_REPORT:
            return "session:PERSIST_REPORT";

        case handoffPrepare::SETTLE:
            return "session:SETTLE";

        default:
            return StateMachine::describeState(value);
    }
}

bool HandoffPrepareExecution::settled() const
{
    return settled_;
}

void HandoffPrepareExecution::persistReport(const std::string& reportText)
{
    persistOwner_ = correlationId_ + "-handoff";

    persistence_ = store_->createHandoff(sessionId_, handoffId_, reportText,
                                          provider_, model_, persistOwner_);

    if (!persistence_.submitted())
        failureMessage_ = persistence_.failureMessage;
}

void HandoffPrepareExecution::execute()
{
    switch (state)
    {
        case handoffPrepare::RESOLVE:
        {
            store_ = owner_->tryAcquireStore();

            if (store_ == nullptr)
            {
                failureMessage_ = "the session store is not available";
                state = handoffPrepare::SETTLE;
                return;
            }

            if (requestReport_)
            {
                // Request the continuity report through the existing inference
                // capability. Automatic agentic dispatch is not a prerequisite;
                // the capture settles from whatever context the inference work
                // runs in.
                capture_ = std::make_shared<HandoffReportCapture>();

                protocol::InvocationRequest reportRequest;

                reportRequest.operation = "inference.chat";

                protocol::Value arguments = protocol::Value::object();

                arguments.setMember("prompt", protocol::Value::text(
                    "Produce a continuity report for this session: summarize the mission "
                    "objectives, completed work, outstanding work, unresolved tool-call "
                    "relationships, important decisions and the current direction. The report "
                    "will replace your inference context; the session's durable state is "
                    "retained unchanged."));
                arguments.setMember("sessionId", protocol::Value::text(sessionId_));

                reportRequest.arguments = std::move(arguments);
                reportRequest.correlationId = correlationId_ + "-report";
                reportRequest.emitter = capture_.get();

                protocol::InvocationOutcome reportOutcome;
                protocol::ProtocolError reportError;

                const bool invoked =
                    owner_->registry()->invoke(reportRequest, reportOutcome, reportError);

                if (!invoked || (!reportOutcome.deferred && !reportOutcome.succeeded))
                {
                    failureMessage_ = reportError.describe();
                    state = handoffPrepare::SETTLE;
                    return;
                }

                state = handoffPrepare::AWAIT_REPORT;
            }
            else
            {
                persistReport(report_);

                state = persistence_.submitted() ? handoffPrepare::AWAIT_PERSIST
                                                : handoffPrepare::SETTLE;
            }
        }

        break;

        case handoffPrepare::AWAIT_PERSIST:
        {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startedAt_);

            if (elapsed >= ownTimeout_)
            {
                failureMessage_ = "the handoff persistence did not complete within this "
                                  "execution's own bound";
                state = handoffPrepare::SETTLE;
                return;
            }

            database::CompletedOperation record;

            if (!store_->scope()->takeCompletedFor(persistOwner_, record))
                return;

            if (record.status != database::OperationStatus::Succeeded ||
                persistence_.outcome == nullptr || !persistence_.outcome->succeeded)
            {
                failureMessage_ = persistence_.outcome != nullptr && !persistence_.outcome->message.empty()
                                      ? persistence_.outcome->message : record.message;
                state = handoffPrepare::SETTLE;
                return;
            }

            state = handoffPrepare::SETTLE;
        }

        break;

        case handoffPrepare::AWAIT_REPORT:
        {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startedAt_);

            if (elapsed >= ownTimeout_)
            {
                failureMessage_ = "the requested continuity report did not settle within this "
                                  "execution's own bound";
                state = handoffPrepare::SETTLE;
                return;
            }

            if (!capture_->ready())
                return;

            if (!capture_->succeeded())
            {
                failureMessage_ = capture_->errorMessage();
                state = handoffPrepare::SETTLE;
                return;
            }

            state = handoffPrepare::PERSIST_REPORT;
        }

        break;

        case handoffPrepare::PERSIST_REPORT:
        {
            persistReport(capture_->text());

            state = persistence_.submitted() ? handoffPrepare::AWAIT_PERSIST
                                            : handoffPrepare::SETTLE;
        }

        break;

        case handoffPrepare::SETTLE:
        {
            settled_ = true;

            if (emitter_ != nullptr && !correlationId_.empty())
            {
                protocol::InvocationOutcome outcome;

                if (failureMessage_.empty() && persistence_.outcome != nullptr &&
                    persistence_.outcome->succeeded)
                {
                    outcome.succeeded = true;
                    outcome.resultType = "session_handoff";

                    protocol::Value value = handoffValue(persistence_.outcome->handoff);

                    value.setMember("created", protocol::Value::boolean(persistence_.outcome->created));
                    value.setMember("requestedReport", protocol::Value::boolean(requestReport_));

                    outcome.result = std::move(value);
                }
                else
                {
                    outcome.succeeded = false;

                    outcome.error.failure = protocol::ProtocolFailure::Internal;
                    outcome.error.message = failureMessage_;
                    outcome.error.executed = false;
                    outcome.error.retryable = false;
                }

                emitter_->settle(correlationId_, outcome);
            }

            owner_->recordExecutionSettled();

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

// ---------------------------------------------------------------------------
// HandoffActivationExecution
// ---------------------------------------------------------------------------

HandoffActivationExecution::HandoffActivationExecution(StateMachineList& machines,
                                                        NativeSessionCapability* owner,
                                                        std::string sessionId,
                                                        std::string handoffId,
                                                        context::ContextBudget budget,
                                                        std::string correlationId,
                                                        protocol::InvocationEmitter* emitter)
    : machines_(machines),
      owner_(owner),
      sessionId_(std::move(sessionId)),
      handoffId_(std::move(handoffId)),
      budget_(budget),
      correlationId_(std::move(correlationId)),
      emitter_(emitter),
      startedAt_(std::chrono::steady_clock::now())
{
    state = handoffActivate::SUBMIT;
}

HandoffActivationExecution::~HandoffActivationExecution() = default;

std::string HandoffActivationExecution::implementationName() const
{
    return "handoff-activate";
}

std::string HandoffActivationExecution::describeState(StateValue value) const
{
    switch (static_cast<StateValue>(value))
    {
        case handoffActivate::SUBMIT:
            return "session:SUBMIT";

        case handoffActivate::AWAIT:
            return "session:AWAIT";

        case handoffActivate::REQUEST:
            return "session:REQUEST";

        case handoffActivate::SETTLE:
            return "session:SETTLE";

        default:
            return StateMachine::describeState(value);
    }
}

bool HandoffActivationExecution::settled() const
{
    return settled_;
}

void HandoffActivationExecution::execute()
{
    switch (state)
    {
        case handoffActivate::SUBMIT:
        {
            store_ = owner_->tryAcquireStore();

            if (store_ == nullptr)
            {
                failureMessage_ = "the session store is not available";
                state = handoffActivate::SETTLE;
                return;
            }

            // The activation marks the durable handoff record. Session identity,
            // complete authoritative history, TODOs, evidence and execution
            // records are untouched by it.
            activationOwner_ = correlationId_ + "-activate";

            activation_ = store_->activateHandoff(handoffId_, handoffId_, activationOwner_);

            state = activation_.submitted() ? handoffActivate::AWAIT
                                            : handoffActivate::SETTLE;
        }

        break;

        case handoffActivate::AWAIT:
        {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startedAt_);

            if (elapsed >= ownTimeout_)
            {
                failureMessage_ = "the handoff activation did not complete within this "
                                  "execution's own bound";
                state = handoffActivate::SETTLE;
                return;
            }

            database::CompletedOperation record;

            if (!store_->scope()->takeCompletedFor(activationOwner_, record))
                return;

            if (record.status != database::OperationStatus::Succeeded ||
                activation_.outcome == nullptr || !activation_.outcome->succeeded)
            {
                failureMessage_ = activation_.outcome != nullptr && !activation_.outcome->message.empty()
                                      ? activation_.outcome->message : record.message;
                state = handoffActivate::SETTLE;
                return;
            }

            state = handoffActivate::REQUEST;
        }

        break;

        case handoffActivate::REQUEST:
        {
            // Request the handoff-rooted context construction. It settles the
            // correlated response when it completes, at a safe inference request
            // boundary; an in-flight request keeps its original context.
            const bool requested = owner_->contextManager()->requestConstruction(
                sessionId_, budget_, true, emitter_, correlationId_, handoffId_);

            if (!requested)
            {
                failureMessage_ = "the handoff-rooted context construction could not be requested";
                state = handoffActivate::SETTLE;
                return;
            }

            // This execution's own obligations are settled; the correlated
            // response arrives later from the construction execution.
            owner_->recordExecutionSettled();
            settled_ = true;

            state = system::FINISHED;
        }

        break;

        case handoffActivate::SETTLE:
        {
            settled_ = true;

            if (emitter_ != nullptr && !correlationId_.empty())
            {
                protocol::InvocationOutcome outcome;

                outcome.succeeded = false;

                outcome.error.failure = protocol::ProtocolFailure::Internal;
                outcome.error.message = failureMessage_;
                outcome.error.executed = false;
                outcome.error.retryable = false;

                emitter_->settle(correlationId_, outcome);
            }

            owner_->recordExecutionSettled();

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

// ---------------------------------------------------------------------------
// NativeSessionCapability
// ---------------------------------------------------------------------------

NativeSessionCapability::NativeSessionCapability(StateMachineList& machines,
                                                session::SessionReadinessStore& storeReadiness,
                                                std::string scopeName,
                                                session::NowTracker* nowTracker,
                                                context::ContextManager* contextManager,
                                                protocol::CapabilityRegistry* capabilityRegistry,
                                                ThreadedRegistry* workers,
                                                inference::InferenceProviderRegistry* providers,
                                                configuration::ConfigurationStore* configurationStore,
                                                connection::ProviderConnectionSettings connectionSettings,
                                                projects::WorkspaceResolver* workspaceResolver,
                                                projects::ProjectRegistry* projectRegistry,
                                                commander::MissionCommanderRegistry* commanders,
                                                std::function<void(const protocol::Value&)> missionNotifier)
    : machines_(machines),
      storeReadiness_(storeReadiness),
      scopeName_(std::move(scopeName)),
      nowTracker_(nowTracker),
      contextManager_(contextManager),
      capabilityRegistry_(capabilityRegistry),
      workers_(workers),
      providers_(providers),
      configurationStore_(configurationStore),
      connectionSettings_(std::move(connectionSettings)),
      workspaceResolver_(workspaceResolver),
      projectRegistry_(projectRegistry),
      commanders_(commanders),
      missionNotifier_(std::move(missionNotifier)),
      repetitionGuard_(std::make_unique<workers::ToolRepetitionGuard>(commanders))
{
}

NativeSessionCapability::~NativeSessionCapability() = default;

// Mission 13.3: commit the session's reasoning budget setting through the
// existing persistence boundary. A repeated write replaces the stored value,
// so the operator's last selection is what reconnecting and restarting the
// engine restore. Returns whether the persistence submission was accepted;
// a refusal is reported with its real reason and is never accommodated.
bool NativeSessionCapability::persistReasoningBudget(const std::string& sessionId,
                                                     std::int64_t tokens)
{
    std::shared_ptr<session::SessionStore> store = tryAcquireStore();

    if (store == nullptr)
        return false;

    const std::string owner = "session-reasoning-budget-set-" + sessionId + "-"
                            + std::to_string(++persistSubmitCount_);

    const auto submitted = store->setSessionMetadata(sessionId, reasoningBudgetMetadataKey,
                                                    std::to_string(tokens), owner);

    return submitted.submitted();
}

void NativeSessionCapability::setResolvedWorkspace(protocol::Value& value,
                                                  const std::string& sessionId) const
{
    if (workspaceResolver_ == nullptr)
        return;

    const projects::WorkspaceResolution resolution = workspaceResolver_->resolve(sessionId);

    if (resolution.resolved)
    {
        value.setMember("projectId", protocol::Value::text(resolution.projectId));
        value.setMember("workspaceRoot", protocol::Value::text(resolution.workspaceRoot));
        value.setMember("projectName", protocol::Value::text(resolution.projectName));
    }
}


std::shared_ptr<agent::AgentLoop> NativeSessionCapability::ensureAgentLoop(const std::string& sessionId)
{
    return ensureAgentLoop(sessionId, false);
}

std::shared_ptr<agent::AgentLoop> NativeSessionCapability::ensureAgentLoop(const std::string& sessionId,
                                                                           bool establishedByRestoration)
{
    std::lock_guard<std::mutex> lock(loopsMutex_);

    const auto found = agentLoops_.find(sessionId);

    if (found != agentLoops_.end())
    {
        std::shared_ptr<agent::AgentLoop> existing = found->second.lock();
        if (existing != nullptr)
            return existing;
    }

    std::shared_ptr<session::SessionStore> store = tryAcquireStore();

    if (store == nullptr || sessionId.empty() || workers_ == nullptr)
        return nullptr;

    // The session's outgoing inference queue is established with its loop;
    // the loop is admitted for independent execution through the threaded
    // registry. Its initialization function is the instance's own entry point.
    auto queue = std::make_shared<queue::OutgoingInferenceQueue>();
    agentQueues_[sessionId] = queue;

    agent::AgentLoopSettings settings;

    // The one authoritative deadline policy this session's loop takes from. No
    // bound is derived here.
    settings.deadlinePolicy = deadlinePolicy_;

    // Engine-owned restoration: the restart policy, whether this loop is
    // established by startup restoration or by an explicit operator action,
    // the selected provider's capacity resolution and lifecycle publication.
    settings.resumeOnEngineRestart = resumeOnEngineRestart_;
    settings.establishedByRestoration = establishedByRestoration;
    settings.defaultProviderSelection = configuredDefaultProvider_;
    settings.defaultModelSelection = configuredDefaultModel_;
    settings.capacityResolutionSettled =
        [this](const std::string& provider, const std::string&)
        {
            return providerResolutionSettled(provider);
        };
    settings.lifecycleObserver = [this](const std::string& id) { publishLifecycle(id); };
    settings.providerSelectionObserver =
        [this](const std::string&, const std::string& provider, const std::string&)
        {
            ensureProviderReadiness(provider);
        };

    std::shared_ptr<agent::AgentLoop> loop = std::make_shared<agent::AgentLoop>(
        *workers_, settings, sessionId, store, capabilityRegistry_, queue.get(), nowTracker_,
        contextManager_, workspaceResolver_);

    // The repetition admission guard: the loop hands it to the tool workers it
    // dispatches, covering native and remotely supplied capabilities at their
    // common admission boundary. The loop itself contains no repetition
    // detection logic.
    loop->setToolRepetitionGuard(repetitionGuard_.get());
    // The session's persisted Repetition lookback setting is restored onto
    // the guard through the existing persistence boundary; the load never
    // blocks establishment.
    restoreRepetitionLookback(sessionId);

    workers_->registerThread("agent-loop-" + sessionId, loop);

    // The Mission Commander for this session: an independent registered state
    // machine evaluating and establishing continuation obligations. It is
    // admitted for independent execution alongside the loop, observes the
    // session's task records through the existing committed-change
    // notification infrastructure, and is published for the model-facing
    // mission capability.
    auto commander = std::make_shared<commander::MissionCommander>(
        sessionId, store, commander::MissionCommanderSettings(), loop, queue.get(),
        nowTracker_, store != nullptr ? store->changeNotifications() : nullptr,
        missionNotifier_);

    workers_->registerThread("mission-commander-" + sessionId, commander);

    // The independent execution deadline monitor for this session: it measures
    // the dispatched invocations against the same authoritative policy, requests
    // cancellation through the responsible execution subsystem on expiry and
    // reports an unresolved cancellation or settlement failure to this session's
    // commander. It is admitted for independent execution alongside the loop and
    // never executes anything itself.
    auto monitor = std::make_shared<execution::ExecutionDeadlineMonitor>(
        sessionId, store, deadlinePolicy_,
          [this, sessionId](const std::string& invocationId, std::string& report) {
              std::shared_ptr<agent::AgentLoop> loop = tryAgentLoop(sessionId);

              if (loop == nullptr)
              {
                  report = "the session's agent loop is unavailable";
                  return false;
              }

              return loop->cancelInvocation(invocationId, report);
          },
          [this, sessionId](const protocol::Value& occurrence) {
              std::shared_ptr<commander::MissionCommander> commander =
                  tryCommander(sessionId);

              if (commander == nullptr)
                  return;

              commander->reportExecutionFailure(occurrence);
          },
          // Execution lifecycle recovery: an unrecoverable invocation reaches a
          // truthful terminal settlement through the ordinary persistence boundary,
          // so it stops gating inference scheduling. No supervisory gate is
          // bypassed; once the invocation is settled, the existing delivery
          // mechanism carries corrective instructions normally.
          [this, sessionId](const std::string& invocationId,
                            const std::string& disposition,
                            const std::string& content, std::string& report) {
              std::shared_ptr<agent::AgentLoop> loop = tryAgentLoop(sessionId);

              if (loop == nullptr)
              {
                  report = "the session's agent loop is unavailable";
                  return false;
              }

              return loop->settleOrphanedInvocation(invocationId, disposition,
                                                   content, report);
          });

    workers_->registerThread("execution-deadline-monitor-" + sessionId, monitor);

    deadlineMonitors_[sessionId] = monitor;

    commandersBySession_[sessionId] = commander;

    if (commanders_ != nullptr)
        commanders_->publish(sessionId, commander);

    // The connection's own bounds load through the existing engine
    // configuration infrastructure. An unpublished configuration keeps the
    // documented defaults; a malformed section is reported, never accommodated.
    connection::ProviderConnectionSettings connectionBounds = connectionSettings_;

    const auto engineConfiguration = configurationStore_ != nullptr
        ? configurationStore_->tryAcquireEngine()
        : nullptr;

    if (engineConfiguration != nullptr)
    {
        connection::ProviderConnectionSettings configured;
        std::string message;

        if (connection::ProviderConnectionSettings::loadFromConfiguration(*engineConfiguration, configured, message))
            connectionBounds = configured;
        else
            connectionBoundsMessage_ = message;
    }

    // Each session's provider connection is admitted for independent execution
    // alongside its loop: it consumes that session's outgoing inference queue
    // through the production provider interface. When the engine has not
    // established the provider registry and configuration, the session simply
    // has no inference delivery; the loop reports its waiting truthfully.
    if (providers_ != nullptr && configurationStore_ != nullptr)
    {
        auto providerConnection = std::make_shared<connection::ProviderConnection>(
            connectionBounds, sessionId, queue.get(), *providers_, configurationStore_,
            capabilityRegistry_, store, nowTracker_, commanders_);

        workers_->registerThread("provider-connection-" + sessionId, providerConnection);
        providerConnections_[sessionId] = providerConnection;
    }

    // Mission 13.3: the session's persisted reasoning budget setting is
    // restored when its loop is established — switching sessions, reconnecting
    // and restarting the engine all reconstruct from the authoritative store.
    // Absence stays absence (Auto); an off-ladder value is reported and not
    // applied. The load is asynchronous through the existing persistence
    // boundary and never blocks establishment.
    restoreReasoningBudget(sessionId, loop);
    agentLoops_[sessionId] = loop;
    return loop;
}
namespace
{

// Engine-owned startup restoration: once the session store is ready, the
// durable lifecycle of every session is listed, and the loop of every active
// session whose lifecycle is not stopped is established. Active sessions with
// committed history but no durable lifecycle were established before durable
// lifecycles existed; they are restored too, paused, since their previous
// state was never recorded. Sessions are established one at a time, each
// once the previous restoration settled, so the shared database boundary is
// never flooded. One bounded polling execution; it never blocks the
// processing context.
class StartupRestorationExecution final : public StateMachine
{
public:
    using Step = std::function<bool()>;

    explicit StartupRestorationExecution(Step step) : step_(std::move(step))
    {
        state = sessionOperation::AWAIT;
    }

    std::string implementationName() const override { return "session-startup-restoration"; }

protected:
    void execute() override
    {
        if (state != sessionOperation::AWAIT)
        {
            state = system::FINISHED;
            return;
        }

        if (step_())
            state = system::FINISHED;
    }

private:
    Step step_;
};

}

void NativeSessionCapability::setSessionRestorationPolicy(bool resumeOnEngineRestart)
{
    resumeOnEngineRestart_ = resumeOnEngineRestart;
}

void NativeSessionCapability::setConfiguredProviderDefault(const std::string& provider,
                                                           const std::string& model)
{
    configuredDefaultProvider_ = provider;
    configuredDefaultModel_ = model;
}

void NativeSessionCapability::setProviderDiscovery(DiscoveryRequester requester)
{
    std::lock_guard<std::mutex> lock(readinessMutex_);
    discoveryRequester_ = std::move(requester);
}

void NativeSessionCapability::reportStartupRestoration(const std::string& phase,
                                                       const std::string& message,
                                                       std::size_t restoredCount)
{
    std::lock_guard<std::mutex> lock(startupMutex_);
    startupRestorationPhase_ = phase;
    startupRestorationMessage_ = message;
    startupRestoredCount_ = restoredCount;
}

std::shared_ptr<StateMachine> NativeSessionCapability::beginStartupRestoration()
{
    struct Progress
    {
        std::shared_ptr<session::SessionStore> store;
        std::shared_ptr<session::SessionMetadataListOutcome> outcome;
        std::string owner = "session-startup-restoration";
        bool submitted = false;
        // 0: listing sessions with a durable lifecycle; 1: listing established
        // sessions without one; 2: establishing the collected sessions in turn.
        int phase = 0;
        std::size_t restored = 0;
        std::size_t unrecorded = 0;
        std::size_t skipped = 0;
        std::string failures;
        std::string unsettled;
        std::chrono::steady_clock::time_point startedAt = std::chrono::steady_clock::now();

        // The sessions to restore, collected from both listings and then
        // established one at a time.
        struct Candidate
        {
            std::string sessionId;
            bool unrecorded = false;
        };

        std::vector<Candidate> candidates;
        std::size_t next = 0;
        std::shared_ptr<agent::AgentLoop> establishing;
        std::string establishingId;
        std::chrono::steady_clock::time_point establishingSince;
    };

    auto progress = std::make_shared<Progress>();

    reportStartupRestoration("awaiting-store", "awaiting the session store", 0);

    return machines_.create<StartupRestorationExecution>([this, progress]() -> bool
    {
        // The store becomes ready independently; its absence is waited for
        // within a bound and then reported, never assumed.
        constexpr auto storeBound = std::chrono::minutes(5);

        if (progress->store == nullptr)
        {
            progress->store = tryAcquireStore();

            if (progress->store == nullptr)
            {
                if (std::chrono::steady_clock::now() - progress->startedAt >= storeBound)
                {
                    reportStartupRestoration("failed", "the session store did not become ready; "
                                                       "no session was restored", 0);
                    return true;
                }

                return false;
            }
        }

        // Restored sessions are established one at a time: each loop's
        // initial authoritative scan and metadata reads share the scope's
        // bounded execution boundary, so establishing every session at once
        // would refuse submissions at the bound and fail restorations that
        // only needed to wait. The next session is established once the
        // previous loop's restoration has settled, or after a bound so one
        // session that cannot settle never withholds the others.
        if (progress->phase == 2)
        {
            constexpr auto settleBound = std::chrono::minutes(2);

            if (progress->establishing != nullptr)
            {
                if (!progress->establishing->restorationComplete())
                {
                    if (std::chrono::steady_clock::now() - progress->establishingSince < settleBound)
                        return false;

                    progress->unsettled += (progress->unsettled.empty() ? "" : ", ") +
                                           progress->establishingId;
                }

                progress->establishing = nullptr;
            }

            if (progress->next < progress->candidates.size())
            {
                const auto candidate = progress->candidates[progress->next++];

                reportStartupRestoration("restoring", "restoring session " +
                                                          std::to_string(progress->next) + " of " +
                                                          std::to_string(progress->candidates.size()),
                                         progress->restored);

                std::shared_ptr<agent::AgentLoop> loop = ensureAgentLoop(candidate.sessionId, true);

                if (loop != nullptr)
                {
                    ++progress->restored;

                    if (candidate.unrecorded)
                        ++progress->unrecorded;

                    progress->establishing = loop;
                    progress->establishingId = candidate.sessionId;
                    progress->establishingSince = std::chrono::steady_clock::now();
                }
                else
                    progress->failures += (progress->failures.empty() ? "" : ", ") + candidate.sessionId;

                return false;
            }

            std::string summary = std::to_string(progress->restored) + " session(s) restored";

            if (progress->unrecorded > 0)
                summary += " (" + std::to_string(progress->unrecorded) +
                           " established before durable lifecycles, restored paused)";

            summary += ", " + std::to_string(progress->skipped) +
                       " stopped or inactive session(s) not restored";

            if (!progress->unsettled.empty())
                summary += "; restoration did not settle within its bound: " + progress->unsettled;

            if (!progress->failures.empty())
                summary += "; could not be established: " + progress->failures;

            reportStartupRestoration(progress->failures.empty() ? "settled" : "failed", summary,
                                     progress->restored);
            return true;
        }

        // Two listings: sessions with a durable lifecycle, then established
        // sessions committed before durable lifecycles existed. The latter
        // have no recorded state, so the restoration decision restores them
        // paused whatever the restart policy.
        if (!progress->submitted)
        {
            const bool unrecorded = progress->phase == 1;
            const auto submitted = unrecorded
                ? progress->store->listSessionsWithHistoryLackingMetadata(agent::lifecycleMetadataKey,
                                                                          progress->owner)
                : progress->store->listSessionMetadataByKey(agent::lifecycleMetadataKey,
                                                            progress->owner);

            if (!submitted.submitted())
            {
                reportStartupRestoration("failed", std::string(unrecorded
                                                       ? "the sessions without a durable lifecycle"
                                                       : "the durable session lifecycles") +
                                                       " could not be listed: " + submitted.failureMessage,
                                         0);
                return true;
            }

            progress->outcome = submitted.outcome;
            progress->submitted = true;
            reportStartupRestoration("listing", unrecorded
                                                    ? "listing sessions established before durable lifecycles"
                                                    : "listing the durable session lifecycles", 0);
            return false;
        }

        database::CompletedOperation record;

        if (!progress->store->scope()->takeCompletedFor(progress->owner, record))
            return false;

        if (record.status != database::OperationStatus::Succeeded || progress->outcome == nullptr ||
            !progress->outcome->succeeded)
        {
            reportStartupRestoration("failed", std::string(progress->phase == 1
                                                   ? "the sessions without a durable lifecycle"
                                                   : "the durable session lifecycles") +
                                                   " could not be listed: " +
                                                   (progress->outcome != nullptr && !progress->outcome->message.empty()
                                                        ? progress->outcome->message
                                                        : record.message), 0);
            return true;
        }

        for (const session::SessionMetadataEntry& entry : progress->outcome->entries)
        {
            agent::LifecycleRecord lifecycle;
            std::string message;

            // A malformed lifecycle is restored (paused by the restoration
            // decision); only a durable stop and an inactive session are not.
            const bool parsed = progress->phase == 0 &&
                                agent::parseLifecycleRecord(entry.value, lifecycle, message);

            if (entry.sessionStatus != "active" ||
                (parsed && lifecycle.state == agent::lifecycleStopped))
            {
                ++progress->skipped;
                continue;
            }

            progress->candidates.push_back({ entry.sessionId, progress->phase == 1 });
        }

        progress->phase = progress->phase == 0 ? 1 : 2;
        progress->submitted = false;
        progress->outcome = nullptr;
        return false;
    });
}

// The failure class actually determined from the provider's own reported message.
// A determined permanent failure is reported as permanent; otherwise it is
// undetermined. Nothing is inferred from a single failed attempt.
std::string classifyDiscoveryFailure(const std::string& message)
{
    if (message.find("404") != std::string::npos ||
        message.find("not found") != std::string::npos ||
        message.find("unsupported") != std::string::npos)
        return "permanent";
    if (message.find("timeout") != std::string::npos ||
        message.find("timed out") != std::string::npos ||
        message.find("connection") != std::string::npos ||
        message.find("not available") != std::string::npos ||
        message.find("500") != std::string::npos ||
        message.find("502") != std::string::npos ||
        message.find("503") != std::string::npos)
        return "transient";
    return "undetermined";
}

// Re-probe a failed provider discovery with bounded attempts and increasing
// backoff. A determined permanent failure is never retried; the bounded retry
// exists so a transient startup failure does not stand as a permanent negative
// report while the same provider serves inference successfully.
void NativeSessionCapability::reProbeProviderReadiness(const std::string& provider)
{
    if (provider.empty())
        return;
    constexpr std::size_t maximumAttempts = 3;
    const std::int64_t backoffMillis[] = { 2000, 5000, 10000 };
    bool eligible = false;
    {
        std::lock_guard<std::mutex> lock(readinessMutex_);
        const auto found = readiness_.find(provider);
        if (found == readiness_.end())
            return;
        const ProviderReadiness& readiness = found->second;
        if (readiness.discovery != "failed")
            return;
        if (readiness.failureClass == "permanent")
            return;
        if (readiness.attemptCount >= maximumAttempts)
            return;
        const std::size_t index = readiness.attemptCount < 3 ? readiness.attemptCount : 2;
        eligible = currentEpochMillis() - readiness.lastAttemptAtMs >= backoffMillis[index];
    }
    if (!eligible)
        return;
    ensureProviderReadiness(provider);
}
void NativeSessionCapability::ensureProviderReadiness(const std::string& provider)
{
    if (provider.empty())
        return;

    DiscoveryRequester requester;

    {
        std::lock_guard<std::mutex> lock(readinessMutex_);

        if (!discoveryRequester_)
            return;

        const auto found = readiness_.find(provider);

        // Discovery is requested once per provider. A failed discovery is
        // re-probed on a status query with bounded backoff, so a transient
        // startup failure never stands as a permanent negative report while the
        // same provider actually serves inference.
        if (found != readiness_.end() && found->second.discovery != "failed")
            return;

        ProviderReadiness& readiness = readiness_[provider];
        readiness.discovery = "pending";
        readiness.message = "model discovery requested by the engine";
        readiness.models.clear();
        readiness.attemptCount += 1;
        readiness.lastAttemptAtMs = currentEpochMillis();
        requester = discoveryRequester_;
    }

    const bool requested = requester(provider,
        [this, provider](bool succeeded, const std::string& message,
                         const std::vector<inference::DiscoveredModel>& models)
        {
            {
                std::lock_guard<std::mutex> lock(readinessMutex_);
                ProviderReadiness& readiness = readiness_[provider];
                readiness.discovery = succeeded ? "succeeded" : "failed";
                readiness.message = message;
        readiness.models = models;
        readiness.failureClass = succeeded ? std::string() : classifyDiscoveryFailure(message);
            }

            // Every session observing this provider re-reports its readiness.
            std::vector<std::string> sessions;
            {
                std::lock_guard<std::mutex> lock(loopsMutex_);
                for (const auto& entry : agentLoops_)
                    sessions.push_back(entry.first);
            }

            for (const std::string& sessionId : sessions)
                publishLifecycle(sessionId);
        });

    if (!requested)
    {
        std::lock_guard<std::mutex> lock(readinessMutex_);
        ProviderReadiness& readiness = readiness_[provider];
        readiness.discovery = "failed";
        readiness.message = "model discovery could not be requested for provider " + provider;
        readiness.failureClass = "undetermined";
        readiness.attemptCount += 1;
        readiness.lastAttemptAtMs = currentEpochMillis();
    }
}

bool NativeSessionCapability::providerResolutionSettled(const std::string& provider) const
{
    std::lock_guard<std::mutex> lock(readinessMutex_);

    // Without engine-owned discovery there is nothing to wait for.
    if (!discoveryRequester_ || provider.empty())
        return true;

    const auto found = readiness_.find(provider);

    return found != readiness_.end() && found->second.discovery != "pending";
}

protocol::Value NativeSessionCapability::providerReadinessValue(const std::string& provider,
                                                                const std::string& model) const
{
    protocol::Value value = protocol::Value::object();

    value.setMember("provider", protocol::Value::text(provider));
    value.setMember("model", protocol::Value::text(model));

    if (provider.empty())
    {
        value.setMember("resolved", protocol::Value::boolean(false));
        value.setMember("discovery", protocol::Value::text("not-requested"));
        value.setMember("ready", protocol::Value::boolean(false));
        value.setMember("message", protocol::Value::text(
            "no provider is selected for this session; select a provider explicitly"));
        return value;
    }

    // The configured entry: an unknown selected provider is reported, never
    // silently replaced by another.
    const std::shared_ptr<const provider::ProviderConfiguration> configuration =
        configurationStore_ != nullptr ? configurationStore_->tryAcquireProviders() : nullptr;
    const bool resolved = configuration != nullptr && configuration->findById(provider) != nullptr;

    value.setMember("resolved", protocol::Value::boolean(resolved));

    std::string discovery = "not-requested";
    std::string message;
    bool listed = false;
    std::optional<std::int64_t> capacity;

    {
        std::lock_guard<std::mutex> lock(readinessMutex_);
        const auto found = readiness_.find(provider);

        if (found != readiness_.end())
        {
            discovery = found->second.discovery;
            message = found->second.message;

            for (const inference::DiscoveredModel& discovered : found->second.models)
                if (discovered.id == model)
                {
                    listed = true;
                    capacity = discovered.contextTokens;
                }
        }
    }

    value.setMember("discovery", protocol::Value::text(discovery));
    value.setMember("modelListed", protocol::Value::boolean(listed));

    if (capacity.has_value())
        value.setMember("capacityTokens", protocol::Value::integer(*capacity));

    const bool ready = resolved && discovery == "succeeded" && (model.empty() || listed);

    if (!resolved)
        message = configuration == nullptr
            ? "the provider configuration is not available"
            : "the selected provider " + provider + " is not configured; no other provider is "
              "substituted";
    else if (discovery == "succeeded" && !model.empty() && !listed)
        message = "the selected model " + model + " is not listed by provider " + provider;
    else if (ready)
        message = "the selected provider and model are available";

    value.setMember("ready", protocol::Value::boolean(ready));
    value.setMember("message", protocol::Value::text(message));
    return value;
}

void NativeSessionCapability::publishLifecycle(const std::string& sessionId)
{
    if (!missionNotifier_)
        return;

    protocol::Value content = protocol::Value::object();
    content.setMember("sessionId", protocol::Value::text(sessionId));
    content.setMember("kind", protocol::Value::text("agent.lifecycle"));
    missionNotifier_(content);
}

std::shared_ptr<agent::AgentLoop> NativeSessionCapability::tryAgentLoop(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(loopsMutex_);
    const auto found = agentLoops_.find(sessionId);
    return found == agentLoops_.end() ? nullptr : found->second.lock();
}

std::vector<AgentDeliveryDiagnosticRecord>
NativeSessionCapability::agentDeliveryDiagnostics() const
{
    std::vector<AgentDeliveryDiagnosticRecord> records;
    std::lock_guard<std::mutex> lock(loopsMutex_);

    for (const auto& entry : agentLoops_)
    {
        const std::shared_ptr<agent::AgentLoop> loop = entry.second.lock();
        if (loop == nullptr)
            continue;

        const agent::AgentStatus status = loop->status();
        AgentDeliveryDiagnosticRecord record;
        record.sessionId = status.sessionId;
        record.stateName = loop->describeState(status.state);
        record.paused = status.paused;
        record.stopped = status.stopped;
        record.pendingInvocationCount = status.pendingInvocationIds.size();
        record.pendingResultCount = status.pendingResultIds.size();
        record.blockingReason = status.blockingReason;
        record.contextFailure = status.blockingContextFailure;
        record.observedSeq = status.observedSeq;
        record.coveredSeq = status.coveredSeq;
        record.contextRevision = status.activeContextRevision;
        record.blockedDeliveryIds = status.blockedDeliveryIds;
        records.push_back(std::move(record));
    }

    return records;
}

// The session's provider connection, when established. Absence stays absence:
// a session without inference delivery reports no connection, and nothing is
// invented in its place.
std::shared_ptr<connection::ProviderConnection> NativeSessionCapability::tryProviderConnection(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(loopsMutex_);
    const auto found = providerConnections_.find(sessionId);
    return found == providerConnections_.end() ? nullptr : found->second.lock();
}

std::shared_ptr<commander::MissionCommander> NativeSessionCapability::tryCommander(const std::string& sessionId) const
{
    std::lock_guard<std::mutex> lock(loopsMutex_);

    const auto found = commandersBySession_.find(sessionId);

    return found == commandersBySession_.end() ? nullptr : found->second.lock();
}

void NativeSessionCapability::setExecutionDeadlinePolicy(const execution::DeadlinePolicy& policy)
{
    deadlinePolicy_ = policy;
}

// HOTFIX — Fragmented File Read Detection: the engine-wide read-fragmentation
// detection policy is made available to the repetition guard that owns the
// detection. Resolved once at startup from the authoritative engine-wide
// configuration; the compiled defaults stand when no policy is set.
void NativeSessionCapability::setReadFragmentationPolicy(const workers::ReadFragmentationPolicy& policy)
{
    if (repetitionGuard_ != nullptr)
        repetitionGuard_->setReadFragmentationPolicy(policy);
}


const protocol::CapabilityDeclaration& NativeSessionCapability::declaration() const
{
    static const protocol::CapabilityDeclaration declared = [] {
        protocol::CapabilityDeclaration declaration;

        declaration.namespaceName = sessionNamespace;
        declaration.description =
            "Native session persistence and context management. Sessions carry information "
            "independent of any inference request, model, provider or process lifetime. The "
            "inference context is a disposable working projection of durable session records; "
            "reconstruction never rewrites history. The model is already executing within an "
            "established session: operations that act on the current session target it by "
            "default, with the originating session identity supplied authoritatively by the "
            "engine, so the model need not supply a session identifier. An explicit sessionId "
            "supports intentional cross-session operations. session.create establishes a "
            "separate, independent session; session.rename changes the title of the existing "
            "session; TODO creation, updates and retrieval default to the session the model "
            "executes in.";
        declaration.origin = sessionHostingOrigin;

        declaration.operations.push_back(operation(
            "create",
            "Create a new, separate and independent session with a stable identity. This "
            "establishes a session distinct from the one you are executing in; it never "
            "targets the current session. Repeating creation with the same identity reports "
            "the existing session.",
            "session_created",
            {
                parameter("sessionId", "string", "A stable session identity. Generated when empty.", false, false),
                parameter("projectScope", "string", "The registered project identity the session belongs to. Empty leaves the session unassociated; a supplied identity must name a registered project.", false, false),
                parameter("title", "string", "A human-readable session title.", false, false),
                parameter("mission", "string", "The mission instruction carried by the session.", false, false)
            }));
        declaration.operations.push_back(operation(
            "rename",
            "Change the title of the existing session. The rename defaults to the session the "
            "model executes in and never creates another session; an explicit sessionId renames "
            "another session intentionally. Session history, TODOs, evidence and execution "
            "records are untouched.",
            "session_renamed",
            {
                parameter("sessionId", "string", "The session to rename. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session rename.", false, false),
                parameter("title", "string", "The new human-readable session title.", true)
            }));

        declaration.operations.push_back(operation(
            "agent.status", "Inspect the native agent loop state.", "agent_status",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));
        declaration.operations.push_back(operation(
            "agent.pause", "Pause automatic model delivery.", "agent_pause",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));
        declaration.operations.push_back(operation(
            "agent.resume", "Resume normal automatic progression.", "agent_resume",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));
        declaration.operations.push_back(operation(
            "agent.stop", "Stop the native agent loop for this session.", "agent_stop",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));
        declaration.operations.push_back(operation(
            "agent.cancel", "Request cancellation of affected running work.", "agent_cancel",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));
        declaration.operations.push_back(operation(
            "agent.cancel_invocation", "Terminate the execution behind one outstanding tool invocation through the responsible execution subsystem. It reports what actually happened: an identity this engine does not hold, or an invocation whose command is not executing, is refused rather than reported as terminated.",
            "agent_cancel_invocation",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
              parameter("invocationId", "string", "The outstanding tool invocation to terminate.", true) }));
        declaration.operations.push_back(operation(
            "agent.submit", "Submit a user message.", "agent_submit",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
              parameter("content", "string", "The user message.", true),
              parameter("provider", "string", "A configured provider entry id.", false),
              parameter("model", "string", "A model override.", false) }));
        declaration.operations.push_back(operation(
            "agent.pending.send", "Send one pending tool result with operator intervention.", "agent_pending_send",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
              parameter("invocationId", "string", "The pending tool invocation identity.", true) }));
        declaration.operations.push_back(operation(
            "agent.pending.withhold", "Keep one pending tool result without delivery.", "agent_pending_withhold",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
              parameter("invocationId", "string", "The pending tool invocation identity.", true) }));
        declaration.operations.push_back(operation(
            "agent.pending.delete", "Delete the pending delivery obligation without erasing history.", "agent_pending_delete",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
              parameter("invocationId", "string", "The pending tool invocation identity.", true) }));
        declaration.operations.push_back(operation(
            "agent.pending.delete_all", "Delete every pending tool-result delivery obligation without erasing history.", "agent_pending_delete_all",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));

        declaration.operations.push_back(operation(
            "agent.auto_continue", "Read or set the session's Auto-continue setting. The setting is owned by the engine session, persisted across interface reloads and engine restarts, independently configurable for each session, and applied without an engine restart. Its absence reports the current setting; its presence sets it.",
            "agent_auto_continue",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
              parameter("enabled", "boolean", "Set the setting when present.", false) }));
        declaration.operations.push_back(operation(
            "agent.repetition_lookback", "Read or set the session's Repetition lookback setting: how many of the session's most recent actual tool executions the repetition guard considers. The setting is owned by the engine session, persisted across interface reloads and engine restarts, independently configurable for each session, and applied without an engine restart. Default 20; minimum 3. Its absence reports the current setting; its presence sets it.",
            "agent_repetition_lookback",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
              parameter("lookback", "integer", "Set the setting when present.", false) }));


        declaration.operations.push_back(operation(
            "agent.reasoning_budget", "Read or set the session's reasoning budget setting. The setting is owned by the engine session, persisted across interface reloads and engine restarts, independently configurable for each session, and applied without an engine restart on the next inference request. Its absence reports the current setting; its presence sets it.",
            "agent_reasoning_budget",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
              parameter("tokens", "integer", "Set the setting when present.", false) }));
        declaration.operations.push_back(operation(
            "agent.authorize_restart", "Record a one-time restart continuation authorization: the next engine instance resumes this session once on restoration if it was running, then the authorization is consumed. It never starts or resumes anything in this engine instance.",
            "agent_restart_authorization",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));
        declaration.operations.push_back(operation(
            "agent.continue", "Request continuation explicitly: the Mission Commander establishes the continuation obligation through the authoritative boundary without fabricating user authorship.",
            "agent_continue",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));

        declaration.operations.push_back(operation(
            "list", "Discover the sessions this engine has persisted.", "session_list", {}));

        declaration.operations.push_back(operation(
            "get", "Inspect one session's current state and committed record counts.",
            "session_state",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));

        declaration.operations.push_back(operation(
            "history", "Retrieve the committed history of a session. Context filtering never "
                       "deletes authoritative records; the full history remains available.",
            "session_history",
            {
                parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
                parameter("afterSeq", "integer", "Only records after this sequence.", false, false),
                parameter("kind", "string", "Only records of this kind.", false, false),
                parameter("offset", "integer", "Start this window at this position of the committed history.", false, false),
                parameter("limit", "integer", "Records one window asks the store for.", false, false)
            }));
        declaration.operations.push_back(operation(
            "now", "Observe NOW information for a session: requests currently being assembled, "
                   "their evolving thinking, response text, tool calls and reported progress. "
                   "NOW is runtime observation, not durable authority.",
            "session_now",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));

        declaration.operations.push_back(operation(
            "context", "Inspect the active and candidate context projections of a session: "
                       "revision, estimated consumption, headroom, excluded categories and the "
                       "last optimization decision.",
            "session_context",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));
        declaration.operations.push_back(operation(
            "context.policy", "Read or set the engine-owned context selection policy. Its absence "
                        "reports the active and candidate policy identities, the mutually exclusive "
                        "source retention mode actually in effect, the independently composable "
                        "exclusion strategies, the promotion pressure and churn bounds, and whether "
                        "an experimental candidate policy is established. Its presence sets the "
                        "experimental candidate policy only: it triggers candidate recalculation and "
                        "never alters the active projection and never implicitly promotes a "
                        "candidate. All accounting and policy evaluation remain engine-owned; the "
                        "browser is a control and presentation surface only.",
            "session_context_policy",
            {
                parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
                parameter("sourceRetentionMode", "string", "One of retain-historical, retain-oldest, consolidate-overlapping, replace-superseded. Sets the experimental candidate policy when present.", false, false),
                parameter("recentInteractionRecords", "integer", "The recent interaction window. Sets the experimental candidate policy when present.", false, false),
                parameter("excludeSupersededFileReads", "boolean", "Range-aware superseded source-read exclusion. Sets the experimental candidate policy when present.", false, false),
                parameter("excludeRedundantToolResults", "boolean", "Duplicate tool-result exclusion. Sets the experimental candidate policy when present.", false, false),
                parameter("excludeRepeatedDirectoryListings", "boolean", "Repeated directory-listing exclusion. Sets the experimental candidate policy when present.", false, false),
                parameter("excludeObsoleteDiagnostics", "boolean", "Obsolete diagnostic exclusion. Sets the experimental candidate policy when present.", false, false),
                parameter("excludeSettledHistoricalReasoning", "boolean", "Settled historical reasoning exclusion. Sets the experimental candidate policy when present.", false, false),
                parameter("excludeHistoricalSourceSnapshots", "boolean", "Historical source-snapshot exclusion. Sets the experimental candidate policy when present.", false, false),
                parameter("excludeConsolidatedSourceRanges", "boolean", "Overlapping-range consolidation exclusion. Sets the experimental candidate policy when present.", false, false),
                parameter("promotionPressurePercent", "integer", "The promotion pressure percent. Sets the experimental candidate policy when present.", false, false),
                parameter("promotionChurnBound", "integer", "The promotion churn bound. Sets the experimental candidate policy when present.", false, false),
                parameter("recalculate", "boolean", "Request candidate recalculation under the experimental policy.", false, true, protocol::Value::boolean(false))
            }));

        declaration.operations.push_back(operation(
            "context.log", "Export a CSV context log: every reported fact about the session's "
                           "context — projections, accounting, evaluation, selection policy, "
                           "exclusions, construction cost, lifecycle and provider selection — "
                           "especially the information the current candidate decision uses. "
                           "The engine owns the log; the interface only delivers it. Absence is "
                           "reported as absence and no figure is computed",
            "session_context_log",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session export.", false, false) }));
        declaration.operations.push_back(operation(
            "context.items", "Export the item-level contents of the constructed active and "
                           "candidate projections — every retained and excluded item exactly as "
                           "constructed, with record identity, correlation identities, resource "
                           "identity, observed fingerprint, covered line range, estimated token "
                           "cost, inclusion status and the applicable selection strategy — plus "
                           "per-resource retained token totals for both projections. The engine "
                           "owns the audit; it represents the final projection, never a "
                           "reconstruction of what selection should have produced",
            "session_context_items",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session export.", false, false) }));


        declaration.operations.push_back(operation(
            "rebuild", "Reconstruct a working context from authoritative records under the "
                       "effective budget. This is routine operation, not exceptional recovery.",
            "session_context_build",
            {
                parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
                parameter("budgetTokens", "integer", "The operator-configured context budget.", false, false),
                parameter("capacityTokens", "integer", "The provider/model physical capacity.", false, false),
                parameter("reserveTokens", "integer", "The reserved generation budget.", false, false),
                parameter("promote", "boolean", "Promote the constructed context at a safe boundary.",
                          false, true, protocol::Value::boolean(false))
            }));

        declaration.operations.push_back(operation(
            "promote", "Promote the candidate context at a safe inference request boundary after "
                       "its reconciliation with committed information.",
            "session_promotion",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));

        declaration.operations.push_back(operation(
            "optimize", "Evaluate whether replacing the active context is economically "
                       "advantageous. Inputs and reasoning are exposed; estimates are "
                       "distinguished from measured information.",
            "session_optimization",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));

        declaration.operations.push_back(operation(
            "handoff.prepare", "Prepare a session-preserving handoff from a supplied report, or "
                               "request a continuity report through the existing inference "
                               "capability. The durable session state is retained unchanged.",
            "session_handoff",
            {
                parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
                parameter("handoffId", "string", "A stable handoff identity. Generated when empty.", false, false),
                parameter("report", "string", "The supplied continuity report.", false, false),
                parameter("provider", "string", "The provider selection for the replacement context.", false, false),
                parameter("model", "string", "The model selection for the replacement context.", false, false),
                parameter("requestReport", "boolean", "Request the report through inference instead.",
                          false, true, protocol::Value::boolean(false))
            }));

        declaration.operations.push_back(operation(
            "handoff.activate", "Activate a prepared handoff: the inference-layer projection is "
                                "replaced while session identity, history, TODOs, evidence and "
                                "execution records are retained. Provider or model may change at "
                                "this boundary.",
            "session_handoff_activation",
            {
                parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
                parameter("handoffId", "string", "The prepared handoff identity.", true),
                parameter("budgetTokens", "integer", "The operator-configured context budget.", false, false),
                parameter("capacityTokens", "integer", "The provider/model physical capacity.", false, false),
                parameter("reserveTokens", "integer", "The reserved generation budget.", false, false)
            }));

        declaration.operations.push_back(operation(
            "todo.add", "Add a session-scoped TODO. The TODO belongs to the session you are "
                        "executing in by default; the originating session identity is supplied "
                        "authoritatively by the engine. An explicit sessionId targets another "
                        "session intentionally.", "session_todo",
            {
                parameter("sessionId", "string", "The target session. The TODO belongs to the session you are executing in by default; supply an explicit identity only for an intentional cross-session TODO.", false, false),
                parameter("todoId", "string", "A stable TODO identity. Generated when empty.", false, false),
                parameter("title", "string", "The TODO title.", true),
                parameter("details", "string", "The TODO details.", false, false)
            }));

        declaration.operations.push_back(operation(
            "todo.list", "List the TODOs of the session you are executing in by default; an "
                        "explicit sessionId lists another session's TODOs intentionally.", "session_todo_list",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session TODO.", false, false) }));

        declaration.operations.push_back(operation(
            "todo.update", "Update a session TODO's status. The TODO defaults to the session "
                        "you are executing in; an explicit sessionId updates another session's "
                        "TODO intentionally.", "session_todo",
            {
                parameter("sessionId", "string", "The target session. The TODO defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session TODO.", false, false),
                parameter("todoId", "string", "The TODO identity.", true),
                parameter("status", "string", "The new status.", true)
            }));

        declaration.operations.push_back(operation(
            "execution.record", "Record one execution attempt against a session. This is the "
                                "foundation for repetition evidence: repeated equivalent "
                                "operations against unchanged conditions are identifiable.",
            "session_execution",
            {
                parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
                parameter("operation", "string", "The operation performed.", true),
                parameter("invocationId", "string", "The invocation identity, when one exists.", false, false),
                parameter("conditionFingerprint", "string", "The fingerprint of the relevant conditions.", false, false),
                parameter("resultFingerprint", "string", "The fingerprint of the result.", false, false),
                parameter("outcome", "string", "The truthful recorded outcome.", false, false)
            }));

        declaration.operations.push_back(operation(
            "repetition", "Identify repeated equivalent operations against unchanged recorded "
                          "conditions and compare their results. The objective is detecting "
                          "absence of progress, not counting identical commands.",
            "session_repetition",
            {
                parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false),
                parameter("operation", "string", "The operation to examine.", true),
                parameter("minRun", "integer", "The minimum run length reported.", false, true,
                          protocol::Value::integer(2))
            }));

        declaration.operations.push_back(operation(
            "handoffs.list", "List a session's handoff history with lifecycle status.",
            "session_handoff_list",
            { parameter("sessionId", "string", "The target session. Defaults to the session you are executing in; supply an explicit identity only for an intentional cross-session operation.", false, false) }));

        return declaration;
    }();

    return declared;
}


// Mission 13.3: restore the session's persisted reasoning budget setting
// onto its loop. The load goes through the existing persistence boundary and
// never blocks establishment; the loop observes the completion on its own
// opportunities. Absence stays absence (Auto); an off-ladder value is
// reported and never applied. An operator setting applied while the load is
// in flight is never overwritten by the persisted value.
void NativeSessionCapability::restoreReasoningBudget(const std::string& sessionId,
                                                     std::shared_ptr<agent::AgentLoop> loop)
{
    std::shared_ptr<session::SessionStore> store = tryAcquireStore();

    if (store == nullptr)
        return;

    auto outcomeHolder = std::make_shared<std::shared_ptr<session::SessionMetadataOutcome>>();
    const std::string owner = "session-reasoning-budget-" + sessionId + "-"
                             + std::to_string(++restoreSubmitCount_);

    // An ordinary independently registered execution over the existing
    // persistence boundary. It submits the load once under its own owner,
    // observes its completion and applies the persisted value; it never blocks
    // establishment and never overwrites an operator setting applied while the
    // load was in flight.
    machines_.create<SessionOperationExecution>(
        machines_, store, owner, owner, nullptr, "session_reasoning_budget",
        [store, sessionId, owner, outcomeHolder](std::string& failureMessage) -> bool
        {
            const auto submitted = store->getSessionMetadata(
                sessionId, reasoningBudgetMetadataKey, owner);

            if (!submitted.submitted())
            {
                failureMessage = submitted.failureMessage;
                return false;
            }

            *outcomeHolder = submitted.outcome;

            return true;
        },
        [sessionId, loop, outcomeHolder]() -> protocol::Value
        {
            protocol::Value value = protocol::Value::object();

            const session::SessionMetadataOutcome& outcome = **outcomeHolder;

            // Absence stays absence: Auto. An off-ladder value is reported
            // and never applied; it is never coerced or substituted.
            if (!outcome.found)
                return value;

            const std::optional<std::int64_t> stored = parseStoredInteger(outcome.value);
            const std::optional<std::int64_t> rung =
                stored.has_value() ? provider::normalizeReasoningBudgetTokens(*stored)
                                   : std::nullopt;

            if (!rung.has_value())
            {
                value.setMember("sessionId", protocol::Value::text(sessionId));
                value.setMember("restored", protocol::Value::boolean(false));
                value.setMember("reason", protocol::Value::text(
                    "the persisted reasoning budget is not one of the established ladder rungs"));
                return value;
            }

            std::string refusalMessage;

            if (!loop->setReasoningBudgetTokens(*rung, refusalMessage))
            {
                value.setMember("sessionId", protocol::Value::text(sessionId));
                value.setMember("restored", protocol::Value::boolean(false));
                value.setMember("reason", protocol::Value::text(refusalMessage));
                return value;
            }

            value.setMember("sessionId", protocol::Value::text(sessionId));
            value.setMember("restored", protocol::Value::boolean(true));
            value.setMember("reasoningBudgetTokens", protocol::Value::integer(*rung));

            return value;
        });
}

void NativeSessionCapability::restoreRepetitionLookback(const std::string& sessionId)
{
    std::shared_ptr<session::SessionStore> store = tryAcquireStore();

    if (store == nullptr)
        return;

    auto outcomeHolder = std::make_shared<std::shared_ptr<session::SessionMetadataOutcome>>();
    const std::string owner = "session-repetition-lookback-" + sessionId + "-"
                             + std::to_string(++restoreSubmitCount_);

    // An ordinary independently registered execution over the existing
    // persistence boundary: it submits the load once under its own owner,
    // observes its completion and applies the resolved persisted value to the
    // guard. It never blocks establishment, and a setting already held for the
    // session — an operator setting or an authoritative observation — is never
    // overwritten by the in-flight load.
    machines_.create<SessionOperationExecution>(
        machines_, store, owner, owner, nullptr, "session_repetition_lookback",
        [store, sessionId, owner, outcomeHolder](std::string& failureMessage) -> bool
        {
            const auto submitted = store->getSessionMetadata(
                sessionId, session::repetitionLookbackMetadataKey, owner);

            if (!submitted.submitted())
            {
                failureMessage = submitted.failureMessage;
                return false;
            }

            *outcomeHolder = submitted.outcome;

            return true;
        },
        [sessionId, this, outcomeHolder]() -> protocol::Value
        {
            const session::SessionMetadataOutcome& outcome = **outcomeHolder;

            // Absence stays the default; text that is not a whole number stays
            // the default and is never repaired; a value below the minimum is
            // raised to the minimum.
            const std::int64_t resolved =
                session::resolveRepetitionLookback(outcome.value, outcome.found);

            if (!repetitionGuard_->holdsLookback(sessionId))
                repetitionGuard_->rememberLookback(sessionId, resolved, outcome.found);

            protocol::Value value = protocol::Value::object();

            value.setMember("sessionId", protocol::Value::text(sessionId));
            value.setMember("restored", protocol::Value::boolean(true));
            value.setMember("repetitionLookback",
                protocol::Value::integer(repetitionGuard_->lookback(sessionId)));

            return value;
        });
}

std::shared_ptr<session::SessionStore> NativeSessionCapability::tryAcquireStore() const
{
    return storeReadiness_.tryAcquire(scopeName_);
}

protocol::CapabilityRegistry* NativeSessionCapability::registry() const
{
    return capabilityRegistry_;
}

context::ContextManager* NativeSessionCapability::contextManager() const
{
    return contextManager_;
}

session::NowTracker* NativeSessionCapability::nowTracker() const
{
    return nowTracker_;
}

std::size_t NativeSessionCapability::invocationCount() const
{
    return invocationCount_;
}

std::size_t NativeSessionCapability::spawnedExecutionCount() const
{
    return spawnedExecutionCount_;
}

std::size_t NativeSessionCapability::refusedExecutionCount() const
{
    return refusedExecutionCount_;
}

std::size_t NativeSessionCapability::deferredRefusalCount() const
{
    return deferredRefusalCount_;
}

void NativeSessionCapability::recordExecutionSettled()
{
    if (inFlight_ > 0)
        --inFlight_;
}

protocol::InvocationOutcome NativeSessionCapability::refuse(protocol::ProtocolError& error,
                                                            protocol::ProtocolFailure kind,
                                                            const std::string& message,
                                                            bool executed, bool retryable)
{
    error.failure = kind;
    error.message = message;
    error.executed = executed;
    error.retryable = retryable;

    protocol::InvocationOutcome outcome;

    outcome.succeeded = false;
    outcome.error = error;

    return outcome;
}

protocol::InvocationOutcome NativeSessionCapability::invoke(const protocol::InvocationRequest& request,
                                                             protocol::ProtocolError& error)
{
    error = protocol::ProtocolError();

    ++invocationCount_;

    const std::string suffix = request.operation.size() > std::string(sessionNamespace).size() + 1
                                ? request.operation.substr(std::string(sessionNamespace).size() + 1)
                                : std::string();
    if (suffix.rfind("agent.", 0) == 0)
    {
        std::string sessionId;
        const protocol::Value* sessionMember = request.arguments.member("sessionId");
        if (sessionMember != nullptr)
            sessionMember->asString(sessionId);
        // The originating session is the default target: an invocation from a
        // serving tool worker carries the session identity through the request,
        // authoritatively. The model need not supply it; an explicit argument
        // supports an intentional cross-session operation.
        if (sessionId.empty())
            sessionId = request.sessionId;

        if (sessionId.empty())
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a session identity is required and no originating session was established",
                          false, false);
        // A one-time restart continuation authorization: recorded durably by
        // this engine instance and consumed exactly once by the restoration of
        // a later instance. It never starts, resumes or establishes anything
        // in this instance.
        if (suffix == "agent.authorize_restart")
        {
            // Operator authority only: a model-originated invocation carries
            // its originating session and is refused.
            if (!request.sessionId.empty())
                return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                              "a restart continuation authorization is an operator decision and "
                              "cannot be recorded by a model-originated invocation",
                              false, false);

            std::shared_ptr<session::SessionStore> store = tryAcquireStore();

            if (store == nullptr)
                return refuse(error, protocol::ProtocolFailure::Internal,
                              "the session store is not available for scope '" + scopeName_ + "'",
                              false, true);

            if (request.correlationId.empty() || request.emitter == nullptr)
                return refuse(error, protocol::ProtocolFailure::InvalidMessage,
                              "this invocation carries no correlation identity to settle", false, false);

            if (!request.emitter->defer(request.correlationId, [] { /* inert by design */ }))
                return refuse(error, protocol::ProtocolFailure::CapacityExhausted,
                              "the deferred settlement capacity is exhausted", false, true);

            agent::RestartAuthorization authorization;
            authorization.state = agent::authorizationAuthorized;
            authorization.authorizedByInstance = engineInstanceIdentity();
            authorization.authorizedAtMillis = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();

            const std::string text = agent::serializeRestartAuthorization(authorization);
            const std::string owner = "session-authorize-restart-" + request.correlationId;

            machines_.create<SessionOperationExecution>(
                machines_, store, owner, request.correlationId, request.emitter,
                "agent_restart_authorization",
                [store, sessionId, owner, text](std::string& failureMessage) -> bool
                {
                    const auto submitted = store->setSessionMetadata(
                        sessionId, agent::restartAuthorizationMetadataKey, text, owner);

                    if (!submitted.submitted())
                    {
                        failureMessage = submitted.failureMessage;
                        return false;
                    }

                    return true;
                },
                [sessionId, authorization]() -> protocol::Value
                {
                    protocol::Value value = protocol::Value::object();
                    value.setMember("sessionId", protocol::Value::text(sessionId));
                    value.setMember("state", protocol::Value::text(authorization.state));
                    value.setMember("authorizedByInstance",
                                    protocol::Value::text(authorization.authorizedByInstance));
                    value.setMember("authorizedAtMillis",
                                    protocol::Value::integer(authorization.authorizedAtMillis));
                    return value;
                });

            protocol::InvocationOutcome deferred;
            deferred.deferred = true;
            return deferred;
        }

        // Observing is not initiating: the status observation reads an already
        // established loop and reports its absence. Selecting a session and
        // polling its state must not start execution.
        const bool observational = suffix == "agent.status"
            || (suffix == "agent.auto_continue"
                && request.arguments.member("enabled") == nullptr)
            || (suffix == "agent.repetition_lookback"
                && request.arguments.member("lookback") == nullptr)
            || (suffix == "agent.reasoning_budget"
                && request.arguments.member("tokens") == nullptr);

        std::shared_ptr<agent::AgentLoop> loop = observational
            ? tryAgentLoop(sessionId)
            : ensureAgentLoop(sessionId);

        if (loop == nullptr)
        {
            if (!observational)
                return refuse(error, protocol::ProtocolFailure::NotFound,
                              "the session or session store is unavailable", false, true);

            // An unestablished loop is reported as absence, never invented.
            protocol::InvocationOutcome absent;
            absent.succeeded = true;
            absent.result = protocol::Value::object();
            absent.result.setMember("sessionId", protocol::Value::text(sessionId));
            absent.result.setMember("established", protocol::Value::boolean(false));

            return absent;
        }

        protocol::InvocationOutcome outcome;
        outcome.succeeded = true;
        outcome.result = protocol::Value::object();
        outcome.result.setMember("established", protocol::Value::boolean(true));
        if (suffix == "agent.pause")
            loop->pause();
        else if (suffix == "agent.resume")
            loop->resume();
        else if (suffix == "agent.stop")
        {
            // Stop settles the session's active and queued work truthfully and
            // immediately. It cancels the dispatched tool workers AND requests
            // cancellation of the session's provider connection, so an
            // outstanding inference request — in any phase, including prompt
            // prefill — is interrupted regardless of whether a token, streaming
            // event or completed response has arrived. The connection reports
            // what actually happened; this action does not assert termination.
            loop->stop();

            if (const std::shared_ptr<connection::ProviderConnection> connection =
                    tryProviderConnection(sessionId))
                connection->requestCancellation();
        }
        else if (suffix == "agent.cancel")
        {
            // Cancel requests cancellation of affected running work regardless
            // of the current inference phase. It reaches the dispatched tool
            // workers and the session's provider connection, so an outstanding
            // inference request is interrupted even during prompt prefill, with
            // no dependence on a token, streaming event or completed response.
            // No further inference is dispatched automatically.
            loop->requestCancellation();

            if (const std::shared_ptr<connection::ProviderConnection> connection =
                    tryProviderConnection(sessionId))
                connection->requestCancellation();
        }
        else if (suffix == "agent.submit")
        {
            std::string content;
            std::string provider;
            std::string model;
            const protocol::Value* contentMember = request.arguments.member("content");
            const protocol::Value* providerMember = request.arguments.member("provider");
            const protocol::Value* modelMember = request.arguments.member("model");
            if (providerMember != nullptr)
                providerMember->asString(provider);
            if (modelMember != nullptr)
                modelMember->asString(model);
            if (contentMember == nullptr || !contentMember->asString(content) || content.empty())
                return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                              "a non-empty user message is required", false, true);

            // A direction that could not be committed is reported with its real
            // reason. Acceptance is never reported for a commitment that did
            // not occur, so an accepted instruction is committed exactly once.
            std::string failureMessage;

            if (!loop->submitUserMessage(content, provider, model, failureMessage))
                return refuse(error, protocol::ProtocolFailure::Internal,
                              "the operator direction could not be committed: " + failureMessage,
                              false, true);
        }
        else if (suffix == "agent.pending.send")
        {
            std::string invocationId;
            const protocol::Value* idMember = request.arguments.member("invocationId");
            if (idMember != nullptr)
                idMember->asString(invocationId);
            loop->sendPendingResult(invocationId);
        }
        else if (suffix == "agent.pending.withhold")
        {
            std::string invocationId;
            const protocol::Value* idMember = request.arguments.member("invocationId");
            if (idMember != nullptr)
                idMember->asString(invocationId);
            loop->withholdPendingResult(invocationId);
        }
        else if (suffix == "agent.pending.delete")
        {
            std::string invocationId;
            const protocol::Value* idMember = request.arguments.member("invocationId");
            if (idMember != nullptr)
                idMember->asString(invocationId);
            loop->deletePendingResult(invocationId);
        }
        else if (suffix == "agent.pending.delete_all")
        {
            loop->deleteAllPendingResults();
        }

        else if (suffix == "agent.cancel_invocation")
        {
            std::string invocationId;
            const protocol::Value* idMember = request.arguments.member("invocationId");

            if (idMember != nullptr)
                idMember->asString(invocationId);

            if (invocationId.empty())
                return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                              "an invocation identity is required", false, false);

            std::string report;
            const bool acted = loop->cancelInvocation(invocationId, report);

            // What actually happened is reported. A refusal names its reason;
            // termination is never asserted where the subsystem did not confirm it.
            protocol::InvocationOutcome outcome;
            outcome.succeeded = acted;
            outcome.result = protocol::Value::object();
            outcome.result.setMember("sessionId", protocol::Value::text(sessionId));
            outcome.result.setMember("invocationId", protocol::Value::text(invocationId));
            outcome.result.setMember("acted", protocol::Value::boolean(acted));
            outcome.result.setMember("report", protocol::Value::text(report));

            if (!acted)
                return refuse(error, protocol::ProtocolFailure::NotFound, report,
                              false, true);

            return outcome;
        }
        else if (suffix == "agent.auto_continue")
        {
            const protocol::Value* enabledMember = request.arguments.member("enabled");

            std::shared_ptr<commander::MissionCommander> commander = tryCommander(sessionId);

            if (commander == nullptr)
            {
                // An unestablished commander is reported as absence, never
                // invented.
                protocol::InvocationOutcome absent;
                absent.succeeded = true;
                absent.result = protocol::Value::object();
                absent.result.setMember("sessionId", protocol::Value::text(sessionId));
                absent.result.setMember("established", protocol::Value::boolean(false));
                absent.result.setMember("commander", protocol::Value::boolean(false));
                return absent;
            }

            protocol::InvocationOutcome outcome;
            outcome.succeeded = true;
            outcome.result = protocol::Value::object();
            outcome.result.setMember("sessionId", protocol::Value::text(sessionId));
            outcome.result.setMember("established", protocol::Value::boolean(true));
            outcome.result.setMember("commander", protocol::Value::boolean(true));

            if (enabledMember != nullptr)
            {
                bool enabled = false;
                enabledMember->asBoolean(enabled);

                // The setting is applied immediately, without an engine
                // restart, and persisted for the session. A persistence
                // refusal is reported with its real reason.
                const bool persisted = commander->setAutoContinue(enabled);

                outcome.result.setMember("autoContinue",
                    protocol::Value::boolean(commander->autoContinue()));
                outcome.result.setMember("autoContinuePersisted",
                    protocol::Value::boolean(persisted));
            }

            outcome.result.setMember("commanderState",
                buildCommanderValue(commander->status()));

            return outcome;
        }
        else if (suffix == "agent.repetition_lookback")
        {
            const protocol::Value* lookbackMember = request.arguments.member("lookback");

            std::shared_ptr<session::SessionStore> store = tryAcquireStore();

            if (store == nullptr)
                return refuse(error, protocol::ProtocolFailure::NotFound,
                              "the session or session store is unavailable", false, true);

            protocol::InvocationOutcome outcome;
            outcome.succeeded = true;
            outcome.result = protocol::Value::object();
            outcome.result.setMember("sessionId", protocol::Value::text(sessionId));
            outcome.result.setMember("established", protocol::Value::boolean(true));
            outcome.result.setMember("loop", protocol::Value::boolean(true));

            // The setting is owned by the session: applied immediately on the
            // next admission observation, without an engine restart, and
            // persisted for the session. A value below the minimum is refused
            // with its reason, never coerced and never substituted. A
            // persistence refusal is reported with its real reason and the
            // prior setting stands.
            bool persisted = repetitionGuard_->lookbackPersisted(sessionId);

            if (lookbackMember != nullptr)
            {
                std::int64_t value = 0;

                if (!lookbackMember->isInteger() || !lookbackMember->asInteger(value))
                    return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                                  "the repetition lookback must be a whole number", false, true);

                if (value < session::minimumRepetitionLookback)
                    return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                                  "the repetition lookback must be at least "
                                  + std::to_string(session::minimumRepetitionLookback)
                                  + " actual tool executions", false, true);

                const std::string owner = "session-repetition-lookback-set-" + sessionId + "-"
                                          + std::to_string(++persistSubmitCount_);

                persisted = store->setSessionMetadata(sessionId,
                                                     session::repetitionLookbackMetadataKey,
                                                     std::to_string(value), owner).submitted();

                if (persisted)
                    repetitionGuard_->rememberLookback(sessionId, value, true);
                else
                    outcome.result.setMember("reason", protocol::Value::text(
                        "the repetition lookback could not be persisted; the prior setting stands"));
            }

            // The setting as the engine now holds it, reported as-is.
            outcome.result.setMember("repetitionLookback",
                protocol::Value::integer(repetitionGuard_->lookback(sessionId)));
            outcome.result.setMember("repetitionLookbackPersisted",
                protocol::Value::boolean(persisted));

            return outcome;
        }
        else if (suffix == "agent.reasoning_budget")
        {
            const protocol::Value* tokensMember = request.arguments.member("tokens");

            // The setting is owned by the loop's session: applied immediately
            // on the next arranged request, without an engine restart, and
            // persisted for the session. The value is validated against the
            // established ladder; an off-ladder value is refused with its
            // reason, never coerced and never substituted. A persistence
            // refusal is reported with its real reason.
            protocol::InvocationOutcome outcome;
            outcome.succeeded = true;
            outcome.result = protocol::Value::object();
            outcome.result.setMember("sessionId", protocol::Value::text(sessionId));
            outcome.result.setMember("established", protocol::Value::boolean(true));
            outcome.result.setMember("loop", protocol::Value::boolean(true));

            std::optional<std::int64_t> requested;

            if (tokensMember != nullptr)
            {
                std::int64_t tokens = 0;
                tokensMember->asInteger(tokens);
                requested = tokens;
            }

            if (requested.has_value())
            {
                std::string refusalMessage;

                if (!loop->setReasoningBudgetTokens(*requested, refusalMessage))
                {
                    // The refusal names what is wrong. The setting is not
                    // applied, not persisted, and never substituted.
                    outcome.result.setMember("reasoningBudgetTokens",
                        reasoningBudgetValue(loop->reasoningBudgetTokens()));
                    outcome.result.setMember("reasoningBudgetPersisted",
                        protocol::Value::boolean(false));
                    outcome.result.setMember("refused", protocol::Value::boolean(true));
                    outcome.result.setMember("reason", protocol::Value::text(refusalMessage));
                    return outcome;
                }

                const bool persisted = persistReasoningBudget(sessionId, *requested);

                outcome.result.setMember("reasoningBudgetTokens",
                    protocol::Value::integer(*requested));
                outcome.result.setMember("reasoningBudgetPersisted",
                    protocol::Value::boolean(persisted));
            }

            // The setting as the engine now holds it, reported as-is.
            outcome.result.setMember("reasoningBudgetTokens",
                reasoningBudgetValue(loop->reasoningBudgetTokens()));

            return outcome;
        }
        else if (suffix == "agent.continue")
        {
            std::shared_ptr<commander::MissionCommander> commander = tryCommander(sessionId);

            if (commander == nullptr)
                return refuse(error, protocol::ProtocolFailure::NotFound,
                              "the session or session store is unavailable", false, true);

            // The explicit operator continuation request is one of the three
            // distinct inputs to the one supervisory mechanism.
            commander->requestOperatorContinuation();

            protocol::InvocationOutcome outcome;
            outcome.succeeded = true;
            outcome.result = protocol::Value::object();
            outcome.result.setMember("sessionId", protocol::Value::text(sessionId));
            outcome.result.setMember("established", protocol::Value::boolean(true));
            outcome.result.setMember("commander", protocol::Value::boolean(true));
            outcome.result.setMember("commanderState",
                buildCommanderValue(commander->status()));

            return outcome;
        }
        agent::AgentStatus status = loop->status();
        outcome.result.setMember("sessionId", protocol::Value::text(status.sessionId));
        outcome.result.setMember("paused", protocol::Value::boolean(status.paused));
        outcome.result.setMember("stopped", protocol::Value::boolean(status.stopped));
        outcome.result.setMember("state", protocol::Value::text(loop->describeState(status.state)));
        outcome.result.setMember("deliveredRequestCount", protocol::Value::integer(
            static_cast<std::int64_t>(status.deliveredRequestCount)));

        protocol::Value pendingResultIds = protocol::Value::array(std::vector<protocol::Value>());
        for (const std::string& invocationId : status.pendingResultIds)
            pendingResultIds.push(protocol::Value::text(invocationId));
        outcome.result.setMember("pendingResultIds", std::move(pendingResultIds));
        outcome.result.setMember("pendingResultCount", protocol::Value::integer(
            static_cast<std::int64_t>(status.pendingResultCount)));
        protocol::Value pendingInvocationIds = protocol::Value::array(std::vector<protocol::Value>());
        for (const std::string& invocationId : status.pendingInvocationIds)
            pendingInvocationIds.push(protocol::Value::text(invocationId));
        outcome.result.setMember("pendingInvocationIds", std::move(pendingInvocationIds));

        // Each outstanding invocation with its durable outstanding information:
        // its operation, its own originating time from its committed record, how
        // long it has been outstanding and the deadline the one authoritative
        // policy gives its operation. An origin that was never captured reports
        // zero and a negative age; nothing is estimated in its place.
        protocol::Value pendingInvocations = protocol::Value::array(std::vector<protocol::Value>());

        for (const agent::PendingInvocation& pending : status.pendingInvocations)
        {
            protocol::Value entry = protocol::Value::object();
            entry.setMember("id", protocol::Value::text(pending.id));
            entry.setMember("operation", protocol::Value::text(pending.operation));
            entry.setMember("outstandingAtMillis", protocol::Value::integer(pending.outstandingAtMillis));
            entry.setMember("ageMillis", protocol::Value::integer(pending.ageMillis));
            entry.setMember("deadlineMillis", protocol::Value::integer(pending.deadlineMillis));
            pendingInvocations.push(std::move(entry));
        }

        outcome.result.setMember("pendingInvocations", std::move(pendingInvocations));
        outcome.result.setMember("interventionReason", protocol::Value::text(status.interventionReason));
        outcome.result.setMember("blockingReason", protocol::Value::text(status.blockingReason));
        outcome.result.setMember("blockingContextFailure",
                                 protocol::Value::text(status.blockingContextFailure));
        outcome.result.setMember("observedSeq", protocol::Value::integer(status.observedSeq));
        outcome.result.setMember("coveredSeq", protocol::Value::integer(status.coveredSeq));
        outcome.result.setMember("activeContextRevision",
                                 protocol::Value::integer(status.activeContextRevision));
        protocol::Value blockedDeliveryIds =
            protocol::Value::array(std::vector<protocol::Value>());
        for (const std::string& invocationId : status.blockedDeliveryIds)
            blockedDeliveryIds.push(protocol::Value::text(invocationId));
        outcome.result.setMember("blockedDeliveryIds", std::move(blockedDeliveryIds));
        outcome.result.setMember("deliveryDispositionsLoaded",
                                 protocol::Value::boolean(status.deliveryDispositionsLoaded));
        outcome.result.setMember("deliveryDispositionsPersisted",
                                 protocol::Value::boolean(status.deliveryDispositionsPersisted));
        outcome.result.setMember("deliveryDispositionPersistenceError",
            protocol::Value::text(status.deliveryDispositionPersistenceError));

        // Mission 13.3: the session's reasoning budget setting as the engine
        // holds it. Null is Auto: no budget asked for. Never invented.
        outcome.result.setMember("reasoningBudgetTokens",
            reasoningBudgetValue(status.reasoningBudgetTokens));
        // The session's Repetition lookback setting as the repetition guard
        // holds it: the persistent per-session window the admission boundary
        // considers. Never invented.
        outcome.result.setMember("repetitionLookback",
            protocol::Value::integer(repetitionGuard_->lookback(sessionId)));
        outcome.result.setMember("repetitionLookbackPersisted",
            protocol::Value::boolean(repetitionGuard_->lookbackPersisted(sessionId)));

        // The concise supervisory state, when a commander is established for
        // this session. Its absence stays absence and is never invented.
        std::shared_ptr<commander::MissionCommander> commander = tryCommander(sessionId);

        if (commander != nullptr)
            outcome.result.setMember("commanderState", buildCommanderValue(commander->status()));

        // Engine-owned restoration, provider readiness and automatic context
        // lifecycle, reported as the engine holds them.
        {
            protocol::Value restoration = protocol::Value::object();
            restoration.setMember("phase", protocol::Value::text(status.restoration.phase));
            restoration.setMember("restoration", protocol::Value::boolean(status.restoration.restoration));
            restoration.setMember("previousState", protocol::Value::text(status.restoration.previousState));
            restoration.setMember("appliedState", protocol::Value::text(status.restoration.appliedState));
            restoration.setMember("reason", protocol::Value::text(status.restoration.reason));
            restoration.setMember("authorizationConsumed",
                                  protocol::Value::boolean(status.restoration.authorizationConsumed));
            restoration.setMember("lifecyclePersisted",
                                  protocol::Value::boolean(status.restoration.lifecyclePersisted));
            restoration.setMember("heldRecoveredInvocations",
                                  protocol::Value::integer(static_cast<std::int64_t>(
                                      status.restoration.heldRecoveredInvocations)));
            restoration.setMember("error", protocol::Value::text(status.restoration.error));
            restoration.setMember("resumeOnEngineRestart", protocol::Value::boolean(resumeOnEngineRestart_));
            outcome.result.setMember("restoration", std::move(restoration));

            protocol::Value selection = protocol::Value::object();
            selection.setMember("provider", protocol::Value::text(status.providerSelection.provider));
            selection.setMember("model", protocol::Value::text(status.providerSelection.model));
            selection.setMember("source", protocol::Value::text(status.providerSelection.source));
            selection.setMember("loaded", protocol::Value::boolean(status.providerSelection.loaded));
            selection.setMember("persisted", protocol::Value::boolean(status.providerSelection.persisted));
            selection.setMember("error", protocol::Value::text(status.providerSelection.error));
            selection.setMember("readiness", providerReadinessValue(status.providerSelection.provider,
                                                                    status.providerSelection.model));
            outcome.result.setMember("providerSelection", std::move(selection));

            protocol::Value lifecycle = protocol::Value::object();
            lifecycle.setMember("phase", protocol::Value::text(status.contextLifecycle.phase));
            lifecycle.setMember("reason", protocol::Value::text(status.contextLifecycle.reason));
            lifecycle.setMember("automaticConstructionCount",
                                protocol::Value::integer(status.contextLifecycle.automaticConstructionCount));
            lifecycle.setMember("automaticEvaluationCount",
                                protocol::Value::integer(status.contextLifecycle.automaticEvaluationCount));
            outcome.result.setMember("contextLifecycle", std::move(lifecycle));

            std::lock_guard<std::mutex> lock(startupMutex_);
            protocol::Value startup = protocol::Value::object();
            startup.setMember("phase", protocol::Value::text(startupRestorationPhase_));
            startup.setMember("message", protocol::Value::text(startupRestorationMessage_));
            startup.setMember("restoredCount",
                              protocol::Value::integer(static_cast<std::int64_t>(startupRestoredCount_)));
            outcome.result.setMember("startupRestoration", std::move(startup));
        }

        return outcome;
    }


    // Immediate, in-memory observations first.
    if (suffix == "now")
    {
        std::string sessionId = stringArgument(request.arguments, "sessionId", std::string());

        // The originating session is the default target; an explicit argument
        // supports an intentional cross-session observation.
        if (sessionId.empty())
            sessionId = request.sessionId;

        if (sessionId.empty())
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a session identity is required and no originating session was established",
                          false, false);
        }

        if (nowTracker_ == nullptr)
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::Internal,
                          "NOW observation is not established", false, true);
        }

        protocol::InvocationOutcome outcome;

        outcome.succeeded = true;
        outcome.resultType = "session_now";

        protocol::Value value = protocol::Value::object();

        value.setMember("sessionId", protocol::Value::text(sessionId));

        const std::optional<session::SessionNow> now = nowTracker_->snapshot(sessionId);

        value.setMember("found", protocol::Value::boolean(now.has_value()));

        protocol::Value requests = protocol::Value::array(std::vector<protocol::Value>());

        if (now.has_value())
        {
            for (const session::NowRequest& tracked : now->requests)
            {
                protocol::Value entry = protocol::Value::object();

                entry.setMember("requestId", protocol::Value::text(tracked.requestId));
                entry.setMember("provider", protocol::Value::text(tracked.provider));
                entry.setMember("model", protocol::Value::text(tracked.model));
                entry.setMember("thinking", protocol::Value::text(tracked.thinking));
                entry.setMember("content", protocol::Value::text(tracked.content));
                entry.setMember("queued", protocol::Value::boolean(tracked.queued));
                entry.setMember("submitted", protocol::Value::boolean(tracked.submitted));
                entry.setMember("terminal", protocol::Value::boolean(tracked.terminal));
                entry.setMember("outcome", protocol::Value::text(tracked.outcome));
                entry.setMember("errorCode", protocol::Value::text(tracked.errorCode));
                entry.setMember("errorMessage", protocol::Value::text(tracked.errorMessage));
                entry.setMember("errorExecuted", protocol::Value::boolean(tracked.errorExecuted));
                entry.setMember("prefillReported", protocol::Value::boolean(tracked.prefillReported));
                entry.setMember("prefillProcessed", protocol::Value::integer(tracked.prefillProcessed));
                entry.setMember("prefillCache", protocol::Value::integer(tracked.prefillCache));
                entry.setMember("prefillTotal", protocol::Value::integer(tracked.prefillTotal));
                entry.setMember("prefillTimeMs", protocol::Value::integer(tracked.prefillTimeMs));

                // The originating timestamps of this request's own information:
                // when it was queued and submitted, when its reasoning and its
                // response began to be generated, when its prefill began and
                // when it settled. Absence stays absence and is never replaced
                // by queueing, commitment or session creation time.
                setOriginMillis(entry, "queuedAtMs", tracked.queuedAtMs);
                setOriginMillis(entry, "submittedAtMs", tracked.submittedAtMs);
                setOriginMillis(entry, "thinkingStartedAtMs", tracked.thinkingStartedAtMs);
                setOriginMillis(entry, "contentStartedAtMs", tracked.contentStartedAtMs);
                setOriginMillis(entry, "prefillStartedAtMs", tracked.prefillStartedAtMs);
                setOriginMillis(entry, "settledAtMs", tracked.settledAtMs);

                protocol::Value toolCalls = protocol::Value::array(std::vector<protocol::Value>());

                for (const session::NowToolCall& call : tracked.toolCalls)
                {
                    protocol::Value callEntry = protocol::Value::object();

                    callEntry.setMember("index", protocol::Value::integer(call.index));
                    callEntry.setMember("callId", protocol::Value::text(call.callId));
                    callEntry.setMember("functionName", protocol::Value::text(call.functionName));
                    // The intended operation the model stated for this call,
                    // reported when it was actually supplied. Absence stays
                    // absence; it is never fabricated.
                    if (!call.purpose.empty())
                        callEntry.setMember("purpose", protocol::Value::text(call.purpose));
                    callEntry.setMember("arguments", protocol::Value::text(call.arguments));
                    callEntry.setMember("argumentsParsed", protocol::Value::boolean(call.argumentsParsed));
                    callEntry.setMember("complete", protocol::Value::boolean(call.complete));

                    if (!call.problem.empty())
                        callEntry.setMember("problem", protocol::Value::text(call.problem));

                    if (!call.resultStatus.empty())
                        callEntry.setMember("resultStatus", protocol::Value::text(call.resultStatus));

                    if (!call.resultContent.empty())
                        callEntry.setMember("resultContent", protocol::Value::text(call.resultContent));

                    // When this call's generation began and when its result
                    // originated. Absence stays absence; nothing is invented.
                    setOriginMillis(callEntry, "startedAtMs", call.startedAtMs);
                    setOriginMillis(callEntry, "resultAtMs", call.resultAtMs);

                    toolCalls.push(std::move(callEntry));
                }

                entry.setMember("toolCalls", std::move(toolCalls));

                requests.push(std::move(entry));
            }
        }

        value.setMember("requests", std::move(requests));

        // The published supervisory intervention observations (this hotfix):
        // the repetition intervention is visible in NOW through the existing
        // observation boundary. Runtime data only; absence stays absence and
        // is never invented. Each held observation carries its identity, kind,
        // role, content, payload and originating time as published.
        protocol::Value interventions = protocol::Value::array(std::vector<protocol::Value>());

        if (now.has_value())
            for (const session::NowIntervention& held : now->interventions)
            {
                protocol::Value entry = protocol::Value::object();

                entry.setMember("id", protocol::Value::text(held.id));
                entry.setMember("kind", protocol::Value::text(held.kind));
                entry.setMember("role", protocol::Value::text(held.role));
                entry.setMember("content", protocol::Value::text(held.content));
                entry.setMember("payload", protocol::Value::text(held.payload));
                setOriginMillis(entry, "originAtMs", held.originAtMs);

                interventions.push(std::move(entry));
            }

        value.setMember("interventions", std::move(interventions));

        outcome.result = std::move(value);

        return outcome;
    }

    if (suffix == "context")
    {
        std::string sessionId = stringArgument(request.arguments, "sessionId", std::string());

        // The originating session is the default target; an explicit argument
        // supports an intentional cross-session observation.
        if (sessionId.empty())
            sessionId = request.sessionId;

        if (sessionId.empty())
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a session identity is required and no originating session was established",
                          false, false);
        }

        if (contextManager_ == nullptr)
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::Internal,
                          "context management is not established", false, true);
        }

        protocol::InvocationOutcome outcome;

        outcome.succeeded = true;
        outcome.resultType = "session_context";

        protocol::Value value = protocol::Value::object();

        value.setMember("sessionId", protocol::Value::text(sessionId));
        value.setMember("active", contextSummaryValue(contextManager_->activeContext(sessionId),
                                                      contextManager_, false));
        value.setMember("candidate", contextSummaryValue(contextManager_->candidateContext(sessionId),
                                                      contextManager_, true));

        const context::SessionContextState* contextState = contextManager_->sessionState(sessionId);

        if (contextState != nullptr)
        {
            value.setMember("candidateStale", protocol::Value::boolean(contextState->candidateStale));
            value.setMember("promotionCount", protocol::Value::integer(contextState->promotionCount));
            value.setMember("rebuildCount", protocol::Value::integer(contextState->rebuildCount));

            if (contextState->hasLastDecision)
                value.setMember("lastDecision", decisionValue(contextState->lastDecision));

            if (!contextState->lastConstructionFailure.empty())
                value.setMember("lastConstructionFailure",
                               protocol::Value::text(contextState->lastConstructionFailure));

            if (!contextState->lastProjectionFailure.empty())
                value.setMember("lastProjectionFailure",
                               protocol::Value::text(contextState->lastProjectionFailure));
        }

        // Automatic candidate evaluation as the engine holds it. Below the
        // threshold the candidate view mirrors the active context and reports
        // no potential reduction; an evaluated candidate reports the actual
        // difference. Evaluation never promotes.
        {
            const context::CandidateEvaluationPolicy policy = contextManager_->candidateEvaluationPolicy();
            const context::CandidateEvaluationState evaluation =
                contextManager_->candidateEvaluation(sessionId);
            const std::shared_ptr<context::InferenceContext> active =
                contextManager_->activeContext(sessionId);
            const std::shared_ptr<context::InferenceContext> candidate =
                contextManager_->candidateContext(sessionId);

            protocol::Value entry = protocol::Value::object();
            entry.setMember("enabled", protocol::Value::boolean(policy.enabled));
            entry.setMember("thresholdPercent", protocol::Value::integer(policy.evaluationThresholdPercent));
            entry.setMember("state", protocol::Value::text(evaluation.state));
            entry.setMember("reason", protocol::Value::text(evaluation.reason));
            entry.setMember("utilizationPercent", protocol::Value::number(evaluation.utilizationPercent));
            entry.setMember("activeRevision", protocol::Value::integer(evaluation.activeRevision));
            entry.setMember("evaluationCount", protocol::Value::integer(evaluation.evaluationCount));

            // Candidate evaluation and candidate promotion are distinct decisions.
            // A genuine candidate is presented whenever it exists and the evaluation
            // is not below the threshold, independently of whether promotion is
            // currently advantageous. A stale candidate is retained and reported
            // with its truthful freshness, never mirrored away: preserving the
            // provider's existing prompt cache is a valid reason not to promote a
            // candidate; it is not a valid reason not to calculate or present one.
            const bool candidatePresent = candidate != nullptr && active != nullptr;
            const bool belowThreshold = evaluation.state == "below-threshold";
            const bool evaluatedCandidate = candidatePresent && !belowThreshold;
            const bool mirrors = !evaluatedCandidate;

            entry.setMember("candidateMirrorsActive", protocol::Value::boolean(mirrors));
            // The potential reduction is the difference of the two displayed
            // occupancies: provider-calibrated when the calibration is
            // established, otherwise the reported estimate difference. The
            // engine reports it; the browser never computes it.
            std::int64_t reductionTokens = 0;

            if (evaluatedCandidate)
            {
                const context::ContextAccounting activeAccounting =
                    contextManager_->accounting(sessionId, false);
                const context::ContextAccounting candidateAccounting =
                    contextManager_->accounting(sessionId, true);

                reductionTokens =
                    activeAccounting.calibrationEstablished && candidateAccounting.calibrationEstablished
                        ? activeAccounting.projectedTokens - candidateAccounting.projectedTokens
                        : active->consumedEstimatedTokens() - candidate->consumedEstimatedTokens();
            }

            entry.setMember("potentialReductionTokens", protocol::Value::integer(reductionTokens));
            entry.setMember("promotionAutomatic", protocol::Value::boolean(false));

            value.setMember("candidateEvaluation", std::move(entry));
        }

        // Active and candidate policy identities, per-strategy exclusion accounting
        // and the measured construction cost. All accounting is engine-owned; the
        // browser presents what the engine reports and computes nothing itself.
        // Savings are estimates and are reported per strategy, so a combination is
        // never double-counted.
        {
            const context::ContextSelectionPolicy configured = contextManager_->policyForConstruction();
            const std::shared_ptr<context::InferenceContext> activeProjection =
                contextManager_->activeContext(sessionId);
            const std::shared_ptr<context::InferenceContext> candidateProjection =
                contextManager_->candidateContext(sessionId);

            protocol::Value policies = protocol::Value::object();
            policies.setMember("configuredPolicyIdentity", protocol::Value::text(configured.identity()));
            policies.setMember("activePolicyIdentity", protocol::Value::text(
                activeProjection != nullptr ? activeProjection->policyIdentity() : std::string()));
            policies.setMember("candidatePolicyIdentity", protocol::Value::text(
                candidateProjection != nullptr ? candidateProjection->policyIdentity() : std::string()));
            policies.setMember("sourceRetentionMode", protocol::Value::text(configured.sourceRetentionMode));
            policies.setMember("recentInteractionRecords", protocol::Value::integer(configured.recentInteractionRecords));
            policies.setMember("excludeSupersededFileReads", protocol::Value::boolean(configured.excludeSupersededFileReads));
            policies.setMember("excludeRedundantToolResults", protocol::Value::boolean(configured.excludeRedundantToolResults));
            policies.setMember("excludeRepeatedDirectoryListings", protocol::Value::boolean(configured.excludeRepeatedDirectoryListings));
            policies.setMember("excludeObsoleteDiagnostics", protocol::Value::boolean(configured.excludeObsoleteDiagnostics));
            policies.setMember("excludeSettledHistoricalReasoning", protocol::Value::boolean(configured.excludeSettledHistoricalReasoning));
            policies.setMember("excludeHistoricalSourceSnapshots", protocol::Value::boolean(configured.excludeHistoricalSourceSnapshots));
            policies.setMember("excludeConsolidatedSourceRanges", protocol::Value::boolean(configured.excludeConsolidatedSourceRanges));
            policies.setMember("promotionPressurePercent", protocol::Value::integer(configured.promotionPressurePercent));
            policies.setMember("promotionChurnBound", protocol::Value::integer(configured.promotionChurnBound));
            policies.setMember("experimentalCandidatePolicyEstablished",
                             protocol::Value::boolean(contextManager_->candidateSelectionPolicyEstablished(sessionId)));

            const context::ContextSelectionPolicy candidatePolicy =
                contextManager_->candidateSelectionPolicy(sessionId);
            policies.setMember("candidateSourceRetentionMode",
                             protocol::Value::text(candidatePolicy.sourceRetentionMode));
            policies.setMember("candidatePolicyIdentity",
                             protocol::Value::text(candidatePolicy.identity()));
            // The candidate settings themselves, so the controls present the
            // authoritative engine settings rather than browser-local values.
            // Absence of an experimental policy leaves the configured policy
            // standing, which these report exactly.
            policies.setMember("candidateExcludeSupersededFileReads",
                             protocol::Value::boolean(candidatePolicy.excludeSupersededFileReads));
            policies.setMember("candidateExcludeRedundantToolResults",
                             protocol::Value::boolean(candidatePolicy.excludeRedundantToolResults));
            policies.setMember("candidateExcludeRepeatedDirectoryListings",
                             protocol::Value::boolean(candidatePolicy.excludeRepeatedDirectoryListings));
            policies.setMember("candidateExcludeObsoleteDiagnostics",
                             protocol::Value::boolean(candidatePolicy.excludeObsoleteDiagnostics));
            policies.setMember("candidateExcludeSettledHistoricalReasoning",
                             protocol::Value::boolean(candidatePolicy.excludeSettledHistoricalReasoning));
            policies.setMember("candidateExcludeHistoricalSourceSnapshots",
                             protocol::Value::boolean(candidatePolicy.excludeHistoricalSourceSnapshots));
            policies.setMember("candidateExcludeConsolidatedSourceRanges",
                             protocol::Value::boolean(candidatePolicy.excludeConsolidatedSourceRanges));

            const context::ContextAccounting activeAccounting =
                contextManager_->accounting(sessionId, false);
            const context::ContextAccounting candidateAccounting =
                contextManager_->accounting(sessionId, true);

            policies.setMember("activeExclusions", exclusionStatisticsValue(activeAccounting.exclusions));
            policies.setMember("candidateExclusions", exclusionStatisticsValue(candidateAccounting.exclusions));
            policies.setMember("activeConstructionCost", constructionCostValue(activeProjection));
            policies.setMember("candidateConstructionCost", constructionCostValue(candidateProjection));
            policies.setMember("tokenCountingIsEstimate", protocol::Value::boolean(true));

            value.setMember("selectionPolicy", std::move(policies));
        }

        // The session's automatic context lifecycle and provider readiness,
        // when its loop is established.
        if (const std::shared_ptr<agent::AgentLoop> loop = tryAgentLoop(sessionId))
        {
            const agent::AgentStatus status = loop->status();
            // A failed discovery is re-probed with bounded backoff when the
            // operator queries status, so a transient startup failure never stands
            // as a permanent negative report while the same provider serves
            // inference. The re-probe is bounded and a determined permanent
            // failure is reported as permanent rather than retried.
            reProbeProviderReadiness(status.providerSelection.provider);
            protocol::Value lifecycle = protocol::Value::object();
            lifecycle.setMember("phase", protocol::Value::text(status.contextLifecycle.phase));
            lifecycle.setMember("reason", protocol::Value::text(status.contextLifecycle.reason));
            lifecycle.setMember("automaticConstructionCount",
                                protocol::Value::integer(status.contextLifecycle.automaticConstructionCount));
            lifecycle.setMember("automaticEvaluationCount",
                                protocol::Value::integer(status.contextLifecycle.automaticEvaluationCount));
            lifecycle.setMember("restorationPhase", protocol::Value::text(status.restoration.phase));
            value.setMember("contextLifecycle", std::move(lifecycle));
            value.setMember("providerReadiness",
                            providerReadinessValue(status.providerSelection.provider,
                                                   status.providerSelection.model));
        }

        outcome.result = std::move(value);

        return outcome;
    }

    // The engine-owned context selection policy: read, or set the experimental
    // candidate policy. Setting it never alters the active projection and never
    // implicitly promotes a candidate; it triggers candidate recalculation only.
    if (suffix == "context.policy")
    {
        std::string sessionId = stringArgument(request.arguments, "sessionId", std::string());

        if (sessionId.empty())
            sessionId = request.sessionId;

        if (sessionId.empty())
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a session identity is required and no originating session was established",
                          false, false);
        }

        if (contextManager_ == nullptr)
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::Internal,
                          "context management is not established", false, true);
        }

        // A setting is read against the established experimental policy, or against
        // the configured policy when none is established: absence is reported as
        // absence and never invented as a setting.
        context::ContextSelectionPolicy policy = contextManager_->candidateSelectionPolicy(sessionId);
        bool settingPresent = false;

        if (request.arguments.member("sourceRetentionMode") != nullptr)
        {
            settingPresent = true;
            if (!request.arguments.member("sourceRetentionMode")->asString(policy.sourceRetentionMode))
            {
                ++refusedExecutionCount_;
                return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                              "sourceRetentionMode must be a string", false, false);
            }
        }

        static const char* booleanSettings[] = {
            "excludeSupersededFileReads", "excludeRedundantToolResults",
            "excludeRepeatedDirectoryListings", "excludeObsoleteDiagnostics",
            "excludeSettledHistoricalReasoning", "excludeHistoricalSourceSnapshots",
            "excludeConsolidatedSourceRanges"
        };

        for (const char* name : booleanSettings)
        {
            const protocol::Value* member = request.arguments.member(name);

            if (member == nullptr)
                continue;

            settingPresent = true;

            bool value = false;

            if (!member->asBoolean(value))
            {
                ++refusedExecutionCount_;
                return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                              std::string(name) + " must be a boolean", false, false);
            }

            if (std::string(name) == "excludeSupersededFileReads")
                policy.excludeSupersededFileReads = value;
            else if (std::string(name) == "excludeRedundantToolResults")
                policy.excludeRedundantToolResults = value;
            else if (std::string(name) == "excludeRepeatedDirectoryListings")
                policy.excludeRepeatedDirectoryListings = value;
            else if (std::string(name) == "excludeObsoleteDiagnostics")
                policy.excludeObsoleteDiagnostics = value;
            else if (std::string(name) == "excludeSettledHistoricalReasoning")
                policy.excludeSettledHistoricalReasoning = value;
            else if (std::string(name) == "excludeHistoricalSourceSnapshots")
                policy.excludeHistoricalSourceSnapshots = value;
            else
                policy.excludeConsolidatedSourceRanges = value;
        }

        for (const char* name : { "recentInteractionRecords", "promotionPressurePercent",
                                 "promotionChurnBound" })
        {
            const protocol::Value* member = request.arguments.member(name);

            if (member == nullptr)
                continue;

            settingPresent = true;

            std::int64_t integer = 0;

            if (!member->asInteger(integer))
            {
                ++refusedExecutionCount_;
                return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                              std::string(name) + " must be an integer", false, false);
            }

            if (std::string(name) == "recentInteractionRecords")
                policy.recentInteractionRecords = integer;
            else if (std::string(name) == "promotionPressurePercent")
                policy.promotionPressurePercent = integer;
            else
                policy.promotionChurnBound = integer;
        }

        protocol::InvocationOutcome outcome;
        outcome.succeeded = true;
        outcome.resultType = "session_context_policy";

        protocol::Value value = protocol::Value::object();
        value.setMember("sessionId", protocol::Value::text(sessionId));
        value.setMember("settingPresent", protocol::Value::boolean(settingPresent));

        // A policy that cannot apply is refused with its real reason; it is never
        // silently accommodated by a default.
        if (settingPresent)
        {
            std::string policyMessage;

            if (!policy.validate(policyMessage))
            {
                ++refusedExecutionCount_;
                return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                              policyMessage, false, false);
            }

            contextManager_->setCandidateSelectionPolicy(sessionId, policy);
        }

        // Automatic candidate recalculation when requested. It constructs a
        // candidate only: the active projection is untouched and no promotion is
        // performed, and recalculation is requested independently of whether any
        // setting changed. The safe-boundary promotion control is a separate
        // decision. A construction already in progress retains the newest
        // requested policy and evaluates it when that construction settles: an
        // operator change is never silently discarded.
        bool recalculationRequested = false;

        if (const protocol::Value* member = request.arguments.member("recalculate"))
        {
            member->asBoolean(recalculationRequested);
        }

        value.setMember("recalculationRequested", protocol::Value::boolean(recalculationRequested));

        if (recalculationRequested)
        {
            const context::ContextBudget budget = contextManager_->budgetFor(sessionId, std::string());

            switch (contextManager_->requestPolicyRecalculation(sessionId, budget))
            {
            case context::ContextManager::PolicyRecalculation::Requested:
                value.setMember("recalculationAccepted", protocol::Value::boolean(true));
                break;

            case context::ContextManager::PolicyRecalculation::Retained:
                value.setMember("recalculationAccepted", protocol::Value::boolean(false));
                value.setMember("recalculationRetained", protocol::Value::boolean(true));
                value.setMember("recalculationRefusal", protocol::Value::text(
                    "a candidate construction for this session is already in progress; "
                    "the requested policy is retained and will be evaluated when that "
                    "construction settles"));
                break;

            case context::ContextManager::PolicyRecalculation::Refused:
                value.setMember("recalculationAccepted", protocol::Value::boolean(false));
                value.setMember("recalculationRefusal", protocol::Value::text(
                    "candidate recalculation could not be requested: the backing store "
                    "is not ready"));
                break;
            }
        }

        value.setMember("activePolicyIdentity", protocol::Value::text(
            contextManager_->activeContext(sessionId) != nullptr
                ? contextManager_->activeContext(sessionId)->policyIdentity() : std::string()));
        value.setMember("candidatePolicyIdentity", protocol::Value::text(policy.identity()));
        value.setMember("configuredPolicyIdentity", protocol::Value::text(
            contextManager_->policyForConstruction().identity()));
        value.setMember("sourceRetentionMode", protocol::Value::text(policy.sourceRetentionMode));
        value.setMember("experimentalCandidatePolicyEstablished",
                         protocol::Value::boolean(settingPresent ||
                             contextManager_->candidateSelectionPolicyEstablished(sessionId)));
        value.setMember("activeProjectionAltered", protocol::Value::boolean(false));
        value.setMember("promoted", protocol::Value::boolean(false));

        outcome.result = std::move(value);

        return outcome;
    }
    // The engine-owned CSV context log: every reported fact about one session's
    // context, especially the information the current candidate decision uses.
    // The engine owns the log; the interface only delivers it.
    if (suffix == "context.log")
    {
        std::string sessionId = stringArgument(request.arguments, "sessionId", std::string());

        if (sessionId.empty())
            sessionId = request.sessionId;

        if (sessionId.empty())
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a session identity is required and no originating session was established",
                          false, false);
        }

        if (contextManager_ == nullptr)
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::Internal,
                          "context management is not established", false, true);
        }

        // The session's lifecycle and provider selection, when its loop is
        // established. Absence stays absence.
        std::optional<agent::AgentStatus> status;

        if (const std::shared_ptr<agent::AgentLoop> loop = tryAgentLoop(sessionId))
            status = loop->status();

        const std::string csv = contextLogCsv(*contextManager_, sessionId,
                                              status.has_value() ? &*status : nullptr);

        protocol::InvocationOutcome outcome;

        outcome.succeeded = true;
        outcome.resultType = "session_context_log";

        protocol::Value value = protocol::Value::object();
        value.setMember("sessionId", protocol::Value::text(sessionId));
        value.setMember("generatedAtMs", protocol::Value::integer(currentEpochMillis()));
        value.setMember("csv", protocol::Value::text(csv));

        outcome.result = std::move(value);

        return outcome;
    }
    // The engine-owned item-level audit of the constructed projections: the
    // final built active and candidate contexts, exactly as constructed.
    if (suffix == "context.items")
    {
        std::string sessionId = stringArgument(request.arguments, "sessionId", std::string());

        if (sessionId.empty())
            sessionId = request.sessionId;

        if (sessionId.empty())
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a session identity is required and no originating session was established",
                          false, false);
        }

        if (contextManager_ == nullptr)
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::Internal,
                          "context management is not established", false, true);
        }

        const std::string csv = contextItemsCsv(*contextManager_, sessionId);

        protocol::InvocationOutcome outcome;

        outcome.succeeded = true;
        outcome.resultType = "session_context_items";

        protocol::Value value = protocol::Value::object();
        value.setMember("sessionId", protocol::Value::text(sessionId));
        value.setMember("generatedAtMs", protocol::Value::integer(currentEpochMillis()));
        value.setMember("csv", protocol::Value::text(csv));

        outcome.result = std::move(value);

        return outcome;
    }


    if (suffix == "promote")
    {
        std::string sessionId = stringArgument(request.arguments, "sessionId", std::string());

        // The originating session is the default target; an explicit argument
        // supports an intentional cross-session operation.
        if (sessionId.empty())
            sessionId = request.sessionId;

        if (sessionId.empty())
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a session identity is required and no originating session was established",
                          false, false);
        }

        if (contextManager_ == nullptr)
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::Internal,
                          "context management is not established", false, true);
        }

        std::string message;

        const bool promoted = contextManager_->promoteCandidate(sessionId, message);

        protocol::InvocationOutcome outcome;

        outcome.succeeded = promoted;
        outcome.resultType = "session_promotion";

        protocol::Value value = protocol::Value::object();

        value.setMember("sessionId", protocol::Value::text(sessionId));
        value.setMember("promoted", protocol::Value::boolean(promoted));

        if (!message.empty())
            value.setMember("message", protocol::Value::text(message));

        outcome.result = std::move(value);

        if (!promoted)
        {
            error.failure = protocol::ProtocolFailure::InvalidArgument;
            error.message = message;
            error.executed = false;
            error.retryable = false;
        }

        return outcome;
    }

    if (suffix == "optimize")
    {
        std::string sessionId = stringArgument(request.arguments, "sessionId", std::string());

        // The originating session is the default target; an explicit argument
        // supports an intentional cross-session operation.
        if (sessionId.empty())
            sessionId = request.sessionId;

        if (sessionId.empty())
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a session identity is required and no originating session was established",
                          false, false);
        }

        if (contextManager_ == nullptr)
        {
            ++refusedExecutionCount_;
            return refuse(error, protocol::ProtocolFailure::Internal,
                          "context management is not established", false, true);
        }

        protocol::InvocationOutcome outcome;

        outcome.succeeded = true;
        outcome.resultType = "session_optimization";

        protocol::Value value = decisionValue(contextManager_->evaluateCompaction(sessionId));

        value.setMember("sessionId", protocol::Value::text(sessionId));

        outcome.result = std::move(value);

        return outcome;
    }

    // Everything below is database-backed and deferred.
    if (request.emitter == nullptr)
    {
        ++refusedExecutionCount_;
        return refuse(error, protocol::ProtocolFailure::Internal,
                      "this invocation provides no emitter to settle its outcome", false, false);
    }

    if (request.correlationId.empty())
    {
        ++refusedExecutionCount_;
        return refuse(error, protocol::ProtocolFailure::InvalidMessage,
                      "this invocation carries no correlation identity to settle", false, false);
    }

    std::string sessionId = stringArgument(request.arguments, "sessionId", std::string());
    // The originating session is the default target for session-scoped operations:
    // an invocation originating from a serving tool worker carries the session
    // identity through the request, authoritatively, exactly as the capability
    // contract provides it. An operator invocation supplies it as an argument.
    // An explicit argument supports an intentional cross-session operation.
    // Creation is the exception: it establishes a separate, independent session
    // and never defaults to the originating session.
    if (sessionId.empty() && suffix != "create")
        sessionId = request.sessionId;

    if (sessionId.empty() && suffix != "create" && suffix != "list")
    {
        ++refusedExecutionCount_;
        return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                      "a session identity is required", false, false);
    }

    std::shared_ptr<session::SessionStore> store = tryAcquireStore();

        if (store == nullptr)
    {
        // The absence is reported, never accommodated.
        ++refusedExecutionCount_;
        return refuse(error, protocol::ProtocolFailure::Internal,
                      "the session store is not available for scope '" + scopeName_ + "'",
                      false, true);
    }

    if (!request.emitter->defer(request.correlationId, [] { /* inert by design */ }))
    {
        ++deferredRefusalCount_;
        return refuse(error, protocol::ProtocolFailure::CapacityExhausted,
                      "the deferred settlement capacity is exhausted", false, true);
    }

    ++spawnedExecutionCount_;
    ++inFlight_;

    const std::string owner = "session-op-" + request.correlationId;

    protocol::InvocationOutcome outcome;

    if (suffix == "create")
    {
        const std::string identity = sessionId.empty() ? generatedIdentity("session") : sessionId;
        const std::string projectScope = stringArgument(request.arguments, "projectScope", std::string());
        const std::string title = stringArgument(request.arguments, "title", std::string());
        const std::string mission = stringArgument(request.arguments, "mission", std::string());

        // Every explicitly supplied association must name a registered project.
        // The refusal names what is wrong; an association is never invented and
        // an existing session is never silently reassigned.
        if (!projectScope.empty() && projectScope != projects::unassociatedScope
            && projectRegistry_ != nullptr && projectRegistry_->isReady()
            && !projectRegistry_->contains(projectScope))
        {
            ++refusedExecutionCount_;

            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "no registered project with identifier '" + projectScope +
                          "'; register it through projects.register first",
                          false, false);
        }

        auto outcomeHolder = std::make_shared<std::shared_ptr<session::CreateSessionOutcome>>();

        machines_.create<SessionOperationExecution>(
            machines_, store, owner, request.correlationId, request.emitter, "session_created",
            [store, outcomeHolder, identity, projectScope, title, mission, owner]
            (std::string& failureMessage) -> bool
            {
                const auto submitted = store->createSession(identity, projectScope, title,
                                                             mission, "{}", owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                // The outcome pointer is set at submission; its contents are
                // filled on the scope's worker thread and read after the
                // completion is observed. Never copied while empty.
                *outcomeHolder = submitted.outcome;

                return true;
            },
            [this, outcomeHolder, identity, projectScope]() -> protocol::Value
            {
                const session::CreateSessionOutcome& outcome = **outcomeHolder;

                if (!outcome.alreadyExisted)
                {
                    if (const std::shared_ptr<agent::AgentLoop> loop = ensureAgentLoop(identity))
                        loop->applyConfiguredDefault();
                }

                // The association is committed with the session it was created
                // with, so restarting the engine or reconnecting a browser
                // preserves it (Mission 11.7, §4).
                if (workspaceResolver_ != nullptr)
                    workspaceResolver_->rememberSessionProject(identity, projectScope);

                protocol::Value value = sessionInfoValue(outcome.session);

                value.setMember("alreadyExisted", protocol::Value::boolean(outcome.alreadyExisted));

                setResolvedWorkspace(value, identity);

                return value;
            });
    }
    else if (suffix == "list")
    {
        auto outcomeHolder = std::make_shared<std::shared_ptr<session::SessionListOutcome>>();

        machines_.create<SessionOperationExecution>(
            machines_, store, owner, request.correlationId, request.emitter, "session_list",
            [store, outcomeHolder, owner](std::string& failureMessage) -> bool
            {
                const auto submitted = store->listSessions(owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [this, outcomeHolder]() -> protocol::Value
            {
                const session::SessionListOutcome& outcome = **outcomeHolder;

                protocol::Value sessions = protocol::Value::array(std::vector<protocol::Value>());

                for (const session::SessionInfo& info : outcome.sessions)
                {
                    protocol::Value entry = sessionInfoValue(info);

                    // The association each session carries is recorded with the
                    // workspace resolution, so reconnecting a browser restores
                    // the association without inventing one (Mission 11.7, §4).
                    if (workspaceResolver_ != nullptr)
                        workspaceResolver_->rememberSessionProject(info.id, info.projectScope);

                    setResolvedWorkspace(entry, info.id);

                    // The stored status column is written once when a session is
                    // created and is never transitioned, so it is not the session's
                    // activity. The runtime fact this engine actually holds is
                    // reported with it: whether this session's agent loop is
                    // established, and what that loop reports.
                    const std::shared_ptr<agent::AgentLoop> loop = tryAgentLoop(info.id);

                    entry.setMember("agentEstablished", protocol::Value::boolean(loop != nullptr));

                    if (loop != nullptr)
                    {
                        const agent::AgentStatus status = loop->status();

                        entry.setMember("agentState", protocol::Value::text(loop->describeState(status.state)));
                        entry.setMember("agentPaused", protocol::Value::boolean(status.paused));
                        entry.setMember("agentStopped", protocol::Value::boolean(status.stopped));

                        // Mission 13.3: the reasoning budget setting as the
                        // engine holds it for this session.
                        entry.setMember("reasoningBudgetTokens",
                            reasoningBudgetValue(status.reasoningBudgetTokens));
                    }

                    // The committed record count this list retrieval computed for
                    // the session; it is reported, never invented.
                    entry.setMember("recordCount", protocol::Value::integer(info.recordCount));

                    sessions.push(std::move(entry));
                }

                protocol::Value value = protocol::Value::object();

                value.setMember("sessions", std::move(sessions));
                value.setMember("count",
                               protocol::Value::integer(static_cast<std::int64_t>(outcome.sessions.size())));

                return value;
            });
    }
    else if (suffix == "get")
    {
        auto outcomeHolder = std::make_shared<std::shared_ptr<session::GetSessionOutcome>>();

        machines_.create<SessionOperationExecution>(
            machines_, store, owner, request.correlationId, request.emitter, "session_state",
            [store, outcomeHolder, sessionId, owner](std::string& failureMessage) -> bool
            {
                const auto submitted = store->getSession(sessionId, owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [this, outcomeHolder, sessionId]() -> protocol::Value
            {
                const session::GetSessionOutcome& outcome = **outcomeHolder;

                protocol::Value value = protocol::Value::object();

                value.setMember("found", protocol::Value::boolean(outcome.found));

                if (outcome.found)
                {
                    // The association is recorded so the workspace resolution
                    // carries it across restarts and reconnects.
                    if (workspaceResolver_ != nullptr)
                        workspaceResolver_->rememberSessionProject(sessionId,
                                                                 outcome.session.projectScope);

                    protocol::Value sessionValue = sessionInfoValue(outcome.session);

                    setResolvedWorkspace(sessionValue, sessionId);

                    // Mission 13.3: the reasoning budget setting as the engine
                    // holds it, when this session's loop is established.
                    // Absence stays absence and is never invented.
                    if (std::shared_ptr<agent::AgentLoop> loop = tryAgentLoop(sessionId))
                        sessionValue.setMember("reasoningBudgetTokens",
                            reasoningBudgetValue(loop->reasoningBudgetTokens()));

                    value.setMember("session", std::move(sessionValue));
                }

                value.setMember("recordCount", protocol::Value::integer(outcome.recordCount));
                value.setMember("executionCount", protocol::Value::integer(outcome.executionCount));
                value.setMember("todoCount", protocol::Value::integer(outcome.todoCount));

                return value;
            });
    }
    else if (suffix == "rename")
    {
        const std::string title = stringArgument(request.arguments, "title", std::string());

        if (title.empty())
        {
            --inFlight_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a session title is required", false, false);
        }

        auto outcomeHolder = std::make_shared<std::shared_ptr<session::RenameSessionOutcome>>();

        machines_.create<SessionOperationExecution>
            (machines_, store, owner, request.correlationId, request.emitter, "session_renamed",
            [store, outcomeHolder, sessionId, title, owner]
            (std::string& failureMessage) -> bool
            {
                const auto submitted = store->renameSession(sessionId, title, owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [this, outcomeHolder, sessionId]() -> protocol::Value
            {
                const session::RenameSessionOutcome& outcome = **outcomeHolder;

                protocol::Value value = protocol::Value::object();

                value.setMember("sessionId", protocol::Value::text(sessionId));
                value.setMember("renamed", protocol::Value::boolean(outcome.found));

                if (outcome.found)
                {
                    protocol::Value sessionValue = sessionInfoValue(outcome.session);

                    setResolvedWorkspace(sessionValue, sessionId);

                    value.setMember("session", std::move(sessionValue));
                }

                return value;
            });
    }
    else if (suffix == "history")
    {
        const std::int64_t afterSeq = integerArgument(request.arguments, "afterSeq").value_or(0);
        const std::string kind = stringArgument(request.arguments, "kind", std::string());
        const std::int64_t offset = integerArgument(request.arguments, "offset").value_or(0);
        const std::int64_t requested = integerArgument(request.arguments, "limit").value_or(0);

        // A window is a transport page over the existing retrieval contract, never a
        // limit on history. A consumer that names no record count receives one window
        // and advances the offset until the engine reports the committed history is
        // complete, so the whole history is still retrieved.
        const std::int64_t windowRecords = requested > 0 ? requested : historyWindowRecords;

        auto outcomeHolder = std::make_shared<std::shared_ptr<session::HistoryWindowOutcome>>();

        machines_.create<SessionOperationExecution>
            (machines_, store, owner, request.correlationId, request.emitter, "session_history",
            [store, outcomeHolder, sessionId, afterSeq, kind, offset, windowRecords, owner]
            (std::string& failureMessage) -> bool
            {
                const auto submitted =
                    store->fetchHistoryWindow(sessionId, kind, afterSeq, offset, windowRecords, owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [outcomeHolder, offset]() -> protocol::Value
            {
                const session::HistoryWindowOutcome& outcome = **outcomeHolder;

                protocol::Value records = protocol::Value::array(std::vector<protocol::Value>());

                // One window carries only as much as frames into exactly one protocol
                // frame. Each record's own serialized size is measured, so the bound is
                // the actual serialized size rather than an assumption taken from raw
                // byte counts. Records that do not fit are never discarded: the offset
                // advances only by the records this window returned, so the next window
                // begins with them and the committed history stays whole.
                std::size_t serializedBytes = 0;
                std::size_t included = 0;

                for (const session::SessionRecord& record : outcome.records)
                {
                    protocol::Value value = recordValue(record);
                    const std::size_t recordBytes = value.serialize().size();

                    if (serializedBytes + recordBytes > historyWindowSerializedBudget)
                        break;

                    serializedBytes += recordBytes;
                    records.push(std::move(value));
                    ++included;
                }

                // A window that carried no record although the store returned some
                // states that explicitly rather than presenting an empty history as
                // the session's committed information.
                const bool stalled = included == 0 && !outcome.records.empty();

                protocol::Value value = protocol::Value::object();

                value.setMember("records", std::move(records));
                value.setMember("count", protocol::Value::integer(static_cast<std::int64_t>(included)));
                value.setMember("offset", protocol::Value::integer(offset));
                value.setMember("nextOffset",
                               protocol::Value::integer(offset + static_cast<std::int64_t>(included)));
                value.setMember("windowCount",
                               protocol::Value::integer(static_cast<std::int64_t>(outcome.records.size())));
                value.setMember("complete", protocol::Value::boolean(outcome.complete && included == outcome.records.size()));
                value.setMember("stalled", protocol::Value::boolean(stalled));
                value.setMember("serializedBytes", protocol::Value::integer(static_cast<std::int64_t>(serializedBytes)));

                // The reported committed count the retrieval filter matches. A
                // consumer presenting progress states this reported information;
                // a count that could not be observed is absent rather than an
                // invented zero.
                if (outcome.total >= 0)
                    value.setMember("total", protocol::Value::integer(outcome.total));

                return value;
            });
    }
    else if (suffix == "rebuild")
    {
        // Routine budget enforcement and candidate construction. The capacity
        // argument establishes the provider/model capacity for this session
        // through the existing context accounting. The construction execution
        // settles this invocation when it completes.
        const std::optional<std::int64_t> capacity = integerArgument(request.arguments, "capacityTokens");

        if (capacity.has_value() && *capacity > 0)
            contextManager_->establishCapacity(sessionId, *capacity);

        if (!contextManager_->requestConstruction(sessionId, budgetFromArguments(request.arguments),
                                                 booleanArgument(request.arguments, "promote", false),
                                                 request.emitter, request.correlationId))
        {
            --inFlight_;
            return refuse(error, protocol::ProtocolFailure::Internal,
                          "the context construction could not be requested", false, true);
        }
    }
    else if (suffix == "handoff.prepare")
    {
        const std::string handoffId = stringArgument(request.arguments, "handoffId", std::string());
        const std::string report = stringArgument(request.arguments, "report", std::string());
        const bool requestReport = booleanArgument(request.arguments, "requestReport", false);

        if (!requestReport && report.empty())
        {
            --inFlight_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a report is required unless requestReport is set", false, false);
        }

        const std::string identity = handoffId.empty() ? generatedIdentity("handoff") : handoffId;

        machines_.create<HandoffPrepareExecution>(
            machines_, this, sessionId, identity, report,
            stringArgument(request.arguments, "provider", std::string()),
            stringArgument(request.arguments, "model", std::string()),
            requestReport, request.correlationId, request.emitter);
    }
    else if (suffix == "handoff.activate")
    {
        const std::string handoffId = stringArgument(request.arguments, "handoffId", std::string());

        if (handoffId.empty())
        {
            --inFlight_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a handoff identity is required", false, false);
        }

        machines_.create<HandoffActivationExecution>(
            machines_, this, sessionId, handoffId, budgetFromArguments(request.arguments),
            request.correlationId, request.emitter);
    }
    else if (suffix == "todo.add")
    {
        const std::string title = stringArgument(request.arguments, "title", std::string());
        const std::string details = stringArgument(request.arguments, "details", std::string());

        if (title.empty())
        {
            --inFlight_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "a TODO title is required", false, false);
        }

        const std::string todoId = stringArgument(request.arguments, "todoId", std::string());
        const std::string identity = todoId.empty() ? generatedIdentity("todo") : todoId;

        auto outcomeHolder = std::make_shared<std::shared_ptr<session::TodoOutcome>>();

        machines_.create<SessionOperationExecution>(
            machines_, store, owner, request.correlationId, request.emitter, "session_todo",
            [store, outcomeHolder, sessionId, identity, title, details, owner]
            (std::string& failureMessage) -> bool
            {
                const auto submitted = store->addTodo(sessionId, identity, title, details, owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [outcomeHolder]() -> protocol::Value
            {
                                return todoValue((**outcomeHolder).todo);
            });
    }
    else if (suffix == "todo.list")
    {
        auto outcomeHolder = std::make_shared<std::shared_ptr<session::TodoListOutcome>>();

        machines_.create<SessionOperationExecution>(
            machines_, store, owner, request.correlationId, request.emitter, "session_todo_list",
            [store, outcomeHolder, sessionId, owner](std::string& failureMessage) -> bool
            {
                const auto submitted = store->listTodos(sessionId, owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [outcomeHolder]() -> protocol::Value
            {
                const session::TodoListOutcome& outcome = **outcomeHolder;

                protocol::Value todos = protocol::Value::array(std::vector<protocol::Value>());

                for (const session::TodoRecord& todo : outcome.todos)
                    todos.push(todoValue(todo));

                protocol::Value value = protocol::Value::object();

                value.setMember("todos", std::move(todos));
                value.setMember("count",
                               protocol::Value::integer(static_cast<std::int64_t>(outcome.todos.size())));

                return value;
            });
    }
    else if (suffix == "todo.update")
    {
        const std::string todoId = stringArgument(request.arguments, "todoId", std::string());
        const std::string status = stringArgument(request.arguments, "status", std::string());

        auto outcomeHolder = std::make_shared<std::shared_ptr<session::TodoOutcome>>();

        machines_.create<SessionOperationExecution>(
            machines_, store, owner, request.correlationId, request.emitter, "session_todo",
            [store, outcomeHolder, sessionId, todoId, status, owner]
            (std::string& failureMessage) -> bool
            {
                const auto submitted = store->updateTodoStatus(sessionId, todoId, status, owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [outcomeHolder]() -> protocol::Value
            {
                                return todoValue((**outcomeHolder).todo);
            });
    }
    else if (suffix == "execution.record")
    {
        const std::string performedOperation = stringArgument(request.arguments, "operation", std::string());

        if (performedOperation.empty())
        {
            --inFlight_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "an operation is required", false, false);
        }

        auto outcomeHolder = std::make_shared<std::shared_ptr<session::ExecutionRecordOutcome>>();

        machines_.create<SessionOperationExecution>(
            machines_, store, owner, request.correlationId, request.emitter, "session_execution",
            [store, outcomeHolder, sessionId, performedOperation,
             invocationId = stringArgument(request.arguments, "invocationId", std::string()),
             conditionFingerprint = stringArgument(request.arguments, "conditionFingerprint", std::string()),
             resultFingerprint = stringArgument(request.arguments, "resultFingerprint", std::string()),
             outcome = stringArgument(request.arguments, "outcome", std::string()), owner]
            (std::string& failureMessage) -> bool
            {
                const auto submitted = store->recordExecution(
                    sessionId, performedOperation, invocationId, conditionFingerprint,
                    resultFingerprint, outcome, owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [outcomeHolder]() -> protocol::Value
            {
                const session::ExecutionRecordOutcome& record = **outcomeHolder;

                protocol::Value value = protocol::Value::object();

                value.setMember("recordId", protocol::Value::text(record.recordId));
                value.setMember("seq", protocol::Value::integer(record.seq));

                return value;
            });
    }
    else if (suffix == "repetition")
    {
        const std::string performedOperation = stringArgument(request.arguments, "operation", std::string());

        if (performedOperation.empty())
        {
            --inFlight_;
            return refuse(error, protocol::ProtocolFailure::InvalidArgument,
                          "an operation is required", false, false);
        }

        const std::int64_t minRun = integerArgument(request.arguments, "minRun").value_or(2);

        auto outcomeHolder = std::make_shared<std::shared_ptr<session::RepetitionOutcome>>();

        machines_.create<SessionOperationExecution>(
            machines_, store, owner, request.correlationId, request.emitter, "session_repetition",
            [store, outcomeHolder, sessionId, performedOperation, minRun, owner]
            (std::string& failureMessage) -> bool
            {
                const auto submitted = store->detectRepetition(sessionId, performedOperation,
                                                               minRun, owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [outcomeHolder, minRun]() -> protocol::Value
            {
                const session::RepetitionOutcome& outcome = **outcomeHolder;

                protocol::Value runs = protocol::Value::array(std::vector<protocol::Value>());

                for (const session::RepetitionRun& run : outcome.runs)
                {
                    protocol::Value entry = protocol::Value::object();

                    entry.setMember("operation", protocol::Value::text(run.operation));
                    entry.setMember("conditionFingerprint",
                                   protocol::Value::text(run.conditionFingerprint));
                    entry.setMember("count", protocol::Value::integer(run.count));
                    entry.setMember("firstSeq", protocol::Value::integer(run.firstSeq));
                    entry.setMember("lastSeq", protocol::Value::integer(run.lastSeq));
                    entry.setMember("identicalResults", protocol::Value::boolean(run.identicalResults));
                    entry.setMember("noProgress", protocol::Value::boolean(run.noProgress));

                    runs.push(std::move(entry));
                }

                protocol::Value value = protocol::Value::object();

                value.setMember("runs", std::move(runs));
                value.setMember("minRun", protocol::Value::integer(minRun));

                return value;
            });
    }
    else if (suffix == "handoffs.list")
    {
        auto outcomeHolder = std::make_shared<std::shared_ptr<session::HandoffListOutcome>>();

        machines_.create<SessionOperationExecution>(
            machines_, store, owner, request.correlationId, request.emitter, "session_handoff_list",
            [store, outcomeHolder, sessionId, owner](std::string& failureMessage) -> bool
            {
                const auto submitted = store->listHandoffs(sessionId, owner);

                if (!submitted.submitted())
                {
                    failureMessage = submitted.failureMessage;
                    return false;
                }

                *outcomeHolder = submitted.outcome;

                return true;
            },
            [outcomeHolder]() -> protocol::Value
            {
                const session::HandoffListOutcome& outcome = **outcomeHolder;

                protocol::Value handoffs = protocol::Value::array(std::vector<protocol::Value>());

                for (const session::HandoffRecord& handoff : outcome.handoffs)
                {
                    protocol::Value entry = protocol::Value::object();

                    entry.setMember("id", protocol::Value::text(handoff.id));
                    entry.setMember("status", protocol::Value::text(handoff.status));
                    entry.setMember("provider", protocol::Value::text(handoff.provider));
                    entry.setMember("model", protocol::Value::text(handoff.model));
                    entry.setMember("reportChars",
                                   protocol::Value::integer(static_cast<std::int64_t>(handoff.report.size())));
                    entry.setMember("createdAt", protocol::Value::text(handoff.createdAt));
                    entry.setMember("activatedAt", protocol::Value::text(handoff.activatedAt));

                    handoffs.push(std::move(entry));
                }

                protocol::Value value = protocol::Value::object();

                value.setMember("handoffs", std::move(handoffs));
                value.setMember("count",
                               protocol::Value::integer(static_cast<std::int64_t>(outcome.handoffs.size())));

                return value;
            });
    }
    else
    {
        --inFlight_;
        return refuse(error, protocol::ProtocolFailure::UnknownOperation,
                      "the session capability does not provide " + request.operation, false, false);
    }

    outcome.deferred = true;

    return outcome;
}

}