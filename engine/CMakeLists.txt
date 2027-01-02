# Alice native engine — independently buildable C++ subproject.
#
# This build never requires the TypeScript extension build or VS Code. Native
# build artifacts stay inside this subproject's own build tree, disjoint from
# the extension's out/, .test-build/, alice/ and any VSIX path.
#
# Assignment 1 established the build foundation. Assignment 2 added the common
# state machine infrastructure and the registered-instance list processor, plus
# focused native verification. Assignment 2.1 corrected foundation concurrency
# Assignment 3 added the native diagnostic subsystem, the interim stdout
# diagnostic transport and the sustained diagnostics demonstration mode.
# Assignment 3.1 added the JSON processing boundary over the vendored simpleson
# parser, native configuration loading, existing provider configuration
# interpretation and the configuration state machine, plus their focused
# verification and the configuration demonstration mode.
# Assignment 4 added the native SQLite infrastructure over the system SQLite
# C library, named database scopes, the per-scope database execution boundary,
# transactional schema initialization and versioning, the database subsystem
# state machine and the database demonstration mode, plus their focused
# verification.
#
# Assignment 5 added the database change notification contract, SQLite change and
# transaction hook integration, the bounded notification dispatcher, the
# notification state machine, the notification demonstration mode and their
# focused verification.
#
# Assignment 6 added the native TCP transport: the socket RAII boundary,
        # configuration-driven transport settings, bidirectional byte transport with
        # bounded buffering and backpressure, stable connection identity and
        # listener readiness, and the listening, accepted-connection and
        # outbound-connection state machines, plus the transport demonstration mode.
        #
        # There is deliberately still no application message framing, protocol codec,
        # bridge, inference or reranker code here; those belong to later assignments.

cmake_minimum_required(VERSION 3.16)

project(alice_engine
        LANGUAGES CXX
        VERSION 0.2.0)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Out-of-source configuration is required so generated artifacts cannot land in
# the repository source tree.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR
        "The native engine must be configured out of source. "
        "Use: cmake -S engine -B engine/build")
endif()

if(MSVC)
    add_compile_options(/W4 /WX)
else()
    add_compile_options(-Wall -Wextra -Wpedantic -Werror)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        add_compile_options(-Wimplicit-fallthrough=3)
    endif()
endif()

# Optional sanitizer verification for the concurrency-sensitive checks. This is
# a build configuration choice only; it adds no dependency and does not change
# the default build. Accepted values: thread, address, undefined, or empty.
set(ALICE_ENGINE_SANITIZER "" CACHE STRING
    "Optional native sanitizer: thread, address, undefined or empty.")

if(NOT ALICE_ENGINE_SANITIZER STREQUAL "" AND NOT MSVC)
    if(ALICE_ENGINE_SANITIZER STREQUAL "thread")
        add_compile_options(-fsanitize=thread -g)
        add_link_options(-fsanitize=thread)
    elseif(ALICE_ENGINE_SANITIZER STREQUAL "address")
        add_compile_options(-fsanitize=address,undefined -g)
        add_link_options(-fsanitize=address,undefined)
    elseif(ALICE_ENGINE_SANITIZER STREQUAL "undefined")
        add_compile_options(-fsanitize=undefined -g)
        add_link_options(-fsanitize=undefined)
    else()
        message(FATAL_ERROR
            "ALICE_ENGINE_SANITIZER must be thread, address, undefined or empty.")
    endif()
endif()

enable_testing()

# The system SQLite C library. Found through pkg-config; the engine links the
# system library rather than vendoring an amalgamation or a second embedded
# database implementation.
find_package(PkgConfig REQUIRED)
pkg_check_modules(ALICE_SQLITE3 REQUIRED sqlite3)

# The system libcurl library: the mature, lightweight HTTP client for inference
# provider communication. HTTP and TLS are not implemented in the engine; the
# system library provides them, found through pkg-config like the SQLite library.
pkg_check_modules(ALICE_LIBCURL REQUIRED libcurl)

# The system OpenSSL libcrypto library: the established SHA-1 digest and base64
# encoding used by the browser interface's WebSocket handshake. No cryptographic
# primitive is reimplemented in the engine; it is found through pkg-config like
# the SQLite and libcurl libraries.
pkg_check_modules(ALICE_LIBCRYPTO REQUIRED libcrypto)

# Common infrastructure, shared by the development executable and the tests so
# verification exercises the production interfaces rather than a copy.
#
# The vendored JSON parser is compiled into the core library here. Its own types
# are used only inside engine/src/json.cpp, so no parser type crosses the JSON
# processing boundary. See engine/third_party/simpleson/PROVENANCE.md.
add_library(alice_engine_core
    src/state_machine.cpp
    src/state_machine_list.cpp
    src/diagnostic.cpp
    src/json.cpp
    src/text_sanitize.cpp
    src/configuration.cpp
    src/provider_configuration.cpp
    third_party/simpleson/json.cpp
    src/configuration_loader.cpp
    src/sqlite.cpp
    src/database.cpp
    src/change_notification.cpp
    src/session_commit_notifier.cpp
    src/activity_notifier.cpp
    src/transport.cpp
    src/tcp_transport.cpp
    src/protocol.cpp
    src/protocol_capabilities.cpp
    src/protocol_session.cpp
    src/web_socket.cpp
    src/web_session.cpp
    src/process_execution.cpp
    src/command_policy.cpp
    src/persistent_shell.cpp
    src/execution_deadlines.cpp
    src/execution_monitor.cpp
    src/native_capability_support.cpp
    src/native_bash_capability.cpp
    src/native_capabilities.cpp
    src/git_status_capability.cpp
    src/capability_composition.cpp
    src/native_file_manipulation_capability.cpp
    src/engine_settings.cpp
    src/native_file_read_capability.cpp
    src/project_registry.cpp
    src/native_file_search_capability.cpp
    src/sse_parser.cpp
    src/http_stream.cpp
    src/openai_compatible_provider.cpp
    src/model_tool_adapter.cpp
    src/inference_capabilities.cpp
    src/session.cpp
    src/session_context.cpp
    src/context_fresh_sources.cpp
    src/session_capabilities.cpp
    src/agent_loop.cpp
    src/agent_restoration.cpp
    src/prefix_continuity.cpp
    src/mission_commander.cpp
    src/threaded_registry.cpp
    src/tool_workers.cpp
    src/tool_repetition.cpp
    src/outgoing_inference.cpp
    src/provider_connection.cpp
    src/capability_demo.cpp
    src/production_startup.cpp
    src/protocol_demo.cpp
)
target_include_directories(alice_engine_core PUBLIC include)
target_include_directories(alice_engine_core SYSTEM PUBLIC ${ALICE_SQLITE3_INCLUDE_DIRS})
target_include_directories(alice_engine_core SYSTEM PUBLIC ${ALICE_LIBCURL_INCLUDE_DIRS})
target_link_libraries(alice_engine_core PUBLIC ${ALICE_SQLITE3_LIBRARIES})
target_link_libraries(alice_engine_core PUBLIC ${ALICE_LIBCURL_LIBRARIES})
target_include_directories(alice_engine_core SYSTEM PUBLIC ${ALICE_LIBCRYPTO_INCLUDE_DIRS})
target_link_libraries(alice_engine_core PUBLIC ${ALICE_LIBCRYPTO_LIBRARIES})

