#ifndef ALICE_ENGINE_COMMAND_POLICY_H
#define ALICE_ENGINE_COMMAND_POLICY_H

//
// command_policy.h — the one authoritative structural command classifier
// (Mission 7, Stage 3).
//
// One classifier evaluates a managed Bash command before any execution is
// admitted. It is a refusal classification, not an approval gate: nothing here
// asks an operator to approve anything, and no execution depends on approval.
//
// Classification is structural, over real shell-syntax tokenization: quotes,
// escapes and command substitutions are read as shell syntax, so a quoted
// literal character is never mistaken for a shell operator. A naive substring
// or raw-text regex gate is deliberately absent — it would refuse `echo "a && b"`
// and `printf '%s' '>'`, which are single commands with literal text.
//
// Refused structures (the established operator restrictions, mandatory):
//
//   - command chaining within one managed invocation (`a && b`, `a; b`, `a || b`)
//   - pipelines (`a | b`)
//   - shell redirection (`>`, `>>`, `<`, `2>&1`, and any fd redirection)
//   - `sleep`-based artificial waiting
//   - unmanaged background execution (trailing `&`, `nohup`, `disown`)
//   - circumvention through shell wrappers (`sh -c`, `bash -c`, `eval`, …)
//
// High-confidence native file reading and searching equivalents are refused
// with an actionable report naming the actual registered capability and its
// usable arguments. The classifier never rewrites the command and never
// substitutes an operation: the refusal states what did not run.
//
// A command whose syntax cannot be classified is refused conservatively rather
// than accommodated on a guess.
//

#include <string>
#include <vector>

#include "alice/engine/protocol.h"

namespace alice::engine::policy
{

// One token read from the command's shell syntax.
struct ShellToken
{
    enum class Kind
    {
        // A literal word: program or argument text. Quoted words carry their
        // literal text exactly.
        Word,

        // A shell operator: ; && || | |& & > >> < << &> and fd redirections.
        Operator,

        // A command or brace substitution ($(...), ${...}). Read as shell
        // syntax; never an operator.
        Substitution
    };

    Kind kind = Kind::Word;
    std::string text;

    // True when the word's text came through quotes or escapes. Its text is
    // the literal value; quoting never changes what the word is.
    bool quoted = false;
};

// The structural reading of one command.
struct CommandAnalysis
{
    // Whether the tokenizer classified the command's structure confidently.
    // False when the syntax could not be read (an unterminated quote, an
    // unclosed substitution): the command is then refused conservatively.
    bool classified = true;

    // The reason classification failed, when it did.
    std::string unparseable;

    std::vector<ShellToken> tokens;

    bool chained = false;
    bool pipelined = false;
    bool redirected = false;
    bool backgrounded = false;

    // True when any command segment's program is `sleep`.
    bool sleepCommand = false;

    // True when any command segment's program is a shell wrapper or `eval`.
    bool shellWrapper = false;

    // The program word of each command segment, in order. A segment with no
    // program word is itself a classification failure.
    std::vector<std::string> segmentPrograms;
};

// The structural reading of one command. Defined once here; consumed at the
// single admission stage preceding any bash execution.
CommandAnalysis analyzeCommand(const std::string& command);

// The decision of one managed command, before execution.
struct CommandDecision
{
    // True when the command may be admitted for execution.
    bool allowed = true;

    // The actionable refusal reason when the command is refused. It names the
    // restriction and, for a native equivalent, the registered capability and
    // its usable arguments. It never describes an operation that was rewritten
    // or substituted: the command was not run.
    std::string reason;

    // The registered native operation address when a high-confidence
    // equivalent exists (file.read, file.search). Empty otherwise.
    std::string operation;

    // The usable arguments of that native operation, exactly as the registered
    // capability declares them. Empty otherwise.
    protocol::Value arguments;
};

// The one authoritative decision for one managed command. Applied before any
// process launch and before any execution outcome is persisted.
CommandDecision evaluateCommand(const std::string& command);

}

#endif // ALICE_ENGINE_COMMAND_POLICY_H