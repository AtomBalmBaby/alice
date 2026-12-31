// Focused native verification for the Assignment 8 native capabilities —
// the Mission 12 native-search preference recognition check.
//
#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{
// Mission 12, Stage 4: the native-preference classifier recognizes the search
// operations the improved native capability now serves directly — ordinary
// source searching, line-numbered structural enumeration, recursive cross-file
// searching and count-only searching — and names the recommended capability
// with its equivalent arguments. Only operations with a semantically adequate
// native equivalent are redirected. Nothing is silently substituted or executed
// as a different operation, shell quoting and escaping are unchanged, no crude
// substring matching is used, and legitimate shell-only operations stay usable.
void checkBashNativeSearchPreferenceRecognition()
{
    std::cout << "bash-native-search-preference-recognition\n";

    policy::NativePreferencePolicy redirectPolicy;
    redirectPolicy.mode = policy::NativePreferenceMode::Redirect;

    // Ordinary source searching through grep.
    const policy::CommandDecision plain =
        policy::evaluateCommand("grep TODO engine/src", redirectPolicy);

    require(!plain.allowed && plain.operation == "file.search",
            "an ordinary grep search is redirected to the native capability");

    require(plain.arguments.serialize().find("\"path\":\"engine/src\"") != std::string::npos &&
            plain.arguments.serialize().find("\"pattern\":\"TODO\"") != std::string::npos,
            "the redirect names the capability's equivalent arguments");

    require(plain.arguments.serialize().find("\"presentation\":\"compact\"") != std::string::npos,
            "the equivalent arguments carry the compact presentation");

    // Line-numbered structural enumeration: the compact presentation is
    // line-numbered, so the enumeration is served.
    const policy::CommandDecision numbered =
        policy::evaluateCommand("grep -n TODO engine/src", redirectPolicy);

    require(!numbered.allowed && numbered.operation == "file.search",
            "line-numbered structural enumeration is redirected");

    // Count-only searching.
    const policy::CommandDecision counted =
        policy::evaluateCommand("grep -c TODO engine/src", redirectPolicy);

    require(!counted.allowed && counted.operation == "file.search",
            "count-only searching is redirected");

    require(counted.arguments.serialize().find("\"presentation\":\"count\"")
            != std::string::npos,
            "the count-only equivalent carries the count presentation");

    // Recursive cross-file searching.
    const policy::CommandDecision recursive =
        policy::evaluateCommand("grep -r TODO engine/src", redirectPolicy);

    require(!recursive.allowed && recursive.operation == "file.search",
            "recursive cross-file searching is redirected");

    // Regular-expression and case-sensitivity semantics.
    const policy::CommandDecision extended =
        policy::evaluateCommand("grep -E ^class engine/src", redirectPolicy);

    require(!extended.allowed && extended.operation == "file.search" &&
            extended.arguments.serialize().find("\"regex\":true") != std::string::npos,
            "an extended-regexp search is redirected with regex semantics");

    const policy::CommandDecision insensitive =
        policy::evaluateCommand("grep -i TODO engine/src", redirectPolicy);

    require(!insensitive.allowed && insensitive.operation == "file.search" &&
            insensitive.arguments.serialize().find("\"case_sensitive\":false")
            != std::string::npos,
            "a case-insensitive search is redirected with case-insensitive semantics");

    const policy::CommandDecision fixed =
        policy::evaluateCommand("grep -F 'a|b' engine/src", redirectPolicy);

    require(!fixed.allowed && fixed.operation == "file.search" &&
            fixed.arguments.serialize().find("\"regex\":true") == std::string::npos,
            "a fixed-string search is redirected as literal matching, not regex"
            " and the quoted alternation is one literal word, never a pipeline");

    // A quoted alternation is one literal word, never a pipeline.
    const policy::CommandDecision quoted =
        policy::evaluateCommand("grep \"TODO|FIXME\" engine/src", redirectPolicy);

    require(!quoted.allowed && quoted.operation == "file.search",
            "a quoted alternation is one literal pattern and is redirected, not a"
            " pipeline");

    // Shapes the native capability does not serve establish no equivalence and
    // stay usable: inversion, context flags, colour and more than one target.
    require(policy::evaluateCommand("grep -v TODO engine/src", redirectPolicy).allowed,
            "an inverted search stays usable: the native capability does not serve it");

    require(policy::evaluateCommand("grep -C2 TODO engine/src", redirectPolicy).allowed,
            "a context-flagged search stays usable: the native capability does not"
            " serve it");

    require(policy::evaluateCommand("grep TODO engine/src engine/include", redirectPolicy).allowed,
            "a multi-target search stays usable rather than being redirected");

    // A command whose text merely names a native-equivalent utility is not
    // prohibited: only the command segment's own program decides.
    require(policy::evaluateCommand("printf 'grep TODO engine/src'", redirectPolicy).allowed,
            "a command merely naming a native-equivalent utility is not prohibited");

    // A disabled native search capability is never claimed as equivalent.
    policy::NativePreferencePolicy disabledPolicy;
    disabledPolicy.mode = policy::NativePreferenceMode::Redirect;
    disabledPolicy.fileSearchEnabled = false;

    require(policy::evaluateCommand("grep -c TODO engine/src", disabledPolicy).allowed,
            "a disabled native search capability is never claimed equivalent");

    // The Off disposition admits the equivalent command with no intervention.
    policy::NativePreferencePolicy offPolicy;
    offPolicy.mode = policy::NativePreferenceMode::Off;

    require(policy::evaluateCommand("grep -c TODO engine/src", offPolicy).allowed,
            "the Off disposition admits the equivalent command with no intervention");

    // The Advisory disposition executes the command as requested and carries
    // corrective guidance naming the capability and its equivalent arguments.
    policy::NativePreferencePolicy advisoryPolicy;
    advisoryPolicy.mode = policy::NativePreferenceMode::Advisory;

    const policy::CommandDecision advised =
        policy::evaluateCommand("grep -c TODO engine/src", advisoryPolicy);

    require(advised.allowed && !advised.guidance.empty() &&
            advised.guidance.find("count") != std::string::npos,
            "the Advisory disposition carries guidance naming the count presentation"
            " and nothing is substituted");

    // The refusal is truthful: nothing was executed and the reason is stated.
    require(plain.reason.find("No command") != std::string::npos,
            "the redirect refusal states that no command was executed");
}

} // namespace nativeCapabilityChecks
