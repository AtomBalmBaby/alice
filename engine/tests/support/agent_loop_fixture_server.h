//
// Shared verification fixtures for the native agent-loop test translation
// units (Mission 11 source decomposition). Extracted unchanged from the
// consolidated agent-loop verification file: the isolated local HTTP fixture
// server, the scripted-response representation, the requirement helper, the
// scratch-root helpers and the scripted tool-call builders. The fixture server
// and its scripts are verification fixtures, labelled as such. No production
// network service, provider configuration, credential or live inference is
// involved.
//
#ifndef ALICE_ENGINE_AGENT_LOOP_FIXTURE_SERVER_H
#define ALICE_ENGINE_AGENT_LOOP_FIXTURE_SERVER_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "alice/engine/json.h"
#include "alice/engine/provider_configuration.h"

namespace alice::engine::testsupport
{

using provider::ProviderConfiguration;

// ---------------------------------------------------------------------------
// The isolated local HTTP fixture server (verification fixture). It serves a
// queue of scripted SSE responses, one per connection, and records every
// request body so the check can assert the actual model input.
// ---------------------------------------------------------------------------

struct ResponseScript
{
    std::vector<std::string> chunks;

    // When nonzero, the response chunks are served only after this delay, so
    // the request stands outstanding across a slow provider and the loop must
    // not accumulate further inference requests for the same session.
    std::int64_t delayMs = 0;
};

class FixtureHttpServer
{
public:
    FixtureHttpServer() = default;

    ~FixtureHttpServer()
    {
        stopping_.store(true);

        if (listener_ >= 0)
        {
            ::shutdown(listener_, SHUT_RDWR);
            ::close(listener_);
            listener_ = -1;
        }

        for (int socket : connectionSockets_)
        {
            ::shutdown(socket, SHUT_RDWR);
            ::close(socket);
        }

        if (acceptThread_.joinable())
            acceptThread_.join();

        for (std::thread& thread : connectionThreads_)
            if (thread.joinable())
                thread.join();
    }

    bool start(std::string& message)
    {
        message.clear();

        if (listener_ >= 0)
            return true;

        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);

        if (listener_ < 0)
        {
            message = "the fixture server could not create a listening socket";
            return false;
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;

        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
        {
            message = "the fixture server could not bind a loopback port";
            ::close(listener_);
            listener_ = -1;
            return false;
        }

        socklen_t length = sizeof(address);

        if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0)
        {
            message = "the fixture server could not read its bound port";
            return false;
        }

        port_ = ntohs(address.sin_port);

        if (::listen(listener_, 16) != 0)
        {
            message = "the fixture server could not listen";
            return false;
        }

        acceptThread_ = std::thread([this] { acceptLoop(); });
        return true;
    }

    std::uint16_t port() const { return port_.load(); }

    void pushScript(ResponseScript script)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        scripts_.push_back(std::move(script));
    }

    std::size_t connectionsHandled() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return connectionsHandled_;
    }

    // The number of connections whose response serving has completed: a served
    // response is finished information the loop observes in the records.
    std::size_t servedCount() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return served_;
    }

    std::vector<std::string> requestBodies() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return requestBodies_;
    }

