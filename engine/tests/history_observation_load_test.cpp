//
// history_observation_load_test.cpp — focused verification that authoritative
// history observation converges when many observers share one saturated
// database scope, as at engine startup when every established session is
// restored at once.
//
//   scope-outstanding-tracks-queued-and-running
//       DatabaseScope::isOutstanding reports an operation while it is queued
//       and while it executes, and no longer once its completion is retained.
//
//   history-observation-awaits-saturated-scope
//       Several restored agent loops and deadline monitors begin their initial
//       history scans while the scope's worker is held far longer than their
//       polling intervals. Each observer awaits its outstanding fetch instead
//       of abandoning and resubmitting it, so the queued work stays bounded
//       and constant while the worker is held, no completion is dropped, and
//       every loop completes its initial scan and settles its restoration once
//       the worker is released.
//
// Every database lives inside an isolated scratch root created by the test.
//

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "alice/engine/agent_loop.h"
#include "alice/engine/database.h"
#include "alice/engine/execution_deadlines.h"
#include "alice/engine/execution_monitor.h"
#include "alice/engine/session.h"
#include "alice/engine/sqlite.h"
#include "alice/engine/state_machine.h"
#include "alice/engine/state_machine_list.h"
#include "alice/engine/threaded_registry.h"

using namespace alice::engine;
using namespace alice::engine::agent;
using namespace alice::engine::database;
using namespace alice::engine::execution;
using namespace alice::engine::session;

namespace
{

int failures = 0;

void require(bool condition, const std::string& description)
{
    std::cout << (condition ? "  OK: " : "  FAIL: ") << description << '\n';

    if (!condition)
        ++failures;
}

std::string scratchRoot(const std::string& checkName)
{
    return "/tmp/alice-native-engine-history-load-test-" + checkName + "-" + std::to_string(getpid());
}

void cleanup(const std::string& root)
{
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

bool awaitCompletion(DatabaseScope& scope, std::uint64_t handleId, const std::string& owner,
                     CompletedOperation& record)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);

