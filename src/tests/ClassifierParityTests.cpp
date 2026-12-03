// SPDX-License-Identifier: Apache-2.0
//
// Every error classifier the library has, compared on the two SQLite paths: the same failure provoked through the
// ODBC SQLite driver and through the native driver must classify the same. Built only with both drivers enabled.

#include "CrossDriverSupport.hpp"

#include <Lightweight/Driver/Dispatch.hpp>
#include <Lightweight/SqlConnectInfo.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlError.hpp>
#include <Lightweight/SqlErrorDetection.hpp>
#include <Lightweight/SqlRetryPolicy.hpp>
#include <Lightweight/SqlServerType.hpp>
#include <Lightweight/SqlStatement.hpp>
#include <Lightweight/SqlTransaction.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

using namespace Lightweight;

namespace
{

/// Every classifier the library has, as one comparable value.
struct Classification
{
    bool unique = false;
    bool foreignKey = false;
    bool tableNotFound = false;
    bool tableExists = false;
    bool transient = false;
    bool queryTimeout = false;
    bool bindClass = false;
    bool notSupported = false;
    SqlErrorTransience retry = SqlErrorTransience::Permanent;

    bool operator==(Classification const&) const = default;
};

/// @param error The failure to classify.
/// @return The answer of every classifier for @p error, as the SQLite dialect asks them.
Classification Classify(SqlErrorInfo const& error)
{
    constexpr auto sqlite = SqlServerType::SQLITE;
    return {
        .unique = IsUniqueConstraintViolation(error, sqlite),
        .foreignKey = IsForeignKeyViolation(error, sqlite),
        .tableNotFound = IsTableNotFoundError(error, sqlite),
        .tableExists = IsTableAlreadyExistsError(error, sqlite),
        .transient = IsTransientError(error),
        .queryTimeout = IsQueryTimeoutError(error),
        .bindClass = IsBindClassError(error),
        .notSupported = IsNotSupportedByDriverError(error),
        .retry = SqlRetryPolicy::For(sqlite).Classifier().Classify(error),
    };
}

/// One way to make a statement fail.
struct Failure
{
    /// What the row provokes.
    std::string_view name;
    /// Statements run first.
    std::vector<std::string_view> setup;
    /// The statement that fails.
    std::string_view failing;
    /// The SQLSTATE the native driver reports.
    std::string_view nativeSqlState;
    /// What every classifier must answer on both paths. NOT NULL and CHECK violations have no classifier in the
    /// library, so they are expected to be recognised by none.
    Classification expected;
};

/// Runs @p setup then @p failing through @p connection.
/// @param connection The connection to run on.
/// @param setup The statements run first.
/// @param failing The statement that must throw.
/// @return The caught exception's info.
SqlErrorInfo Provoke(SqlConnection& connection, std::span<std::string_view const> setup, std::string_view failing)
{
    auto stmt = SqlStatement { connection };
    for (auto const sql: setup)
        (void) stmt.ExecuteDirect(sql);
    try
    {
        (void) stmt.ExecuteDirect(failing);
    }
    catch (SqlException const& e)
    {
        return e.info();
    }
    FAIL("the failing statement did not throw: " << failing);
    return {};
}

/// @param failure The row to provoke.
/// @param driver The driver to provoke it through, on a fresh database file removed before returning.
/// @return The caught error.
SqlErrorInfo ProvokeThrough(SqlDriverId driver, Failure const& failure)
{
    auto const file = TemporaryDatabase {};
    auto connection = file.Open(driver);
    return Provoke(connection, failure.setup, failure.failing);
}

SqlErrorInfo ProvokeThroughOdbc(Failure const& failure)
{
    return ProvokeThrough(SqlDriverId::Odbc, failure);
}

SqlErrorInfo ProvokeThroughNative(Failure const& failure)
{
    return ProvokeThrough(SqlDriverId::Sqlite3, failure);
}

// clang-format off
inline const std::array<Failure, 9> Failures {
    Failure { .name = "unique", .setup = { "CREATE TABLE t(a INTEGER UNIQUE)", "INSERT INTO t VALUES (1)" }, .failing = "INSERT INTO t VALUES (1)", .nativeSqlState = "23505", .expected = { .unique = true } },
    Failure { .name = "primary key", .setup = { "CREATE TABLE t(a INTEGER PRIMARY KEY)", "INSERT INTO t VALUES (1)" }, .failing = "INSERT INTO t VALUES (1)", .nativeSqlState = "23505", .expected = { .unique = true } },
    Failure { .name = "foreign key", .setup = { "PRAGMA foreign_keys = ON", "CREATE TABLE p(a INTEGER PRIMARY KEY)", "CREATE TABLE c(a INTEGER REFERENCES p(a))" }, .failing = "INSERT INTO c VALUES (7)", .nativeSqlState = "23503", .expected = { .foreignKey = true } },
    Failure { .name = "not null", .setup = { "CREATE TABLE t(a INTEGER NOT NULL)" }, .failing = "INSERT INTO t VALUES (NULL)", .nativeSqlState = "23502", .expected = {} },
    Failure { .name = "check", .setup = { "CREATE TABLE t(a INTEGER CHECK (a > 0))" }, .failing = "INSERT INTO t VALUES (0)", .nativeSqlState = "23514", .expected = {} },
    Failure { .name = "table missing", .setup = {}, .failing = "SELECT a FROM missing", .nativeSqlState = "42S02", .expected = { .tableNotFound = true } },
    Failure { .name = "column missing", .setup = { "CREATE TABLE t(a INTEGER)" }, .failing = "SELECT nope FROM t", .nativeSqlState = "42S22", .expected = {} },
    Failure { .name = "table exists", .setup = { "CREATE TABLE t(a INTEGER)" }, .failing = "CREATE TABLE t(a INTEGER)", .nativeSqlState = "42S01", .expected = { .tableExists = true } },
    Failure { .name = "syntax", .setup = {}, .failing = "SELEC 1", .nativeSqlState = "42000", .expected = {} },
};
// clang-format on

} // namespace