add_executable(alice-engine
    src/main.cpp
    src/demo_state_machines.cpp
    src/configuration_demo.cpp
    src/database_demo.cpp
    src/notification_demo.cpp
    src/tcp_demo.cpp)
target_link_libraries(alice-engine PRIVATE alice_engine_core)
target_compile_definitions(alice-engine PRIVATE
    ALICE_ENGINE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")

# Minimal executable smoke test: runs the built engine and requires a
# successful exit code. The engine path is supplied as a compile definition so
# the test exercises the actual artifact rather than a copy.
add_executable(engine_smoke_test tests/smoke_test.cpp)
target_compile_definitions(engine_smoke_test PRIVATE
    ALICE_ENGINE_PATH="$<TARGET_FILE:alice-engine>")
add_test(NAME engine_smoke COMMAND engine_smoke_test)

# Focused state machine verification. One executable, one named CTest per
# verification area, so each area has its own real exit code. The first eleven
# checks are the Assignment 2 behavioural coverage; the remaining nine are the
# Assignment 2.1 regression coverage.
add_executable(state_machine_test tests/state_machine_test.cpp)
target_link_libraries(state_machine_test PRIVATE alice_engine_core)

set(STATE_MACHINE_CHECKS
    ordered-progression
    instance-independence
    waiting
    state-owned-transitions
    timing
    external-state-access
    concurrent-interaction
    dynamic-registration
    garbage-collection
    shutdown
    diagnostic-independence
    coherent-snapshot
    request-last-wins
    request-after-consumption
    request-concurrency
    destruction-outside-mutex
    accounting-concurrency
    duplicate-registration
    processor-ownership
    external-finished-handling)

foreach(check IN LISTS STATE_MACHINE_CHECKS)
    add_test(NAME state_machine_${check}
             COMMAND state_machine_test ${check})
endforeach()

# Focused diagnostic verification. One executable, one named CTest per area,
# so each area has its own real exit code.
add_executable(engine_diagnostics_test tests/diagnostics_test.cpp)
target_link_libraries(engine_diagnostics_test PRIVATE alice_engine_core)

set(DIAGNOSTIC_CHECKS
    diagnostic-instance-identity
    implementation-state-naming
    coherent-state-timing
    registration-retirement-visibility
    diagnostics-without-consumer
    slow-consumer-isolation
    bounded-diagnostic-buffering
    diagnostic-record-serialization
    foundation-perfect-forwarding
    foundation-claim-restriction
    finished-versus-graceful-shutdown
    diagnostic-machine-lifecycle)

foreach(check IN LISTS DIAGNOSTIC_CHECKS)
    add_test(NAME diagnostics_${check}
             COMMAND engine_diagnostics_test ${check})
endforeach()

# Focused JSON boundary verification.
add_executable(engine_json_test tests/json_test.cpp)
target_link_libraries(engine_json_test PRIVATE alice_engine_core)

set(JSON_CHECKS
    json-valid-parse
    json-serialize-round-trip
    json-unicode-and-surrogate-pairs
    json-escaped-strings
    json-nested-structures
    json-malformed-input-rejection
    json-control-character-escaping
    json-nesting-depth-bound)

foreach(check IN LISTS JSON_CHECKS)
    add_test(NAME ${check} COMMAND engine_json_test ${check})
endforeach()

# Focused configuration loading verification. The fixtures are sanitized and
# live in the source tree, so their location is supplied as a compile definition.
add_executable(engine_configuration_test tests/configuration_test.cpp)
target_link_libraries(engine_configuration_test PRIVATE alice_engine_core)
target_compile_definitions(engine_configuration_test PRIVATE
    ALICE_ENGINE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")

set(CONFIGURATION_CHECKS
    configuration-file-access-failure
    configuration-parse-failure
    configuration-root-not-object
    configuration-required-values
    configuration-optional-values-and-defaults
    configuration-invalid-value-types
    configuration-nested-and-array-access)

foreach(check IN LISTS CONFIGURATION_CHECKS)
    add_test(NAME ${check} COMMAND engine_configuration_test ${check})
endforeach()

# Focused provider configuration compatibility verification.
add_executable(engine_provider_configuration_test tests/provider_configuration_test.cpp)
target_link_libraries(engine_provider_configuration_test PRIVATE alice_engine_core)
target_compile_definitions(engine_provider_configuration_test PRIVATE
    ALICE_ENGINE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")

set(PROVIDER_CONFIGURATION_CHECKS
    provider-object-keyed-format
    provider-array-format
    provider-role-resolution
    provider-multiple-providers-and-roles
    provider-settings-retrieval
    provider-specific-option-preservation
    provider-credential-reference-without-disclosure
    provider-invalid-entry-reporting
    provider-communication-distinction)

foreach(check IN LISTS PROVIDER_CONFIGURATION_CHECKS)
    add_test(NAME ${check} COMMAND engine_provider_configuration_test ${check})
endforeach()

# Focused configuration lifecycle verification.
add_executable(engine_configuration_loader_test tests/configuration_loader_test.cpp)
target_link_libraries(engine_configuration_loader_test PRIVATE alice_engine_core)
target_compile_definitions(engine_configuration_loader_test PRIVATE
    ALICE_ENGINE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")

set(CONFIGURATION_LOADER_CHECKS
    loader-readiness-after-successful-load
    loader-failure-reporting
    loader-independent-progression
    loader-without-diagnostic-consumer
    loader-shutdown-settling)

foreach(check IN LISTS CONFIGURATION_LOADER_CHECKS)
    add_test(NAME ${check} COMMAND engine_configuration_loader_test ${check})
endforeach()

# Focused database infrastructure verification. Each check gets its own real
# exit code. Database fixtures live in isolated scratch directories created by
# the test itself; no production database is touched.
add_executable(engine_database_test tests/database_test.cpp)
target_link_libraries(engine_database_test PRIVATE alice_engine_core)
target_compile_definitions(engine_database_test PRIVATE
    ALICE_ENGINE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")

set(DATABASE_CHECKS
    database-create-and-reopen
    database-statement-lifecycle
    database-parameter-binding-and-results
    database-transaction-commit-and-rollback
    database-error-propagation
    database-schema-initialization
    database-schema-version-recognition
    database-settings-from-configuration
    database-scope-resolution-isolation
    database-configuration-readiness-gating
    database-subsystem-lifecycle
    database-concurrent-submission
    database-write-contention
    database-independent-progress
    database-bounded-submission
    database-shutdown-with-outstanding-work
    database-durable-recovery
    database-resource-cleanup
    database-diagnostic-visibility
    database-submission-rejection-accounting
    database-chronology-index-and-window-integrity)

foreach(check IN LISTS DATABASE_CHECKS)
    add_test(NAME ${check} COMMAND engine_database_test ${check})
endforeach()

# Focused database change notification verification. Each check gets its own real
# exit code. Every database lives in an isolated scratch directory created by the
# test itself; no production database is touched.
add_executable(engine_change_notification_test tests/change_notification_test.cpp)
target_link_libraries(engine_change_notification_test PRIVATE alice_engine_core)

set(CHANGE_NOTIFICATION_CHECKS
    notification-commit-publishes
    notification-rollback-suppression
    notification-failed-commit-suppression
    notification-multiple-changes-one-transaction
    notification-scope-isolation
    notification-relevance-filtering
    notification-multiple-subscribers
    notification-subscription-registration-retirement
    notification-consolidation
    notification-bounded-buffering-overflow
    notification-slow-consumer-isolation
    notification-independent-progression
    notification-duplicate-indications
    notification-outstanding-work-revalidation
    notification-initialization-with-committed-information
    notification-recovery-after-process-restart
    notification-graceful-shutdown-cleanup
    notification-diagnostic-visibility
    notification-publication-after-transaction-completion
    notification-publication-after-autocommit-completion
    notification-not-visible-before-committed-information
    notification-commit-bridge
    activity-notification-bridge
    notification-savepoint-rollback-semantics)

foreach(check IN LISTS CHANGE_NOTIFICATION_CHECKS)
    add_test(NAME ${check} COMMAND engine_change_notification_test ${check})
endforeach()

# Focused TCP transport verification. Each check gets its own real exit code.
# Every connection uses loopback networking on isolated operating-system-assigned
# ports. No production network service, firewall or configuration is touched, and
# the transport is exercised through real sockets rather than simulated queues.
add_executable(engine_transport_test tests/transport_test.cpp)
target_link_libraries(engine_transport_test PRIVATE alice_engine_core)

set(TRANSPORT_CHECKS
    transport-socket-resource-lifecycle
    transport-listener-initialization
    transport-bind-failure-and-error-propagation
    transport-outbound-connection-success
    transport-outbound-connection-failure
    transport-multiple-independent-connections
    transport-bidirectional-data-transfer
    transport-binary-payload-preservation
    transport-partial-reads-and-writes
    transport-temporary-unavailability
    transport-establishment-timeout
    transport-bounded-send-buffering
    transport-bounded-receive-buffering
    transport-slow-peer-isolation
    transport-backpressure
    transport-orderly-peer-closure
    transport-unexpected-peer-closure
    transport-connection-identity-and-stale-reference
    transport-retired-identity-bookkeeping-released
    transport-resolution-abandonment-does-not-block
    transport-dynamic-admission-and-retirement
    transport-independent-state-machine-progression
    transport-graceful-shutdown-with-pending-activity
    transport-separate-process-communication
    transport-operation-without-clients
    transport-settings-from-configuration
    transport-diagnostics-visibility)

foreach(check IN LISTS TRANSPORT_CHECKS)
    add_test(NAME ${check} COMMAND engine_transport_test ${check})
endforeach()

# Focused universal communication protocol verification. Each check gets its own real
# exit code. Real TCP sockets over loopback on isolated operating-system-assigned ports
# are used throughout; the protocol is never simulated with in-memory queues. The shared
# golden vectors under engine/protocol/fixtures are the authority for frame bytes, so
# neither implementation defines the layout by asserting its own output.
add_executable(engine_protocol_test tests/protocol_test.cpp)
target_link_libraries(engine_protocol_test PRIVATE alice_engine_core)
target_include_directories(engine_protocol_test PRIVATE src)
target_link_libraries(engine_protocol_test PRIVATE alice_engine_core)
target_compile_definitions(engine_protocol_test PRIVATE
    ALICE_PROTOCOL_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/protocol/fixtures")

set(PROTOCOL_CHECKS
    protocol-golden-frame-encoding
    protocol-incremental-framing
    protocol-invalid-and-oversized-frames
    protocol-identifier-precision-and-unicode
    protocol-message-validation
    protocol-capability-registration-and-discovery
    protocol-local-invocation
    protocol-session-interoperability
    protocol-correlation-handling
    protocol-connection-loss-with-outstanding-requests
    protocol-bounded-storage-and-backpressure
    protocol-independent-progression-and-no-clients
    protocol-diagnostics-visibility)

foreach(check IN LISTS PROTOCOL_CHECKS)
    add_test(NAME ${check} COMMAND engine_protocol_test ${check})
endforeach()

# Focused UTF-8 validation, repair and character-boundary verification
# (Mission 21). The observed failure was a provider rejecting a request with an
# invalid UTF-8 decoding error, and the first repair attempt corrupted outgoing
# requests by refusing valid ASCII. Each check gets its own real exit code; no
# database, provider configuration, credential or production file is involved.
add_executable(engine_text_sanitize_test tests/text_sanitize_test.cpp)
target_link_libraries(engine_text_sanitize_test PRIVATE alice_engine_core)

set(TEXT_SANITIZE_CHECKS
    text-sanitize-valid-utf8-accepted
    text-sanitize-invalid-sequences-repaired
    text-truncate-character-boundary
    text-sanitize-large-body-linearity
)

foreach(check IN LISTS TEXT_SANITIZE_CHECKS)
    add_test(NAME ${check} COMMAND engine_text_sanitize_test ${check})
endforeach()

# Focused native capability verification. Each check gets its own real exit code. Filesystem
# operations run against real temporary files created inside an isolated storage root by the
# test itself; nothing outside it is touched and no production data is involved. The session
# integration check uses real TCP sockets on an isolated operating-system-assigned port.
add_executable(engine_native_capabilities_test
    tests/native_capabilities_test.cpp
    tests/native_file_checks.cpp
    tests/native_file_search_checks.cpp
    tests/native_bash_policy_checks.cpp
    tests/native_namespace_catalog_check.cpp
    tests/native_presentation_checks.cpp
    tests/native_bash_run_check.cpp
    tests/native_character_boundary_check.cpp
    tests/native_session_integration_check.cpp
    tests/native_search_presentation_modes_check.cpp
    tests/native_search_count_accounting_check.cpp
    tests/native_bash_search_preference_check.cpp
    tests/native_bash_session_shell_death_check.cpp
)
target_link_libraries(engine_native_capabilities_test PRIVATE alice_engine_core)
target_include_directories(engine_native_capabilities_test PRIVATE src tests)

set(NATIVE_CAPABILITY_CHECKS
    native-file-write-and-read
    native-file-delete-real-and-missing
    native-file-delete-failure
    native-file-list-and-stat
    native-file-structured-errors
    native-file-concurrent-invocations
    native-file-independent-progression
    native-file-deferred-settlement-and-cancellation
    native-file-bounded-concurrency
    native-file-ranged-read-from-large-file
    native-file-registration-and-discovery
    native-file-diagnostic-visibility
    native-file-session-integration
    native-bash-run
    native-file-character-boundary-truncation
    native-file-search-literal-and-regex
    native-file-search-recursive-traversal-and-filtering
    native-file-search-gitignore-and-utf8
    native-file-search-result-bounds-and-continuation
    native-file-search-cancellation
    native-file-search-provider-presentation
    native-file-search-binary-exclusion
    native-file-search-ignored-build-directories
    native-file-search-oversized-line
    native-file-search-aggregate-bound-and-continuation
    native-file-search-provider-representation
    native-file-search-universal-presentation
    native-file-search-presentation-modes
    native-file-search-count-accounting
    native-file-read-universal-presentation
    capability-file-namespace-catalog
    bash-policy-refusals
    bash-native-preference-policy
    bash-session-persistent-state
    bash-session-concurrent-independent
    bash-queued-command-cancel
    bash-session-close-settles-queued
    model-catalog-policy-guidance
    bash-now-live-output-increments
    bash-session-concurrency-bound
    bash-session-shell-death-recovers
    bash-native-search-preference-recognition)

foreach(check IN LISTS NATIVE_CAPABILITY_CHECKS)
    add_test(NAME ${check} COMMAND engine_native_capabilities_test ${check})
endforeach()

# Focused verification of the one bounded, cancellable child process execution.
# Each check gets its own real exit code; no production data is involved.
add_executable(engine_execution_process_test tests/execution_process_test.cpp)
target_link_libraries(engine_execution_process_test PRIVATE alice_engine_core)

set(EXECUTION_PROCESS_CHECKS
    execution-stdin-blocking-removed
    execution-normal
    execution-deadline
    execution-cancellation
    execution-descendant-grace
    execution-empty-command
    execution-reuse-consecutive
    execution-independent-concurrent
    execution-listening-socket-not-inherited
    execution-shutdown-reaps-outstanding-child)

foreach(check IN LISTS EXECUTION_PROCESS_CHECKS)
    add_test(NAME ${check} COMMAND engine_execution_process_test ${check})
endforeach()

# Focused verification of the independent execution deadline monitor and the
# terminal settlement of an unrecoverable invocation, over the real SessionStore
# and database harness in an isolated scratch root.
add_executable(engine_execution_monitor_test tests/execution_monitor_test.cpp)
target_link_libraries(engine_execution_monitor_test PRIVATE alice_engine_core)

set(EXECUTION_MONITOR_CHECKS
    monitor-expiry-cancel-unknown
    monitor-cancel-unsettled
    monitor-restart-recovery
    monitor-uncaptured-origin)

foreach(check IN LISTS EXECUTION_MONITOR_CHECKS)
    add_test(NAME ${check} COMMAND engine_execution_monitor_test ${check})
endforeach()

# Focused native file-capability verification (Mission 8 consolidation). Each
# check gets its own real exit code. Every file lives in an isolated temporary
# directory created by the test itself; the operator's real workspaces, projects
# and databases are never opened, modified or assumed. Project isolation runs
# against two distinct worktree directories inside the isolated root, and no VS
# Code instance is connected or required.
add_executable(engine_source_edit_test tests/source_edit_test.cpp)
target_link_libraries(engine_source_edit_test PRIVATE alice_engine_core)

set(SOURCE_EDIT_CHECKS
    file-edit-write-and-replace
    file-edit-read-lines-and-fingerprint
    file-edit-bounded-range
    file-edit-line-operations
    file-edit-replace-text
    file-edit-multiple-edits-one-snapshot
    file-edit-stale-fingerprint
    file-edit-ambiguous-and-overlapping-edits
    file-edit-unicode-whitespace-line-endings
    file-edit-project-isolation
    file-edit-authorization-boundaries
    file-edit-registration-and-catalog
    file-edit-multiline-content
    file-edit-append
    file-edit-stale-fingerprint-recovery
    file-edit-stale-recovery-policy
    file-edit-invalid-edit-requests
    file-edit-move-and-copy
    file-edit-delete-list-and-stat
)

foreach(check IN LISTS SOURCE_EDIT_CHECKS)
    add_test(NAME ${check} COMMAND engine_source_edit_test ${check})
endforeach()

# Focused verification of universal capability composition (Mission 9). Each check
# gets its own real exit code. The real composition capability, the real tool worker,
# the real native file and bash capabilities and the real SessionStore run over
# isolated scratch roots; no production database, workspace or credential is touched.
add_executable(engine_composition_test tests/composition_test.cpp)
target_link_libraries(engine_composition_test PRIVATE alice_engine_core)

set(COMPOSITION_CHECKS
    compose-copy-range-to-new-file
    compose-insert-range-into-existing-file
    compose-bash-stdout-to-file
    compose-unrelated-capabilities
    compose-reject-invalid-range-type-reference
    compose-upstream-failure-blocks-downstream
    compose-cancellation-partial-execution
    compose-concurrent-sessions
    compose-intermediate-payloads-not-model-facing
    compose-exact-content-preservation
    compose-ordinary-invocations-unchanged
    compose-restart-reconciliation
    compose-registration-and-catalog
    compose-rejects-incomplete-source-content
)

foreach(check IN LISTS COMPOSITION_CHECKS)
    add_test(NAME ${check} COMMAND engine_composition_test ${check})
endforeach()

# Focused inference provider verification. Each check gets its own real exit code.
# An isolated local HTTP test server on an operating-system-assigned loopback port
# serves scripted SSE responses; no production network service, provider
# configuration or credential is touched, and no live inference is involved.
add_executable(engine_inference_test tests/inference_test.cpp)
target_link_libraries(engine_inference_test PRIVATE alice_engine_core)

set(INFERENCE_CHECKS
    inference-sse-fragmented-delivery
    inference-thinking-and-content
    inference-multiple-tool-calls
    inference-malformed-tool-call
    inference-provider-error
    inference-connection-loss
    inference-timeout
    inference-cancellation
    inference-concurrent-requests
    inference-independent-progression
    inference-clean-shutdown
    inference-model-discovery
    inference-tool-adapter-translation
    inference-provider-absence
    inference-no-global-state
    inference-frame-reader-retention
    inference-final-sse-record-and-drainage
    inference-session-integration
    inference-common-tool-parameters
    inference-purpose-metadata
    inference-invocation-purpose-setting
    inference-rejected-tool-calls-interpretation
    inference-invalid-utf8-request-repaired
    inference-valid-utf8-request-preserved)

foreach(check IN LISTS INFERENCE_CHECKS)
    add_test(NAME ${check} COMMAND engine_inference_test ${check})
endforeach()

# Focused session persistence and context management verification. Each check gets its
# own real exit code. Every database lives in an isolated scratch directory created by
# the test itself; no production database is touched and no live inference is involved.
add_executable(engine_session_test tests/session_test.cpp)
target_link_libraries(engine_session_test PRIVATE alice_engine_core)

set(SESSION_CHECKS
    session-create-and-list
    session-record-commit-once
    session-inference-commit-once
    session-rejected-tool-call-evidence
    session-truthful-outcomes
    session-unresolved-tool-relationships
    session-history-after-filtering
    session-large-history-shrinkage
    session-history-window-delivery
    session-history-window-chronology
    session-budget-and-headroom
    session-internal-records-excluded-from-context-accounting
    session-essential-fit-failure
    session-active-candidate-coexistence
    session-candidate-reconciliation-before-promotion
    session-promotion-safe-boundary
    session-promotion-changes-projection-without-changing-was
    session-compaction-economics
    session-handoff-preserves-session
    session-handoff-pending-execution-identities
    session-repetition-detection
    session-todos
    session-now-observability
    session-now-origin-timestamps
    session-restart-recovery
    session-independent-progression
    session-graceful-shutdown
    session-capability-invoke
    session-historical-chronology
    session-purpose-persistence
    session-reasoning-budget-persistence
    session-origin-defaulting)

foreach(check IN LISTS SESSION_CHECKS)
    add_test(NAME ${check} COMMAND engine_session_test ${check})
endforeach()

# Focused native agentic loop verification (Mission 11.1). Each check gets its own
# real exit code. The actual production AgentLoop state machine runs in its own
# independently executing thread through the threaded registry, its provider
# connection consumes the outgoing inference queue through the production
# provider interface over an isolated scripted fixture server, and tool workers
# execute through the real native filesystem capability against real temporary
# files inside an isolated storage root. No substitute agentic loop, no directly
# invoked tools standing in for model-generated invocations, and no manual forcing
# of subsequent inference states.
add_executable(engine_agent_loop_test
    tests/agent_loop_test.cpp
    tests/agent_loop_core_test.cpp
    tests/agent_loop_recovery_test.cpp
    tests/agent_loop_context_test.cpp
    tests/agent_loop_routing_test.cpp
    tests/agent_loop_file_edit_test.cpp
    tests/agent_loop_repetition_test.cpp
    tests/agent_loop_rejected_test.cpp
    tests/agent_loop_budget_test.cpp
    tests/agent_loop_presentation_test.cpp
    tests/agent_loop_delivery_test.cpp)
target_link_libraries(engine_agent_loop_test PRIVATE alice_engine_core)

set(AGENT_LOOP_CHECKS
    agent-loop-end-to-end
    agent-loop-multiple-cycles
    agent-loop-failed-tool
    agent-loop-pause-resume
    agent-loop-pending-dispositions
    agent-loop-cancellation
    agent-loop-graceful-shutdown
    agent-loop-multiple-sessions
    agent-loop-restart-recovery
    agent-loop-incomplete-tool-call
    agent-loop-failed-request
    agent-loop-slow-provider-single-request
    agent-loop-multiple-invocations-settle
    agent-loop-pause-preserves-outstanding
    agent-loop-failed-request-preserves-outstanding
    agent-loop-supervisory-instruction-pending
    agent-loop-independent-sessions-concurrent
    agent-loop-request-identity-uniqueness
    agent-loop-existing-session-instruction
    agent-loop-recovery-cycle
    agent-loop-context-authority
    agent-loop-capacity-communication
    agent-loop-instruction-commit-once
    agent-loop-settled-results-are-history
    agent-loop-bash-run
    agent-loop-bash-project-workspace
    agent-loop-bash-output-retrieval
    agent-loop-project-capability-routing
    agent-loop-legacy-session-routing
    agent-loop-file-edit-cycle
    agent-loop-tool-repetition-interception
    agent-loop-tool-repetition-interleaved
    agent-loop-repetition-corrective-disabled
    agent-loop-repetition-corrective-auto-continue
    agent-loop-repetition-progressive-intervention
    agent-loop-read-fragmentation-corrective
    agent-loop-reasoning-budget-request-parameters
    agent-loop-reasoning-budget-off-ladder-refused
    agent-loop-reasoning-budget-unsupported-provider
    agent-loop-rejected-tool-corrective
    agent-loop-universal-result-presentation
    agent-loop-external-capability-presentation
    agent-loop-bash-presentation-bounded
    agent-loop-bash-retained-search
    agent-loop-bash-retained-pagination
    agent-loop-recovery-pagination-settlement
    agent-loop-durable-withholding
    agent-loop-failed-reconstruction-block
    agent-loop-excluded-result-blocks-delivery
    agent-loop-protected-context-recovers-delivery)

foreach(check IN LISTS AGENT_LOOP_CHECKS)
    add_test(NAME ${check} COMMAND engine_agent_loop_test ${check})
endforeach()

# Focused verification of the pure policies behind the automatic session
# context lifecycle and provider prefix continuity: the restart restoration
# decision, the durable lifecycle records, the provider-facing prefix
# comparison, stable synthetic TODO ordering across extension and the
# provider-facing token estimate. No thread, database or network is involved.
add_executable(engine_session_lifecycle_policy_test tests/session_lifecycle_policy_test.cpp)
target_link_libraries(engine_session_lifecycle_policy_test PRIVATE alice_engine_core)

set(SESSION_LIFECYCLE_POLICY_CHECKS
    lifecycle-restoration-decision
    lifecycle-metadata-records
    prefix-continuity-comparison
    prefix-continuity-tracker
    context-todo-order-stable
    context-provider-facing-estimate)

foreach(check IN LISTS SESSION_LIFECYCLE_POLICY_CHECKS)
    add_test(NAME ${check} COMMAND engine_session_lifecycle_policy_test ${check})
endforeach()

# Focused verification of the automatic session context lifecycle and provider
# prefix continuity over the production agent loop, provider connection and
# context manager: restoration across a genuine engine process restart without
# browser interaction or provider reselection, automatic context establishment,
# threshold-gated candidate evaluation without promotion, and consecutive
# tool-driven requests that extend the previous provider-facing request exactly
# with measured usage. The provider is the isolated local fixture server.
add_executable(engine_session_lifecycle_restart_test tests/session_lifecycle_restart_test.cpp)
target_include_directories(engine_session_lifecycle_restart_test PRIVATE tests)
target_link_libraries(engine_session_lifecycle_restart_test PRIVATE alice_engine_core)

set(SESSION_LIFECYCLE_RESTART_CHECKS
    lifecycle-restart-restores-provider-and-context
    lifecycle-upgrade-restores-unrecorded-sessions
    lifecycle-startup-restoration-paced
    lifecycle-candidate-evaluation-threshold
    prefix-continuity-tool-cycle
    context-pending-guard-ownership)

foreach(check IN LISTS SESSION_LIFECYCLE_RESTART_CHECKS)
    add_test(NAME ${check} COMMAND engine_session_lifecycle_restart_test ${check})
endforeach()

# Focused verification of provider-calibrated context presentation (Mission 11
# delivery-liveness follow-up). The production context builder, context manager
# and session capability run over synthesized authoritative records: the
# displayed occupancy and category breakdown are proportionally normalized to
# the provider measurement of the same provider and model, sum exactly to the
# displayed total, and the calibration is invalidated when the provider or
# model changes. No database, thread, network or live inference is involved.
add_executable(engine_calibration_test tests/context_calibration_test.cpp)
target_link_libraries(engine_calibration_test PRIVATE alice_engine_core)

set(CALIBRATION_CHECKS
    calibration-measurement-greater-than-estimate
    calibration-measurement-smaller-than-estimate
    calibration-exact-agreement
    calibration-category-rounding-consistency
    calibration-missing-measurement
    calibration-changed-revision
    calibration-provider-model-change
    calibration-candidate-and-reduction
    calibration-under-and-over-estimation
    calibration-threshold-crossing
    calibration-compaction-authoritative)

foreach(check IN LISTS CALIBRATION_CHECKS)
    add_test(NAME ${check} COMMAND engine_calibration_test ${check})
endforeach()

# Focused verification of context selection correctness and the configurable
# optimization strategies (Mission 11 — Context Management: Correctness and
# Configurable Selection). The production ContextBuilder runs over synthesized
# authoritative records shaped exactly as production commits them: tool
# invocations whose arguments are nested JSON objects, and correlated results
# carrying their own canonical path, retained range and observed original source
# fingerprint. It verifies that the superseded-source-read policy is no longer
# dead code, that supersession is range-aware rather than path-only, that an
# excluded invocation excludes its correlated result so no tool message carries an
# empty call id, that outstanding delivery obligations stay essential, that each
# source retention mode behaves as documented and never presents historical source
# as current, that per-strategy savings are never double-counted, and that
# incremental maintenance applies the same exclusions while preserving the
# provider-facing prefix. No database, thread, network, live inference or provider
# is involved, and no authoritative record is modified.
add_executable(engine_selection_test tests/context_selection_test.cpp)
target_link_libraries(engine_selection_test PRIVATE alice_engine_core)

set(SELECTION_CHECKS
    selection-arguments-parsed-as-committed-object
    selection-supersession-is-range-aware
    selection-correlation-integrity
    selection-outstanding-delivery-obligations-preserved
    selection-retention-modes
    selection-historical-source-never-presented-as-current
    selection-per-strategy-savings-not-double-counted
    incremental-maintenance-applies-exclusions
    selection-required-result-never-excluded-as-redundant
    live-evidence-fragmented-read-accounting)

foreach(check IN LISTS SELECTION_CHECKS)
    add_test(NAME ${check} COMMAND engine_selection_test ${check})
endforeach()

# Live-session context selection benchmark. A measurement tool, deliberately not a
# CTest entry: it depends on an operator session and must never be a precondition of
# the suite. It copies the live database into a temporary directory so the engine's
# own reading path runs against the copy and the operator's authoritative history
# cannot be modified; it promotes nothing and commits no projection.
add_executable(engine_context_benchmark tests/context_selection_benchmark.cpp)
target_link_libraries(engine_context_benchmark PRIVATE alice_engine_core)

# Engine-facing verification of the context selection policy controls: the same
# capability operation path the browser interface invokes. A real database scope
# backs the recalculation so the request is genuinely observable. It proves the
# invariant that an experimental candidate setting does not alter the active
# projection and does not implicitly promote, and that an unusable retention mode
# is refused with its real reason rather than silently accommodated.
add_executable(engine_policy_interface_test tests/context_policy_interface_test.cpp)
target_link_libraries(engine_policy_interface_test PRIVATE alice_engine_core)

set(POLICY_INTERFACE_CHECKS
    policy-interface-reports-policy-identities
    policy-interface-reports-exclusions-and-construction-cost
    policy-interface-setting-candidate-does-not-alter-active
    policy-interface-recalculation-without-promotion
    policy-interface-recalculation-without-setting-change
    policy-interface-retained-recalculation-evaluated-at-settle
    policy-interface-experimental-policy-is-session-scoped
    policy-interface-construction-during-active-inference
    policy-interface-refuses-invalid-retention-mode
    policy-interface-strategy-toggles-change-candidate-size
    policy-interface-context-log-csv
    policy-interface-context-items-csv
    policy-interface-admission-ceiling-projected-consumption
    policy-interface-candidate-rebuild-reevaluates-decision
    policy-interface-replace-fresh)

foreach(check IN LISTS POLICY_INTERFACE_CHECKS)
    add_test(NAME ${check} COMMAND engine_policy_interface_test ${check})
endforeach()

# Focused verification of the inference transfer deadline correction (Mission
# 11 delivery-liveness follow-up hotfix). The HTTP transport imposes no
# mandatory finite inference duration (its default total bound is zero,
# unlimited), and the optional inference timeout (inference.totalTimeoutMs,
# default zero) propagates through the provider connection's absolute-duration
# bound. No server, thread, network or live inference is involved.
add_executable(engine_inference_deadline_test tests/inference_deadline_test.cpp)
target_link_libraries(engine_inference_deadline_test PRIVATE alice_engine_core)

set(INFERENCE_DEADLINE_CHECKS
    deadline-no-arbitrary-total-bound
    deadline-configured-inference-timeout)

foreach(check IN LISTS INFERENCE_DEADLINE_CHECKS)
    add_test(NAME ${check} COMMAND engine_inference_deadline_test ${check})
endforeach()

# Focused verification that candidate evaluation and presentation are
# independent of promotion conditions (Mission 11 delivery-liveness follow-up).
# The production context builder, context manager and session capability run
# over synthesized authoritative records: a genuine optimized candidate is
# presented whenever it exists and the evaluation is not below the threshold,
# independently of whether promotion is advantageous; a stale candidate is
# retained and reported with its truthful freshness, never mirrored away. The
# candidate is genuinely smaller through the existing selection policies while
# the active context and its provider prompt cache are deliberately retained.
# No database, thread, network, live inference, additional inference request,
# arbitrary timer or polling loop.
add_executable(engine_candidate_presentation_test tests/candidate_presentation_test.cpp)
target_link_libraries(engine_candidate_presentation_test PRIVATE alice_engine_core)

set(CANDIDATE_PRESENTATION_CHECKS
    candidate-presented-above-threshold
    candidate-stale-retained-truthfully
    candidate-mirrors-below-threshold
    candidate-retained-across-revisions)

foreach(check IN LISTS CANDIDATE_PRESENTATION_CHECKS)
    add_test(NAME ${check} COMMAND engine_candidate_presentation_test ${check})
endforeach()

# Focused verification that authoritative history observation converges when
# many observers share one saturated database scope, as when engine startup
# restores every established session at once: an outstanding fetch is awaited,
# never abandoned and resubmitted. Every database lives in an isolated scratch
# directory created by the test.
add_executable(engine_history_observation_load_test tests/history_observation_load_test.cpp)
target_link_libraries(engine_history_observation_load_test PRIVATE alice_engine_core)

set(HISTORY_OBSERVATION_LOAD_CHECKS
    scope-outstanding-tracks-queued-and-running
    history-observation-awaits-saturated-scope)

foreach(check IN LISTS HISTORY_OBSERVATION_LOAD_CHECKS)
    add_test(NAME ${check} COMMAND engine_history_observation_load_test ${check})
endforeach()

# Focused regression verification for inference cancellation during prefill,
# reasoning and generation. Each check gets its own real exit code. The provider
# connection consumes an outgoing inference queue over an isolated scripted
# fixture server that accepts a request but produces no response bytes until
# cancelled; the operator's Stop and Cancel actions are exercised through the
# ordinary session capability invocation mechanism. Every database lives in an
# isolated scratch directory created by the test itself; no production network
# service, provider configuration or credential is touched, and no live inference
# is involved.
add_executable(engine_inference_cancellation_test tests/inference_cancellation_test.cpp)
target_include_directories(engine_inference_cancellation_test PRIVATE tests)
target_link_libraries(engine_inference_cancellation_test PRIVATE alice_engine_core)

set(INFERENCE_CANCELLATION_CHECKS
    cancellation-prefill
    cancellation-reasoning
    cancellation-generation
    cancellation-stop-requests-connection
    cancellation-cancel-requests-connection)

foreach(check IN LISTS INFERENCE_CANCELLATION_CHECKS)
    add_test(NAME ${check} COMMAND engine_inference_cancellation_test ${check})
endforeach()

# Focused Mission Commander continuation verification (Mission 13.2). Each check gets its
# Focused Mission Commander continuation verification (Mission 13.2). Each check gets its
# own real exit code. The actual production state machines run: the Mission Commander in
# its own independently executing thread, the AgentLoop and its provider connection over an
# isolated scripted fixture server, and tool workers through the real native capabilities.
# The Mission 13.1 premature-termination failure is reproduced with a scripted provider:
# the model requests and consumes tool results, then returns a successful terminal
# response without tool calls while mission work remains outstanding; the Mission
# Commander establishes a continuation obligation and resumes progression without an
# operator message. Every database lives in an isolated scratch directory created by the
# test itself; no production database, provider configuration or credential is touched.
add_executable(engine_mission_commander_test tests/mission_commander_test.cpp)
target_link_libraries(engine_mission_commander_test PRIVATE alice_engine_core)

set(MISSION_COMMANDER_CHECKS
    commander-premature-termination
    commander-self-continuation
    commander-mission-complete
    commander-await-operator
    commander-auto-continue-disabled
    commander-operator-continue-pause
    commander-operator-resume-supersedes-durably
    commander-disposition-survives-after-resume
    commander-disposition-supersession-restart
    commander-lifecycle-controls-never-supersede
    commander-outstanding-request
    commander-repeated-termination
    commander-two-sessions
    commander-restart-recovery
    commander-task-observation
    commander-disposition-validation
    commander-origin-session-cycle
    commander-repetition-corrective
    commander-rejected-tool-corrective
    commander-auto-continue-default
    commander-disposition-instruction-advertising
    commander-non-progress-repetition)

foreach(check IN LISTS MISSION_COMMANDER_CHECKS)
    add_test(NAME ${check} COMMAND engine_mission_commander_test ${check})
endforeach()

# Focused verification of the tool repetition intervention. Each check gets its
# own real exit code. The actual production interfaces run: the SessionStore's
# single bounded retrieval over the existing session database, the deterministic
# admission decision, the real ToolWorker through the real native filesystem
# capability and the registry's remote router for a participant-supplied
# capability, and the real Mission Commander observation. Every database lives
# in an isolated scratch directory created by the test itself; no production
# database, provider configuration or credential is touched.
add_executable(engine_tool_repetition_test tests/tool_repetition_test.cpp)
target_link_libraries(engine_tool_repetition_test PRIVATE alice_engine_core)

set(TOOL_REPETITION_CHECKS
    repetition-admission-query
    repetition-lookback-setting
    repetition-interleaved-matches-triggered
    repetition-alternating-matches-triggered
    repetition-changed-result-prevents-interception
    repetition-expired-window
    repetition-session-isolation
    repetition-refused-result-is-not-an-execution
    repetition-worker-native
    repetition-worker-remote
    repetition-query-plan
    repetition-read-fragmentation-adjacent
    repetition-read-fragmentation-overlapping
    repetition-read-fragmentation-separated
    repetition-read-fragmentation-different-files
    repetition-read-fragmentation-disabled
    repetition-read-fragmentation-thresholds
    repetition-read-fragmentation-ordinary-reads-unaffected
    repetition-read-fragmentation-session-isolation
    repetition-read-fragmentation-bash-source
    repetition-meaningful-identity
    repetition-0aw4tk-replay
    repetition-legitimate-pagination-permitted
    repetition-admission-deferral-under-saturation
    repetition-admission-deferral-recovers)

foreach(check IN LISTS TOOL_REPETITION_CHECKS)
    add_test(NAME ${check} COMMAND engine_tool_repetition_test ${check})
endforeach()

# Focused independent-thread registry verification (Mission 11.1, §1–§2, §11).
# Each check gets its own real exit code. Registered instances execute on their
# own OS execution threads; the operating system schedules them.
add_executable(engine_threaded_registry_test tests/threaded_registry_test.cpp)
target_link_libraries(engine_threaded_registry_test PRIVATE alice_engine_core)

set(THREADED_REGISTRY_CHECKS
    registry-independent-execution
    registry-waiting-non-obstruction
    registry-short-lived-retirement
    registry-persistent-worker-identity
    registry-shutdown-join
    registry-duplicate-registration
)

foreach(check IN LISTS THREADED_REGISTRY_CHECKS)
    add_test(NAME threaded_registry_${check}
             COMMAND engine_threaded_registry_test ${check})
endforeach()

# Focused verification of the browser interface hosting (Mission 11.2). Each check gets
# its own real exit code. Real TCP sockets over loopback on isolated operating-system-
# assigned ports are used throughout: the same listening endpoint serves HTTP static
# delivery from an isolated temporary web root created by the test itself, the existing
# native protocol framing, and WebSocket as another transport for the universal
# capability protocol. No production network service, database or credential is touched.
add_executable(engine_web_test tests/web_test.cpp)
target_link_libraries(engine_web_test PRIVATE alice_engine_core)

set(WEB_CHECKS
    web-http-static-index
    web-http-static-asset
    web-http-unknown-path
    web-http-traversal-rejected
    web-http-keep-alive
    web-native-protocol-interop
    web-ws-handshake-rfc6455
    web-ws-origin-rejected
    web-ws-host-rejected
    web-ws-discovery-and-invocation
    web-ws-fragmented-frames
    web-ws-close-handshake
    web-graceful-shutdown
    web-ws-projects-without-vscode
)

foreach(check IN LISTS WEB_CHECKS)
    add_test(NAME ${check} COMMAND engine_web_test ${check})
endforeach()

# Focused project identity, permanent storage and workspace resolution verification
# (Mission 11.7). Each check gets its own real exit code. Every database, every
# workspace and every configuration lives in an isolated temporary directory created
# by the test itself; the operator's real configuration, projects and databases are
# never opened, modified or assumed.
add_executable(engine_project_test tests/project_test.cpp)
target_link_libraries(engine_project_test PRIVATE alice_engine_core)
target_include_directories(engine_project_test PRIVATE src)

set(PROJECT_CHECKS
    project-config-defaults
    project-config-precedence
    project-config-invalid-rejection
    project-config-read-fragmentation
    project-storage-isolation
    project-config-native-preference
    project-register-two-worktrees
    project-identity-persistence
    project-session-association-persistence
    project-workspace-filesystem-both-projects
    project-bash-working-directory
    project-no-cross-project-contamination
    project-unassociated-session-access
)

foreach(check IN LISTS PROJECT_CHECKS)
    add_test(NAME ${check} COMMAND engine_project_test ${check})
endforeach()