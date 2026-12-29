#ifndef ALICE_ENGINE_AGENT_LOOP_BASH_CHECKS_H
#define ALICE_ENGINE_AGENT_LOOP_BASH_CHECKS_H

// The managed bash responsibility group of native agent-loop checks
// (Mission 11 source decomposition). Declared here so the agent-loop test
// dispatcher can invoke each check by its established regression identity.

void checkBashRunEndToEnd();
void checkBashProjectWorkspace();
void checkBashOutputRetrieval();

#endif // ALICE_ENGINE_AGENT_LOOP_BASH_CHECKS_H