TEST_CASE("ClassifierParity: the same failure classifies the same on both SQLite paths", "[ClassifierParity]")
{
    for (auto const& failure: Failures)
    {
        INFO(failure.name);
        auto const viaOdbc = ProvokeThroughOdbc(failure);
        auto const viaNative = ProvokeThroughNative(failure);
        INFO("odbc: " << viaOdbc.sqlState << " " << viaOdbc.nativeErrorCode << " " << viaOdbc.message);
        INFO("native: " << viaNative.sqlState << " " << viaNative.nativeErrorCode << " " << viaNative.message);
        CHECK(viaNative.sqlState == failure.nativeSqlState);
        CHECK(Classify(viaNative) == failure.expected);
        CHECK(Classify(viaOdbc) == failure.expected);
    }
}

TEST_CASE("ClassifierParity: a locked database is a retryable failure on both SQLite paths", "[ClassifierParity]")
{
    for (auto const driver: { SqlDriverId::Odbc, SqlDriverId::Sqlite3 })
    {
        INFO(Driver::NameOf(driver));
        auto const file = TemporaryDatabase { "CREATE TABLE t(a INTEGER)" };
        auto holder = file.Open(driver, SqliteConnectionSettings { .busyTimeout = std::chrono::milliseconds { 0 } });
        auto blocked = file.Open(driver, SqliteConnectionSettings { .busyTimeout = std::chrono::milliseconds { 0 } });
        auto stmt = SqlStatement { blocked };
        stmt.Prepare("INSERT INTO t VALUES (2)");
        auto error = std::optional<SqlErrorInfo> {};
        {
            auto transaction = SqlTransaction { holder, SqlTransactionMode::ROLLBACK };
            (void) SqlStatement { holder }.ExecuteDirect("INSERT INTO t VALUES (1)");
            try
            {
                (void) stmt.Execute();
            }
            catch (SqlException const& e)
            {
                error = e.info();
            }
            transaction.Commit();
        }
        REQUIRE(error.has_value());
        auto const caught = error.value_or(SqlErrorInfo {}); // REQUIRE above stops the test when it is empty
        INFO("state " << caught.sqlState << " code " << caught.nativeErrorCode << " message " << caught.message);
        CHECK(IsTransientError(caught));
        CHECK(SqlRetryPolicy::For(SqlServerType::SQLITE).Classifier().Classify(caught) == SqlErrorTransience::Transient);
        CHECK_FALSE(IsQueryTimeoutError(caught));
        if (driver == SqlDriverId::Sqlite3)
        {
            CHECK(caught.sqlState == "40001");
            CHECK((caught.nativeErrorCode & 0xFF) == 5);
        }
        auto cursor = stmt.Execute();
        CHECK(cursor.NumRowsAffected() == 1);
    }
}

