// SPDX-License-Identifier: Apache-2.0
//
// Tests for the fault-injection seam.
//
// Some error-recovery paths cannot be reached through a real driver. The backup/restore workers
// retry on *transient* errors (SQLSTATE class 08, HYT00/HYT01, class 40), but every fault a test
// can provoke from the outside — an unreachable driver, an unwritable database path, a dropped
// table — surfaces as HY000, which the retry policy classifies as non-transient. Those arms are
// therefore unreachable, not merely untested, without a seam.
//
// SqlFaultSource closes that gap: it substitutes a scripted failure for a call the driver reported
// as successful, so a test can make any SQLSTATE appear at the point the library checks a
// statement handle.

#include "CapturingWarningLogger.hpp"
#include "ScriptedFaultSource.hpp"
#include "Utils.hpp"

#include <Lightweight/Driver/Odbc/Diagnostics.hpp>
#include <Lightweight/SqlBackup/Common.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlError.hpp>
#include <Lightweight/SqlRetryPolicy.hpp>
#include <Lightweight/SqlStatement.hpp>
#include <Lightweight/SqlStatistics.hpp>
#include <Lightweight/Utils.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <functional>
#include <optional>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Lightweight;
using Lightweight::Driver::Odbc::GetFaultSource;
using Lightweight::Driver::Odbc::RequireSuccess;
using Lightweight::Driver::Odbc::SqlFaultSource;
using Lightweight::Driver::Odbc::ToResult;
using Lightweight::Tests::ScopedFaultSource;
using Lightweight::Tests::ScriptedFaultSource;

namespace
{

SqlErrorInfo MakeError(std::string sqlState, std::string message = {})
{
    return SqlErrorInfo {
        .nativeErrorCode = 0,
        .sqlState = std::move(sqlState),
        .message = std::move(message),
    };
}

/// A minimal fake predating connection-handle support (#585): overrides only @c NextFailure, the
/// only extension point that existed before. Used to prove @c SqlFaultSource::NextConnectionFailure
/// keeps its documented default (never injects) for such a fake, so it keeps compiling and
/// behaving exactly as before.
class StatementOnlyFaultSource: public SqlFaultSource
{
  public:
    [[nodiscard]] std::optional<SqlErrorInfo> NextFailure(SQLHSTMT /*hStmt*/,
                                                          std::source_location const& /*sourceLocation*/) override
    {
        return MakeError("HYC00", "should never surface on a connection check");
    }
};

} // namespace