private:
    void acceptLoop()
    {
        while (!stopping_.load())
        {
            const int socket = ::accept(listener_, nullptr, nullptr);

            if (socket < 0)
                return;

            {
                std::lock_guard<std::mutex> lock(mutex_);
                connectionSockets_.push_back(socket);
                ++connectionsHandled_;
            }

            connectionThreads_.push_back(std::thread([this, socket] { handleConnection(socket); }));
        }
    }

    void handleConnection(int socket)
    {
        std::string head;
        std::size_t contentLength = 0;

        while (head.find("\r\n\r\n") == std::string::npos)
        {
            char buffer[1024];
            const ssize_t received = ::recv(socket, buffer, sizeof(buffer), 0);

            if (received <= 0)
            {
                ::close(socket);
                return;
            }

            head.append(buffer, static_cast<std::size_t>(received));
        }

        const std::size_t headEnd = head.find("\r\n\r\n");

        std::string lower = head;
        for (char& character : lower)
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));

        const std::size_t lengthPosition = lower.find("content-length:");

        if (lengthPosition != std::string::npos)
        {
            const std::size_t digits = lengthPosition + 15;
            std::size_t end = head.find("\r\n", digits);
            if (end == std::string::npos)
                end = head.size();
            contentLength = std::strtoul(head.substr(digits, end - digits).c_str(), nullptr, 10);
        }

        std::string body;

        if (headEnd != std::string::npos && headEnd + 4 < head.size())
            body = head.substr(headEnd + 4);

        while (body.size() < contentLength)
        {
            char buffer[4096];
            const ssize_t received = ::recv(socket, buffer, sizeof(buffer), 0);

            if (received <= 0)
                break;

            body.append(buffer, static_cast<std::size_t>(received));
        }

        ResponseScript script;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            requestBodies_.push_back(body);

            if (!scripts_.empty())
            {
                script = scripts_.front();
                scripts_.erase(scripts_.begin());
            }
        }

        const std::string header =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Cache-Control: no-cache\r\n"
            "Connection: close\r\n\r\n";

        ::send(socket, header.data(), header.size(), 0);

        for (const std::string& chunk : script.chunks)
        {
            if (script.delayMs > 0)
                ::usleep(static_cast<unsigned int>(script.delayMs) * 1000u);
            ::send(socket, chunk.data(), chunk.size(), 0);
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++served_;
        }

        ::close(socket);
    }

    int listener_ = -1;
    std::atomic<bool> stopping_{ false };
    std::atomic<std::uint16_t> port_{ 0 };
    std::thread acceptThread_;
    std::vector<std::thread> connectionThreads_;
    std::vector<int> connectionSockets_;

    mutable std::mutex mutex_;
    std::vector<ResponseScript> scripts_;
    std::vector<std::string> requestBodies_;
    std::size_t connectionsHandled_ = 0;
    std::size_t served_ = 0;
};

inline std::string sseRecord(const std::string& payload)
{
    return "data: " + payload + "\n\n";
}

// A fixture provider configuration that does NOT take a reasoning count: the
// llamacpp identity is reachable but is not recognised as budget-capable
// (no strata marker, no usual port). The session's budget setting must never
// reach this provider, and no different budget substitutes for it.
inline std::shared_ptr<const ProviderConfiguration> fixtureProvidersWithoutBudget(std::uint16_t port)
{
    const std::string text =
        "{"
        "\"fixture-intent\": {"
        "  \"id\": \"fixture-intent\","
        "  \"label\": \"Fixture Intent Server\","
        "  \"modelName\": \"fixture-model\","
        "  \"provider\": \"llamacpp\","
        "  \"type\": \"intent\","
        "  \"apiHostname\": \"127.0.0.1\","
        "  \"apiPort\": " + std::to_string(port) + ","
        "  \"apiProtocol\": \"http\","
        "  \"apiPath\": \"/v1\","
        "  \"apiKey\": \"\"}}";

    json::Document document;
    std::string message;

    if (!json::Document::parse(text, document, message))
        return nullptr;

    auto configuration = std::make_shared<ProviderConfiguration>();

    if (!ProviderConfiguration::fromDocument(document, *configuration, message))
        return nullptr;

    return configuration;
}

inline std::shared_ptr<const ProviderConfiguration> fixtureProviders(std::uint16_t port)
{
    const std::string text =
        "{"
        "\"fixture-intent\": {"
        "  \"id\": \"fixture-intent\","
        "  \"label\": \"Fixture Strata Intent Server\","
        "  \"modelName\": \"fixture-model\","
        "  \"provider\": \"llamacpp\","
        "  \"type\": \"intent\","
        "  \"apiHostname\": \"127.0.0.1\","
        "  \"apiPort\": " + std::to_string(port) + ","
        "  \"apiProtocol\": \"http\","
        "  \"apiPath\": \"/v1\","
        "  \"apiKey\": \"\""
        "}}";

    json::Document document;
    std::string message;

    if (!json::Document::parse(text, document, message))
        return nullptr;

    auto configuration = std::make_shared<ProviderConfiguration>();

    if (!ProviderConfiguration::fromDocument(document, *configuration, message))
        return nullptr;

    return configuration;
}

