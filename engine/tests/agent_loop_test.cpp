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
// The checks themselves live in the purpose-specific translation units beside
// this file; this file is the single executable entry point that dispatches the
// named check and reports the shared requirement accounting.
//

#include "agent_loop_checks.h"

using namespace agentLoopChecks;

// Entry point: dispatch the named check and report the shared requirement
// accounting. main lives in the agentLoopChecks namespace so it can reach the
// check declarations and the single shared failure counter.
namespace agentLoopChecks
{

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
    else if (check == "agent-loop-repetition-progressive-intervention")
        checkProgressiveRepetitionIntervention();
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
    else if (check == "agent-loop-bash-presentation-bounded")
        checkBashPresentationBounded();
    else if (check == "agent-loop-bash-retained-pagination")
        checkBashRetainedPagination();
    else if (check == "agent-loop-bash-retained-search")
        checkBashRetainedSearch();
    else if (check == "agent-loop-recovery-pagination-settlement")
        checkRecoveryPaginationDoesNotRedispatch();
    else if (check == "agent-loop-durable-withholding")
        checkDurableWithholdingAcrossRecreation();
    else if (check == "agent-loop-failed-reconstruction-block")
        checkFailedReconstructionIsActionableAndNotRepeated();
    else if (check == "agent-loop-excluded-result-blocks-delivery")
        checkExcludedPendingResultNeverSubmitsInference();
    else if (check == "agent-loop-protected-context-recovers-delivery")
        checkProtectedCandidateRecoversPendingDelivery();
    else
    {
        std::cerr << "unknown check: " << check << '\n';
        return 2;
    }

    if (agentTestFailures != 0)
    {
        std::cout << "failures: " << agentTestFailures << '\n';
        return 1;
    }

    std::cout << "PASS\n";
    return 0;
}

}

int main(int argc, char** argv)
{
    return agentLoopChecks::main(argc, argv);
}