    while (std::chrono::steady_clock::now() < deadline)
    {
        if (scope.takeCompletedFor(owner, record) && record.id == handleId)
            return true;

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return false;
}

bool runOperation(DatabaseScope& scope, DatabaseOperation operation, const std::string& owner)
{
    std::uint64_t handleId = 0;
    SubmissionFailure failure;

    if (!scope.submit(std::move(operation), handleId, failure, owner))
        return false;

    CompletedOperation record;
    return awaitCompletion(scope, handleId, owner, record) &&
           record.status == OperationStatus::Succeeded;
}

std::shared_ptr<DatabaseScope> openScope(const std::string& root)
{
    std::filesystem::create_directories(root);
    const std::string path = (std::filesystem::path(root) / (std::string(engineScopeName) + ".db")).string();

    auto scope = std::make_shared<DatabaseScope>(engineScopeName, path, sqlite::ConnectionSettings(),
                                                 DatabaseScope::defaultSubmissionCapacity, nullptr);

    const bool opened = runOperation(*scope,
        [path](sqlite::Connection& connection, OperationResult& result)
        {
            sqlite::ErrorInfo error;
            result.succeeded = false;

            if (!connection.open(path, error) ||
                !connection.applySettings(sqlite::ConnectionSettings(), error))
            {
                result.message = error.describe();
                return;
            }

            SchemaOutcome outcome;
            std::string message;

            if (!initializeSchema(connection, demonstrationSchemaVersion, outcome) ||
                !initializeSessionSchema(connection, message))
            {
                result.message = outcome.message + message;
                return;
            }

            result.succeeded = true;
        },
        "history-load-open");

    return opened ? scope : nullptr;
}

// Commit one session holding `count` assistant responses of a realistic size
// in a single transaction, so the initial scan spans several bounded pages.
bool establishSession(SessionStore& store, DatabaseScope& scope, const std::string& sessionId, int count)
{
    auto created = store.createSession(sessionId, "history-load", "history load", "", "{}",
                                       "history-load-create-" + sessionId);
    CompletedOperation record;

    if (!created.submitted() ||
        !awaitCompletion(scope, created.handle, "history-load-create-" + sessionId, record) ||
        created.outcome == nullptr || !created.outcome->succeeded)
        return false;

    return runOperation(scope,
        [sessionId, count](sqlite::Connection& connection, OperationResult& result)
        {
            sqlite::ErrorInfo error;
            result.succeeded = false;

            if (!connection.execute("BEGIN", error))
            {
                result.message = error.describe();
                return;
            }

            sqlite::Statement statement;

            if (!connection.prepare(
                    "INSERT INTO session_records (id, session_id, seq, kind, role, content, payload,"
                    " recorded_at) VALUES (?, ?, ?, 'assistant_response', 'assistant', ?, '{}',"
                    " '2026-01-01T00:00:00Z')", statement, error))
            {
                result.message = error.describe();
                return;
            }

            const std::string content(4096, 'x');

            for (int index = 1; index <= count; ++index)
            {
                statement.reset();
                statement.bindText(1, sessionId + "-record-" + std::to_string(index));
                statement.bindText(2, sessionId);
                statement.bindInteger(3, index);
                statement.bindText(4, content);

                if (!statement.run(error))
                {
                    result.message = error.describe();
                    return;
                }
            }

            result.succeeded = connection.execute("COMMIT", error);
            result.message = error.describe();
        },
        "history-load-records-" + sessionId);
}

// ---------------------------------------------------------------------------

void checkOutstandingTracking()
{
    std::cout << "scope-outstanding-tracks-queued-and-running\n";

    const std::string root = scratchRoot("outstanding");
    auto scope = openScope(root);
    require(scope != nullptr, "the isolated scope is established");

    if (scope == nullptr)
        return;

    std::atomic<bool> entered{ false };
    std::atomic<bool> released{ false };
    std::uint64_t heldId = 0;
    std::uint64_t queuedId = 0;
    SubmissionFailure failure;

    scope->submit([&](sqlite::Connection&, OperationResult& result)
                  {
                      entered.store(true);
                      while (!released.load())
                          std::this_thread::sleep_for(std::chrono::milliseconds(1));
                      result.succeeded = true;
                  },
                  heldId, failure, "outstanding-held");
    scope->submit([](sqlite::Connection&, OperationResult& result) { result.succeeded = true; },
                  queuedId, failure, "outstanding-queued");

    while (!entered.load())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    require(scope->isOutstanding(heldId), "an executing operation is outstanding");
    require(scope->isOutstanding(queuedId), "a queued operation is outstanding");
    require(!scope->isOutstanding(0) && !scope->isOutstanding(queuedId + 100),
            "an unknown handle is not outstanding");

    released.store(true);

    CompletedOperation record;
    require(awaitCompletion(*scope, queuedId, "outstanding-queued", record),
            "the queued operation completes");
    require(!scope->isOutstanding(heldId) && !scope->isOutstanding(queuedId),
            "a completed operation is no longer outstanding");
    require(awaitCompletion(*scope, heldId, "outstanding-held", record),
            "the held operation's completion is retained for its submitter");

    scope->shutdown();
    cleanup(root);
}

void checkSaturatedScopeConverges()
{
    std::cout << "history-observation-awaits-saturated-scope\n";

    const std::string root = scratchRoot("saturated");
    auto scope = openScope(root);
    require(scope != nullptr, "the isolated scope is established");

    if (scope == nullptr)
        return;

    auto store = std::make_shared<SessionStore>(scope, nullptr);

    const int sessionCount = 5;
    const int recordsPerSession = 700;
    std::vector<std::string> sessions;

    for (int index = 0; index < sessionCount; ++index)
    {
        sessions.push_back("session-history-load-" + std::to_string(index));
        require(establishSession(*store, *scope, sessions.back(), recordsPerSession),
                "session " + sessions.back() + " holds " + std::to_string(recordsPerSession) +
                " committed records");
    }

    // The worker is held, as by a long operation or a backlog of other
    // sessions' work, before any observer submits.
    std::atomic<bool> released{ false };
    std::uint64_t holdId = 0;
    SubmissionFailure failure;
    require(scope->submit([&](sqlite::Connection&, OperationResult& result)
                          {
                              while (!released.load())
                                  std::this_thread::sleep_for(std::chrono::milliseconds(1));
                              result.succeeded = true;
                          },
                          holdId, failure, "history-load-hold"),
            "the scope's worker is held");

    ThreadedRegistry workers;
    StateMachineList machines;
    std::vector<std::shared_ptr<AgentLoop>> loops;
    const auto pollingInterval = std::chrono::milliseconds(20);

    for (const std::string& sessionId : sessions)
    {
        AgentLoopSettings settings;
        settings.pollingInterval = pollingInterval;
        settings.establishedByRestoration = true;

        auto loop = std::make_shared<AgentLoop>(workers, settings, sessionId, store, nullptr, nullptr);
        loops.push_back(loop);
        machines.admit(loop);

        machines.admit(std::make_shared<ExecutionDeadlineMonitor>(
            sessionId, store, DeadlinePolicy(),
            std::function<bool(const std::string&, std::string&)>{},
            std::function<void(const protocol::Value&)>{},
            std::function<bool(const std::string&, const std::string&, const std::string&, std::string&)>{},
            pollingInterval));
    }

    auto driveFor = [&](std::chrono::milliseconds duration)
    {
        const auto until = std::chrono::steady_clock::now() + duration;

        while (std::chrono::steady_clock::now() < until)
        {
            machines.processOnce();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };

    // Many polling intervals elapse while every fetch is still queued.
    driveFor(std::chrono::milliseconds(200));
    const std::size_t queuedEarly = scope->pendingCount();
    driveFor(std::chrono::milliseconds(400));
    const std::size_t queuedLate = scope->pendingCount();

    std::cout << "  queued while held: " << queuedEarly << " -> " << queuedLate << '\n';

    require(queuedLate == queuedEarly,
            "no observer resubmits an outstanding fetch while the worker is held");
    require(queuedLate < DatabaseScope::defaultSubmissionCapacity,
            "the submission queue stays below its bound");

    released.store(true);

    CompletedOperation record;
    require(awaitCompletion(*scope, holdId, "history-load-hold", record), "the held operation completes");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    auto allSettled = [&]
    {
        for (const auto& loop : loops)
            if (loop->status().restoration.phase != "settled")
                return false;
        return true;
    };

    while (!allSettled() && std::chrono::steady_clock::now() < deadline)
    {
        machines.processOnce();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    require(allSettled(), "every restored loop completes its initial scan and settles its restoration");

    for (const auto& loop : loops)
    {
        const AgentStatus status = loop->status();
        require(status.paused && status.restoration.appliedState == "paused",
                "a session without a recorded lifecycle is restored paused");
    }

    require(scope->droppedCompletedCount() == 0, "no completion was dropped at the retained-record bound");

    scope->shutdown();
    cleanup(root);
}

} // namespace

int main(int argc, char** argv)
{
    const std::string check = argc > 1 ? argv[1] : "all";

    if (check == "all" || check == "scope-outstanding-tracks-queued-and-running")
        checkOutstandingTracking();
    if (check == "all" || check == "history-observation-awaits-saturated-scope")
        checkSaturatedScopeConverges();

    if (failures != 0)
    {
        std::cout << failures << " failure(s)\n";
        return 1;
    }

    std::cout << "all checks passed\n";
    return 0;
}