// A scripted response that requests one native file tool call.
inline ResponseScript toolCallScript(const std::string& callId, const std::string& functionName,
                                     const std::string& argumentsJson)
{
    ResponseScript script;

    script.chunks.push_back(sseRecord(
        "{\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"" + callId +
        "\",\"function\":{\"name\":\"" + functionName + "\",\"arguments\":\"" + argumentsJson + "\"}}]}}]}"));

    script.chunks.push_back(sseRecord("{\"choices\":[{\"finish_reason\":\"tool_calls\"}]}"));
    script.chunks.push_back(sseRecord("[DONE]"));

    return script;
}

// A scripted response that produces a final assistant text.
inline ResponseScript finalTextScript(const std::string& text)
{
    ResponseScript script;

    script.chunks.push_back(sseRecord(
        "{\"choices\":[{\"delta\":{\"content\":\"" + text + "\"},\"finish_reason\":\"stop\"}]}"));
    script.chunks.push_back(sseRecord("[DONE]"));

    return script;
}

// One model-generated tool call carried by a scripted response: its own stable
// call identity, its own declared function name and its own committed argument
// set. The identity is the correlation the provider-facing tool result carries,
// so it is a real identity and never a stand-in for another field.
struct ScriptedToolCall
{
    std::string id;
    std::string functionName;
    std::string argumentsJson;
};

// A scripted response that requests several tool calls in one model response,
// each at its own index with its own identity, so one inference turn produces
// multiple tool invocations whose results must all settle before the next
// request is constructed and delivered together.
inline ResponseScript multiToolCallScript(const std::vector<ScriptedToolCall>& calls)
{
    ResponseScript script;

    protocol::Value callList = protocol::Value::array(std::vector<protocol::Value>());

    std::int64_t index = 0;

    for (const ScriptedToolCall& call : calls)
    {
        protocol::Value function = protocol::Value::object();
        function.setMember("name", protocol::Value::text(call.functionName));
        function.setMember("arguments", protocol::Value::text(call.argumentsJson));

        protocol::Value entry = protocol::Value::object();
        entry.setMember("index", protocol::Value::integer(index));
        entry.setMember("id", protocol::Value::text(call.id));
        entry.setMember("function", std::move(function));

        callList.push(std::move(entry));
        ++index;
    }

    protocol::Value delta = protocol::Value::object();
    delta.setMember("tool_calls", std::move(callList));

    protocol::Value choice = protocol::Value::object();
    choice.setMember("delta", std::move(delta));

    protocol::Value root = protocol::Value::object();
    root.setMember("choices", protocol::Value::array(std::vector<protocol::Value>{ std::move(choice) }));

    script.chunks.push_back(sseRecord(root.serialize()));
    script.chunks.push_back(sseRecord("{\"choices\":[{\"finish_reason\":\"tool_calls\"}]}"));
    script.chunks.push_back(sseRecord("[DONE]"));

    return script;
}

// A scripted response whose chunks are served only after a deliberate delay:
// the request stands outstanding across a slow provider. The delay reproduces
// the accumulation failure in which further inference requests are generated
// for the same session while one request is still executing.
inline ResponseScript delayedScript(const std::vector<std::string>& chunks,
                                    std::chrono::milliseconds delay)
{
    ResponseScript script;

    script.chunks = chunks;
    script.delayMs = delay.count();
    return script;
}

}

#endif // ALICE_ENGINE_AGENT_LOOP_FIXTURE_SERVER_H
