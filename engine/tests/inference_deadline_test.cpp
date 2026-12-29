/**
 * Focused native verification for the inference transfer deadline correction
 * (Mission 11 delivery-liveness follow-up hotfix).
 *
 * The corrected defect: Alice terminated a healthy inference request after
 * exactly 600 seconds while the provider was actively processing a large
 * prompt. The originating deadline was the HTTP transport's own mandatory
 * total bound (HttpRequest total, 600000 ms). It stayed active because the
 * provider connection applied its configured timeout to the request only when
 * positive, and the connection's default is zero — so the transport's invented
 * 600 s bound remained. The correction removes the mandatory finite inference
 * duration: the transport's default total bound is zero (unlimited), and the
 * optional inference timeout in the engine configuration (inference.totalTimeoutMs,
 * default zero) propagates through the provider connection's absolute-duration
 * bound. Connection establishment, operator Stop/Cancel and truthful settlement
 * are unaffected, and no substitute arbitrary timeout was introduced.
 *
 * No server, thread, network or live inference is involved.
 */

#include <chrono>
#include <iostream>
#include <string>

#include "alice/engine/configuration.h"
#include "alice/engine/http_stream.h"
#include "alice/engine/provider_connection.h"

using namespace alice::engine;

namespace
{

int failures = 0;

void require(bool condition, const std::string& description)
{
    if (condition)
    {
        std::cout << "  OK: " << description << '\n';
        return;
    }

    ++failures;
    std::cout << "  FAIL: " << description << '\n';
}

}

void checkNoArbitraryTotalBound()
{
    std::cout << "deadline-no-arbitrary-total-bound\n";

    // The transport imposes no mandatory finite inference duration. Its default
    // total bound is zero, so a healthy request is never cut short by an
    // invented limit; it runs until the provider completes or the consumer
    // cancels it.
    http::HttpRequest request;
    require(request.totalTimeout.count() == 0,
            "the transport's default total bound is zero (unlimited inference duration)");

    // The provider connection's own absolute duration bound defaults to zero.
    // The no-progress bound remains, sized so a genuine prefill of a large
    // context is never cut short and is reset by real provider progress.
    connection::ProviderConnectionSettings settings;
    require(settings.totalTimeout.count() == 0,
            "the provider connection's default absolute bound is zero (unlimited)");
    require(settings.idleTimeout.count() > 0,
            "the no-progress bound remains for genuine stalls");
}

void checkConfiguredInferenceTimeout()
{
    std::cout << "deadline-configured-inference-timeout\n";

    configuration::LoadDiagnostic diagnostic;
    std::string message;

    // An absent inference section keeps the documented unlimited default.
    configuration::Configuration bare;
    require(configuration::loadText("{\"engine\":{}}", "bare", bare, diagnostic),
            "a configuration was loaded");

    connection::ProviderConnectionSettings defaults;
    require(connection::ProviderConnectionSettings::loadFromConfiguration(bare, defaults, message),
            "settings load with no inference section");
    require(defaults.totalTimeout.count() == 0,
            "the absent inference timeout defaults to unlimited duration");

    // A configured inference timeout propagates through the production
    // configuration into the provider connection's absolute-duration bound.
    configuration::Configuration configured;
    require(configuration::loadText("{\"inference\":{\"totalTimeoutMs\":90000}}",
                                    "configured", configured, diagnostic),
            "a configured inference section was loaded");

    connection::ProviderConnectionSettings explicitSettings;
    require(connection::ProviderConnectionSettings::loadFromConfiguration(
                configured, explicitSettings, message),
            "configured settings load");
    require(explicitSettings.totalTimeout == std::chrono::milliseconds(90000),
            "the configured inference timeout propagates to the provider connection");
    require(explicitSettings.idleTimeout.count() > 0,
            "the no-progress bound is preserved alongside the total bound");
}

int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : std::string();

    if (check == "deadline-no-arbitrary-total-bound")
        checkNoArbitraryTotalBound();
    else if (check == "deadline-configured-inference-timeout")
        checkConfiguredInferenceTimeout();
    else
    {
        std::cerr << "unknown check: " << check << '\n';
        return 2;
    }

    if (failures != 0)
    {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }

    return 0;
}