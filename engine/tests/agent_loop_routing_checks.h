#ifndef ALICE_ENGINE_AGENT_LOOP_ROUTING_CHECKS_H
#define ALICE_ENGINE_AGENT_LOOP_ROUTING_CHECKS_H

// The project capability routing responsibility group of native agent-loop
// checks (Mission 11 source decomposition). Declared here so the agent-loop
// test dispatcher can invoke each check by its established regression identity.

void checkProjectCapabilityRouting();
void checkLegacySessionRouting();

#endif // ALICE_ENGINE_AGENT_LOOP_ROUTING_CHECKS_H