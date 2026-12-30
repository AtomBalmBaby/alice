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

#include <cstdint>
#include <string>
#include <vector>

#include "alice/engine/configuration.h"
#include "alice/engine/protocol.h"

namespace alice::engine::policy
{

// The operator-configurable native-capability preference disposition. Bash is the
// universal fallback for operations the enabled native capabilities do not
// adequately serve; it is never the default mechanism for ordinary file inspection
// and manipulation. A command is never prohibited merely because its text contains
// the name of a native-equivalent utility: only the actual command segment's own
// program establishes an equivalence.
//
//   Off       — existing command admission behaviour, no native-preference intervention.
//   Advisory  — the command executes and corrective native-capability guidance is
//               provided alongside its real output. Nothing is refused.
//   Redirect   — an unambiguous native-equivalent operation is refused before
//               execution and the appropriate enabled native capability is named.
//
// Redirect is the compiled default for clearly equivalent source-inspection
// operations.
enum class NativePreferenceMode
{
    Off,
    Advisory,
    Redirect
};

// The preference policy in effect. It states the disposition and which native
// operations are actually enabled, so an unavailable or disabled capability is
// never offered as the recommended mechanism.
struct NativePreferencePolicy
{
    NativePreferenceMode mode = NativePreferenceMode::Redirect;

    // Whether the registered native file-reading and file-searching operations are
    // enabled as the preferred mechanism. An operation that is not enabled is never
    // claimed as a native equivalent, and the command stays usable.
    bool fileReadEnabled = true;
    bool fileSearchEnabled = true;

    // The disposition's configured name: "off", "advisory" or "redirect".
    std::string modeName() const;

    // Retrieve this policy from a loaded engine-wide configuration, applying the
    // compiled defaults when the paths are absent and preserving an existing
    // operator configuration. A present value of the wrong kind, or a disposition
    // outside the documented set, is reported and fails: it is never silently
    // defaulted over.
    bool loadFromConfiguration(const configuration::Configuration& configuration,
                               NativePreferencePolicy& output, std::string& message);
};

// The single-source acquisition one command establishes when the command is an
// unambiguous read of one file's line range. This is recognition, not policy: the
// same recognition serves the native-preference disposition and the
// fragmented-source-read detection, whichever tool performed the acquisition. An
// acquisition whose absolute range cannot be established reliably reports an
// unbounded range, so absence is never invented.
struct SourceAcquisition
{
    // True when the command establishes one unambiguous source read.
    bool established = false;

    // The canonical path and its actually requested inclusive line range. A range
    // bound of zero is unbounded and was never established.
    std::string path;
    std::int64_t startLine = 0;
    std::int64_t endLine = 0;
};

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

    // The corrective native-capability guidance for the Advisory disposition: the
    // command was executed as requested and this guidance accompanies its real
    // output through the model-facing presentation. Empty in every other
    // disposition, and empty whenever no equivalence was established.
    std::string guidance;
};

// The one authoritative decision for one managed command, applied under one
// preference policy. Applied before any process launch and before any execution
// outcome is persisted. The default is the compiled default policy: Redirect.
CommandDecision evaluateCommand(const std::string& command,
                                const NativePreferencePolicy& policy = NativePreferencePolicy());

// The single-source acquisition one command establishes, recognized identically for
// every configured disposition and for every target filename. Absence stays
// absence: a command that establishes no unambiguous source read reports none.
SourceAcquisition recognizeSourceAcquisition(const std::string& command);

}

#endif // ALICE_ENGINE_COMMAND_POLICY_H