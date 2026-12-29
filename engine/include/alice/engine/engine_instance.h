#ifndef ALICE_ENGINE_ENGINE_INSTANCE_H
#define ALICE_ENGINE_ENGINE_INSTANCE_H

//
// The identity of this engine process instance. Durable state written by one
// engine instance is recognised by a later instance as belonging to an
// earlier process: that distinguishes an engine restart from a loop merely
// re-established within the same process.
//

#include <chrono>
#include <string>

#include <unistd.h>

namespace alice::engine
{

inline const std::string& engineInstanceIdentity()
{
    static const std::string identity =
        "engine-" + std::to_string(static_cast<long long>(::getpid())) + "-" +
        std::to_string(static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count()));

    return identity;
}

}

#endif // ALICE_ENGINE_ENGINE_INSTANCE_H
