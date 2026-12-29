//
// Focused native verification for the Mission 11.1 agentic execution cycle.
//
// Every check runs the actual production state machines through the production
// interfaces: the AgentLoop runs in its own independently executing thread
// admitted through the threaded registry; the ProviderConnection consumes the
// outgoing inference queue in its own thread and communicates through the
// production inference provider interface over an isolated scripted fixture
// server; tool workers execute through the real consolidated native file capability
// against real temporary files inside an isolated storage root. No substitute
// agentic loop, no directly invoked tools standing in for model-generated
// invocations, and no manual forcing of subsequent inference states.
//
// The fixture server and its scripts are verification fixtures, labelled as
// such. No production network service, provider configuration, credential or
// live inference is involved. Every database lives in an isolated scratch
// directory created by the test itself.
//

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "alice/engine/agent_loop.h"
#include "alice/engine/configuration_loader.h"
#include "alice/engine/database.h"
#include "alice/engine/inference_provider.h"
#include "alice/engine/json.h"
#include "alice/engine/mission_commander.h"
#include "alice/engine/native_capabilities.h"
#include "alice/engine/openai_compatible_provider.h"
#include "alice/engine/outgoing_inference.h"
#include "alice/engine/protocol.h"
#include "alice/engine/protocol_capabilities.h"
#include "alice/engine/protocol_session.h"
#include "alice/engine/tcp_transport.h"
#include "alice/engine/project_registry.h"
#include "alice/engine/provider_configuration.h"
#include "alice/engine/provider_connection.h"
#include "alice/engine/session.h"
#include "alice/engine/session_context.h"
#include "alice/engine/sqlite.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/threaded_registry.h"
#include "alice/engine/tool_repetition.h"
#include "support/agent_loop_fixture.h"
#include "support/agent_loop_check_support.h"
#include "agent_loop_cycle_checks.h"
#include "agent_loop_bash_checks.h"
#include "agent_loop_routing_checks.h"
#include "agent_loop_file_edit_checks.h"
#include "agent_loop_repetition_checks.h"
#include "agent_loop_rejected_tool_checks.h"
#include "agent_loop_reasoning_budget_checks.h"
#include "agent_loop_presentation_checks.h"
#include "support/agent_loop_fixture_server.h"

using namespace alice::engine;
using namespace alice::engine::agent;
using namespace alice::engine::connection;
using namespace alice::engine::queue;
using namespace alice::engine::protocol;
using namespace alice::engine::inference;
using namespace alice::engine::commander;
using namespace alice::engine::capabilities;
using namespace alice::engine::configuration;

// ---------------------------------------------------------------------------
// Checks.
// ---------------------------------------------------------------------------


int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : std::string();

    if (check == "agent-loop-end-to-end")
        checkEndToEnd();
    else if (check == "agent-loop-multiple-cycles")
        checkMultipleCycles();
    else if (check == "agent-loop-failed-tool")
        checkFailedTool();
    else if (check == "agent-loop-pause-resume")
        checkPauseResume();
    else if (check == "agent-loop-pending-dispositions")
        checkPendingDispositions();
    else if (check == "agent-loop-cancellation")
        checkCancellation();
    else if (check == "agent-loop-graceful-shutdown")
        checkGracefulShutdown();
    else if (check == "agent-loop-multiple-sessions")
        checkMultipleSessions();
    else if (check == "agent-loop-restart-recovery")
        checkRestartRecovery();
    else if (check == "agent-loop-incomplete-tool-call")
        checkIncompleteToolCall();
    else if (check == "agent-loop-failed-request")
        checkFailedRequest();
    else if (check == "agent-loop-slow-provider-single-request")
        checkSlowProviderSingleRequestGate();
    else if (check == "agent-loop-multiple-invocations-settle")
        checkMultipleInvocationsSettleBeforeNextRequest();
    else if (check == "agent-loop-pause-preserves-outstanding")
        checkPausePreservesOutstandingInformation();
    else if (check == "agent-loop-failed-request-preserves-outstanding")
        checkFailedRequestPreservesOutstandingInformation();
    else if (check == "agent-loop-supervisory-instruction-pending")
        checkSupervisoryInstructionReachesNextRequest();
    else if (check == "agent-loop-independent-sessions-concurrent")
        checkIndependentSessionsConcurrentProgress();
    else if (check == "agent-loop-request-identity-uniqueness")
        checkRequestIdentityUniqueness();
    else if (check == "agent-loop-existing-session-instruction")
        checkExistingSessionInstruction();
    else if (check == "agent-loop-recovery-cycle")
        checkRecoveryCycle();
    else if (check == "agent-loop-context-authority")
        checkContextAuthority();
    else if (check == "agent-loop-instruction-commit-once")
        checkInstructionCommitOnceAcrossRecreation();
    else if (check == "agent-loop-settled-results-are-history")
        checkSettledResultsAreHistory();
    else if (check == "agent-loop-capacity-communication")
        checkCapacityCommunication();
    else if (check == "agent-loop-bash-run")
        checkBashRunEndToEnd();
    else if (check == "agent-loop-bash-project-workspace")
        checkBashProjectWorkspace();
    else if (check == "agent-loop-bash-output-retrieval")
        checkBashOutputRetrieval();
    else if (check == "agent-loop-project-capability-routing")
        checkProjectCapabilityRouting();
    else if (check == "agent-loop-legacy-session-routing")
        checkLegacySessionRouting();
    else if (check == "agent-loop-file-edit-cycle")
        checkFileEditCycle();
    else if (check == "agent-loop-tool-repetition-interception")
        checkToolRepetitionInterception();
    else if (check == "agent-loop-tool-repetition-interleaved")
        checkToolRepetitionInterleaved();
    else if (check == "agent-loop-repetition-corrective-disabled")
        checkRepetitionCorrectiveInstruction(false);
    else if (check == "agent-loop-repetition-corrective-auto-continue")
        checkRepetitionCorrectiveInstruction(true);
    else if (check == "agent-loop-read-fragmentation-corrective")
        checkReadFragmentationCorrective();
    else if (check == "agent-loop-rejected-tool-corrective")
        checkRejectedToolCallRecovery();
    else if (check == "agent-loop-reasoning-budget-request-parameters")
        checkReasoningBudgetRequestParameters();
    else if (check == "agent-loop-reasoning-budget-off-ladder-refused")
        checkReasoningBudgetOffLadderRefused();
    else if (check == "agent-loop-reasoning-budget-unsupported-provider")
        checkReasoningBudgetUnsupportedProvider();
    else if (check == "agent-loop-universal-result-presentation")
        checkUniversalResultPresentation();
    else if (check == "agent-loop-external-capability-presentation")
        checkExternalCapabilityPresentation();
    else
    {
        std::cerr << "unknown check: " << check << '\n';
        return 2;
    }

    if (agentLoopFailures() != 0)
    {
        std::cout << "failures: " << agentLoopFailures() << '\n';
        return 1;
    }

    std::cout << "PASS\n";
    return 0;
}