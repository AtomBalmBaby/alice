//
// Shared check-support helpers for the native agent-loop test translation
// units (Mission 11 source decomposition). The requirement accounting, the
// scratch-root helper and the cleanup helper were extracted unchanged from
// the consolidated agent-loop verification file; every responsibility-grouped
// check translation unit shares these definitions instead of duplicating them.
// The fixture server, the scripted-response representation, the assembled
// fixture and the request-inspection helpers are reused through
// agent_loop_fixture.h and agent_loop_fixture_server.h.
//
#ifndef ALICE_ENGINE_AGENT_LOOP_CHECK_SUPPORT_H
#define ALICE_ENGINE_AGENT_LOOP_CHECK_SUPPORT_H

#include <string>
#include <unistd.h>

#include "support/agent_loop_fixture.h"

// The requirement counter of one test executable. Each executable owns its
// own counter through this function-local static; no global state is shared
// across independent test executables.
inline int& agentLoopFailures()
{
    static int counter = 0;
    return counter;
}

inline void require(bool condition, const std::string& description)
{
    if (condition)
    {
        std::cout << "  OK: " << description << '\n';
        return;
    }

    ++agentLoopFailures();
    std::cout << "  FAIL: " << description << '\n';
}

inline std::string scratchRoot(const std::string& checkName)
{
    return "/tmp/alice-native-engine-agent-loop-test-" + checkName + "-" + std::to_string(getpid());
}

inline void cleanup(const std::string& root)
{
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

#endif // ALICE_ENGINE_AGENT_LOOP_CHECK_SUPPORT_H