// The ODBC SQLite driver cannot provoke SQLITE_LOCKED this way: it reads a result set ahead, so no statement is
// left mid-flight to lock the table and the DROP succeeds. What it reports for the condition is its generic
// SQLSTATE with SQLite's own message and the primary code, which the second error below spells out literally.
TEST_CASE("ClassifierParity: a table locked by an open cursor of its own connection classifies the same",
          "[ClassifierParity]")
{
    auto const file = TemporaryDatabase { "CREATE TABLE t(a INTEGER); INSERT INTO t VALUES (1); INSERT INTO t VALUES (2)" };
    auto connection = file.Open(SqlDriverId::Sqlite3);
    auto reader = SqlStatement { connection };
    auto cursor = reader.ExecuteDirect("SELECT a FROM t");
    REQUIRE(cursor.FetchRow()); // the SELECT is mid-flight: the table is read-locked
    auto error = std::optional<SqlErrorInfo> {};
    try
    {
        (void) SqlStatement { connection }.ExecuteDirect("DROP TABLE t");
    }
    catch (SqlException const& e)
    {
        error = e.info();
    }
    REQUIRE(error.has_value());
    auto const caught = error.value_or(SqlErrorInfo {}); // REQUIRE above stops the test when it is empty
    INFO("state " << caught.sqlState << " code " << caught.nativeErrorCode << " message " << caught.message);
    CHECK(caught.sqlState == "40001");

    auto const asOdbcReportsIt =
        SqlErrorInfo { .nativeErrorCode = 6, .sqlState = "HY000", .message = "database table is locked (6)" };
    auto const expected = Classification { .transient = true, .retry = SqlErrorTransience::Transient };
    CHECK(Classify(caught) == expected);
    CHECK(Classify(asOdbcReportsIt) == expected);
}

namespace
{

/// Begins a SqlTransaction through @p driver, makes SQLite roll it back by itself with an ON CONFLICT ROLLBACK
/// violation, then commits.
/// @param driver The driver to run through, on a fresh database file removed before returning.
/// @return The failure the commit reported.
SqlErrorInfo CommitAfterAutomaticRollback(SqlDriverId driver)
{
    auto const file = TemporaryDatabase { R"(CREATE TABLE "t"("id" INTEGER, "k" INTEGER UNIQUE ON CONFLICT ROLLBACK))" };
    auto connection = file.Open(driver);
    auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
    (void) SqlStatement { connection }.ExecuteDirect(R"(INSERT INTO "t" VALUES (1, 1))");
    // The violation SQLite answers with the rollback; what is classified is the commit's failure after it.
    CHECK_THROWS_AS(SqlStatement { connection }.ExecuteDirect(R"(INSERT INTO "t" VALUES (2, 1))"), SqlException);
    CHECK_FALSE(transaction.TryCommit());
    return transaction.LastError().value_or(SqlErrorInfo {});
}

} // namespace

// A commit after SQLite rolled the transaction back by itself must not be taken for transient on one SQLite path and for
// permanent on the other: a retry policy wrapping the transaction would redo it on one path only.
TEST_CASE("ClassifierParity: a commit after SQLite rolled the transaction back by itself", "[ClassifierParity]")
{
    auto const viaOdbc = CommitAfterAutomaticRollback(SqlDriverId::Odbc);
    auto const viaNative = CommitAfterAutomaticRollback(SqlDriverId::Sqlite3);
    INFO("odbc: '" << viaOdbc.sqlState << "' " << viaOdbc.nativeErrorCode << " " << viaOdbc.message);
    INFO("native: '" << viaNative.sqlState << "' " << viaNative.nativeErrorCode << " " << viaNative.message);
    auto const retry = [](SqlErrorInfo const& error) {
        return SqlRetryPolicy::For(SqlServerType::SQLITE).Classifier().Classify(error);
    };
    // An empty ODBC error would make both parity checks below pass whatever the native path reports.
    CHECK_FALSE(viaOdbc.sqlState.empty());
    CheckWindowsMeasuredOdbcOutcome(
        "the SQLSTATE of a commit after an automatic rollback through ODBC", viaOdbc.sqlState, "HY000");
    CHECK(viaNative.sqlState == "25000"); // Decision 14: the ODBC path takes it as permanent, so the native one does
    CHECK_FALSE(IsTransientError(viaNative));
    CHECK(IsTransientError(viaNative) == IsTransientError(viaOdbc));
    CHECK(retry(viaNative) == retry(viaOdbc));
}
