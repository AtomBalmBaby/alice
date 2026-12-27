//
// Shared verification support for the native engine's focused test
// translation units.
//
// This header holds the reusable fixtures that several purpose-specific test
// translation units need, so a harness is written once and shared rather than
// duplicated into each oversized test file. It contains the isolated local HTTP
// fixture server, the scripted-response representation, the requirement helper,
// the scratch-root helpers and the fixture provider configuration builder.
//
// The fixture server and its scripts are verification fixtures, labelled as
// such. No production network service, provider configuration, credential or
// live inference is involved. Every database and scratch directory lives inside
// an isolated root created by the test itself.
//
#ifndef ALICE_ENGINE_TEST_SUPPORT_H
#define ALICE_ENGINE_TEST_SUPPORT_H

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
// Requirement accounting. Each test translation unit owns its own counter; the
// helper records one requirement against it without any global state shared
// across translation units.
// ---------------------------------------------------------------------------

inline void require(bool condition, const std::string& description, int& failures)
{
    if (condition)
    {
        std::cout << "  OK: " << description << '\n';
        return;
    }

    ++failures;
    std::cout << "  FAIL: " << description << '\n';
}

inline std::string scratchRoot(const std::string& checkName)
{
    return "/tmp/alice-native-engine-test-" + checkName + "-" + std::to_string(getpid());
}

inline void cleanup(const std::string& root)
{
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

// ---------------------------------------------------------------------------
// One scripted response. A script may carry prefix chunks that are served, and
// then either end normally or stand outstanding until the client cancels it
// (`stall`). A stall with no prefix chunks produces no response bytes at all —
// a genuine prompt prefill in which the provider accepts the request but yields
// nothing until cancelled. Prefix chunks let a request reach the reasoning or
// generation phase before it stalls.
// ---------------------------------------------------------------------------

struct ResponseScript
{
    std::vector<std::string> chunks;

    // True when the request is accepted and read but stands outstanding until
    // the client's cancellation closes the connection. When prefix chunks are
    // present they are served first, so the request reaches the reasoning or
    // generation phase before it stalls.
    bool stall = false;
};

inline std::string sseRecord(const std::string& payload)
{
    return "data: " + payload + "\n\n";
}

// A scripted response that accepts the request and produces NO response bytes
// until cancelled: the request stands outstanding in prompt prefill.
inline ResponseScript stallPrefillScript()
{
    ResponseScript script;
    script.stall = true;
    return script;
}

// A scripted response that emits one reasoning increment, then stalls with no
// further bytes: the request stands outstanding during reasoning.
inline ResponseScript stallReasoningScript(const std::string& thinking)
{
    ResponseScript script;

    script.chunks.push_back(sseRecord(
        "{\"choices\":[{\"delta\":{\"reasoning_content\":\"" + thinking + "\"}}]}"));
    script.stall = true;
    return script;
}

// A scripted response that emits one content increment, then stalls with no
// further bytes: the request stands outstanding during generation.
inline ResponseScript stallGenerationScript(const std::string& content)
{
    ResponseScript script;

    script.chunks.push_back(sseRecord(
        "{\"choices\":[{\"delta\":{\"content\":\"" + content + "\"}}]}"));
    script.stall = true;
    return script;
}

// ---------------------------------------------------------------------------
// The isolated local HTTP fixture server (verification fixture). It serves a
// queue of scripted responses, one per connection, and records every request
// body so a check can assert the actual model input. It also counts the response
// increments it has sent, so a check can confirm a request reached a known
// phase before it is cancelled.
// ---------------------------------------------------------------------------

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

    // The number of connections whose response serving completed normally. A
    // stalled connection never completes normally; it ends only by cancellation.
    std::size_t servedCount() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return served_;
    }

    // The response increments sent across all connections. A check uses this to
    // confirm a request reached a known phase (prefill: none, reasoning: the
    // reasoning increment, generation: the content increment) before cancelling.
    std::size_t incrementsSent() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return incrementsSent_;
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

        // A stall with no prefix chunks produces no response bytes at all: the
        // request stands outstanding in prompt prefill until the client's
        // cancellation closes the connection. No header is sent.
        if (script.stall && script.chunks.empty())
        {
            char buffer[1024];

            while (::recv(socket, buffer, sizeof(buffer), 0) > 0)
            {
            }

            ::close(socket);
            return;
        }

        const std::string header =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Cache-Control: no-cache\r\n"
            "Connection: close\r\n\r\n";

        ::send(socket, header.data(), header.size(), 0);

        for (const std::string& chunk : script.chunks)
        {
            ::send(socket, chunk.data(), chunk.size(), 0);

            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++incrementsSent_;
            }
        }

        if (script.stall)
        {
            // The request reached a known phase, then stands outstanding. The
            // connection is closed only by the client's cancellation or by the
            // server's disposal.
            char buffer[1024];

            while (::recv(socket, buffer, sizeof(buffer), 0) > 0)
            {
            }

            ::close(socket);
            return;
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
    std::size_t incrementsSent_ = 0;
};

// ---------------------------------------------------------------------------
// A fixture provider configuration that resolves to a local endpoint so the
// OpenAI-compatible driver can communicate with it over the fixture server.
// ---------------------------------------------------------------------------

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

}

#endif // ALICE_ENGINE_TEST_SUPPORT_H