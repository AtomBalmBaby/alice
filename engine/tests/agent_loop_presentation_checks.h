#ifndef ALICE_ENGINE_AGENT_LOOP_PRESENTATION_CHECKS_H
#define ALICE_ENGINE_AGENT_LOOP_PRESENTATION_CHECKS_H

// The universal result presentation responsibility group of native
// agent-loop checks (Mission 11 source decomposition). Declared here so the
// agent-loop test dispatcher can invoke each check by its established
// regression identity.

void checkUniversalResultPresentation();
void checkExternalCapabilityPresentation();

#endif // ALICE_ENGINE_AGENT_LOOP_PRESENTATION_CHECKS_H