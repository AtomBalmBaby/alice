#ifndef ALICE_ENGINE_AGENT_LOOP_REASONING_BUDGET_CHECKS_H
#define ALICE_ENGINE_AGENT_LOOP_REASONING_BUDGET_CHECKS_H

// The session-level reasoning budget responsibility group of native
// agent-loop checks (Mission 11 source decomposition). Declared here so the
// agent-loop test dispatcher can invoke each check by its established
// regression identity.

void checkReasoningBudgetRequestParameters();
void checkReasoningBudgetOffLadderRefused();
void checkReasoningBudgetUnsupportedProvider();

#endif // ALICE_ENGINE_AGENT_LOOP_REASONING_BUDGET_CHECKS_H