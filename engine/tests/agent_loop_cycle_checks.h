#ifndef ALICE_ENGINE_AGENT_LOOP_CYCLE_CHECKS_H
#define ALICE_ENGINE_AGENT_LOOP_CYCLE_CHECKS_H

// The cycle and lifecycle responsibility group of native agent-loop checks
// (Mission 11 source decomposition). Declared here so the agent-loop test
// dispatcher can invoke each check by its established regression identity.

void checkEndToEnd();
void checkMultipleCycles();
void checkFailedTool();
void checkPauseResume();
void checkPendingDispositions();
void checkCancellation();
void checkGracefulShutdown();
void checkMultipleSessions();
void checkRestartRecovery();
void checkSettledResultsAreHistory();
void checkIncompleteToolCall();
void checkFailedRequest();
void checkSlowProviderSingleRequestGate();
void checkMultipleInvocationsSettleBeforeNextRequest();
void checkPausePreservesOutstandingInformation();
void checkFailedRequestPreservesOutstandingInformation();
void checkSupervisoryInstructionReachesNextRequest();
void checkIndependentSessionsConcurrentProgress();
void checkRequestIdentityUniqueness();
void checkExistingSessionInstruction();
void checkRecoveryCycle();
void checkContextAuthority();
void checkCapacityCommunication();
void checkInstructionCommitOnceAcrossRecreation();

#endif // ALICE_ENGINE_AGENT_LOOP_CYCLE_CHECKS_H