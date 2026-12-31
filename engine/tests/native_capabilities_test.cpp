/**
 * Focused native verification for the Assignment 8 native capabilities.
 *
 * One executable, dispatched by check name so each verification area has its own CTest
 * entry and its own real exit code.
 *
 * Every check exercises the production interfaces: the universal capability contract, the
 * native file capabilities, its independent execution state machines, the registered-
 * instance processor and, for the integration check, real protocol sessions over real TCP
 * sockets on an isolated loopback port. The transport is never simulated with in-memory
 * queues.
 *
 * Deletion is exercised against real temporary files created by this test, including the
 * failure and nonexistent-file cases. Nothing outside the isolated storage root created
 * for the run is touched, and no production data, credential or conversation is involved.
 *
 * This translation unit holds only the entry point: the shared fixture harness lives in
 * native_capabilities_checks.h, and each check's implementation lives in its own
 * purpose-specific translation unit inside the nativeCapabilityChecks namespace.
 */

#include "native_capabilities_checks.h"

namespace nativeCapabilityChecks
{

void checkWriteAndRead();
void checkDeleteRealAndMissing();
void checkDeleteFailure();
void checkListAndStat();
void checkStructuredErrors();
void checkConcurrentInvocations();
void checkIndependentProgression();
void checkDeferredSettlementAndCancellation();
void checkBoundedConcurrency();
void checkRangedReadFromLargeFile();
void checkRegistrationAndDiscovery();
void checkDiagnosticVisibility();
void checkSessionIntegration();
void checkBashRun();
void checkCharacterBoundaryTruncation();
void checkSearchLiteralAndRegex();
void checkSearchRecursiveTraversalAndFiltering();
void checkSearchGitignoreAndUtf8();
void checkSearchBoundsAndContinuation();
void checkSearchCancellation();
void checkSearchProviderPresentation();
void checkSearchBinaryExclusion();
void checkSearchIgnoredBuildDirectories();
void checkSearchOversizedLine();
void checkSearchAggregateBoundAndContinuation();
void checkSearchProviderRepresentation();
void checkFileNamespaceCatalog();
void checkBashPolicyRefusals();
void checkBashNativePreferencePolicy();
void checkBashSessionPersistentState();
void checkBashSessionConcurrentIndependent();
void checkBashQueuedCommandCancel();
void checkBashSessionCloseSettlesQueued();
void checkModelCatalogPolicyGuidance();
void checkNowLiveOutputIncrements();
void checkBashSessionConcurrencyBound();
void checkSearchUniversalPresentation();
void checkReadUniversalPresentation();
void checkSearchPresentationModes();
void checkSearchCountAccounting();
void checkBashNativeSearchPreferenceRecognition();
void checkBashSessionShellDeathRecovers();

// The dispatching entry point lives inside the namespace so it reaches the check
// declarations and the shared failure counter exactly as in the single-file form.
// A thin global main forwards to it.
int mainImpl(int argc, char** argv)
{
    if (argc < 2)
    {
        std::cout << "usage: native_capabilities_test <check>\n";
        return 2;
    }

    const std::string check = argv[1];

    if (check == "native-file-write-and-read")
        checkWriteAndRead();
    else if (check == "native-file-delete-real-and-missing")
        checkDeleteRealAndMissing();
    else if (check == "native-file-delete-failure")
        checkDeleteFailure();
    else if (check == "native-file-list-and-stat")
        checkListAndStat();
    else if (check == "native-file-structured-errors")
        checkStructuredErrors();
    else if (check == "native-file-concurrent-invocations")
        checkConcurrentInvocations();
    else if (check == "native-file-independent-progression")
        checkIndependentProgression();
    else if (check == "native-file-deferred-settlement-and-cancellation")
        checkDeferredSettlementAndCancellation();
    else if (check == "native-file-bounded-concurrency")
        checkBoundedConcurrency();
    else if (check == "native-file-ranged-read-from-large-file")
        checkRangedReadFromLargeFile();
    else if (check == "native-file-registration-and-discovery")
        checkRegistrationAndDiscovery();
    else if (check == "native-file-diagnostic-visibility")
        checkDiagnosticVisibility();
    else if (check == "native-file-session-integration")
        checkSessionIntegration();
    else if (check == "native-bash-run")
        checkBashRun();
    else if (check == "native-file-character-boundary-truncation")
        checkCharacterBoundaryTruncation();
    else if (check == "native-file-search-literal-and-regex")
        checkSearchLiteralAndRegex();
    else if (check == "native-file-search-recursive-traversal-and-filtering")
        checkSearchRecursiveTraversalAndFiltering();
    else if (check == "native-file-search-gitignore-and-utf8")
        checkSearchGitignoreAndUtf8();
    else if (check == "native-file-search-result-bounds-and-continuation")
        checkSearchBoundsAndContinuation();
    else if (check == "native-file-search-cancellation")
        checkSearchCancellation();
    else if (check == "native-file-search-provider-presentation")
        checkSearchProviderPresentation();
    else if (check == "native-file-search-binary-exclusion")
        checkSearchBinaryExclusion();
    else if (check == "native-file-search-ignored-build-directories")
        checkSearchIgnoredBuildDirectories();
    else if (check == "native-file-search-oversized-line")
        checkSearchOversizedLine();
    else if (check == "native-file-search-aggregate-bound-and-continuation")
        checkSearchAggregateBoundAndContinuation();
    else if (check == "native-file-search-provider-representation")
        checkSearchProviderRepresentation();
    else if (check == "native-file-search-universal-presentation")
        checkSearchUniversalPresentation();
    else if (check == "native-file-search-presentation-modes")
        checkSearchPresentationModes();
    else if (check == "native-file-search-count-accounting")
        checkSearchCountAccounting();
    else if (check == "native-file-read-universal-presentation")
        checkReadUniversalPresentation();
    else if (check == "capability-file-namespace-catalog")
        checkFileNamespaceCatalog();
    else if (check == "bash-policy-refusals")
        checkBashPolicyRefusals();
    else if (check == "bash-native-preference-policy")
        checkBashNativePreferencePolicy();
    else if (check == "bash-session-persistent-state")
        checkBashSessionPersistentState();
    else if (check == "bash-session-concurrent-independent")
        checkBashSessionConcurrentIndependent();
    else if (check == "bash-queued-command-cancel")
        checkBashQueuedCommandCancel();
    else if (check == "bash-session-close-settles-queued")
        checkBashSessionCloseSettlesQueued();
    else if (check == "model-catalog-policy-guidance")
        checkModelCatalogPolicyGuidance();
    else if (check == "bash-now-live-output-increments")
        checkNowLiveOutputIncrements();
    else if (check == "bash-session-concurrency-bound")
        checkBashSessionConcurrencyBound();
    else if (check == "bash-session-shell-death-recovers")
        checkBashSessionShellDeathRecovers();
    else if (check == "bash-native-search-preference-recognition")
        checkBashNativeSearchPreferenceRecognition();
    else
    {
        std::cout << "unknown check: " << check << '\n';
        return 2;
    }

    if (failures > 0)
    {
        std::cout << "\nFAILED: " << failures << " assertion(s)\n";
        return 1;
    }

    std::cout << "\npassed\n";
    return 0;
}

} // namespace nativeCapabilityChecks

int main(int argc, char** argv)
{
    return nativeCapabilityChecks::mainImpl(argc, argv);
}