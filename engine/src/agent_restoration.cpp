//
// Automatic session lifecycle restoration: durable record encoding and the
// restoration decision. See agent_restoration.h.
//

#include "alice/engine/agent_restoration.h"

#include "alice/engine/json.h"
#include "alice/engine/protocol.h"

namespace alice::engine::agent
{

namespace
{

bool parseObject(const std::string& text, json::Document& document, std::string& message)
{
    if (!json::Document::parse(text, document, message))
        return false;

    if (!document.root().isObject())
    {
        message = "the stored value is not a JSON object";
        return false;
    }

    return true;
}

void readString(const json::Node& root, const char* key, std::string& output)
{
    std::string message;

    if (const json::Node* node = root.member(key))
        if (node->isString())
            node->asString(output, message);
}

void readInteger(const json::Node& root, const char* key, std::int64_t& output)
{
    std::string message;

    if (const json::Node* node = root.member(key))
        if (node->isNumber())
            node->asInteger(output, message);
}

void readBoolean(const json::Node& root, const char* key, bool& output)
{
    std::string message;

    if (const json::Node* node = root.member(key))
        if (node->isBoolean())
            node->asBoolean(output, message);
}

}

bool parseLifecycleRecord(const std::string& text, LifecycleRecord& output, std::string& message)
{
    json::Document document;

    if (!parseObject(text, document, message))
        return false;

    output = LifecycleRecord();
    readString(document.root(), "state", output.state);
    readString(document.root(), "engineInstance", output.engineInstance);
    readInteger(document.root(), "updatedAtMillis", output.updatedAtMillis);

    if (output.state != lifecycleRunning && output.state != lifecyclePaused &&
        output.state != lifecycleStopped)
    {
        message = "the stored lifecycle state '" + output.state + "' is not running, paused or stopped";
        return false;
    }

    return true;
}

std::string serializeLifecycleRecord(const LifecycleRecord& record)
{
    protocol::Value value = protocol::Value::object();
    value.setMember("state", protocol::Value::text(record.state));
    value.setMember("engineInstance", protocol::Value::text(record.engineInstance));
    value.setMember("updatedAtMillis", protocol::Value::integer(record.updatedAtMillis));
    return value.serialize();
}

bool parseProviderSelectionRecord(const std::string& text, ProviderSelectionRecord& output,
                                  std::string& message)
{
    json::Document document;

    if (!parseObject(text, document, message))
        return false;

    output = ProviderSelectionRecord();
    readString(document.root(), "provider", output.provider);
    readString(document.root(), "model", output.model);

    if (output.provider.empty())
    {
        message = "the stored provider selection names no provider";
        return false;
    }

    return true;
}

std::string serializeProviderSelectionRecord(const ProviderSelectionRecord& record)
{
    protocol::Value value = protocol::Value::object();
    value.setMember("provider", protocol::Value::text(record.provider));
    value.setMember("model", protocol::Value::text(record.model));
    return value.serialize();
}

bool parseRestartAuthorization(const std::string& text, RestartAuthorization& output,
                               std::string& message)
{
    json::Document document;

    if (!parseObject(text, document, message))
        return false;

    output = RestartAuthorization();
    readString(document.root(), "state", output.state);
    readString(document.root(), "authorizedByInstance", output.authorizedByInstance);
    readInteger(document.root(), "authorizedAtMillis", output.authorizedAtMillis);
    readString(document.root(), "consumedByInstance", output.consumedByInstance);
    readInteger(document.root(), "consumedAtMillis", output.consumedAtMillis);
    readBoolean(document.root(), "applied", output.applied);
    readString(document.root(), "outcome", output.outcome);

    if (output.state != authorizationAuthorized && output.state != authorizationConsumed)
    {
        message = "the stored authorization state '" + output.state + "' is not authorized or consumed";
        return false;
    }

    return true;
}

std::string serializeRestartAuthorization(const RestartAuthorization& authorization)
{
    protocol::Value value = protocol::Value::object();
    value.setMember("state", protocol::Value::text(authorization.state));
    value.setMember("authorizedByInstance", protocol::Value::text(authorization.authorizedByInstance));
    value.setMember("authorizedAtMillis", protocol::Value::integer(authorization.authorizedAtMillis));

    if (authorization.state == authorizationConsumed)
    {
        value.setMember("consumedByInstance", protocol::Value::text(authorization.consumedByInstance));
        value.setMember("consumedAtMillis", protocol::Value::integer(authorization.consumedAtMillis));
        value.setMember("applied", protocol::Value::boolean(authorization.applied));
        value.setMember("outcome", protocol::Value::text(authorization.outcome));
    }

    return value.serialize();
}

RestorationDecision decideRestoration(const RestorationInputs& inputs)
{
    RestorationDecision decision;

    if (inputs.lifecycleFound && inputs.lifecycle.engineInstance == inputs.currentInstance)
    {
        // Re-established within this engine instance: nothing is being
        // restored. A loop recreated after Stop runs as a newly requested loop
        // does; an operator pause stands.
        decision.previousState = inputs.lifecycle.state;
        decision.run = inputs.lifecycle.state != lifecyclePaused;
        decision.reason = "the loop was re-established within this engine instance";
        return decision;
    }

    if (!inputs.lifecycleFound && !inputs.priorHistory)
    {
        decision.run = true;
        decision.reason = "a new session: there is nothing to restore";
        return decision;
    }

    decision.restoration = true;
    decision.previousState = inputs.lifecycleFound ? inputs.lifecycle.state : std::string("unknown");
    // A pending authorization belongs to this restart. It is consumed by this
    // restoration whether or not it is what permits running, so it can never
    // apply to a later, unrelated restart.
    decision.consumeAuthorization = inputs.authorizationAvailable;

    if (inputs.operatorEstablished && decision.previousState != lifecyclePaused)
    {
        decision.run = true;
        decision.reason = "the loop was established by an explicit operator action";
        return decision;
    }

    if (decision.previousState == lifecycleStopped)
    {
        decision.reason = "the session was stopped; stopped sessions are never resumed";
        return decision;
    }

    if (decision.previousState == lifecyclePaused)
    {
        decision.reason = "the operator had paused the session; operator withholding is preserved";
        return decision;
    }

    if (decision.previousState != lifecycleRunning)
    {
        decision.reason = "the previous lifecycle state was not recorded; restored paused, awaiting the operator";
        return decision;
    }

    if (inputs.authorizationAvailable)
    {
        decision.run = true;
        decision.runRequiresAuthorization = !inputs.resumeOnEngineRestart;
        decision.reason = "the session was running and a one-time restart continuation authorization is consumed";
        return decision;
    }

    if (inputs.resumeOnEngineRestart)
    {
        decision.run = true;
        decision.reason = "the session was running and session.resumeOnEngineRestart preserves it";
        return decision;
    }

    decision.reason = "the session was running; restored paused, awaiting operator Resume "
                      "(session.resumeOnEngineRestart is false)";
    return decision;
}

}