TEST_CASE("SqlFaultSource install and clear round-trips", "[SqlFaultSeam]")
{
    // Asserted as a round-trip rather than as "null before installing": the slot is process-global,
    // so a bare precondition check would depend on test ordering (the suite is run with
    // `--order rand` in some setups) and on no other translation unit leaking a source.
    auto* const before = GetFaultSource();

    ScriptedFaultSource source { MakeError("08S01"), 0 };
    {
        ScopedFaultSource const installed { &source };
        CHECK(GetFaultSource() == &source);
    }
    CHECK(GetFaultSource() == before);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlFaultSource is never consulted for a null statement handle", "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {},
                       SqlDriverId::Sqlite3); // the ODBC driver's fault seam; its handles are null natively
    // RequireSuccess guards SQLAllocHandle during SqlStatement construction, where the handle is
    // not yet valid. Injecting there would unwind out of the constructor with the handle allocated
    // but unowned, leaking it. The library skips injection while hStmt is SQL_NULL_HSTMT, so
    // constructing a statement under an always-failing source must still succeed.
    ScriptedFaultSource source { MakeError("08S01"), 1000 };
    ScopedFaultSource const installed { &source };

    CHECK_NOTHROW(SqlStatement {});

    // Directly, too: a null handle is skipped before the source is ever asked.
    CHECK_NOTHROW(RequireSuccess(Driver::Odbc::Statement { SQL_NULL_HSTMT }, ToResult(SQL_SUCCESS)));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlFaultSource turns a successful statement into a SqlException", "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // the ODBC driver's fault seam; no native seam
    ScriptedFaultSource source { MakeError("08S01", "connection dropped"), 1 };
    ScopedFaultSource const installed { &source };

    auto stmt = SqlStatement {};

    // The statement itself is valid — the driver succeeds and the seam substitutes the failure.
    CHECK_THROWS_AS(stmt.ExecuteDirect("SELECT 1"), SqlException);
    CHECK(source.ConsultCount() >= 1);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlFaultSource injects a SQLSTATE the retry policy treats as transient", "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // the ODBC driver's fault seam; no native seam
    // This is the point of the seam: HY000 is what every externally-provokable fault reports, and
    // it is NOT transient. Only an injected class-08 error reaches the retry arms.
    CHECK_FALSE(SqlBackup::detail::IsTransientError(MakeError("HY000", "no such table")));

    ScriptedFaultSource source { MakeError("08S01", "connection dropped"), 1 };
    ScopedFaultSource const installed { &source };

    auto stmt = SqlStatement {};
    try
    {
        (void) stmt.ExecuteDirect("SELECT 1");
        FAIL("expected the injected failure to surface");
    }
    catch (SqlException const& e)
    {
        CHECK(e.info().sqlState == "08S01");
        CHECK(SqlBackup::detail::IsTransientError(e.info()));
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlFaultSource stops failing once its script is exhausted", "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // the ODBC driver's fault seam; no native seam
    ScriptedFaultSource source { MakeError("08S01"), 1 };
    ScopedFaultSource const installed { &source };

    {
        auto stmt = SqlStatement {};
        CHECK_THROWS_AS(stmt.ExecuteDirect("SELECT 1"), SqlException);
    }

    // The script is spent, so the real (successful) result is allowed through. This is what lets a
    // test drive "fails N times, then recovers" retry behaviour.
    //
    // A *fresh* statement is used deliberately. Injecting a failure after the driver already
    // executed the query leaves that statement's cursor open, so reusing it raises
    // "HY010 - The cursor is open" on MS SQL Server and PostgreSQL (SQLite is more permissive).
    // The production retry paths behave the same way: they discard the connection and reconnect
    // rather than re-executing on the statement that failed.
    auto recovered = SqlStatement {};
    CHECK_NOTHROW(recovered.ExecuteDirect("SELECT 1"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlFaultSource costs nothing when no source is installed", "[SqlFaultSeam]")
{
    REQUIRE(GetFaultSource() == nullptr);

    // With no source configured the success path is the plain early return it always was.
    auto stmt = SqlStatement {};
    CHECK_NOTHROW(stmt.ExecuteDirect("SELECT 1"));
}

// ================================================================================================
// Retrofitted call sites (#585): inline SQL_SUCCEEDED(...) checks that now go through the seam via
// detail::CheckOdbcCall / detail::CheckOdbcConnectionCall instead of checking the return
// code directly. Both were previously invisible to SqlFaultSource entirely.
// ================================================================================================

/// Creates a fresh probe table for the stale-plan retry tests and returns a parameterless INSERT
/// against it.
///
/// A statement that yields no result set is deliberate. The seam turns a *successful* SQLExecute
/// into a failure verdict, so the retry runs on a handle the driver still considers busy: with a
/// SELECT, the first execute leaves its cursor open and the re-execute fails with
/// 24000 Invalid cursor state on MS SQL Server and PostgreSQL. That situation cannot arise in
/// production - this arm is only ever reached after an execute that genuinely failed, and a failed
/// execute opens no cursor - so the test avoids it rather than the library defending against it.
///
/// @param stmt Statement to create the table through.
/// @param tableName Probe table to create.
/// @return The INSERT statement text, to be prepared byte-identically on every round.
std::string CreateRetryProbeTable(SqlStatement& stmt, std::string_view tableName)
{
    stmt.MigrateDirect([tableName](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable(std::string(tableName))
            .PrimaryKeyWithAutoIncrement("id")
            .RequiredColumn("value", SqlColumnTypeDefinitions::Integer {});
    });
    return stmt.Query(tableName).Insert().Set("value", 42).ToSql();
}

/// @param tableName Table to count.
/// @return The number of rows currently in @p tableName.
///
/// Deliberately counts through a statement of its own. Reusing the statement under test would
/// prepare a different query on that handle, which clears `m_reusedPreparedQuery` - the very
/// precondition `RetryStalePreparedStatement` gates on - and silently disarm the test.
[[nodiscard]] int RowCount(std::string_view tableName)
{
    auto stmt = SqlStatement {};
    return stmt.ExecuteDirectScalar<int>(stmt.Query(tableName).Select().Count()).value_or(-1);
}

/// Prepares and executes @p query once, so that a later `Prepare` of the same text reuses the
/// handle's already-prepared statement and sets `m_reusedPreparedQuery` - the precondition
/// `RetryStalePreparedStatement` needs before an installed fault source can matter at all.
///
/// @param stmt Statement to warm up.
/// @param query Query text, reused byte-identically on the next round.
void WarmUpReusedPreparedQuery(SqlStatement& stmt, std::string_view query)
{
    stmt.Prepare(query);
    (void) stmt.Execute();
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlFaultSource drives RetryStalePreparedStatement through an actual re-prepare",
                 "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // the ODBC driver's fault seam; no native seam
    // The point of routing this gate through the seam is not that the seam gets consulted - it is
    // that the recovery arm behind the gate becomes reachable. That needs the injected diagnostic
    // to survive: the real SQLExecute succeeded, so Driver::Odbc::Diagnose would report
    // an empty SQLSTATE, match no stale-plan state, and return before re-preparing.
    auto stmt = SqlStatement {};
    auto const query = CreateRetryProbeTable(stmt, "FaultSeamRetry");
    WarmUpReusedPreparedQuery(stmt, query);

    // 42S02 is one of the SQLSTATEs the function treats as "the cached plan is stale", so this is
    // the diagnostic that must reach the state comparison for the re-prepare to happen.
    ScriptedFaultSource source { MakeError("42S02", "cached plan is stale"), 1, "RetryStalePreparedStatement" };
    ScopedFaultSource const installed { &source };
    CapturingWarningLogger const warnings;

    stmt.Prepare(query);
    (void) stmt.Execute();

    // The re-prepare announces itself with exactly one warning, so this is the assertion that the
    // recovery arm ran rather than the gate merely being passed. It fails if the injected error is
    // dropped on the way out of the seam: the handle would report an empty SQLSTATE, match no
    // stale-plan state, and return before re-preparing.
    CHECK(warnings.AnyWarningContains("Re-preparing statement"));
    CHECK(source.ConsultCount() >= 1);

    // Three rows, and every one of them is evidence: the warm-up wrote the first, the execute that
    // the seam then reported as failed really did write the second, and the third exists only
    // because the recovery arm re-prepared and the caller re-executed. A retry that did not happen
    // leaves two.
    CHECK(RowCount("FaultSeamRetry") == 3);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlFaultSource's injected non-stale diagnostic leaves the prepared statement alone",
                 "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // the ODBC driver's fault seam; no native seam
    // The complement of the test above, and the reason the injected diagnostic has to be the real
    // one rather than a stand-in for "something failed": only the stale-plan SQLSTATEs earn a
    // re-prepare, and 08S01 is not one of them.
    auto stmt = SqlStatement {};
    auto const query = CreateRetryProbeTable(stmt, "FaultSeamNoRetry");
    WarmUpReusedPreparedQuery(stmt, query);

    ScriptedFaultSource source { MakeError("08S01", "connection dropped"), 1, "RetryStalePreparedStatement" };
    ScopedFaultSource const installed { &source };
    CapturingWarningLogger const warnings;

    stmt.Prepare(query);
    (void) stmt.Execute();

    CHECK(source.ConsultCount() >= 1);
    CHECK_FALSE(warnings.AnyWarningContains("Re-preparing statement"));
    // Two rows rather than three: the gate was passed, but 08S01 is not a stale-plan state, so no
    // re-prepare and no second execute.
    CHECK(RowCount("FaultSeamNoRetry") == 2);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlFaultSource forces the SQL_COPT_SS_ENCRYPT connection check to fail", "[SqlFaultSeam]")
{
    // SqlConnection::Connect(SqlConnectionDataSource const&) checks the pre-connect encryption
    // attribute (in Driver::Odbc::Connect) via detail::CheckOdbcConnectionCall() instead of a bare
    // SQL_SUCCEEDED(sqlReturn). No driver in the test matrix rejects SQL_COPT_SS_ENCRYPT at set
    // time (see the comment at the call site), so a fault source is the only way to exercise the
    // "fail the connection rather than silently downgrade" branch at all.
    ScriptedFaultSource source { MakeError("HYC00", "encryption attribute rejected"), 1, "Connect" };
    ScopedFaultSource const installed { &source };

    // The datasource name never has to resolve to anything real: the injected failure fires before
    // SQLConnectW is ever reached, at the attribute-set step that precedes it.
    auto connection = SqlConnection { std::nullopt };
    auto const dataSource = SqlConnectionDataSource {
        .datasource = "lightweight-585-does-not-exist",
        .username = {},
        .password = {},
        .encryption = SqlEncryptionMode::Enabled,
    };

    // This fails if the retrofit is reverted for a different reason than a bogus DSN would: with a
    // bare SQL_SUCCEEDED(sqlReturn), Connect() still returns false eventually (SQLConnectW rejects
    // the unresolvable DSN), but the seam is never consulted - ConsultCount stays 0. With the
    // retrofit, the injected failure fires first, before SQLConnectW is ever called.
    CapturingWarningLogger const diagnostics;
    CHECK_FALSE(connection.Connect(dataSource));
    CHECK(source.ConsultCount() >= 1);

    // And the branch reports the diagnostic it was actually given. The SQLSetConnectAttrW that
    // preceded it really succeeded, so LastError() has nothing to do with this failure: reading the
    // handle instead of the outcome would log an empty or unrelated driver diagnostic here.
    CHECK(diagnostics.AnyErrorHasState("HYC00"));
}

// ================================================================================================
// detail::CheckOdbcCall / detail::CheckOdbcConnectionCall: direct coverage of the helpers'
// own safety guards, exercised without going through a real recovery call site.
// ================================================================================================

TEST_CASE("detail::CheckOdbcCall is never consulted for a null statement handle", "[SqlFaultSeam]")
{
    // Mirrors "SqlFaultSource is never consulted for a null statement handle" above, but calls the
    // helper directly rather than through RequireSuccess.
    ScriptedFaultSource source { MakeError("08S01"), 1000 };
    ScopedFaultSource const installed { &source };

    CHECK(Driver::Odbc::detail::CheckOdbcCall(SQL_SUCCESS, SQL_NULL_HSTMT));
    CHECK(source.ConsultCount() == 0);
}

TEST_CASE("detail::CheckOdbcConnectionCall is never consulted for a null connection handle", "[SqlFaultSeam]")
{
    ScriptedFaultSource source { MakeError("HYC00"), 1000 };
    ScopedFaultSource const installed { &source };

    CHECK(Driver::Odbc::detail::CheckOdbcConnectionCall(SQL_SUCCESS, SQL_NULL_HDBC));
    CHECK(source.ConsultCount() == 0);
}

TEST_CASE("detail::CheckOdbcConnectionCall returns false for a genuine failure without consulting the seam",
          "[SqlFaultSeam]")
{
    // Injection only ever turns a success into a failure, never the reverse: a call that actually
    // failed short-circuits before the fault source is asked at all. SQL_NULL_HDBC is fine here -
    // this branch returns before the handle is ever inspected.
    ScriptedFaultSource source { MakeError("HYC00"), 1000 };
    ScopedFaultSource const installed { &source };

    CHECK_FALSE(Driver::Odbc::detail::CheckOdbcConnectionCall(SQL_ERROR, SQL_NULL_HDBC));
    CHECK(source.ConsultCount() == 0);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlFaultSource's default NextConnectionFailure never injects, for fakes that predate "
                 "connection-handle support",
                 "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {},
                       SqlDriverId::Sqlite3); // the ODBC driver's fault seam; its handles are null natively
    // A live (if unrelated) connection handle, obtained before the fault source is installed below -
    // StatementOnlyFaultSource::NextFailure injects unconditionally, so constructing this under it
    // would fail on the statement's own setup calls, which is not what this test is about.
    auto stmt = SqlStatement {};
    auto* const hDbc = Driver::Odbc::NativeHandle(stmt.Connection());

    // A fake that overrides only NextFailure (the pre-#585 seam surface) must leave connection
    // checks completely unaffected: SqlFaultSource::NextConnectionFailure's default body always
    // returns nullopt, regardless of what NextFailure would have injected.
    StatementOnlyFaultSource source;
    ScopedFaultSource const installed { &source };

    CHECK(Driver::Odbc::detail::CheckOdbcConnectionCall(SQL_SUCCESS, hDbc));
}

// ================================================================================================
// SqlConnection::Connect() retries a transient connect failure (#13). A real server cannot be made
// to refuse exactly N connects on demand, so the fault seam fails the connect call itself.
// ================================================================================================

namespace
{

/// Backoff used by the connect-retry tests: short, doubling delays a RecordingRetrySleeper captures.
[[nodiscard]] SqlRetrySettings ConnectRetry(unsigned maxRetries)
{
    return SqlRetrySettings {
        .maxRetries = maxRetries,
        .initialDelay = std::chrono::milliseconds { 10 },
        .backoffMultiplier = 2.0,
        .maxDelay = std::chrono::milliseconds { 1'000 },
        .totalDelayBudget = std::chrono::milliseconds { 0 },
    };
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "Connect retries a transient connect failure until it succeeds", "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // the ODBC driver's fault seam; no native seam (the native
                                                                // retry is pinned by Sqlite3DriverTests)
    // Two refused connects (08001: unable to establish the connection), then the server is back.
    ScriptedFaultSource source { MakeError("08001", "server is restarting"), 2, "ConnectOnce" };
    ScopedFaultSource const installed { &source };
    CapturingWarningLogger const diagnostics;
    RecordingRetrySleeper sleeper;

    auto connection = SqlConnection { std::nullopt };
    connection.SetConnectRetrySettings(ConnectRetry(3), &sleeper);

    REQUIRE(connection.Connect(SqlConnection::DefaultConnectionString()));
    CHECK(source.ConsultCount() == 3);
    CHECK(sleeper.Slept() == std::vector { std::chrono::milliseconds { 10 }, std::chrono::milliseconds { 20 } });
    CHECK(diagnostics.AnyWarningContains("retrying in 10 ms (1/3)"));
    CHECK(diagnostics.AnyWarningContains("retrying in 20 ms (2/3)"));

    // The connection that finally came up is a working one.
    auto stmt = SqlStatement { connection };
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT 42").value_or(0) == 42);
}

TEST_CASE_METHOD(SqlTestFixture, "Connect gives up once the connect retries are spent", "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // the ODBC driver's fault seam; no native seam (the native
                                                                // retry is pinned by Sqlite3DriverTests)
    ScriptedFaultSource source { MakeError("08001", "server is down"), 100, "ConnectOnce" };
    ScopedFaultSource const installed { &source };
    CapturingWarningLogger const diagnostics;
    RecordingRetrySleeper sleeper;

    auto connection = SqlConnection { std::nullopt };
    connection.SetConnectRetrySettings(ConnectRetry(2), &sleeper);

    CHECK_FALSE(connection.Connect(SqlConnection::DefaultConnectionString()));
    CHECK(source.ConsultCount() == 3); // the first attempt and two retries
    CHECK(sleeper.Slept().size() == 2);
}

TEST_CASE_METHOD(SqlTestFixture, "Connect does not retry a permanent connect failure", "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // the ODBC driver's fault seam; no native seam (the native
                                                                // retry is pinned by Sqlite3DriverTests)
    // Rejected credentials (28000) fail identically on every attempt, so retrying only delays the error.
    ScriptedFaultSource source { MakeError("28000", "login failed"), 100, "ConnectOnce" };
    ScopedFaultSource const installed { &source };
    RecordingRetrySleeper sleeper;

    auto connection = SqlConnection { std::nullopt };
    connection.SetConnectRetrySettings(ConnectRetry(3), &sleeper);

    CHECK_FALSE(connection.Connect(SqlConnection::DefaultConnectionString()));
    CHECK(source.ConsultCount() == 1);
    CHECK(sleeper.Slept().empty());
}

TEST_CASE_METHOD(SqlTestFixture, "Connect does not retry unless asked to", "[SqlFaultSeam]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // the ODBC driver's fault seam; no native seam (the native
                                                                // retry is pinned by Sqlite3DriverTests)
    REQUIRE(SqlConnection::DefaultConnectRetrySettings().maxRetries == 0);

    ScriptedFaultSource source { MakeError("08001", "server is restarting"), 1, "ConnectOnce" };
    ScopedFaultSource const installed { &source };

    auto connection = SqlConnection { std::nullopt };
    CHECK(connection.ConnectRetrySettings().maxRetries == 0);
    CHECK_FALSE(connection.Connect(SqlConnection::DefaultConnectionString()));
    CHECK(source.ConsultCount() == 1);
}

TEST_CASE("The process-wide connect-retry default reaches newly constructed connections", "[SqlFaultSeam]")
{
    auto const previous = SqlConnection::DefaultConnectRetrySettings();
    auto const restore = detail::Finally([&] { SqlConnection::SetDefaultConnectRetrySettings(previous); });

    SqlConnection::SetDefaultConnectRetrySettings(ConnectRetry(5));
    auto const connection = SqlConnection { std::nullopt };
    CHECK(connection.ConnectRetrySettings().maxRetries == 5);
    CHECK(connection.ConnectRetrySettings().initialDelay == std::chrono::milliseconds { 10 });
}

// ================================================================================================
// Connect() is noexcept, yet the setup it runs once the driver connected executes statements and
// user code: an exception from there must fail the connect, not reach the noexcept boundary.
// ================================================================================================

namespace
{

/// Records the opened and closed reports of sessions, as "opened " and "closed ", while it is the active logger.
class SessionEventLogger: public SqlLogger::Null
{
  public:
    /// @param events Receives the reports, in order.
    explicit SessionEventLogger(std::string& events):
        _events { events },
        _previous { &SqlLogger::GetLogger() }
    {
        SqlLogger::SetLogger(*this);
    }

    SessionEventLogger(SessionEventLogger const&) = delete;
    SessionEventLogger(SessionEventLogger&&) = delete;
    SessionEventLogger& operator=(SessionEventLogger const&) = delete;
    SessionEventLogger& operator=(SessionEventLogger&&) = delete;

    ~SessionEventLogger() override
    {
        SqlLogger::SetLogger(*_previous);
    }

    void OnConnectionOpened(SqlConnection const& /*connection*/) override
    {
        _events += "opened ";
    }

    void OnConnectionClosed(SqlConnection const& /*connection*/) override
    {
        _events += "closed ";
    }

  private:
    std::string& _events;
    SqlLogger* _previous;
};

/// Installs @p hook as the post-connected hook for its lifetime, then reinstates the fixture's.
struct ScopedPostConnectedHook
{
    explicit ScopedPostConnectedHook(std::function<void(SqlConnection&)> hook)
    {
        SqlConnection::SetPostConnectedHook(std::move(hook));
    }

    ScopedPostConnectedHook(ScopedPostConnectedHook const&) = delete;
    ScopedPostConnectedHook(ScopedPostConnectedHook&&) = delete;
    ScopedPostConnectedHook& operator=(ScopedPostConnectedHook const&) = delete;
    ScopedPostConnectedHook& operator=(ScopedPostConnectedHook&&) = delete;

    ~ScopedPostConnectedHook()
    {
        SqlConnection::SetPostConnectedHook(&SqlTestFixture::PostConnectedHook);
    }
};

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "Connect fails rather than terminates when the post-connected hook throws",
                 "[SqlFaultSeam]")
{
    auto const statisticsEnabled = ScopedSqlStatisticsEnabled {};
    auto connection = SqlConnection { std::nullopt };
    auto const before = SqlStatistics::Instance().Snapshot();
    auto events = std::string {};
    {
        auto const logger = SessionEventLogger { events };
        auto const hook = ScopedPostConnectedHook { [](SqlConnection& /*connection*/) {
            throw std::runtime_error { "the application's setup failed" };
        } };
        CHECK_FALSE(connection.Connect(SqlConnection::DefaultConnectInfo()));
    }
    CHECK(connection.LastError().message.contains("the application's setup failed"));
    CHECK_FALSE(connection.IsAlive());

    // The hook runs after the session was reported opened; failing it reports the session closed, so
    // the logger and the statistics see the pair.
    CHECK(events == "opened closed ");
    auto const after = SqlStatistics::Instance().Snapshot();
    CHECK(after.connectionsOpened - before.connectionsOpened == 1);
    CHECK(after.connectionsClosed - before.connectionsClosed == 1);

    // The failed attempt left nothing behind that stops the next one.
    REQUIRE(connection.Connect(SqlConnection::DefaultConnectInfo()));
    auto stmt = SqlStatement { connection };
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT 42").value_or(0) == 42);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Connect fails rather than terminates when a connect-time session statement fails",
                 "[SqlFaultSeam]")
{
    // Only SQL Server has a session statement that PostConnect() issues through a SqlStatement, which
    // throws on failure (SET ANSI_WARNINGS, for the string-truncation mode).
    if (SqlConnection {}.ServerType() != SqlServerType::MICROSOFT_SQL)
        SKIP("No connect-time session statement that throws on this DBMS");

    ScriptedFaultSource source { MakeError("HY000", "session setup refused"), 1, "ApplyStringTruncationMode" };
    ScopedFaultSource const installed { &source };

    auto connection = SqlConnection { std::nullopt };
    CHECK_FALSE(connection.Connect(SqlConnection::DefaultConnectionString()));
    CHECK(source.ConsultCount() == 1);
    CHECK(connection.LastError().message.contains("session setup refused"));
    CHECK_FALSE(connection.IsAlive());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "A data-source connect fails rather than terminates when the logger throws",
                 "[SqlFaultSeam]")
{
    // The installed logger is user code; it reports the failed connect from inside noexcept code.
    struct ThrowingLogger: SqlLogger::Null
    {
        void OnError(SqlErrorInfo const& /*errorInfo*/, std::source_location /*sourceLocation*/) override
        {
            throw std::runtime_error { "logger failure" };
        }
    };
    auto logger = ThrowingLogger {};
    auto* const previous = &SqlLogger::GetLogger();
    SqlLogger::SetLogger(logger);

    auto connection = SqlConnection { std::nullopt };
    auto const connected = connection.Connect(SqlConnectionDataSource {
        .datasource = "LightweightNoSuchDSN",
        .username = "user",
        .password = "password",
        .timeout = std::chrono::seconds { 1 },
    });
    SqlLogger::SetLogger(*previous);

    CHECK_FALSE(connected);
}
