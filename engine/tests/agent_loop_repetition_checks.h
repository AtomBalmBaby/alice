#ifndef ALICE_ENGINE_AGENT_LOOP_REPETITION_CHECKS_H
#define ALICE_ENGINE_AGENT_LOOP_REPETITION_CHECKS_H

// The tool repetition intervention responsibility group of native agent-loop
// checks (Mission 11 source decomposition). Declared here so the agent-loop
// test dispatcher can invoke each check by its established regression identity.

void checkToolRepetitionInterception();
void checkToolRepetitionInterleaved();
void checkRepetitionCorrectiveInstruction(bool autoContinue);
void checkReadFragmentationCorrective();

#endif // ALICE_ENGINE_AGENT_LOOP_REPETITION_CHECKS_H