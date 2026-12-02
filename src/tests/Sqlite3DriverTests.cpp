// SPDX-License-Identifier: Apache-2.0
//
// Tests of the native SQLite3 driver (Driver/Sqlite3/), built only when LIGHTWEIGHT_DRIVERS contains SQLITE3.

#include "CapturingWarningLogger.hpp"
#include "FastPathSupport.hpp"
#include "UniqueTempPath.hpp"
#include "Utils.hpp"

#include <Lightweight/DataBinder/BasicStringBinder.hpp>
#include <Lightweight/DataBinder/Core.hpp>
#include <Lightweight/DataBinder/Primitives.hpp>
#include <Lightweight/DataBinder/SqlBinary.hpp>
#include <Lightweight/DataBinder/SqlDateTime.hpp>
#include <Lightweight/DataBinder/SqlDynamicBinary.hpp>
#include <Lightweight/DataBinder/SqlDynamicString.hpp>
#include <Lightweight/DataBinder/SqlFixedString.hpp>
#include <Lightweight/DataBinder/SqlNullValue.hpp>
#include <Lightweight/DataBinder/SqlText.hpp>
#include <Lightweight/DataBinder/SqlVariant.hpp>
#include <Lightweight/DataBinder/StdOptional.hpp>
#include <Lightweight/DataBinder/StdString.hpp>
#include <Lightweight/DataBinder/UnicodeConverter.hpp>
#include <Lightweight/DataMapper/DataMapper.hpp>
#include <Lightweight/Driver/Concept.hpp>
#include <Lightweight/Driver/Dispatch.hpp>
#include <Lightweight/Driver/Sqlite3/Connection.hpp>
#include <Lightweight/Driver/Sqlite3/Diagnostics.hpp>
#include <Lightweight/Driver/Sqlite3/Handles.hpp>
#include <Lightweight/Driver/Sqlite3/Statement.hpp>
#include <Lightweight/SqlConnectInfo.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlError.hpp>
#include <Lightweight/SqlErrorDetection.hpp>
#include <Lightweight/SqlLogger.hpp>
#include <Lightweight/SqlPreparedStatementCache.hpp>
#include <Lightweight/SqlQueryFormatter.hpp>
#include <Lightweight/SqlRetryPolicy.hpp>
#include <Lightweight/SqlServerType.hpp>
#include <Lightweight/SqlStatement.hpp>
#include <Lightweight/SqlTransaction.hpp>
#include <Lightweight/Utils.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_predicate.hpp>

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include <Lightweight/DataBinder/SqlRawColumn.hpp>
    #include <Lightweight/Driver/Odbc/Handles.hpp>
#endif

// Only when the test executable reaches the very SQLite instance the library uses (see src/tests/CMakeLists.txt).
#if defined(LIGHTWEIGHT_TEST_SHARES_SQLITE)
    #include <sqlite3.h>
#endif

#include <algorithm>
#include <array>
#include <cfloat>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace Lightweight;
using namespace std::string_view_literals;

namespace Sq = Lightweight::Driver::Sqlite3;

namespace
{

/// A native connection on a database (":memory:" by default) with one statement; closes both when destroyed.
struct NativeDb
{
    Sq::Connection connection {};
    Sq::Statement stmt {};

    explicit NativeDb(std::string database = ":memory:")
    {
        Sq::Allocate(connection);
        auto const connected =
            Sq::Connect(connection, SqliteConnectInfo { .database = std::move(database) }, std::source_location::current());
        auto const allocated = Sq::Allocate(connection, stmt);
        REQUIRE(connected.has_value());
        REQUIRE(Succeeded(allocated));
    }

    NativeDb(NativeDb const&) = delete;
    NativeDb(NativeDb&&) = delete;
    NativeDb& operator=(NativeDb const&) = delete;
    NativeDb& operator=(NativeDb&&) = delete;

    ~NativeDb()
    {
        Sq::Free(stmt);
        std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
    }

    /// Executes each argument, one statement each, on the statement.
    template <typename... Sql>
    void Direct(Sql const&... sql)
    {
        (Run(sql), ...);
    }

    /// Executes @p sql on the statement and requires it to succeed.
    void Run(std::string_view sql)
    {
        INFO(sql);
        auto const result = Sq::ExecuteDirect(stmt, sql, true);
        INFO(Sq::Diagnose(stmt).message);
        REQUIRE(Succeeded(result));
    }
};

/// A type whose binder exists for the native driver only, to pin what RegisterOutputColumn hands GetColumn.
struct NativeCounter
{
    std::int64_t value {};
    SqlServerType serverType {};
    std::string driverName {};
};

} // namespace

template <>
struct Lightweight::SqlDataBinder<NativeCounter>
{
    static SqlResult GetColumn(Sq::Statement& stmt,
                               SqlColumnIndex column,
                               NativeCounter* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb)
    {
        result->serverType = cb.ServerType();
        result->driverName = cb.DriverName();
        return Sq::ReadInt64(stmt, column, result->value, indicator);
    }
};

// The handle structs are plain data the tagged handles store verbatim: one pointer to driver-owned state.
static_assert(Lightweight::Driver::SqlDriverHandleStruct<Lightweight::Driver::Sqlite3::Statement>);
static_assert(Lightweight::Driver::SqlDriverHandleStruct<Lightweight::Driver::Sqlite3::Connection>);
static_assert(sizeof(Lightweight::Driver::Sqlite3::Statement) == sizeof(void*));
static_assert(std::to_underlying(Lightweight::SqlDriverId::Odbc) == 0
              && std::to_underlying(Lightweight::SqlDriverId::Sqlite3) == 1);

TEST_CASE("The linked SQLite is at least the supported minimum", "[Sqlite3Driver]")
{
    CHECK(Driver::Sqlite3::LibraryVersionNumber() >= 3'037'000);
    CHECK_FALSE(Driver::Sqlite3::LibraryVersion().empty());
}

TEST_CASE("SQLite result codes map onto real SQLSTATEs", "[Sqlite3Driver]")
{
    CHECK(Sq::SqlStateFromResultCode(2067, "UNIQUE constraint failed: T.c") == "23505");
    CHECK(Sq::SqlStateFromResultCode(1555, "UNIQUE constraint failed: T.id") == "23505");
    CHECK(Sq::SqlStateFromResultCode(787, "FOREIGN KEY constraint failed") == "23503");
    CHECK(Sq::SqlStateFromResultCode(1299, "NOT NULL constraint failed: T.c") == "23502");
    CHECK(Sq::SqlStateFromResultCode(275, "CHECK constraint failed: c") == "23514");
    CHECK(Sq::SqlStateFromResultCode(19, "constraint failed") == "23000");
    CHECK(Sq::SqlStateFromResultCode(5, "database is locked") == "40001");
    CHECK(Sq::SqlStateFromResultCode(517, "database is locked") == "40001");       // SQLITE_BUSY_SNAPSHOT
    CHECK(Sq::SqlStateFromResultCode(262, "database table is locked") == "40001"); // SQLITE_LOCKED_SHAREDCACHE
    CHECK(Sq::SqlStateFromResultCode(25, "column index out of range") == "07009");
    CHECK(Sq::SqlStateFromResultCode(1, "no such table: Missing") == "42S02");
    CHECK(Sq::SqlStateFromResultCode(1, "no such column: nope") == "42S22");
    CHECK(Sq::SqlStateFromResultCode(1, "table T already exists") == "42S01");
    CHECK(Sq::SqlStateFromResultCode(1, "near \"SELEC\": syntax error") == "42000");
    CHECK(Sq::SqlStateFromResultCode(14, "unable to open database file") == "HY000");
    CHECK(Sq::SqlStateFromResultCode(9999, "") == "HY000");
    CHECK(Sq::MakeErrorInfo(2067, "x").nativeErrorCode == 2067);
}

TEST_CASE("Sqlite3 connection: open, describe, close", "[Sqlite3Driver]")
{
    auto connection = Sq::Connection {};
    Sq::Allocate(connection);
    REQUIRE(Sq::IsAllocated(connection));
    CHECK_FALSE(Sq::IsAlive(connection));
    REQUIRE(Sq::Connect(connection, SqliteConnectInfo { .database = ":memory:" }, std::source_location::current()));
    CHECK(Sq::IsAlive(connection));
    CHECK(Sq::ServerName(connection) == "SQLite");
    CHECK(ServerTypeFromServerName(Sq::ServerName(connection)) == SqlServerType::SQLITE);
    CHECK(Sq::ServerVersion(connection) == Sq::LibraryVersion());
    CHECK(Sq::DatabaseName(connection) == ":memory:");
    std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
    CHECK(connection == Sq::Connection {});
    std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read); // closing nothing is safe
}

TEST_CASE("Sqlite3 connection: a failed open is reported and kept", "[Sqlite3Driver]")
{
    auto connection = Sq::Connection {};
    Sq::Allocate(connection);
    auto const missing = Utf8Path(std::filesystem::temp_directory_path() / "lightweight-no-such-dir" / "x.db");
    auto const opened = Sq::Connect(connection,
                                    SqliteConnectInfo { .database = missing, .flags = SqliteOpenFlags::ReadWrite },
                                    std::source_location::current());
    REQUIRE_FALSE(opened);
    CHECK(opened.error().nativeErrorCode == 14);
    CHECK(opened.error().sqlState == "HY000");
    CHECK_FALSE(opened.error().message.empty());
    CHECK(Sq::LastError(connection).nativeErrorCode == 14);
    CHECK_FALSE(Sq::IsAlive(connection));
    std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
}

TEST_CASE("Sqlite3 connection: transactions are BEGIN / COMMIT / ROLLBACK", "[Sqlite3Driver]")
{
    auto connection = Sq::Connection {};
    Sq::Allocate(connection);
    REQUIRE(Sq::Connect(connection, SqliteConnectInfo { .database = ":memory:" }, std::source_location::current()));
    CHECK_FALSE(Sq::TransactionActive(connection));
    CHECK(Succeeded(Sq::SetAutoCommit(connection, false)));
    CHECK(Sq::TransactionActive(connection));
    CHECK(Succeeded(Sq::SetAutoCommit(connection, false))); // already open: nothing to do
    CHECK(Succeeded(Sq::Commit(connection)));
    CHECK_FALSE(Sq::TransactionActive(connection));
    CHECK(Succeeded(Sq::Commit(connection))); // nothing open: success
    CHECK(Succeeded(Sq::SetAutoCommit(connection, false)));
    CHECK(Sq::RollbackOpenTransaction(connection));
    CHECK_FALSE(Sq::TransactionActive(connection));
    CHECK(Succeeded(Sq::SetIsolation(connection, SqlIsolationMode::ReadUncommitted)));
    CHECK(Succeeded(Sq::SetIsolation(connection, SqlIsolationMode::Serializable)));
    CHECK_FALSE(Succeeded(Sq::SetIsolation(connection, static_cast<SqlIsolationMode>(3))));
    CHECK(Sq::LastError(connection).sqlState == "HY024");
    std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
}

TEST_CASE("Sqlite3 connection: closing releases the database file", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("lightweight-sqlite3-driver-close", ".db");
    std::filesystem::remove(path);

    auto connection = Sq::Connection {};
    Sq::Allocate(connection);
    REQUIRE(Sq::Connect(connection, SqliteConnectInfo { .database = Utf8Path(path) }, std::source_location::current()));
    CHECK(Sq::DatabaseName(connection) == Utf8Path(path));
    CHECK(Sq::NativeHandle(connection) != nullptr);
    REQUIRE(Succeeded(Sq::SetAutoCommit(connection, false)));
    REQUIRE(Succeeded(Sq::SetAutoCommit(connection, true))); // COMMIT of the open transaction
    CHECK_FALSE(Sq::TransactionActive(connection));

    // Connecting again closes the previous database first, on the same state.
    REQUIRE(Sq::Connect(connection, SqliteConnectInfo { .database = Utf8Path(path) }, std::source_location::current()));
    CHECK(Sq::IsAlive(connection));

    std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
    CHECK(Sq::NativeHandle(connection) == nullptr);

    // On Windows a file cannot be deleted while a handle to it is open: deleting it proves nothing leaked.
    auto ec = std::error_code {};
    CHECK(std::filesystem::remove(path, ec));
    CHECK_FALSE(ec);
}

// It asks SQLite itself about the library's connection, so it is compiled only where the test shares the
// library's SQLite (LIGHTWEIGHT_TEST_SHARES_SQLITE, see src/tests/CMakeLists.txt).
#if defined(LIGHTWEIGHT_TEST_SHARES_SQLITE)
// IsPrivateInMemoryDatabase calls "file::memory:" without SqliteOpenFlags::Uri a file name. That holds for every
// SQLite build: one built with SQLITE_USE_URI would read the name as a URI on its own, so the driver hands it over
// as "./file::memory:". sqlite3_db_filename tells the two apart: empty for an in-memory database.
TEST_CASE("Sqlite3 connection: a file: name is a URI only with SqliteOpenFlags::Uri", "[Sqlite3Driver]")
{
    INFO(std::format("linked SQLite {}, SQLITE_USE_URI: {}", sqlite3_libversion(), sqlite3_compileoption_used("USE_URI")));
    auto connection = Sq::Connection {};
    Sq::Allocate(connection);

    auto const uriFlags = SqliteOpenFlags::ReadWrite | SqliteOpenFlags::Create | SqliteOpenFlags::Uri;
    REQUIRE(Sq::Connect(
        connection, SqliteConnectInfo { .database = "file::memory:", .flags = uriFlags }, std::source_location::current()));
    CHECK(std::string_view { sqlite3_db_filename(Sq::NativeHandle(connection), "main") }.empty()); // in memory
    std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);

    // Without the flag: a file of that name - or no database at all where the platform rejects the name (Windows).
    if (Sq::Connect(connection, SqliteConnectInfo { .database = "file::memory:" }, std::source_location::current()))
    {
        auto const fileName = std::string { sqlite3_db_filename(Sq::NativeHandle(connection), "main") };
        std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
        CHECK(fileName.ends_with("file::memory:"));
        auto ec = std::error_code {};
        std::filesystem::remove(std::filesystem::path { std::u8string { fileName.begin(), fileName.end() } }, ec);
    }
    else
        CHECK((Sq::LastError(connection).nativeErrorCode & 0xFF) == SQLITE_CANTOPEN);
}
#endif

TEST_CASE("Sqlite3 connection: transaction control on a connection that is not open", "[Sqlite3Driver]")
{
    auto connection = Sq::Connection {};
    CHECK_FALSE(Succeeded(Sq::SetAutoCommit(connection, false))); // no state at all
    Sq::Allocate(connection);
    CHECK_FALSE(Sq::TransactionActive(connection));
    // Allocated but never connected: no session, so an error with 08003, as ODBC reports it.
    CHECK_FALSE(Succeeded(Sq::Commit(connection)));
    CHECK(Sq::LastError(connection).sqlState == "08003");
    CHECK_FALSE(Succeeded(Sq::Rollback(connection)));
    CHECK_FALSE(Succeeded(Sq::SetAutoCommit(connection, true)));
    CHECK_FALSE(Succeeded(Sq::SetAutoCommit(connection, false)));
    CHECK(Sq::LastError(connection).sqlState == "08003");
    CHECK_FALSE(Sq::RollbackOpenTransaction(connection));
    CHECK(Sq::UserName(connection).empty());
    CHECK(Sq::DriverName(connection) == "sqlite3-native");
    CHECK(Sq::TransactionsAllowed(connection));
    std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
}

TEST_CASE("SQLite result codes: every row of the SQLSTATE table", "[Sqlite3Driver]")
{
    struct Row
    {
        int code;
        std::string_view message;
        std::string_view sqlState;
    };
    // One case per row of the table in Diagnostics.cpp, most specific first, with the literal SQLSTATE expected.
    auto const rows = std::array {
        Row { .code = 2067, .message = "UNIQUE constraint failed: t.a", .sqlState = "23505" },        // CONSTRAINT_UNIQUE
        Row { .code = 1555, .message = "UNIQUE constraint failed: t.id", .sqlState = "23505" },       // ..._PRIMARYKEY
        Row { .code = 2579, .message = "UNIQUE constraint failed: t.rowid", .sqlState = "23505" },    // ..._ROWID
        Row { .code = 787, .message = "FOREIGN KEY constraint failed", .sqlState = "23503" },         // ..._FOREIGNKEY
        Row { .code = 1299, .message = "NOT NULL constraint failed: t.a", .sqlState = "23502" },      // ..._NOTNULL
        Row { .code = 275, .message = "CHECK constraint failed: c", .sqlState = "23514" },            // ..._CHECK
        Row { .code = 1811, .message = "trigger raised", .sqlState = "23000" },                       // ..._TRIGGER
        Row { .code = 517, .message = "database is locked", .sqlState = "40001" },                    // BUSY_SNAPSHOT
        Row { .code = 262, .message = "database table is locked", .sqlState = "40001" },              // LOCKED_SHAREDCACHE
        Row { .code = 25, .message = "column index out of range", .sqlState = "07009" },              // RANGE
        Row { .code = 1032, .message = "attempt to write a readonly database", .sqlState = "25006" }, // READONLY_DBMOVED
        Row { .code = 7, .message = "out of memory", .sqlState = "HY001" },                           // NOMEM
        Row { .code = 9, .message = "interrupted", .sqlState = "HY008" },                             // INTERRUPT
        Row { .code = 266, .message = "disk I/O error", .sqlState = "58030" },                        // IOERR_READ
        Row { .code = 13, .message = "database or disk is full", .sqlState = "53100" },               // FULL
        Row { .code = 267, .message = "database disk image is malformed", .sqlState = "XX001" },      // CORRUPT_VTAB
        Row { .code = 26, .message = "file is not a database", .sqlState = "XX001" },                 // NOTADB
        Row { .code = 18, .message = "string or blob too big", .sqlState = "22001" },                 // TOOBIG
        Row { .code = 21, .message = "bad parameter or other API misuse", .sqlState = "HY010" },      // MISUSE
        Row { .code = 3, .message = "access permission denied", .sqlState = "42501" },                // PERM
        Row { .code = 279, .message = "authorization denied", .sqlState = "42501" },                  // AUTH_USER
        Row { .code = 1, .message = "no such table: Missing", .sqlState = "42S02" },                  // ERROR
        Row { .code = 1, .message = "no such column: nope", .sqlState = "42S22" },                    // ERROR
        Row { .code = 1, .message = "table t already exists", .sqlState = "42S01" },                  // ERROR
        Row { .code = 1, .message = "near \"SELEC\": syntax error", .sqlState = "42000" },            // ERROR
        Row { .code = 1, .message = "some other error", .sqlState = "HY000" },                        // no row matches
        Row { .code = 14, .message = "unable to open database file", .sqlState = "HY000" },           // no row matches
    };
    for (auto const& row: rows)
    {
        INFO(row.code << ": " << row.message);
        CHECK(Sq::SqlStateFromResultCode(row.code, row.message) == row.sqlState);
    }
}

TEST_CASE("Sqlite3 connection: invalid open flags are rejected before SQLite sees them", "[Sqlite3Driver]")
{
    auto const invalid = std::array {
        static_cast<SqliteOpenFlags>(0),
        SqliteOpenFlags::Create,
        SqliteOpenFlags::ReadOnly | SqliteOpenFlags::ReadWrite,
        SqliteOpenFlags::ReadOnly | SqliteOpenFlags::Create,
        SqliteOpenFlags::ReadWrite | static_cast<SqliteOpenFlags>(16),
    };
    for (auto const flags: invalid)
    {
        INFO(static_cast<int>(flags));
        auto connection = Sq::Connection {};
        Sq::Allocate(connection);
        auto const opened = Sq::Connect(
            connection, SqliteConnectInfo { .database = ":memory:", .flags = flags }, std::source_location::current());
        REQUIRE_FALSE(opened.has_value());
        CHECK(opened.error().sqlState == "HY024");
        CHECK(Sq::LastError(connection).sqlState == "HY024");
        CHECK_FALSE(Sq::IsAlive(connection));
        std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
    }
}

TEST_CASE("Sqlite3 connection: a failing transaction-control statement is kept in LastError", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("PRAGMA foreign_keys = ON",
              "CREATE TABLE parent(id INTEGER PRIMARY KEY)",
              "CREATE TABLE child(p INTEGER REFERENCES parent(id) DEFERRABLE INITIALLY DEFERRED)");
    REQUIRE(Succeeded(Sq::SetAutoCommit(db.connection, false)));
    db.Direct("INSERT INTO child VALUES (42)"); // deferred: fails only at COMMIT
    CHECK(Sq::Commit(db.connection) == SqlResult::Error);
    CHECK(Sq::LastError(db.connection).sqlState == "23503");
    CHECK(Sq::LastError(db.connection).nativeErrorCode == 787);
    CHECK(Sq::TransactionActive(db.connection)); // a failed COMMIT leaves the transaction open
    CHECK(Succeeded(Sq::Rollback(db.connection)));
    CHECK_FALSE(Sq::TransactionActive(db.connection));
}

TEST_CASE("Sqlite3 connection: a COMMIT that fails keeps the transaction begun, so it can be committed later",
          "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("PRAGMA foreign_keys = ON",
              "CREATE TABLE parent(id INTEGER PRIMARY KEY)",
              "CREATE TABLE child(p INTEGER REFERENCES parent(id) DEFERRABLE INITIALLY DEFERRED)");
    REQUIRE(Succeeded(Sq::SetAutoCommit(db.connection, false)));
    db.Direct("INSERT INTO child VALUES (42)");
    CHECK(Sq::Commit(db.connection) == SqlResult::Error); // the deferred foreign key fails it; still open
    db.Direct("INSERT INTO parent VALUES (42)");
    CHECK(Succeeded(Sq::Commit(db.connection)));
    CHECK_FALSE(Sq::TransactionActive(db.connection));
    db.Direct("SELECT count(*) FROM child");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto count = std::int64_t {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, count, &indicator)));
    CHECK(count == 1);
}

TEST_CASE("Sqlite3 connection: a commit after SQLite rolled the transaction back by itself fails with 25000",
          "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(id INTEGER, k INTEGER UNIQUE ON CONFLICT ROLLBACK)");
    auto const rollBackBySqlite = [&db] {
        REQUIRE(Succeeded(Sq::SetAutoCommit(db.connection, false)));
        db.Direct("INSERT INTO t VALUES (1, 1)");
        CHECK(Sq::ExecuteDirect(db.stmt, "INSERT INTO t VALUES (2, 1)", false) == SqlResult::Error);
        CHECK_FALSE(Sq::TransactionActive(db.connection)); // SQLite ended it
    };

    rollBackBySqlite();
    CHECK(Sq::Commit(db.connection) == SqlResult::Error);
    auto const error = Sq::LastError(db.connection);
    CHECK(error.sqlState == "25000");
    CHECK_FALSE(IsTransientError(error)); // as the ODBC path classifies its failed commit (Decision 14)
    // A commit retried after the failure fails again: only a rollback ends the transaction SQLite rolled back.
    CHECK(Sq::Commit(db.connection) == SqlResult::Error);
    CHECK(Sq::LastError(db.connection).sqlState == "25000");
    CHECK(Succeeded(Sq::Rollback(db.connection)));
    CHECK(Succeeded(Sq::Commit(db.connection))); // ended: nothing to commit
    // A new transaction on the same connection works.
    REQUIRE(Succeeded(Sq::SetAutoCommit(db.connection, false)));
    db.Direct("INSERT INTO t VALUES (5, 5)");
    CHECK(Succeeded(Sq::Commit(db.connection)));
    CHECK_FALSE(Sq::TransactionActive(db.connection));

    rollBackBySqlite();
    CHECK(Sq::SetAutoCommit(db.connection, true) == SqlResult::Error);
    CHECK(Sq::LastError(db.connection).sqlState == "25000");
    CHECK(Sq::SetAutoCommit(db.connection, true) == SqlResult::Error); // still begun
    CHECK(Succeeded(Sq::Rollback(db.connection)));

    rollBackBySqlite();
    CHECK(Succeeded(Sq::Rollback(db.connection))); // already rolled back: quietly nothing to do
    CHECK(Succeeded(Sq::Commit(db.connection)));

    rollBackBySqlite();
    CHECK(Sq::RollbackOpenTransaction(db.connection));
    CHECK(Succeeded(Sq::Commit(db.connection)));

    rollBackBySqlite();
    REQUIRE(Sq::Connect(db.connection, SqliteConnectInfo { .database = ":memory:" }, std::source_location::current()));
    CHECK(Succeeded(Sq::Commit(db.connection))); // a new session begins with no transaction
}

TEST_CASE("Sqlite3 connection: a transaction begun outside SetAutoCommit is adopted and committed", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER)", "BEGIN", "INSERT INTO t VALUES (1)");
    REQUIRE(Sq::TransactionActive(db.connection));
    REQUIRE(Succeeded(Sq::SetAutoCommit(db.connection, false))); // adopts the open transaction
    db.Direct("INSERT INTO t VALUES (2)");
    CHECK(Succeeded(Sq::Commit(db.connection)));
    CHECK_FALSE(Sq::TransactionActive(db.connection));
    db.Direct("SELECT count(*) FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto count = std::int64_t {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, count, &indicator)));
    CHECK(count == 2);
}

TEST_CASE("Native: a SqlTransaction whose transaction SQLite rolled back fails to commit and stores none of it",
          "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    (void) SqlStatement { connection }.ExecuteDirect(
        R"(CREATE TABLE t(id INTEGER, k INTEGER); CREATE TRIGGER refuse BEFORE INSERT ON t WHEN NEW.k < 0
           BEGIN SELECT RAISE(ROLLBACK, 'refused'); END;)");
    {
        auto transaction = SqlTransaction { connection };
        (void) SqlStatement { connection }.ExecuteDirect("INSERT INTO t VALUES (1, 1)");
        CHECK_THROWS_AS(SqlStatement { connection }.ExecuteDirect("INSERT INTO t VALUES (2, -1)"), SqlException);
        CHECK_THROWS_AS(transaction.Commit(), SqlTransactionException);
        CHECK(connection.LastError().sqlState == "25000");
    } // the destructor's rollback has nothing left to do and succeeds
    CHECK_FALSE(connection.TransactionActive());
    CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>("SELECT count(*) FROM t").value_or(-1) == 0);
    {
        auto transaction = SqlTransaction { connection }; // the connection is usable for the next transaction
        (void) SqlStatement { connection }.ExecuteDirect("INSERT INTO t VALUES (3, 3)");
        transaction.Commit();
    }
    CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>("SELECT count(*) FROM t").value_or(-1) == 1);
}

TEST_CASE("Sqlite3 connection: a database whose file name is not ASCII", "[Sqlite3Driver]")
{
    auto path = UniqueTempPath("lightweight");
    path += std::filesystem::path { u8"-ümläut-日本.db" }; // not ASCII, and unique to the run
    std::filesystem::remove(path);
    {
        auto db = NativeDb { Utf8Path(path) };
        db.Direct("CREATE TABLE t(a TEXT)", "INSERT INTO t VALUES ('x')", "SELECT a FROM t");
        REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
        auto text = std::string_view {};
        auto indicator = SqlIndicator {};
        REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, text, &indicator)));
        CHECK(text == "x");
    }
    CHECK(std::filesystem::exists(path)); // created under its real name, not a mis-decoded one
    auto ec = std::error_code {};
    CHECK(std::filesystem::remove(path, ec));
    CHECK_FALSE(ec);
}

TEST_CASE("Sqlite3 statement: the first row is not lost, rows come in order", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER, b TEXT)", "INSERT INTO t VALUES (1, 'one')", "INSERT INTO t VALUES (2, 'two')");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT a, b FROM t ORDER BY a", true)));
    auto columns = std::int16_t {};
    auto parameters = std::int16_t { -1 };
    REQUIRE(Succeeded(Sq::NumResultColumns(db.stmt, columns)));
    REQUIRE(Succeeded(Sq::NumParameters(db.stmt, parameters)));
    CHECK(columns == 2);
    CHECK(parameters == 0);
    REQUIRE(Sq::Execute(db.stmt) == SqlResult::Success);
    auto a = std::int64_t {};
    auto b = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, a, &indicator)));
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 2, b, &indicator)));
    CHECK(a == 1);
    CHECK(b == "one");
    CHECK(indicator == 3);
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, a, &indicator)));
    CHECK(a == 2);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
}

TEST_CASE("Sqlite3 statement: rows affected, NULL, out-of-range column", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER)", "INSERT INTO t VALUES (1)", "INSERT INTO t VALUES (NULL)");
    db.Direct("UPDATE t SET a = 7");
    auto affected = std::ptrdiff_t {};
    REQUIRE(Succeeded(Sq::NumRowsAffected(db.stmt, affected)));
    CHECK(affected == 2);
    db.Direct("SELECT NULL");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto value = std::int64_t { 42 };
    auto indicator = SqlIndicator {};
    CHECK(Sq::ReadInt64(db.stmt, 1, value, &indicator) == SqlResult::Success);
    CHECK(indicator == SqlNullData);
    CHECK(value == 42);
    CHECK(Sq::ReadInt64(db.stmt, 1, value, nullptr) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "22002");
    CHECK(Sq::ReadInt64(db.stmt, 2, value, &indicator) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07009");
    db.Direct("UPDATE t SET a = 8");
    CHECK(Sq::Fetch(db.stmt) == SqlResult::Error); // no result set
    CHECK(Sq::Diagnose(db.stmt).sqlState == "24000");
}

TEST_CASE("Driver dispatch: OpenCatalog on a native statement reports the not-supported error", "[DriverDispatch]")
{
    auto db = NativeDb {};
    auto const statement = Driver::StatementHandle { db.stmt }; // aliases db.stmt, which db frees
    for (auto const kind: { Driver::SqlCatalogRequest::Kind::Tables,
                            Driver::SqlCatalogRequest::Kind::Columns,
                            Driver::SqlCatalogRequest::Kind::PrimaryKeys,
                            Driver::SqlCatalogRequest::Kind::ForeignKeys,
                            Driver::SqlCatalogRequest::Kind::Statistics })
    {
        INFO(std::format("catalog function {}", std::to_underlying(kind)));
        auto const request = Driver::SqlCatalogRequest { .kind = kind,
                                                         .catalog = {},
                                                         .schema = {},
                                                         .table = "t",
                                                         .foreignCatalog = {},
                                                         .foreignSchema = {},
                                                         .foreignTable = {},
                                                         .uniqueOnly = false,
                                                         .wideText = true };
        CHECK(Driver::OpenCatalog(statement, request) == SqlResult::Error);
        auto const error = Driver::Diagnose(statement);
        CHECK(error.sqlState == "IM001");
        CHECK(error.nativeErrorCode == 0);
        CHECK(error.message == "catalog access is not supported by the SQLite3 driver");
    }
    auto const escape = Driver::SearchPatternEscape(Driver::ConnectionHandle { db.connection });
    REQUIRE_FALSE(escape.has_value());
    CHECK(escape.error().sqlState == "IM001");
    CHECK(escape.error().message == "catalog access is not supported by the SQLite3 driver");
    CHECK(Driver::CatalogColumnType(statement, -1) == SqlResultColumnType::Unknown);
}

TEST_CASE("Sqlite3 statement: the neutral description and text-parameter operations", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER, b TEXT)", "INSERT INTO t VALUES (1, 'one')");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT a, b, ?1 FROM t", true)));

    // The UTF-16 text parameter: lengthIndicator bytes of the text are bound.
    auto text = std::u16string { u"\u00e4\u00f6x" };
    auto length = static_cast<SqlIndicator>(2 * sizeof(char16_t)); // only the first two characters
    REQUIRE(Succeeded(Sq::BindUtf16TextParameter(db.stmt, 1, text.data(), 128, length)));
    REQUIRE(Sq::Execute(db.stmt) == SqlResult::Success);
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto echoed = std::u16string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText16(db.stmt, 3, echoed, &indicator)));
    CHECK(echoed == u"\u00e4\u00f6");

    // A negative length (ODBC's NULL or NUL-terminated markers) is refused, not bound as empty text.
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT a, b, ?1 FROM t", true)));
    auto nullLength = SqlNullData;
    CHECK(Sq::BindUtf16TextParameter(db.stmt, 1, text.data(), 128, nullLength) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "HY090");
    auto ntsLength = SqlIndicator { -3 };
    CHECK(Sq::BindUtf16TextParameter(db.stmt, 1, text.data(), 128, ntsLength) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "HY090");
    REQUIRE(Succeeded(Sq::BindUtf16TextParameter(db.stmt, 1, text.data(), 128, length)));
    REQUIRE(Sq::Execute(db.stmt) == SqlResult::Success);
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);

    // The column description: the type ColumnType reports, and no column size.
    auto description = Driver::SqlColumnDescription { .type = SqlResultColumnType::Unknown, .columnSize = 99 };
    REQUIRE(Succeeded(Sq::DescribeColumn(db.stmt, 1, description)));
    CHECK(description.type == Sq::ColumnType(db.stmt, 1).value_or(SqlResultColumnType::Unknown));
    CHECK(description.type != SqlResultColumnType::Unknown);
    CHECK(description.columnSize == 0);
    REQUIRE(Succeeded(Sq::DescribeColumn(db.stmt, 2, description)));
    CHECK(description.type == Sq::ColumnType(db.stmt, 2).value_or(SqlResultColumnType::Unknown));
    CHECK(Sq::DescribeColumn(db.stmt, 9, description) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07009");

    // No SQL type codes, the default bound size, no row arrays to reset.
    CHECK_FALSE(Sq::DescribeResultColumnSqlType(db.stmt, 1).has_value());
    CHECK(Sq::DeclaredBoundColumnSize(db.stmt, 2, SqlOutputColumnLength::Characters) == detail::DefaultBoundColumnSize);
    Sq::ResetRowArrayAttributes(db.stmt);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
}

TEST_CASE("Sqlite3 statement: write statements reference bound text, row statements copy it", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(b TEXT)");
    auto text = std::string { "before" };
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?)", true)));
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 1, text)));
    text[0] = 'X'; // changed between bind and Execute
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    text = "before";
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT b, ?1 FROM t", true)));
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 1, text)));
    text[0] = 'Y';
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto stored = std::string_view {};
    auto echoed = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, stored, &indicator)));
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 2, echoed, &indicator)));
    CHECK(stored == "Xefore"); // referenced: the write saw the caller's bytes at Execute()
    CHECK(echoed == "before"); // copied at bind: the row statement kept its own
}

// Review Focus 2
TEST_CASE("Sqlite3 statement: a row statement's parameter may die right after Execute", "[Sqlite3Driver]")
{
    auto const prefix = std::string_view { "a parameter longer than any small-string buffer: " };
    auto db = NativeDb {};
    db.Direct(
        "CREATE TABLE t(a INTEGER)", "INSERT INTO t VALUES (1)", "INSERT INTO t VALUES (2)", "INSERT INTO t VALUES (3)");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT a, ?1 || a, ?2 FROM t ORDER BY a", true)));
    {
        auto text = std::make_unique<std::string>(prefix);
        auto blob =
            std::make_unique<std::array<std::byte, 3>>(std::array { std::byte { 1 }, std::byte { 0 }, std::byte { 2 } });
        REQUIRE(Succeeded(Sq::BindText(db.stmt, 1, *text)));
        REQUIRE(Succeeded(Sq::BindBlob(db.stmt, 2, std::span<std::byte const> { *blob })));
        REQUIRE(Succeeded(Sq::Execute(db.stmt)));
        text.reset(); // freed while rows are still to come (ASan reports any read of it)
        blob.reset();
    }
    auto rows = 0;
    while (Sq::Fetch(db.stmt) == SqlResult::Success)
    {
        ++rows;
        auto a = std::int64_t {};
        auto echoed = std::string_view {};
        auto bytes = std::span<std::byte const> {};
        auto indicator = SqlIndicator {};
        REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, a, &indicator)));
        REQUIRE(Succeeded(Sq::ReadText(db.stmt, 2, echoed, &indicator)));
        CHECK(echoed == std::string { prefix } + std::to_string(a));
        REQUIRE(Succeeded(Sq::ReadBlob(db.stmt, 3, bytes, &indicator)));
        REQUIRE(bytes.size() == 3);
        CHECK(indicator == 3);
        CHECK(bytes[1] == std::byte { 0 });
        CHECK(bytes[2] == std::byte { 2 });
    }
    CHECK(rows == 3);
}

// A write statement keeps its bindings across executions, as on ODBC: executing it again writes the values bound,
// never NULLs; only a parameter that is not bound (since ResetParameters, here) is an error.
TEST_CASE("Sqlite3 statement: executing a write again without binding writes the values bound", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER)");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?)", true)));
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 5)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt))); // the binding stays
    REQUIRE(Succeeded(Sq::ResetParameters(db.stmt)));
    CHECK(Sq::Execute(db.stmt) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07002");
    CHECK(Sq::Diagnose(db.stmt).message
          == "parameters are not bound (parameter 1 has no value): bind every parameter before Execute()");
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 6)));
    CHECK(Succeeded(Sq::Execute(db.stmt))); // and the statement is usable again
    db.Direct("SELECT count(*), count(a), sum(a) FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto rows = std::int64_t {};
    auto nonNull = std::int64_t {};
    auto sum = std::int64_t {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, rows, &indicator)));
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 2, nonNull, &indicator)));
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 3, sum, &indicator)));
    CHECK(rows == 3);
    CHECK(nonNull == 3);
    CHECK(sum == 16);
}

TEST_CASE("Sqlite3 statement: empty text and blob are stored empty, not NULL", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(b TEXT, c BLOB)");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?, ?)", true)));
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 1, std::string_view {})));
    REQUIRE(Succeeded(Sq::BindBlob(db.stmt, 2, std::span<std::byte const> {})));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    db.Direct("SELECT quote(b), quote(c) FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto b = std::string_view {};
    auto c = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, b, &indicator)));
    CHECK(b == "''");
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 2, c, &indicator)));
    CHECK(c == "X''");
}

// Review Focus 4
TEST_CASE("Sqlite3 statement: embedded NULs and empty values keep their full length", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(id INTEGER, b TEXT, c BLOB)");
    auto const text = "a\0b\0"sv;
    auto const bytes = std::array { std::byte { 0 }, std::byte { 0xFF }, std::byte { 0 } };
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?, ?, ?)", true)));
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 1)));
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 2, text)));
    REQUIRE(Succeeded(Sq::BindBlob(db.stmt, 3, bytes)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 2)));
    REQUIRE(Succeeded(Sq::BindText16(db.stmt, 2, std::u16string_view {})));
    REQUIRE(Succeeded(Sq::BindNull(db.stmt, 3)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));

    db.Direct("SELECT b, c, length(CAST(b AS BLOB)), typeof(b) FROM t ORDER BY id");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto readText = std::string_view {};
    auto readBytes = std::span<std::byte const> {};
    auto length = std::int64_t {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, readText, &indicator)));
    CHECK(readText == text);
    CHECK(indicator == 4);
    REQUIRE(Succeeded(Sq::ReadBlob(db.stmt, 2, readBytes, &indicator)));
    CHECK(std::ranges::equal(readBytes, bytes));
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 3, length, &indicator)));
    CHECK(length == 4);

    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto type = std::string_view {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 4, type, &indicator)));
    CHECK(type == "text"); // empty UTF-16 text is empty text, not NULL
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, readText, &indicator)));
    CHECK(readText.empty());
    CHECK(indicator == 0);
    CHECK(Succeeded(Sq::ReadBlob(db.stmt, 2, readBytes, &indicator)));
    CHECK(indicator == SqlNullData);
}

TEST_CASE("Sqlite3 statement: UTF-16 text and floating point round-trip", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(b TEXT, d REAL)");
    auto const text = std::u16string_view { u"Grüße 日本" };
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?, ?)", true)));
    REQUIRE(Succeeded(Sq::BindText16(db.stmt, 1, text)));
    REQUIRE(Succeeded(Sq::BindDouble(db.stmt, 2, 2.5)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    db.Direct("SELECT b, d FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto utf16 = std::u16string_view {};
    auto value = double {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText16(db.stmt, 1, utf16, &indicator)));
    CHECK(utf16 == text);
    CHECK(std::cmp_equal(indicator, text.size() * sizeof(char16_t)));
    auto utf8 = std::string_view {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, utf8, &indicator)));
    CHECK(utf8
          == "Gr\xC3\xBC\xC3\x9F"
             "e \xE6\x97\xA5\xE6\x9C\xAC");
    REQUIRE(Succeeded(Sq::ReadDouble(db.stmt, 2, value, &indicator)));
    CHECK(value == 2.5);
    CHECK(std::cmp_equal(indicator, sizeof(double)));
}

// Review Focus 7
TEST_CASE("Sqlite3 statement: a failed write keeps its bindings", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)", "INSERT INTO t VALUES (1, 'kept')");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?, ?)", true)));
    auto text = std::string { "rejected" };
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 1)));
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 2, text)));
    CHECK(Sq::Execute(db.stmt) == SqlResult::Error); // primary key violation
    CHECK(Sq::Diagnose(db.stmt).sqlState == "23505");
    CHECK(Sq::Execute(db.stmt) == SqlResult::Error); // still bound: the same 23505 again, as on ODBC
    CHECK(Sq::Diagnose(db.stmt).sqlState == "23505");
    CHECK(Sq::NativeHandle(db.stmt) != nullptr);
}

// Review Focus 3
TEST_CASE("Sqlite3 statement: a statement that failed executes again", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)", "INSERT INTO t VALUES (1, 'kept')");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?, ?)", true)));
    {
        auto text = std::make_unique<std::string>("rejected, and gone before the next execute");
        REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 1)));
        REQUIRE(Succeeded(Sq::BindText(db.stmt, 2, *text)));
        CHECK(Sq::Execute(db.stmt) == SqlResult::Error);
    } // the referenced text dies here: the failed Execute released it
    CHECK(Sq::Diagnose(db.stmt).sqlState == "23505");
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 2)));
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 2, "accepted"sv)));
    CHECK(Sq::Execute(db.stmt) == SqlResult::Success);
    auto affected = std::ptrdiff_t {};
    REQUIRE(Succeeded(Sq::NumRowsAffected(db.stmt, affected)));
    CHECK(affected == 1);
    db.Direct("SELECT count(*) FROM t WHERE b IS NULL");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto nulls = std::int64_t { -1 };
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, nulls, &indicator)));
    CHECK(nulls == 0);
}

TEST_CASE("Sqlite3 statement: a statement allocated before the connection is open", "[Sqlite3Driver]")
{
    auto connection = Sq::Connection {};
    Sq::Allocate(connection);
    auto stmt = Sq::Statement {};
    REQUIRE(Succeeded(Sq::Allocate(connection, stmt)));
    CHECK(Sq::Prepare(stmt, "SELECT 1", true) == SqlResult::Error);
    CHECK(Sq::Diagnose(stmt).sqlState == "08003");
    REQUIRE(Sq::Connect(connection, SqliteConnectInfo { .database = ":memory:" }, std::source_location::current()));
    CHECK(Succeeded(Sq::Prepare(stmt, "SELECT 1", true))); // usable once the connection is open
    Sq::Free(stmt);
    std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
}

// The native driver's wait on a locked database is sqlite3_busy_timeout, which PRAGMA busy_timeout sets: the
// default is the ODBC path's (60 s), and a change applies at once, so nothing waits for the next connect.
TEST_CASE("Native: the busy timeout defaults to 60 s and a change applies at once", "[Sqlite3Driver][SqlConnection]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto const busyTimeout = [&] {
        return SqlStatement { connection }.ExecuteDirectScalar<std::int64_t>("PRAGMA busy_timeout").value_or(-1);
    };
    CHECK(busyTimeout() == SqliteBusyTimeoutDefault.count());
    auto const effect = connection.SetSqliteSettings({ .busyTimeout = std::chrono::milliseconds { 250 } });
    REQUIRE(effect.has_value());
    CHECK(effect.value_or(SqliteSettingsEffect::BusyTimeoutAtNextConnect) == SqliteSettingsEffect::Applied);
    CHECK(busyTimeout() == 250);
}

TEST_CASE("Sqlite3 connection: Disconnect of a connection that is not open keeps its statements", "[Sqlite3Driver]")
{
    auto connection = Sq::Connection {};
    Sq::Allocate(connection);
    auto stmt = Sq::Statement {};
    REQUIRE(Succeeded(Sq::Allocate(connection, stmt)));
    CHECK(Sq::Disconnect(connection) == SqlResult::Success); // nothing to end: no database is open
    REQUIRE(Sq::Connect(connection, SqliteConnectInfo { .database = ":memory:" }, std::source_location::current()));
    CHECK(Succeeded(Sq::Prepare(stmt, "SELECT 1", true))); // not orphaned by the Disconnect above

    // Disconnecting an open connection ends its session: the statement is orphaned.
    CHECK(Sq::Disconnect(connection) == SqlResult::Success);
    CHECK(Sq::Prepare(stmt, "SELECT 1", true) == SqlResult::Error);
    CHECK(Sq::Diagnose(stmt).sqlState == "08003");
    Sq::Free(stmt);
    std::ignore = Sq::Close(connection, Driver::CloseDiagnostic::Read);
}

TEST_CASE("Sqlite3 statement: Fail records a binder's own error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    CHECK(Sq::Fail(db.stmt, "22003", "numeric value out of range") == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "22003");
    CHECK(Sq::Diagnose(db.stmt).message == "numeric value out of range");
    CHECK(Sq::Diagnose(db.stmt).nativeErrorCode == 0);
}

TEST_CASE("Sqlite3 statement: registered readers fill bound targets on every row", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER)", "INSERT INTO t VALUES (10)", "INSERT INTO t VALUES (20)");
    auto target = std::int64_t {};
    auto indicator = SqlIndicator {};
    auto const reader = [](Sq::Statement& stmt, SqlColumnIndex column, void* out, SqlIndicator* ind) {
        return Sq::ReadInt64(stmt, column, *static_cast<std::int64_t*>(out), ind);
    };
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT a FROM t ORDER BY a", true)));
    REQUIRE(Succeeded(Sq::RegisterOutputReader(db.stmt, 1, reader, &target, &indicator)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    CHECK(target == 10);
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    CHECK(target == 20);
    REQUIRE(Succeeded(Sq::UnbindColumns(db.stmt)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    target = -1;
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    CHECK(target == -1);
}

TEST_CASE("Sqlite3 statement: RegisterOutputColumn reads through the type's GetColumn", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER, b INTEGER)", "INSERT INTO t VALUES (1, 100)", "INSERT INTO t VALUES (2, 200)");
    auto first = NativeCounter {};
    auto second = NativeCounter {};
    auto firstIndicator = SqlIndicator {};
    auto secondIndicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT a, b FROM t ORDER BY a", true)));
    REQUIRE(Succeeded(Sq::RegisterOutputColumn(db.stmt, 2, &first, &firstIndicator))); // replaced below
    REQUIRE(Succeeded(Sq::RegisterOutputColumn(db.stmt, 2, &second, &secondIndicator)));
    REQUIRE(Succeeded(Sq::RegisterOutputColumn(db.stmt, 1, &first, &firstIndicator)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    CHECK(first.value == 1);
    CHECK(second.value == 100);
    CHECK(firstIndicator == 8);
    CHECK(first.serverType == SqlServerType::SQLITE);
    CHECK(first.driverName == "sqlite3-native");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    CHECK(first.value == 2);
    CHECK(second.value == 200);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
}

TEST_CASE("Sqlite3 statement: a failing reader stops the row, which stays readable", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER, b INTEGER)", "INSERT INTO t VALUES (1, 2)");
    auto calls = 0;
    auto const failing = [](Sq::Statement& stmt, SqlColumnIndex /*column*/, void* out, SqlIndicator* /*ind*/) {
        ++*static_cast<int*>(out);
        return Sq::Fail(stmt, "22003", "numeric value out of range");
    };
    auto const counting = [](Sq::Statement& /*stmt*/, SqlColumnIndex /*column*/, void* out, SqlIndicator* /*ind*/) {
        ++*static_cast<int*>(out);
        return SqlResult::Success;
    };
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT a, b FROM t", true)));
    REQUIRE(Succeeded(Sq::RegisterOutputReader(db.stmt, 1, failing, &calls, nullptr)));
    REQUIRE(Succeeded(Sq::RegisterOutputReader(db.stmt, 2, counting, &calls, nullptr)));
    CHECK(Sq::RegisterOutputReader(db.stmt, 0, counting, &calls, nullptr) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07009");
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    CHECK(Sq::Fetch(db.stmt) == SqlResult::Error);
    CHECK(calls == 1); // the second reader did not run
    CHECK(Sq::Diagnose(db.stmt).sqlState == "22003");
    auto b = std::int64_t {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 2, b, &indicator)));
    CHECK(b == 2);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
}

TEST_CASE("Sqlite3 statement: a failure is the statement's own and does not disable it", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto other = Sq::Statement {};
    REQUIRE(Succeeded(Sq::Allocate(db.connection, other)));
    CHECK(Sq::Prepare(db.stmt, "SELEC 1", true) == SqlResult::Error);
    REQUIRE(Succeeded(Sq::ExecuteDirect(other, "SELECT 1", true))); // another statement succeeds in between
    CHECK(Sq::Diagnose(db.stmt).sqlState == "42000");
    CHECK(Sq::Diagnose(db.stmt).nativeErrorCode == 1);
    CHECK(Succeeded(Sq::Prepare(db.stmt, "SELECT 1", true)));
    Sq::Free(other);
}

TEST_CASE("Sqlite3 statement: one statement per prepared text, cursor and describe errors", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER, b VARCHAR(30))");
    CHECK(Sq::Prepare(db.stmt, "SELECT 1; SELECT 2", true) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "42000");
    CHECK(Sq::Diagnose(db.stmt).message == "Prepare() takes one statement");
    CHECK(Sq::NativeHandle(db.stmt) == nullptr);                                // nothing of the refused text stays prepared
    CHECK(Sq::Prepare(db.stmt, "SELECT 1; SELEC 2", true) == SqlResult::Error); // a broken one is a statement too
    CHECK(Sq::Diagnose(db.stmt).sqlState == "42000");
    CHECK(Sq::NativeHandle(db.stmt) == nullptr);
    CHECK(Succeeded(Sq::Prepare(db.stmt, "SELECT 1; ; -- a comment\n /* and another */ ;", true)));
    CHECK(Sq::NativeHandle(db.stmt) != nullptr);
    CHECK(Succeeded(Sq::Prepare(db.stmt, " ; ; SELECT 1", true))); // empty statements before it are no statement
    CHECK(Sq::NativeHandle(db.stmt) != nullptr);
    CHECK(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 1; -- a trailing comment", true)));
    CHECK(Succeeded(Sq::ExecuteDirect(db.stmt, " /* only a comment */ ", true)));
    CHECK(Sq::Execute(db.stmt) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "HY010");

    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT a, b, 1 + 1 FROM t WHERE a = ?", true)));
    auto parameters = std::int16_t {};
    REQUIRE(Succeeded(Sq::NumParameters(db.stmt, parameters)));
    CHECK(parameters == 1);
    CHECK(Sq::ColumnDeclaredType(db.stmt, 1) == "INTEGER");
    CHECK(Sq::ColumnDeclaredType(db.stmt, 2) == "VARCHAR(30)");
    CHECK(Sq::ColumnDeclaredType(db.stmt, 3).empty());
    CHECK(Sq::ColumnDeclaredType(db.stmt, 4).empty());
    auto value = std::int64_t {};
    auto indicator = SqlIndicator {};
    CHECK(Sq::ReadInt64(db.stmt, 1, value, &indicator) == SqlResult::Error); // not executed: no current row
    CHECK(Sq::Diagnose(db.stmt).sqlState == "24000");
    CHECK(Sq::Fetch(db.stmt) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "24000");
    CHECK(Sq::BindInt64(db.stmt, 2, 1) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07009");
    CHECK_FALSE(Sq::ColumnType(db.stmt, 4).has_value());
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07009");
    auto timeout = std::chrono::seconds { 5 };
    CHECK(Succeeded(Sq::SetQueryTimeout(db.stmt, std::chrono::seconds { 30 })));
    CHECK(Succeeded(Sq::QueryTimeout(db.stmt, timeout)));
    CHECK(timeout == std::chrono::seconds { 0 });
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);
}

TEST_CASE("Sqlite3 statement: column types follow the storage class of the row at hand", "[Sqlite3Driver]")
{
    struct Expected
    {
        SqlColumnIndex column;
        Sq::StorageClass storage;
        SqlResultColumnType type;
    };
    auto db = NativeDb {};
    db.Direct("SELECT 1, 1.5, 'x', x'00', NULL");
    auto const expectations = std::array {
        Expected { .column = 1, .storage = Sq::StorageClass::Integer, .type = SqlResultColumnType::BigInt },
        Expected { .column = 2, .storage = Sq::StorageClass::Float, .type = SqlResultColumnType::Double },
        Expected { .column = 3, .storage = Sq::StorageClass::Text, .type = SqlResultColumnType::VarChar },
        Expected { .column = 4, .storage = Sq::StorageClass::Blob, .type = SqlResultColumnType::VarBinary },
        Expected { .column = 5, .storage = Sq::StorageClass::Null, .type = SqlResultColumnType::Unknown },
    };
    for (auto const& expected: expectations)
    {
        INFO(expected.column);
        CHECK(Sq::ColumnStorageClass(db.stmt, expected.column) == expected.storage); // the pending row
        auto const columnType = Sq::ColumnType(db.stmt, expected.column);
        REQUIRE(columnType.has_value());
        CHECK(columnType.value_or(SqlResultColumnType::Guid) == expected.type);
    }
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    CHECK(Sq::ColumnStorageClass(db.stmt, 3) == Sq::StorageClass::Text);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
    CHECK(Sq::ColumnStorageClass(db.stmt, 3) == Sq::StorageClass::Null); // no row at hand
}

TEST_CASE("Sqlite3 statement: RequireSuccess throws as the library's policy says", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    CHECK_NOTHROW(Sq::RequireSuccess(db.stmt, SqlResult::Success, std::source_location::current()));
    CHECK(Sq::CheckResult(db.stmt, SqlResult::Success, std::source_location::current()).succeeded);
    auto const failed = Sq::CheckResult(db.stmt, SqlResult::Error, std::source_location::current());
    CHECK_FALSE(failed.succeeded);
    CHECK_FALSE(failed.injectedError.has_value());

    auto const prepared = Sq::Prepare(db.stmt, "SELECT * FROM missing", true);
    CHECK_THROWS_AS(Sq::RequireSuccess(db.stmt, prepared, std::source_location::current()), SqlException);
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT ?", true)));
    auto const bound = Sq::BindInt64(db.stmt, 2, 1);
    CHECK_THROWS_AS(Sq::RequireSuccess(db.stmt, bound, std::source_location::current()), std::invalid_argument);
}

TEST_CASE("Sqlite3 statement: allocating on another connection moves the statement there", "[Sqlite3Driver]")
{
    auto first = NativeDb {};
    auto second = NativeDb {};
    auto stmt = Sq::Statement {};
    REQUIRE(Succeeded(Sq::Allocate(first.connection, stmt)));
    REQUIRE(Succeeded(Sq::Prepare(stmt, "SELECT 1", true)));
    REQUIRE(Succeeded(Sq::Allocate(second.connection, stmt)));                // the same state, registered with the second
    CHECK(Sq::NativeHandle(stmt) == nullptr);                                 // its statement of the first one is finalized
    std::ignore = Sq::Close(first.connection, Driver::CloseDiagnostic::Read); // must not touch the moved statement
    CHECK(Succeeded(Sq::ExecuteDirect(stmt, "SELECT 2", true)));
    Sq::Free(stmt);
    CHECK(Sq::Allocate(Sq::Connection {}, stmt) == SqlResult::Error); // a connection without state
    CHECK(stmt == Sq::Statement {});
}

// Review Focus 5
TEST_CASE("Sqlite3: closing a connection releases the statements it still has", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("lightweight-close-with-statements", ".db");
    std::filesystem::remove(path);
    {
        auto db = NativeDb { Utf8Path(path) };
        db.Direct("CREATE TABLE t(a INTEGER)", "INSERT INTO t VALUES (1)");
        REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT a FROM t", true)));
        REQUIRE(Succeeded(Sq::Execute(db.stmt))); // a statement with an open result
        std::ignore = Sq::Close(db.connection, Driver::CloseDiagnostic::Read);
        CHECK(std::filesystem::remove(path));            // Windows: fails while any handle is open
        CHECK(Sq::Execute(db.stmt) == SqlResult::Error); // the orphaned statement is still valid memory
        CHECK(Sq::Diagnose(db.stmt).sqlState == "08003");
        Sq::DiscardResults(db.stmt);
    } // NativeDb's destructor frees the orphan
}

TEST_CASE("Sqlite3: every operation of an orphaned statement fails cleanly", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto target = std::int64_t {};
    auto indicator = SqlIndicator {};
    db.Direct("SELECT 1");
    auto const reader = [](Sq::Statement& stmt, SqlColumnIndex column, void* out, SqlIndicator* ind) {
        return Sq::ReadInt64(stmt, column, *static_cast<std::int64_t*>(out), ind);
    };
    REQUIRE(Succeeded(Sq::RegisterOutputReader(db.stmt, 1, reader, &target, &indicator)));

    SECTION("closed")
    {
        std::ignore = Sq::Close(db.connection, Driver::CloseDiagnostic::Read);
    }
    SECTION("connected again")
    {
        REQUIRE(Sq::Connect(db.connection, SqliteConnectInfo { .database = ":memory:" }, std::source_location::current()));
    }

    CHECK(Sq::NativeHandle(db.stmt) == nullptr);
    CHECK(Sq::ExpandedSql(db.stmt).empty());
    auto const requireNotOpen = [&](SqlResult result) {
        CHECK(result == SqlResult::Error);
        CHECK(Sq::Diagnose(db.stmt).sqlState == "08003");
    };
    auto count = std::int16_t {};
    auto rows = std::ptrdiff_t {};
    auto timeout = std::chrono::seconds {};
    auto text = std::string_view {};
    requireNotOpen(Sq::Prepare(db.stmt, "SELECT 1", true));
    requireNotOpen(Sq::Execute(db.stmt));
    requireNotOpen(Sq::ExecuteDirect(db.stmt, "SELECT 1", true));
    requireNotOpen(Sq::Fetch(db.stmt));
    requireNotOpen(Sq::MoreResults(db.stmt));
    requireNotOpen(Sq::UnbindColumns(db.stmt));
    requireNotOpen(Sq::ResetParameters(db.stmt));
    requireNotOpen(Sq::NumResultColumns(db.stmt, count));
    requireNotOpen(Sq::NumParameters(db.stmt, count));
    requireNotOpen(Sq::NumRowsAffected(db.stmt, rows));
    requireNotOpen(Sq::SetQueryTimeout(db.stmt, std::chrono::seconds { 1 }));
    requireNotOpen(Sq::QueryTimeout(db.stmt, timeout));
    requireNotOpen(Sq::BindInt64(db.stmt, 1, 1));
    requireNotOpen(Sq::ReadText(db.stmt, 1, text, &indicator));
    requireNotOpen(Sq::RegisterOutputReader(db.stmt, 1, reader, &target, &indicator));
    CHECK_FALSE(Sq::ColumnType(db.stmt, 1).has_value());
    CHECK(Sq::ColumnStorageClass(db.stmt, 1) == Sq::StorageClass::Null);
    CHECK(Sq::ColumnDeclaredType(db.stmt, 1).empty());
    Sq::CloseCursor(db.stmt);
    Sq::DiscardResults(db.stmt);
    Sq::ResetParameterArrays(db.stmt);
    Sq::Free(db.stmt); // and Free works on it
    CHECK(db.stmt == Sq::Statement {});
}

// Review Focus 7, revised by the caller contract of #718: a write statement references the bytes bound to it and keeps
// the binding across executions, on success and on failure, as an ODBC driver does; the caller keeps the value alive as
// long as the binding is executed. Binding one parameter again changes only that one (never a silent NULL in the other).
TEST_CASE("Sqlite3 statement: Execute keeps the referenced bindings on success and on failure", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)", "INSERT INTO t VALUES (1, 'kept')");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?, ?)", true)));

    auto const firstKey = std::int64_t { GENERATE(1, 2) }; // 1: primary key violation, 2: a successful insert
    INFO("first execute " << (firstKey == 1 ? "fails" : "succeeds"));
    auto const text = std::string { "referenced by every execute of the binding" };
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, firstKey)));
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 2, text)));
    CHECK(Succeeded(Sq::Execute(db.stmt)) == (firstKey == 2));
    CHECK(Sq::ExpandedSql(db.stmt).contains("referenced by every execute of the binding")); // still bound

    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 3))); // only parameter 1 is bound again
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    db.Direct("SELECT b FROM t WHERE a = 3");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto stored = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, stored, &indicator)));
    CHECK(stored == text);
}

TEST_CASE("Sqlite3 statement: every parameter must be bound, each counted once", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b TEXT)", "INSERT INTO t VALUES (1, 10, 'keep me')");
    auto const readRow = [&] {
        auto reader = Sq::Statement {};
        REQUIRE(Succeeded(Sq::Allocate(db.connection, reader)));
        REQUIRE(Succeeded(Sq::ExecuteDirect(reader, "SELECT a, b FROM t WHERE id = 1", true)));
        REQUIRE(Sq::Fetch(reader) == SqlResult::Success);
        auto a = std::int64_t {};
        auto b = std::string_view {};
        auto indicator = SqlIndicator {};
        REQUIRE(Succeeded(Sq::ReadInt64(reader, 1, a, &indicator)));
        REQUIRE(Succeeded(Sq::ReadText(reader, 2, b, &indicator)));
        auto result = std::pair { a, std::string { b } };
        Sq::Free(reader);
        return result;
    };

    // The ODBC loop idiom "bind all once, then rebind only what changes": the second iteration keeps b as bound.
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "UPDATE t SET a = ?, b = ? WHERE id = ?", true)));
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 11)));
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 2, "keep me"sv)));
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 3, 1)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 3, 1)));
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 12)));
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 13))); // the same index twice counts once
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    CHECK(readRow() == std::pair { std::int64_t { 13 }, std::string { "keep me" } });

    // ResetParameters forgets what was bound.
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 2, "changed"sv)));
    REQUIRE(Succeeded(Sq::ResetParameters(db.stmt)));
    CHECK(Sq::Execute(db.stmt) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).message.contains("parameter 1 has no value"));

    // Numbered parameters: ?3 alone is 3 parameters; the gaps must be bound too.
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "UPDATE t SET a = ?3 WHERE id = 1", true)));
    auto parameters = std::int16_t {};
    REQUIRE(Succeeded(Sq::NumParameters(db.stmt, parameters)));
    CHECK(parameters == 3);
    REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 3, 30)));
    CHECK(Sq::Execute(db.stmt) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).message.contains("parameter 1 has no value"));
    REQUIRE(Succeeded(Sq::BindNull(db.stmt, 1)));
    REQUIRE(Succeeded(Sq::BindNull(db.stmt, 2)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt))); // ?3 stayed bound through the failed Execute
    CHECK(readRow().first == 30);
}

TEST_CASE("Sqlite3 statement: a row statement needs its parameters bound once", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)");

    SECTION("SELECT: bound once, executed many times")
    {
        REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT ?1 + 1", true)));
        CHECK(Sq::Execute(db.stmt) == SqlResult::Error); // nothing bound yet: 07002, as on ODBC
        CHECK(Sq::Diagnose(db.stmt).sqlState == "07002");
        REQUIRE(Succeeded(Sq::BindInt64(db.stmt, 1, 41)));
        for (auto const run: { 1, 2 })
        {
            INFO(run);
            REQUIRE(Succeeded(Sq::Execute(db.stmt))); // the copied binding stays
            REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
            auto value = std::int64_t {};
            auto indicator = SqlIndicator {};
            REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, value, &indicator)));
            CHECK(value == 42);
        }
    }
    SECTION("INSERT ... RETURNING with nothing bound writes nothing")
    {
        REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t(b) VALUES (?) RETURNING a", true)));
        CHECK(Sq::Execute(db.stmt) == SqlResult::Error);
        CHECK(Sq::Diagnose(db.stmt).sqlState == "07002");
        db.Direct("SELECT count(*) FROM t");
        REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
        auto rows = std::int64_t { -1 };
        auto indicator = SqlIndicator {};
        REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, rows, &indicator)));
        CHECK(rows == 0);
    }
}

TEST_CASE("Sqlite3 statement: a SELECT reports no changed rows whatever another statement wrote", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER)", "INSERT INTO t VALUES (1)", "INSERT INTO t VALUES (2)");
    auto writer = Sq::Statement {};
    REQUIRE(Succeeded(Sq::Allocate(db.connection, writer)));
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT a FROM t", true))); // a cursor is open
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    REQUIRE(Succeeded(Sq::ExecuteDirect(writer, "UPDATE t SET a = a + 10", true)));
    auto affected = std::ptrdiff_t { -1 };
    REQUIRE(Succeeded(Sq::NumRowsAffected(writer, affected)));
    CHECK(affected == 2);
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::NoData); // completed after the other statement's write
    REQUIRE(Succeeded(Sq::NumRowsAffected(db.stmt, affected)));
    CHECK(affected == 0);
    Sq::Free(writer);
}

TEST_CASE("Sqlite3 statement: rows affected is never a stale count of an earlier statement", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER)", "INSERT INTO t VALUES (1)", "INSERT INTO t VALUES (2)");
    auto const requireAffected = [&](std::ptrdiff_t expected) {
        auto affected = std::ptrdiff_t { -1 };
        REQUIRE(Succeeded(Sq::NumRowsAffected(db.stmt, affected)));
        CHECK(affected == expected);
    };

    db.Direct("UPDATE t SET a = 7");
    requireAffected(2);
    db.Direct("CREATE INDEX i ON t(a)");
    requireAffected(0);

    db.Direct("UPDATE t SET a = 8");
    db.Direct("BEGIN");
    requireAffected(0);
    db.Direct("DELETE FROM t WHERE a = 8 AND rowid = 1");
    requireAffected(1);
    db.Direct("COMMIT");
    requireAffected(0);
    db.Direct("PRAGMA user_version = 3");
    requireAffected(0);

    db.Direct("UPDATE t SET a = 9");
    db.Direct("SELECT a FROM t");
    requireAffected(0);
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
    requireAffected(0); // completed, and changed nothing
}

TEST_CASE("Sqlite3 statement: rows affected of INSERT ... RETURNING is known when it completes", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY, b TEXT)",
              "INSERT INTO t(b) VALUES ('seed')",
              "UPDATE t SET b = 'none'"); // sqlite3_changes64 now reads 1
    auto affected = std::ptrdiff_t { -1 };

    SECTION("fetched to the end")
    {
        db.Direct("INSERT INTO t(b) VALUES ('x'), ('y') RETURNING a");
        REQUIRE(Succeeded(Sq::NumRowsAffected(db.stmt, affected)));
        CHECK(affected == 0); // written, but not reported before completion
        REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
        REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
        CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
        REQUIRE(Succeeded(Sq::NumRowsAffected(db.stmt, affected)));
        CHECK(affected == 2);
    }
    SECTION("cursor closed early")
    {
        db.Direct("INSERT INTO t(b) VALUES ('x'), ('y') RETURNING a");
        REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
        Sq::CloseCursor(db.stmt);
        REQUIRE(Succeeded(Sq::NumRowsAffected(db.stmt, affected)));
        CHECK(affected == 0); // never completed through the driver: not known
        db.Direct("SELECT count(*) FROM t");
        REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
        auto rows = std::int64_t {};
        auto indicator = SqlIndicator {};
        REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, rows, &indicator)));
        CHECK(rows == 3); // SQLite wrote both rows on the first step all the same
    }
}

TEST_CASE("Sqlite3 statement: a re-allocated statement keeps nothing of its former life", "[Sqlite3Driver]")
{
    auto first = NativeDb {};
    auto second = NativeDb {};
    auto stmt = Sq::Statement {};
    REQUIRE(Succeeded(Sq::Allocate(first.connection, stmt)));
    auto oldTarget = std::make_unique<NativeCounter>();
    auto oldIndicator = std::make_unique<SqlIndicator>(SqlIndicator { 77 });
    REQUIRE(Succeeded(Sq::Prepare(stmt, "SELECT ?", true)));
    REQUIRE(Succeeded(Sq::BindInt64(stmt, 1, 5)));
    REQUIRE(Succeeded(Sq::RegisterOutputColumn(stmt, 1, oldTarget.get(), oldIndicator.get())));
    REQUIRE(Succeeded(Sq::Execute(stmt))); // leaves a pending row
    CHECK(Sq::Fail(stmt, "22003", "an old error") == SqlResult::Error);

    REQUIRE(Succeeded(Sq::Allocate(second.connection, stmt)));
    CHECK(Sq::Diagnose(stmt).sqlState != "22003");
    CHECK(Sq::Diagnose(stmt).message.empty());
    REQUIRE(Succeeded(Sq::Prepare(stmt, "SELECT 1", true)));
    REQUIRE(Succeeded(Sq::Execute(stmt)));
    REQUIRE(Sq::Fetch(stmt) == SqlResult::Success);
    CHECK(oldTarget->value == 0); // the reader of the former statement is gone
    CHECK(*oldIndicator == 77);
    auto affected = std::ptrdiff_t { -1 };
    REQUIRE(Succeeded(Sq::NumRowsAffected(stmt, affected)));
    CHECK(affected == 0);
    Sq::Free(stmt);
}

TEST_CASE("Sqlite3 statement: more parameters than a 16-bit count can report are refused", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto const prepared = Sq::Prepare(db.stmt, "SELECT ?40000", true);
    auto const error = Sq::Diagnose(db.stmt);
    // SQLite's own limit (SQLITE_MAX_VARIABLE_NUMBER, 32766 by default) may already refuse the statement.
    if (error.message.contains("variable number must be between"))
        SKIP("this SQLite allows fewer than 40000 parameters: " << error.message);
    CHECK(prepared == SqlResult::Error);
    CHECK(error.sqlState == "HY000");
    CHECK(error.message.contains("32767"));
    CHECK(Sq::NativeHandle(db.stmt) == nullptr);
    auto count = std::int16_t { -1 };
    REQUIRE(Succeeded(Sq::NumParameters(db.stmt, count)));
    CHECK(count == 0); // never a wrapped, negative count
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT ?32767", true)));
    REQUIRE(Succeeded(Sq::NumParameters(db.stmt, count)));
    CHECK(count == 32767);
}

// A failed Execute of a write statement (a parameter missing) writes nothing and keeps the parameters that are bound,
// as every other return does: binding the missing one completes the binding.
TEST_CASE("Sqlite3 statement: an Execute refused for a missing parameter keeps the others", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a TEXT, b TEXT)");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?, ?)", true)));
    auto const text = std::string { "bound by reference, kept through the refused Execute" };
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 1, text)));
    CHECK(Sq::Execute(db.stmt) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07002");
    CHECK(Sq::Diagnose(db.stmt).message.contains("parameter 2 has no value"));
    CHECK(Sq::ExpandedSql(db.stmt).contains("kept through the refused Execute")); // parameter 1 is still bound

    auto const countRows = [&] {
        auto counter = Sq::Statement {};
        REQUIRE(Succeeded(Sq::Allocate(db.connection, counter)));
        REQUIRE(Succeeded(Sq::ExecuteDirect(counter, "SELECT count(*) FROM t", true)));
        REQUIRE(Sq::Fetch(counter) == SqlResult::Success);
        auto rows = std::int64_t { -1 };
        auto indicator = SqlIndicator {};
        REQUIRE(Succeeded(Sq::ReadInt64(counter, 1, rows, &indicator)));
        Sq::Free(counter);
        return rows;
    };
    CHECK(countRows() == 0); // nothing written

    REQUIRE(Succeeded(Sq::BindNull(db.stmt, 2)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    CHECK(countRows() == 1);
}

// Decision 13: one ExecuteDirect text may hold several statements; the first with result columns is the current
// result set, the rest of the text runs through MoreResults / DiscardResults / the next query.
TEST_CASE("Sqlite3 statement: several statements in one ExecuteDirect", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt,
                                        "CREATE TABLE t(a INTEGER); INSERT INTO t VALUES (1); INSERT INTO t VALUES (2); "
                                        "SELECT count(*) FROM t; INSERT INTO t VALUES (3)",
                                        true)));
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto count = std::int64_t {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, count, &indicator)));
    CHECK(count == 2);                                    // the statement after the SELECT has not run yet
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData); // runs it; no further result set
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT count(*) FROM t; INSERT INTO t VALUES (4)", true)));
    Sq::DiscardResults(db.stmt); // closing the cursor runs the rest
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT count(*) FROM t; INSERT INTO t VALUES (5)", true)));
    REQUIRE(
        Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT count(*) FROM t", true))); // a new query runs the pending tail first
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, count, &indicator)));
    CHECK(count == 5);
}

TEST_CASE("Sqlite3 statement: a failing statement in the middle stops the text", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY)");
    CHECK(Sq::ExecuteDirect(db.stmt, "INSERT INTO t VALUES (1); INSERT INTO t VALUES (1); INSERT INTO t VALUES (2)", true)
          == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "23505");
    db.Direct("SELECT count(*) FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto count = std::int64_t {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, count, &indicator)));
    CHECK(count == 1);
    CHECK(Sq::Prepare(db.stmt, "SELECT 1; SELECT 2", true) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "42000");
}

namespace
{

/// Fetches the one row of the current result set of @p stmt and returns its first column as an integer.
std::int64_t FetchSingleInt64(Sq::Statement& stmt)
{
    REQUIRE(Sq::Fetch(stmt) == SqlResult::Success);
    auto value = std::int64_t {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadInt64(stmt, 1, value, &indicator)));
    return value;
}

/// The number of rows of table @c t, counted on @p db's statement.
std::int64_t CountRowsOfT(NativeDb& db)
{
    db.Direct("SELECT count(*) FROM t");
    return FetchSingleInt64(db.stmt);
}

/// The change count @p stmt reports.
std::ptrdiff_t RowsAffected(Sq::Statement const& stmt)
{
    auto rows = std::ptrdiff_t { -1 };
    REQUIRE(Succeeded(Sq::NumRowsAffected(stmt, rows)));
    return rows;
}

} // namespace

TEST_CASE("Sqlite3 statement: each result set of a text is reached through MoreResults", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 1; SELECT 2", true)));
    CHECK(FetchSingleInt64(db.stmt) == 1);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::Success);
    CHECK(FetchSingleInt64(db.stmt) == 2);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData); // and again

    // A result set left unread is closed by MoreResults; an empty one is a result set as well.
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 1; SELECT 2 WHERE 0; SELECT 3", true)));
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::Success);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::Success);
    CHECK(FetchSingleInt64(db.stmt) == 3);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);
}

TEST_CASE("Sqlite3 statement: rows affected after a text is the last completed statement's", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER); INSERT INTO t VALUES (1), (2), (3); UPDATE t SET a = a + 1 WHERE a > 1");
    CHECK(RowsAffected(db.stmt) == 2);
    db.Direct("INSERT INTO t VALUES (4), (5); CREATE INDEX t_a ON t(a)");
    CHECK(RowsAffected(db.stmt) == 0); // the CREATE INDEX completed last
    db.Direct("DELETE FROM t WHERE a = 5; ; -- trailing\n");
    CHECK(RowsAffected(db.stmt) == 1); // trailing empty statements complete nothing

    REQUIRE(
        Succeeded(Sq::ExecuteDirect(db.stmt, "INSERT INTO t VALUES (7), (8); SELECT count(*) FROM t; DELETE FROM t", true)));
    CHECK(RowsAffected(db.stmt) == 2); // the INSERT; the SELECT has not completed
    CHECK(FetchSingleInt64(db.stmt) == 6);
    CHECK(Sq::Fetch(db.stmt) == SqlResult::NoData);
    CHECK(RowsAffected(db.stmt) == 0); // the SELECT completed: no change
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);
    CHECK(RowsAffected(db.stmt) == 6); // the DELETE

    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 1; INSERT INTO t VALUES (1), (2), (3); SELECT 2", true)));
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::Success);
    CHECK(RowsAffected(db.stmt) == 3); // the INSERT between the two result sets
}

TEST_CASE("Sqlite3 statement: a failure in the pending text surfaces from MoreResults", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY)", "INSERT INTO t VALUES (1)");
    REQUIRE(Succeeded(
        Sq::ExecuteDirect(db.stmt, "SELECT 1; INSERT INTO t VALUES (1); INSERT INTO t VALUES (2); SELECT 3", true)));
    CHECK(FetchSingleInt64(db.stmt) == 1);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "23505");
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData); // the text stopped at the failing statement
    CHECK(CountRowsOfT(db) == 1);                         // (2) was never inserted
}

TEST_CASE("Sqlite3 statement: DiscardResults drops a failure of the pending text", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY)", "INSERT INTO t VALUES (1)");
    REQUIRE(Succeeded(Sq::ExecuteDirect(
        db.stmt, "SELECT 1; INSERT INTO t VALUES (2); INSERT INTO t VALUES (1); INSERT INTO t VALUES (3)", true)));
    auto const before = Sq::Diagnose(db.stmt).sqlState;
    Sq::DiscardResults(db.stmt);
    CHECK(Sq::Diagnose(db.stmt).sqlState == before); // dropped: the statement reports what it reported before
    CHECK(before != "23505");
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);
    CHECK(CountRowsOfT(db) == 2); // (2) ran, the duplicate stopped the text before (3)
    db.Direct("INSERT INTO t VALUES (4)");
    CHECK(CountRowsOfT(db) == 3); // and the statement is usable
}

TEST_CASE("Sqlite3 statement: blanks, comments and bare semicolons between statements", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct(" ; -- a comment\n ; /* x */ CREATE TABLE t(a INTEGER) ;; /* y */ ;\n INSERT INTO t VALUES (1) ; -- end");
    CHECK(CountRowsOfT(db) == 1);
    db.Direct("; ;  -- nothing but a comment");
    CHECK(Sq::NativeHandle(db.stmt) == nullptr);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);

    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 1 ; /* between */ ; SELECT 2 ; -- after", true)));
    CHECK(FetchSingleInt64(db.stmt) == 1);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::Success);
    CHECK(FetchSingleInt64(db.stmt) == 2);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);
}

TEST_CASE("Sqlite3 statement: a text takes no parameters", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    CHECK(Sq::ExecuteDirect(db.stmt, "CREATE TABLE t(a INTEGER); INSERT INTO t VALUES (?); INSERT INTO t VALUES (2)", true)
          == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07002");
    CHECK(CountRowsOfT(db) == 0); // the table exists; nothing after the refused statement ran

    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 1; SELECT ?; INSERT INTO t VALUES (3)", true)));
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07002");
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);
    CHECK(CountRowsOfT(db) == 0);
}

TEST_CASE("Sqlite3 statement: Prepare runs a pending text first", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER)");
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 1; INSERT INTO t VALUES (1); SELECT 2", true)));
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT count(*) FROM t", true)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    CHECK(FetchSingleInt64(db.stmt) == 1);
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData); // nothing of the old text is pending any more
}

TEST_CASE("Sqlite3: a connection closed while a text is pending runs nothing of it", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("lightweight-close-with-pending-text", ".db");
    std::filesystem::remove(path);
    {
        auto db = NativeDb { Utf8Path(path) };
        db.Direct("CREATE TABLE t(a INTEGER)");
        REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 1; INSERT INTO t VALUES (1); SELECT 2", true)));

        SECTION("closed")
        {
            std::ignore = Sq::Close(db.connection, Driver::CloseDiagnostic::Read);
        }
        SECTION("connected again")
        {
            REQUIRE(
                Sq::Connect(db.connection, SqliteConnectInfo { .database = ":memory:" }, std::source_location::current()));
        }

        CHECK(Sq::NativeHandle(db.stmt) == nullptr);
        CHECK(Sq::MoreResults(db.stmt) == SqlResult::Error);
        CHECK(Sq::Diagnose(db.stmt).sqlState == "08003");
        CHECK(Sq::Fetch(db.stmt) == SqlResult::Error);
        CHECK(Sq::Diagnose(db.stmt).sqlState == "08003");
        Sq::DiscardResults(db.stmt);
        Sq::CloseCursor(db.stmt);
    } // NativeDb's destructor frees the orphan
    {
        auto db = NativeDb { Utf8Path(path) };
        CHECK(CountRowsOfT(db) == 0); // the pending INSERT never ran
    }
    std::filesystem::remove(path);
}

// A statement of a moved-from connection is abandoned when it is destroyed: its state may still be attached to the
// database the moved-to connection now owns, and the rest of its text must not run there.
TEST_CASE("Sqlite3: a statement of a moved-from connection runs nothing of its pending text", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    (void) SqlStatement { connection }.ExecuteDirect("CREATE TABLE t(a INTEGER)");
    auto movedTo = std::optional<SqlConnection> {};
    {
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect("SELECT 1; INSERT INTO t VALUES (1)"); // the INSERT is pending
        movedTo.emplace(std::move(connection));
    } // cursor and statement destroyed while the moved-to connection is open
    REQUIRE(movedTo.has_value());
    CHECK(SqlStatement { *movedTo }.ExecuteDirectScalar<int>("SELECT count(*) FROM t").value_or(-1) == 0);
}

TEST_CASE("Sqlite3 statement: a NUL in the SQL text is an error, not the end of the text", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER)");
    auto const requireNulRefused = [&](SqlResult result) {
        CHECK(result == SqlResult::Error);
        CHECK(Sq::Diagnose(db.stmt).sqlState == "42000");
        CHECK(Sq::Diagnose(db.stmt).message == "the SQL text holds a NUL character");
    };

    requireNulRefused(Sq::Prepare(db.stmt, "SELECT 1;\0SELECT 2"sv, true));
    CHECK(Sq::NativeHandle(db.stmt) == nullptr);
    requireNulRefused(Sq::Prepare(db.stmt, "SELECT 1\0"sv, true));
    requireNulRefused(Sq::Prepare(db.stmt, "\0SELECT 1"sv, true));

    // A text holding a NUL runs none of its statements, wherever the NUL is.
    requireNulRefused(Sq::ExecuteDirect(db.stmt, "INSERT INTO t VALUES (1);\0INSERT INTO t VALUES (2)"sv, true));
    requireNulRefused(Sq::ExecuteDirect(db.stmt, "SELECT 1; INSERT INTO t VALUES (3);\0INSERT INTO t VALUES (4)"sv, true));
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData); // nothing of the refused text is pending
    requireNulRefused(Sq::ExecuteDirect(db.stmt, "INSERT INTO t VALUES (5); \0"sv, true));       // after a blank
    requireNulRefused(Sq::ExecuteDirect(db.stmt, "INSERT INTO t VALUES (6); -- x\n\0"sv, true)); // after a comment
    requireNulRefused(Sq::ExecuteDirect(db.stmt, "INSERT INTO t VALUES (7)\0"sv, true));         // trailing
    requireNulRefused(Sq::ExecuteDirect(db.stmt, "INSERT INTO t VALUES ('a\0b')"sv, true));      // in a literal
    CHECK(Sq::NativeHandle(db.stmt) == nullptr);
    CHECK(CountRowsOfT(db) == 0);
}

TEST_CASE("Sqlite3 statement: rows affected does not carry over into a later text or statement", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER)");
    db.Direct("INSERT INTO t VALUES (1), (2), (3); SELECT 1");
    CHECK(RowsAffected(db.stmt) == 3); // the INSERT, the last completed statement
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    db.Direct(" ; -- nothing");
    CHECK(RowsAffected(db.stmt) == 0); // a text holding no statement completes nothing
    db.Direct("INSERT INTO t VALUES (4), (5)");
    CHECK(Sq::ExecuteDirect(db.stmt, "SELEC 1", true) == SqlResult::Error);
    CHECK(RowsAffected(db.stmt) == 0); // a failed text that completed nothing
    db.Direct("INSERT INTO t VALUES (6), (7)");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT count(*) FROM t", true)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    CHECK(RowsAffected(db.stmt) == 0); // a prepared statement starts from nothing either
    CHECK(FetchSingleInt64(db.stmt) == 7);
}

TEST_CASE("Sqlite3 statement: the pending tail is a copy of the text", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a TEXT)");
    auto const value = std::string(64, 'v'); // longer than any small-string buffer
    auto text = std::make_unique<std::string>("SELECT 1; INSERT INTO t VALUES ('" + value + "')");
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, *text, true)));
    std::ranges::fill(*text, 'Z');
    text.reset();
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);
    db.Direct("SELECT a FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto stored = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, stored, &indicator)));
    CHECK(stored == value);
}

TEST_CASE("Sqlite3 statement: rows affected after a failed text is its last completed statement's", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY)");
    CHECK(Sq::ExecuteDirect(db.stmt, "INSERT INTO t VALUES (1), (2); INSERT INTO t VALUES (1)", true) == SqlResult::Error);
    CHECK(RowsAffected(db.stmt) == 2);
}

// {{{ Leaf binders on the SQLite3 statement

namespace
{

/// A binder callback for the native driver: plans are stored, and run when the test says so; indicator and
/// staging storage come from deques, so what was handed out keeps its address.
struct TestBinderCallback final: SqlDataBinderCallback
{
    std::vector<std::function<void()>> postExecute;
    std::vector<std::function<void()>> postProcess;
    std::vector<SqlOutputColumnPreFetch> preFetch; // the native binders plan none (see RoundTripThroughBinder)
    std::deque<SqlIndicator> indicators;
    std::deque<std::vector<SqlIndicator>> indicatorArrays;
    std::deque<std::vector<std::byte>> staging;
    std::string driverName = "sqlite3-native";

    void PlanPostExecuteCallback(std::function<void()>&& callback) override
    {
        postExecute.push_back(std::move(callback));
    }

    void PlanPostProcessOutputColumn(std::function<void()>&& callback) override
    {
        postProcess.push_back(std::move(callback));
    }

    void PlanPreFetchOutputColumn(SqlOutputColumnPreFetch const& step) override
    {
        preFetch.push_back(step);
    }

    SqlIndicator* ProvideInputIndicator() override
    {
        return &indicators.emplace_back();
    }

    SqlIndicator* ProvideInputIndicators(size_t rowCount) override
    {
        return indicatorArrays.emplace_back(rowCount).data();
    }

    std::byte* ProvideBatchStagingBuffer(std::size_t byteCount) override
    {
        return staging.emplace_back(byteCount).data();
    }

    [[nodiscard]] SqlServerType ServerType() const noexcept override
    {
        return SqlServerType::SQLITE;
    }

    [[nodiscard]] std::string const& DriverName() const noexcept override
    {
        return driverName;
    }

    /// Runs and forgets the callbacks planned for after the execution.
    void RunPostExecute()
    {
        for (auto const& callback: std::exchange(postExecute, {}))
            callback();
    }

    /// Runs and forgets the callbacks planned for after a fetched row, as SqlStatement does per row.
    void RunPostProcess()
    {
        for (auto const& callback: std::exchange(postProcess, {}))
            callback();
    }
};

/// Stores @p value through its binder into a fresh one-column table and reads it back twice: through
/// GetColumn, and through OutputColumn registered before the execution. Returns the first.
template <typename T>
T RoundTripThroughBinder(NativeDb& db, T const& value)
{
    db.Direct("DROP TABLE IF EXISTS t", "CREATE TABLE t(c)");

    auto insertCallback = TestBinderCallback {};
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?)", true)));
    REQUIRE(Succeeded(SqlDataBinder<T>::InputParameter(db.stmt, 1, value, insertCallback)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    insertCallback.RunPostExecute();

    auto a = T {};
    auto aIndicator = SqlIndicator {};
    auto getCallback = TestBinderCallback {};
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT c FROM t", true)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    REQUIRE(Succeeded(SqlDataBinder<T>::GetColumn(db.stmt, 1, &a, &aIndicator, getCallback)));

    auto b = T {};
    auto bIndicator = SqlIndicator {};
    auto outputCallback = TestBinderCallback {};
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT c FROM t", true)));
    REQUIRE(Succeeded(SqlDataBinder<T>::OutputColumn(db.stmt, 1, &b, &bIndicator, outputCallback)));
    // The native binders plan no pre-fetch step: the reader they register fills the target afresh for every
    // row, so there is no bound buffer to restore between fetches (the ODBC binders' reason for one).
    CHECK(outputCallback.preFetch.empty());
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    outputCallback.RunPostProcess();

    CHECK(a == b);
    REQUIRE(Succeeded(Sq::UnbindColumns(db.stmt))); // the reader would outlive @c b
    Sq::CloseCursor(db.stmt);
    return a;
}

/// What GetColumn made of the single column of a SELECT.
template <typename T>
struct LiteralRead
{
    SqlResult result {};
    T value {};
    SqlIndicator indicator {};
    std::string sqlState;
};

/// Runs @p select, fetches its row and reads column 1 through SqlDataBinder<T>::GetColumn into a value
/// starting as @p initial; the SQLSTATE is recorded for an error.
template <typename T>
LiteralRead<T> ReadLiteral(NativeDb& db, std::string_view select, T initial = T {})
{
    db.Run(select);
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto read = LiteralRead<T> {};
    read.value = std::move(initial);
    auto callback = TestBinderCallback {};
    read.result = SqlDataBinder<T>::GetColumn(db.stmt, 1, &read.value, &read.indicator, callback);
    if (read.result == SqlResult::Error)
        read.sqlState = Sq::Diagnose(db.stmt).sqlState;
    return read;
}

/// Tells whether reading @p select as @p T fails with 22003.
template <typename T>
bool IsOutOfRange(NativeDb& db, std::string_view select)
{
    auto const read = ReadLiteral<T>(db, select);
    return read.result == SqlResult::Error && read.sqlState == "22003";
}

} // namespace

TEST_CASE("Sqlite3 binders: arithmetic types round-trip", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    CHECK(RoundTripThroughBinder(db, true) == true);
    CHECK(RoundTripThroughBinder(db, 'x') == 'x');
    CHECK(RoundTripThroughBinder(db, std::int8_t { -128 }) == -128);
    CHECK(RoundTripThroughBinder(db, std::uint16_t { 65535 }) == 65535);
    CHECK(RoundTripThroughBinder(db, (std::numeric_limits<std::int64_t>::min)())
          == (std::numeric_limits<std::int64_t>::min)());
    CHECK(RoundTripThroughBinder(db, (std::numeric_limits<std::uint64_t>::max)())
          == (std::numeric_limits<std::uint64_t>::max)());
    CHECK(RoundTripThroughBinder(db, 1.5F) == 1.5F);
    CHECK(RoundTripThroughBinder(db, 0.1) == 0.1);
    CHECK(RoundTripThroughBinder(db, std::optional<int> {}) == std::nullopt);
    CHECK(RoundTripThroughBinder(db, std::optional<int> { 42 }) == 42);
}

TEST_CASE("Sqlite3 binders: a stored integer too large for the target type is an error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("SELECT 70000");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto value = std::int16_t {};
    auto indicator = SqlIndicator {};
    auto callback = TestBinderCallback {};
    CHECK(SqlDataBinder<std::int16_t>::GetColumn(db.stmt, 1, &value, &indicator, callback) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "22003");
}

// A bound reader that fails makes Fetch fail with the reader's own diagnostic.
TEST_CASE("Sqlite3 binders: a conversion error in a bound column surfaces from Fetch", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("SELECT 70000");
    auto value = std::int16_t {};
    auto indicator = SqlIndicator {};
    auto callback = TestBinderCallback {};
    REQUIRE(Succeeded(SqlDataBinder<std::int16_t>::OutputColumn(db.stmt, 1, &value, &indicator, callback)));
    CHECK(Sq::Fetch(db.stmt) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "22003");
}

TEST_CASE("Sqlite3 binders: every integral width refuses a value outside its range, in both directions", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    // int8_t and uint32_t accept the form earlier versions stored through ODBC as well (see the next test): the
    // values outside both ranges are refused.
    CHECK(IsOutOfRange<std::int8_t>(db, "SELECT 256"));
    CHECK(IsOutOfRange<std::int8_t>(db, "SELECT -129"));
    CHECK(IsOutOfRange<std::uint8_t>(db, "SELECT 256"));
    CHECK(IsOutOfRange<std::uint8_t>(db, "SELECT -1"));
    CHECK(IsOutOfRange<std::int16_t>(db, "SELECT -32769"));
    CHECK(IsOutOfRange<std::uint16_t>(db, "SELECT 65536"));
    CHECK(IsOutOfRange<std::uint16_t>(db, "SELECT -1"));
    CHECK(IsOutOfRange<std::int32_t>(db, "SELECT 2147483648"));
    CHECK(IsOutOfRange<std::int32_t>(db, "SELECT -2147483649"));
    CHECK(IsOutOfRange<std::uint32_t>(db, "SELECT 4294967296"));
    CHECK(IsOutOfRange<std::uint32_t>(db, "SELECT -2147483649"));

    CHECK(ReadLiteral<std::int8_t>(db, "SELECT -128").value == -128);
    CHECK(ReadLiteral<std::uint8_t>(db, "SELECT 255").value == 255);
    CHECK(ReadLiteral<std::int32_t>(db, "SELECT -2147483648").value == (std::numeric_limits<std::int32_t>::min)());
    CHECK(ReadLiteral<std::uint32_t>(db, "SELECT 4294967295").value == (std::numeric_limits<std::uint32_t>::max)());
}

TEST_CASE("Sqlite3 binders: a 64-bit integer keeps its bit pattern, with no range check", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    REQUIRE(RoundTripThroughBinder(db, (std::numeric_limits<std::uint64_t>::max)())
            == (std::numeric_limits<std::uint64_t>::max)());
    auto const stored = ReadLiteral<std::int64_t>(db, "SELECT c FROM t");
    CHECK(stored.value == -1); // UINT64_MAX is stored as its two's-complement pattern
    CHECK(ReadLiteral<std::uint64_t>(db, "SELECT -1").value == (std::numeric_limits<std::uint64_t>::max)());
    CHECK(ReadLiteral<std::uint64_t>(db, "SELECT 9223372036854775807").value == 9223372036854775807ULL);
    CHECK(ReadLiteral<unsigned long long>(db, "SELECT -1").value == (std::numeric_limits<unsigned long long>::max)());
    CHECK(ReadLiteral<long long>(db, "SELECT -9223372036854775807").value == -9223372036854775807LL);
}

// The rows an older version stored through the SQLite ODBC driver, which did not convert SQL_C_STINYINT and
// SQL_C_ULONG over their range, read back as written: an int8_t -128..-1 stored as 128..255, a uint32_t above
// INT32_MAX stored as its negative 32-bit pattern. As the ODBC path reads them now.
TEST_CASE("Sqlite3 binders: int8_t and uint32_t read the rows earlier versions stored", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    CHECK(ReadLiteral<std::int8_t>(db, "SELECT 128").value == -128);
    CHECK(ReadLiteral<std::int8_t>(db, "SELECT 255").value == -1);
    CHECK(ReadLiteral<std::uint32_t>(db, "SELECT -1").value == (std::numeric_limits<std::uint32_t>::max)());
    CHECK(ReadLiteral<std::uint32_t>(db, "SELECT -2147483648").value == 2147483648U);
    // The true values are what the driver stores.
    CHECK(RoundTripThroughBinder(db, std::int8_t { -1 }) == -1);
    CHECK(RoundTripThroughBinder(db, (std::numeric_limits<std::uint32_t>::max)())
          == (std::numeric_limits<std::uint32_t>::max)());
    CHECK(ReadLiteral<std::int64_t>(db, "SELECT c FROM t").value == 4294967295LL);
}

// The rule of the ODBC path's bool read: 0 and 1, a real in [0, 2) as its integral part, anything else 22003; text
// reads as NULL (see SqlDataBinder<bool>).
TEST_CASE("Sqlite3 binders: bool reads 0 and 1, and refuses any other number", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    CHECK(ReadLiteral<bool>(db, "SELECT 1", false).value);
    CHECK_FALSE(ReadLiteral<bool>(db, "SELECT 0", true).value);
    CHECK(ReadLiteral<bool>(db, "SELECT 1.5", false).value);
    CHECK_FALSE(ReadLiteral<bool>(db, "SELECT 0.5", true).value);
    CHECK(IsOutOfRange<bool>(db, "SELECT 2"));
    CHECK(IsOutOfRange<bool>(db, "SELECT -1"));
    CHECK(IsOutOfRange<bool>(db, "SELECT 2.0"));
    CHECK(IsOutOfRange<bool>(db, "SELECT -0.5"));
    CHECK(ReadLiteral<bool>(db, "SELECT 'true'", true).indicator == SqlNullData);
    CHECK(RoundTripThroughBinder(db, false) == false);
    CHECK(RoundTripThroughBinder(db, true) == true);
}

TEST_CASE("Sqlite3 binders: char reads the first byte of the text, an empty text as NUL", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    CHECK(ReadLiteral<char>(db, "SELECT 'hello'", 'z').value == 'h');
    CHECK(ReadLiteral<char>(db, "SELECT ''", 'z').value == '\0');
    auto const read = ReadLiteral<char>(db, "SELECT 'q'", 'z');
    CHECK(read.result == SqlResult::Success);
    CHECK(read.indicator == 1);
}

TEST_CASE("Sqlite3 binders: a char is bound as one byte of text", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto callback = TestBinderCallback {};
    auto const value = 'x';
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT typeof(?), length(?)", true)));
    REQUIRE(Succeeded(SqlDataBinder<char>::InputParameter(db.stmt, 1, value, callback)));
    REQUIRE(Succeeded(SqlDataBinder<char>::InputParameter(db.stmt, 2, value, callback)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto type = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, type, &indicator)));
    CHECK(type == "text");
    auto length = std::int64_t {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 2, length, &indicator)));
    CHECK(length == 1);
}

TEST_CASE("Sqlite3 binders: NULL leaves a non-optional target untouched and reports it", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto const asInt = ReadLiteral<std::int32_t>(db, "SELECT NULL", 7);
    CHECK(asInt.result == SqlResult::Success);
    CHECK(asInt.indicator == SqlNullData);
    CHECK(asInt.value == 7);
    auto const asDouble = ReadLiteral<double>(db, "SELECT NULL", 2.5);
    CHECK(asDouble.indicator == SqlNullData);
    CHECK(asDouble.value == 2.5);
    auto const asBool = ReadLiteral<bool>(db, "SELECT NULL", true);
    CHECK(asBool.indicator == SqlNullData);
    CHECK(asBool.value);
    auto const asChar = ReadLiteral<char>(db, "SELECT NULL", 'z');
    CHECK(asChar.indicator == SqlNullData);
    CHECK(asChar.value == 'z');
}

TEST_CASE("Sqlite3 binders: a floating-point value beyond float's range is an error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    CHECK(IsOutOfRange<float>(db, "SELECT 1e300"));
    CHECK(IsOutOfRange<float>(db, "SELECT -1e300"));
    CHECK(ReadLiteral<double>(db, "SELECT 1e300").value == 1e300);
    CHECK(ReadLiteral<float>(db, "SELECT 2").value == 2.0F); // an integer reads as a floating-point number
}

TEST_CASE("Sqlite3 binders: SqlNullValue binds NULL", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto callback = TestBinderCallback {};
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "SELECT typeof(?)", true)));
    REQUIRE(Succeeded(SqlDataBinder<SqlNullType>::InputParameter(db.stmt, 1, SqlNullValue, callback)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto type = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, type, &indicator)));
    CHECK(type == "null");
}

// }}}

// {{{ Binder details pinned after review

TEST_CASE("Sqlite3 binders: a char is bound by reference, read at Execute", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(c TEXT)");
    auto callback = TestBinderCallback {};
    auto value = 'a';
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?)", true)));
    REQUIRE(Succeeded(SqlDataBinder<char>::InputParameter(db.stmt, 1, value, callback)));
    value = 'b';
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    callback.RunPostExecute();
    // the byte bound is the caller's storage, read at Execute: the cell holds what `value` holds by then
    CHECK(ReadLiteral<char>(db, "SELECT c FROM t").value == value);
    CHECK(value == 'b');
}

TEST_CASE("Sqlite3 binders: float's own limit and infinity are not out of range", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(c REAL)", "INSERT INTO t VALUES (3.4028234663852886e+38)"); // FLT_MAX
    auto const max = ReadLiteral<float>(db, "SELECT c FROM t");
    CHECK(max.result == SqlResult::Success);
    CHECK(max.value == FLT_MAX);
    auto const infinity = ReadLiteral<float>(db, "SELECT 9e999"); // SQLite stores it as +inf
    CHECK(infinity.result == SqlResult::Success);
    CHECK(infinity.sqlState.empty());
    CHECK(infinity.value == std::numeric_limits<float>::infinity());
}

TEST_CASE("Sqlite3 binders: the test callback forgets the readers it ran", "[Sqlite3Driver]")
{
    auto callback = TestBinderCallback {};
    auto runs = 0;
    callback.PlanPostProcessOutputColumn([&runs] { ++runs; });
    callback.RunPostProcess();
    callback.RunPostProcess(); // as SqlStatement does per fetched row: a plan runs once
    CHECK(runs == 1);
    CHECK(callback.postProcess.empty());
}

// The lead byte of a multi-byte character, as the ODBC SQL_C_CHAR read of one byte yields it.
TEST_CASE("Sqlite3 binders: char reads the first byte of a multi-byte character", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto const read = ReadLiteral<char>(db, "SELECT '\xC3\xA4'", 'z'); // U+00E4, two UTF-8 bytes
    CHECK(read.result == SqlResult::Success);
    CHECK(static_cast<unsigned char>(read.value) == 0xC3);
}

TEST_CASE("Sqlite3 binders: a bound true is stored as the integer 1", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(c)");
    auto callback = TestBinderCallback {};
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?)", true)));
    REQUIRE(Succeeded(SqlDataBinder<bool>::InputParameter(db.stmt, 1, true, callback)));
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    callback.RunPostExecute();
    db.Run("SELECT typeof(c), c FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto type = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, type, &indicator)));
    CHECK(type == "integer");
    auto stored = std::int64_t {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 2, stored, &indicator)));
    CHECK(stored == 1);
}

#if defined(LIGHTWEIGHT_TEST_SHARES_SQLITE)
TEST_CASE("Sqlite3 statement: a bind that fails unbinds an already bound parameter", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(c TEXT)");
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?)", true)));
    REQUIRE(Succeeded(Sq::BindText(db.stmt, 1, "short")));
    // SQLite refuses a value beyond its length limit with SQLITE_TOOBIG, after releasing the old one.
    (void) sqlite3_limit(Sq::NativeHandle(db.connection), SQLITE_LIMIT_LENGTH, 8);
    CHECK(Sq::BindText(db.stmt, 1, "far longer than eight bytes") == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).nativeErrorCode == SQLITE_TOOBIG);
    CHECK(Sq::Execute(db.stmt) == SqlResult::Error); // not run with a value the caller believes replaced
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07002");
    db.Run("SELECT count(*) FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto count = std::int64_t { -1 };
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadInt64(db.stmt, 1, count, &indicator)));
    CHECK(count == 0);
}
#endif

// }}}

// {{{ Native connections through SqlConnection: the driver is in the enabled driver set

static_assert(Driver::IsEnabled(SqlDriverId::Sqlite3));
static_assert(Driver::NameOf(SqlDriverId::Sqlite3) == "SQLite3");
static_assert(!Driver::SupportsParameterArrays(SqlDriverId::Sqlite3)
              && !Driver::StatementsDieWithConnection(SqlDriverId::Sqlite3));

TEST_CASE("A native connection is SQLite to everything above the driver", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    CHECK(connection.IsAlive());
    CHECK(connection.DriverId() == SqlDriverId::Sqlite3);
    CHECK(connection.ServerType() == SqlServerType::SQLITE);
    CHECK(&connection.QueryFormatter() == SqlQueryFormatter::Get(SqlServerType::SQLITE));
    CHECK_FALSE(connection.SupportsNativeRowBatch());
    CHECK_FALSE(connection.SupportsNativeRowArrayFetch());
    CHECK(connection.RoundTripsNarrowTextByteExact());
    CHECK(std::get<SqliteConnectInfo>(connection.ConnectInfo()).database == ":memory:");
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    CHECK(Driver::Odbc::NativeHandle(connection) == nullptr);
#endif
    CHECK(Driver::Sqlite3::NativeHandle(connection) != nullptr);

    auto stmt = SqlStatement { connection };
    CHECK(stmt.DriverId() == SqlDriverId::Sqlite3);
    (void) stmt.ExecuteDirect("CREATE TABLE t(a INTEGER)");
    stmt.Prepare("INSERT INTO t VALUES (?)");
    CHECK(Driver::Sqlite3::NativeHandle(stmt) != nullptr);
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    CHECK(Driver::Odbc::NativeHandle(stmt) == nullptr);
#endif
    (void) stmt.Execute(1);
    CHECK(stmt.Execute(2).NumRowsAffected() == 1); // bound again by Execute(args...)
    auto cursor = stmt.ExecuteDirect("SELECT a FROM t ORDER BY a");
    CHECK(cursor.NumColumnsAffected() == 1);
    auto sum = 0;
    while (cursor.FetchRow())
        sum += cursor.GetColumn<int>(1);
    CHECK(sum == 3);
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
namespace
{
/// A leaf type whose binder has an ODBC overload and no SQLite one.
struct OdbcOnlyValue
{
    int value {};
};
} // namespace

template <>
struct Lightweight::SqlDataBinder<OdbcOnlyValue>
{
    static SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                    SqlColumnIndex column,
                                    OdbcOnlyValue const& value,
                                    SqlDataBinderCallback& cb)
    {
        return SqlDataBinder<int>::InputParameter(stmt, column, value.value, cb);
    }
};

TEST_CASE("A binder without an overload for the driver fails with the one error", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    stmt.Prepare("SELECT ?");
    try
    {
        (void) stmt.Execute(OdbcOnlyValue { 1 });
        FAIL("expected IM001");
    }
    catch (SqlException const& e)
    {
        CHECK(e.info().sqlState == "IM001");
        CHECK(e.info().message.starts_with("binding a value of type "));
        CHECK(e.info().message.ends_with(" is not supported by the SQLite3 driver"));
    }
    stmt.Prepare("SELECT 1"); // and the statement is not disabled by it
    (void) stmt.Execute();
}
#endif

TEST_CASE("Every :memory: connection has its own database", "[Sqlite3Driver]")
{
    auto first = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto second = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    (void) SqlStatement { first }.ExecuteDirect("CREATE TABLE only_in_first(a INTEGER)");
    CHECK_THROWS_AS(SqlStatement { second }.ExecuteDirect("SELECT a FROM only_in_first"), SqlException);
}

TEST_CASE("A native statement is usable after it failed", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(a INTEGER PRIMARY KEY)");
    (void) stmt.ExecuteDirect("INSERT INTO t VALUES (1)");
    CHECK_THROWS_AS(stmt.Prepare("SELEC 1"), SqlException);
    CHECK(stmt.LastError().sqlState == "42000");
    stmt.Prepare("INSERT INTO t VALUES (1)");
    try
    {
        (void) stmt.Execute();
        FAIL("expected a constraint violation");
    }
    catch (SqlException const& e)
    {
        CHECK(e.info().sqlState == "23505");
        CHECK(e.info().nativeErrorCode == 1555);
        CHECK(IsUniqueConstraintViolation(e.info(), SqlServerType::SQLITE));
    }
    stmt.Prepare("INSERT INTO t VALUES (2)");
    CHECK(stmt.Execute().NumRowsAffected() == 1);
}

TEST_CASE("A native statement may outlive its connection", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("lightweight-outlive", ".db");
    std::filesystem::remove(path);
    {
        auto connection = SqlConnection { SqliteConnectInfo { .database = Utf8Path(path) } };
        auto stmt = SqlStatement { connection };
        (void) stmt.ExecuteDirect("CREATE TABLE t(a INTEGER)");
        auto cursor = stmt.ExecuteDirect("SELECT a FROM t");
        connection.Close();
        CHECK(std::filesystem::remove(path)); // nothing keeps the file open
        CHECK_THROWS_AS(stmt.ExecuteDirect("SELECT 1"), SqlException);
        CHECK(stmt.LastError().sqlState == "08003");
    } // cursor and statement destroyed after their connection: no crash, no leak (ASan leg)
}

TEST_CASE("A native connection describes its server and runs the post-connect hook", "[Sqlite3Driver]")
{
    auto connected = std::vector<SqlDriverId> {};
    SqlConnection::SetPostConnectedHook([&connected](SqlConnection& c) { connected.push_back(c.DriverId()); });
    auto const resetHook = detail::Finally([] { SqlConnection::ResetPostConnectedHook(); });

    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    CHECK(connected == std::vector { SqlDriverId::Sqlite3 });
    CHECK(connection.ServerName() == "SQLite");
    CHECK(connection.ServerVersion() == Driver::Sqlite3::LibraryVersion());
    CHECK(connection.DatabaseName() == ":memory:");
    CHECK(connection.DriverName() == "sqlite3-native");
    CHECK(connection.UserName().empty());
    CHECK(connection.TransactionsAllowed());
}

TEST_CASE("A native connection commits and rolls back through SqlTransaction", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    (void) SqlStatement { connection }.ExecuteDirect("CREATE TABLE t(a INTEGER)");
    {
        auto transaction = SqlTransaction { connection };
        CHECK(connection.TransactionActive());
        (void) SqlStatement { connection }.ExecuteDirect("INSERT INTO t VALUES (1)");
        transaction.Commit();
    }
    CHECK_FALSE(connection.TransactionActive());
    {
        auto transaction = SqlTransaction { connection };
        (void) SqlStatement { connection }.ExecuteDirect("INSERT INTO t VALUES (2)");
        transaction.Rollback();
    }
    CHECK_FALSE(connection.TransactionActive());
    CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>("SELECT count(*) FROM t").value_or(-1) == 1);
}

TEST_CASE_METHOD(SqlTestFixture, "The fixture starts every test on an empty database", "[Sqlite3Driver]")
{
    auto stmt = SqlStatement {};
    if (stmt.DriverId() != SqlDriverId::Sqlite3)
        SKIP("runs on sqlite3-native");
    CHECK(GetAllTableNames(stmt).empty()); // whatever earlier tests left behind is gone
    (void) stmt.ExecuteDirect("PRAGMA foreign_keys = ON");
    REQUIRE(stmt.ExecuteDirectScalar<int>("PRAGMA foreign_keys").value_or(-1) == 1);
    (void) stmt.ExecuteDirect("CREATE TABLE parent(id INTEGER PRIMARY KEY)");
    (void) stmt.ExecuteDirect("CREATE TABLE child(id INTEGER PRIMARY KEY, p INTEGER REFERENCES parent(id))");
    (void) stmt.ExecuteDirect("INSERT INTO parent VALUES (1)");
    (void) stmt.ExecuteDirect("INSERT INTO child VALUES (1, 1)");
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "sqliteX"(id INTEGER))");                  // not one of SQLite's own
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "with ""quote"" and space"(id INTEGER))"); // dropped spelled as named
    CHECK(GetAllTableNames(stmt).size() == 4);
    CHECK_THROWS_AS(stmt.ExecuteDirect("DROP TABLE parent"), SqlException); // enforcement is on
    DropAllTablesInDatabase(stmt);                                          // foreign keys do not stop it
    CHECK(GetAllTableNames(stmt).empty());
    CHECK(stmt.ExecuteDirectScalar<int>("PRAGMA foreign_keys").value_or(-1) == 1); // and are on again
}

// A statement prepared before a same-driver reconnect and destroyed after it must not pool its stale handle into
// the new session's cache: the connection-session identity (SqlConnection::SessionId()) tells the statement that its
// session ended, so it releases its native state without pooling it, and the next Prepare of the same text gets a
// fresh statement that runs.
TEST_CASE("A statement prepared before a same-driver reconnect is not reused after it", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("lightweight-native-reconnect", ".db");
    auto const removeFile = detail::Finally([&] {
        auto ec = std::error_code {};
        std::filesystem::remove(path, ec);
    });
    auto const info = SqliteConnectInfo { .database = Utf8Path(path) };
    auto connection = SqlConnection { info };
    connection.SetPreparedStatementCacheCapacity(4);
    {
        auto beforeReconnect = std::optional<SqlStatement> { std::in_place, connection };
        REQUIRE_NOTHROW(beforeReconnect->Prepare("SELECT 1"));
        connection.Close();
        REQUIRE(connection.Connect(info));
        connection.SetPreparedStatementCacheCapacity(4);
        REQUIRE(connection.PreparedStatementCache().IsEnabled());
        // Used before it is destroyed, it reports the ended session as on ODBC.
        CHECK_THROWS_MATCHES(
            (void) beforeReconnect->Execute(), SqlException, Catch::Matchers::Predicate<SqlException>([](auto const& e) {
                return e.info().sqlState == "08003";
            }));
        beforeReconnect.reset();
    }
    CHECK(connection.PreparedStatementCache().Size() == 0); // the stale statement was not pooled

    auto stmt = SqlStatement { connection };
    stmt.Prepare("SELECT 1");
    auto cursor = stmt.Execute();
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<int>(1) == 1);
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
namespace
{
/// Whether the test environment's default connect info is an ODBC one that connects here.
bool OdbcConnectsHere()
{
    auto const& info = SqlConnection::DefaultConnectInfo();
    if (std::holds_alternative<SqliteConnectInfo>(info))
        return false;
    auto probe = SqlConnection { std::nullopt };
    return probe.Connect(info);
}

/// Counts the connection-closed events the logger sees.
class ClosedCounter final: public SqlLogger::Null
{
  public:
    void OnConnectionClosed(SqlConnection const& /*connection*/) override
    {
        ++closed;
    }

    int closed = 0;
};

/// Installs @p logger for the lifetime of the guard, then restores the logger installed before.
class ScopedLogger
{
  public:
    explicit ScopedLogger(SqlLogger& logger):
        m_previous { &SqlLogger::GetLogger() }
    {
        SqlLogger::SetLogger(logger);
    }

    ScopedLogger(ScopedLogger const&) = delete;
    ScopedLogger(ScopedLogger&&) = delete;
    ScopedLogger& operator=(ScopedLogger const&) = delete;
    ScopedLogger& operator=(ScopedLogger&&) = delete;

    ~ScopedLogger()
    {
        SqlLogger::SetLogger(*m_previous);
    }

  private:
    SqlLogger* m_previous;
};
} // namespace

TEST_CASE("One SqlConnection object can move from ODBC to native and back", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("lightweight-switch", ".db");
    auto const odbc = SqlTestFixture::OdbcSqliteConnectionString(path);
    if (!odbc)
        SKIP("no sqlite3 entry in the test environment file");
    auto const removeFile = detail::Finally([&] {
        auto ec = std::error_code {};
        std::filesystem::remove(path, ec);
    });
    auto connection = SqlConnection { std::nullopt };
    CHECK(connection.DriverId() == SqlDriverId::Odbc); // first enabled driver
    REQUIRE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
    CHECK(connection.DriverId() == SqlDriverId::Sqlite3);
    REQUIRE(connection.Connect(UnwrapOptional(odbc)));
    CHECK(connection.DriverId() == SqlDriverId::Odbc);
    CHECK(connection.ServerType() == SqlServerType::SQLITE);
}

namespace
{
/// Counts the opened and closed reports of one connection.
class OneConnectionEvents final: public SqlLogger::Null
{
  public:
    explicit OneConnectionEvents(std::uint64_t connectionId):
        m_connectionId { connectionId }
    {
    }

    void OnConnectionOpened(SqlConnection const& connection) override
    {
        if (connection.ConnectionId() == m_connectionId)
            ++m_opened;
    }

    void OnConnectionClosed(SqlConnection const& connection) override
    {
        if (connection.ConnectionId() == m_connectionId)
            ++m_closed;
    }

    /// @return How often the connection was reported opened.
    [[nodiscard]] int Opened() const noexcept
    {
        return m_opened;
    }

    /// @return How often the connection was reported closed.
    [[nodiscard]] int Closed() const noexcept
    {
        return m_closed;
    }

  private:
    std::uint64_t m_connectionId;
    int m_opened = 0;
    int m_closed = 0;
};
} // namespace

TEST_CASE("Rebinding a connection reports closed only for a session that was reported opened", "[Sqlite3Driver]")
{
    // A connection without connect info holds an allocated ODBC handle that never connected: nothing was reported
    // opened, so switching it to the native driver reports nothing closed.
    {
        auto connection = SqlConnection { std::nullopt };
        auto events = OneConnectionEvents { connection.ConnectionId() };
        {
            auto const scopedLogger = ScopedLogger { events };
            REQUIRE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
            CHECK(events.Opened() == 1);
            CHECK(events.Closed() == 0);
            connection.Close();
        }
        CHECK(events.Closed() == 1);
    }

    if (!OdbcConnectsHere())
        SKIP("the default connect info gives no ODBC connection here");

    // ODBC then native: the ODBC session was opened, so its close is reported by the switch.
    {
        auto connection = SqlConnection { SqlConnection::DefaultConnectInfo() };
        auto events = OneConnectionEvents { connection.ConnectionId() };
        {
            auto const scopedLogger = ScopedLogger { events };
            REQUIRE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
            CHECK(events.Opened() == 1);
            CHECK(events.Closed() == 1);
        }
    }
    // Native then ODBC.
    {
        auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
        auto events = OneConnectionEvents { connection.ConnectionId() };
        {
            auto const scopedLogger = ScopedLogger { events };
            REQUIRE(connection.Connect(SqlConnection::DefaultConnectInfo()));
            CHECK(events.Opened() == 1);
            CHECK(events.Closed() == 1);
        }
    }
    // Opened and closed stay balanced when the connection ends.
    {
        auto connection = SqlConnection { std::nullopt };
        auto events = OneConnectionEvents { connection.ConnectionId() };
        {
            auto const scopedLogger = ScopedLogger { events };
            REQUIRE(connection.Connect(SqlConnection::DefaultConnectInfo()));
            REQUIRE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
            connection.Close();
        }
        CHECK(events.Opened() == 2);
        CHECK(events.Closed() == 2);
    }
}

TEST_CASE("Connecting a live ODBC connection natively closes it first", "[Sqlite3Driver]")
{
    if (!OdbcConnectsHere())
        SKIP("the default connect info gives no ODBC connection here");

    auto connection = SqlConnection { SqlConnection::DefaultConnectInfo() };
    connection.SetPreparedStatementCacheCapacity(4);
    auto const pools = connection.SupportsPreparedStatementReuse();

    // Prepared on ODBC and destroyed after the switch: it must neither touch its dead ODBC handle nor be pooled
    // into the native connection's cache.
    auto beforeSwitch = std::optional<SqlStatement> { std::in_place, connection };
    beforeSwitch->Prepare("SELECT 1");
    {
        auto pooled = SqlStatement { connection };
        pooled.Prepare("SELECT 2");
    }
    CHECK(connection.PreparedStatementCache().Size() == (pools ? 1U : 0U));

    auto counter = ClosedCounter {};
    {
        auto const scopedLogger = ScopedLogger { counter };
        REQUIRE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
    }
    CHECK(counter.closed == 1); // the ODBC connection was closed through SqlConnection::Close()
    CHECK(connection.DriverId() == SqlDriverId::Sqlite3);
    CHECK(connection.ServerType() == SqlServerType::SQLITE);
    CHECK(Driver::Odbc::NativeHandle(connection) == nullptr);
    CHECK(connection.PreparedStatementCache().Size() == 0);

    beforeSwitch.reset();
    CHECK(connection.PreparedStatementCache().Size() == 0);
    CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>("SELECT 7").value_or(0) == 7);
}

/// Records the connection events in the order they come: 'o' opened, 'c' closed, 'e' an error.
class ConnectionEventRecorder final: public SqlLogger::Null
{
  public:
    void OnConnectionOpened(SqlConnection const& /*connection*/) override
    {
        events += 'o';
    }

    void OnConnectionClosed(SqlConnection const& /*connection*/) override
    {
        events += 'c';
    }

    void OnError(SqlErrorInfo const& /*errorInfo*/, std::source_location /*sourceLocation*/) override
    {
        events += 'e';
    }

    /// The events so far.
    std::string events;
};

// The order of the connection events is the ODBC path's on the native driver too: a reconnect reports the session it
// replaces closed before the new one opened, a failed connect reports nothing (and leaves no session to close), and
// Close() reports the session closed once.
TEST_CASE("Native: connection events come in the ODBC path's order", "[Sqlite3Driver][SqlConnection]")
{
    auto recorder = ConnectionEventRecorder {};
    auto const scopedLogger = ScopedLogger { recorder };
    auto const missing = SqliteConnectInfo { .database = Utf8Path(UniqueTempPath("lightweight-missing", ".db")),
                                             .flags = SqliteOpenFlags::ReadOnly };
    {
        auto connection = SqlConnection { std::nullopt };
        REQUIRE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
        CHECK(recorder.events == "o");
        REQUIRE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
        CHECK(recorder.events == "oco");
        CHECK_FALSE(connection.Connect(missing)); // ends the session it replaces, then fails
        CHECK(recorder.events == "ococ");
        connection.Close(); // no session left: nothing to report
        CHECK(recorder.events == "ococ");
    }
    CHECK(recorder.events == "ococ");

    recorder.events.clear();
    {
        auto neverConnected = SqlConnection { std::nullopt };
        CHECK_FALSE(neverConnected.Connect(missing));
    }
    CHECK(recorder.events.empty()); // a failed first connect is not reported closed

    recorder.events.clear();
    {
        auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    }
    CHECK(recorder.events == "oc");
}

// Switching one SqlConnection between the drivers reports each session's close exactly once, before the next opens.
TEST_CASE("Native: switching drivers reports each session closed once", "[Sqlite3Driver][SqlConnection]")
{
    if (!OdbcConnectsHere())
        SKIP("the default connect info gives no ODBC connection here");
    auto recorder = ConnectionEventRecorder {};
    auto const scopedLogger = ScopedLogger { recorder };
    {
        auto connection = SqlConnection { std::nullopt };
        REQUIRE(connection.Connect(SqlConnection::DefaultConnectInfo()));
        REQUIRE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
        REQUIRE(connection.DriverId() == SqlDriverId::Sqlite3);
        REQUIRE(connection.Connect(SqlConnection::DefaultConnectInfo()));
        REQUIRE(connection.DriverId() == SqlDriverId::Odbc);
        CHECK(recorder.events == "ococo");
    }
    CHECK(recorder.events == "ocococ");
}

TEST_CASE("Connecting a live native connection through ODBC closes it first", "[Sqlite3Driver]")
{
    if (!OdbcConnectsHere())
        SKIP("the default connect info gives no ODBC connection here");

    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    connection.SetPreparedStatementCacheCapacity(4);
    auto beforeSwitch = std::optional<SqlStatement> { std::in_place, connection };
    beforeSwitch->Prepare("SELECT 1");
    auto destroyedAfterSwitch = std::optional<SqlStatement> { std::in_place, connection };
    destroyedAfterSwitch->Prepare("SELECT 3");

    auto counter = ClosedCounter {};
    {
        auto const scopedLogger = ScopedLogger { counter };
        REQUIRE(connection.Connect(SqlConnection::DefaultConnectInfo()));
    }
    CHECK(counter.closed == 1);
    CHECK(connection.DriverId() == SqlDriverId::Odbc);
    CHECK(Driver::Sqlite3::NativeHandle(connection) == nullptr);
    CHECK(beforeSwitch->DriverId() == SqlDriverId::Sqlite3); // orphaned: its native statement went with the close

    // The switch ended the session the statement was prepared in: executing what it prepared there is an error.
    CHECK_THROWS_MATCHES(
        (void) beforeSwitch->Execute(), SqlException, Catch::Matchers::Predicate<SqlException>([](auto const& e) {
            return e.info().sqlState == "08003";
        }));

    // Preparing again gives up the held handle first: as one of an ended session it is released by its own driver
    // and never parked in the ODBC connection's cache, and the statement prepares on a fresh ODBC handle.
    connection.SetPreparedStatementCacheCapacity(4);
    auto const pools = connection.PreparedStatementCache().IsEnabled();
    destroyedAfterSwitch.reset(); // destroyed holding the SQLite statement: not pooled either
    CHECK(connection.PreparedStatementCache().Size() == 0);
    beforeSwitch->Prepare("SELECT 2");
    CHECK(beforeSwitch->DriverId() == SqlDriverId::Odbc);
    CHECK(connection.PreparedStatementCache().Size() == 0); // the SQLite statement was not pooled
    {
        auto cursor = beforeSwitch->Execute();
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 2);
    }

    beforeSwitch.reset(); // now it holds a live ODBC handle of this session, which the cache may take
    CHECK(connection.PreparedStatementCache().Size() == (pools ? 1U : 0U));
    CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>("SELECT 7").value_or(0) == 7);
}

// A native connection exchanges narrow text as the UTF-8 it is (Narrow) and reads every bound column in full on each
// fetch (ReadsBoundColumnsAgain's fallback, true), whatever an earlier ODBC session of the same object detected: an
// ODBC SQLite connection with the OEMCP option binds narrow text wide, SQL Server cannot read a bound column again.
TEST_CASE("A native connection has its own narrow-text mode and bound-column reads, also after ODBC", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    CHECK(connection.NarrowTextBindingMode() == detail::NarrowTextBinding::Narrow);
    CHECK(connection.ReadsBoundColumnsAgain());

    if (!OdbcConnectsHere())
        SKIP("the default connect info gives no ODBC connection here");
    auto odbcInfo = SqlConnection::DefaultConnectInfo();
    if (auto* const string = std::get_if<SqlConnectionString>(&odbcInfo);
        string && SqlConnection { odbcInfo }.ServerType() == SqlServerType::SQLITE)
        string->value += ";OEMCP=1"; // the SQLite ODBC driver's option: narrow text bound wide, if the platform has it
    REQUIRE(connection.Connect(odbcInfo));
    REQUIRE(connection.DriverId() == SqlDriverId::Odbc);
    INFO(std::format("through ODBC: narrow-text mode {}, reads bound columns again {}",
                     static_cast<int>(connection.NarrowTextBindingMode()),
                     connection.ReadsBoundColumnsAgain()));

    REQUIRE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
    REQUIRE(connection.DriverId() == SqlDriverId::Sqlite3);
    CHECK(connection.NarrowTextBindingMode() == detail::NarrowTextBinding::Narrow);
    CHECK(connection.ReadsBoundColumnsAgain());
}

TEST_CASE("A native connection moved onto an ODBC connection, and on", "[Sqlite3Driver]")
{
    if (!OdbcConnectsHere())
        SKIP("the default connect info gives no ODBC connection here");

    auto target = SqlConnection { SqlConnection::DefaultConnectInfo() };
    REQUIRE(target.DriverId() == SqlDriverId::Odbc);
    target = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    CHECK(target.DriverId() == SqlDriverId::Sqlite3);
    CHECK(target.IsAlive());
    CHECK(SqlStatement { target }.ExecuteDirectScalar<int>("SELECT 7").value_or(0) == 7);

    auto moved = SqlConnection { std::move(target) };
    CHECK(moved.DriverId() == SqlDriverId::Sqlite3);
    CHECK(SqlStatement { moved }.ExecuteDirectScalar<int>("SELECT 8").value_or(0) == 8);
}

TEST_CASE("A native statement moved onto an ODBC statement", "[Sqlite3Driver]")
{
    if (!OdbcConnectsHere())
        SKIP("the default connect info gives no ODBC connection here");

    auto odbc = SqlConnection { SqlConnection::DefaultConnectInfo() };
    auto native = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto source = SqlStatement { native };
    source.Prepare("SELECT 42");
    auto target = SqlStatement { odbc };
    target = std::move(source);
    CHECK(target.DriverId() == SqlDriverId::Sqlite3);
    auto cursor = target.Execute();
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<int>(1) == 42);
}
#endif

// }}}

// {{{ Date and time binders on the native driver

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

TEST_CASE("Native: date and time text in other spellings", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    using namespace std::chrono;
    CHECK(stmt.ExecuteDirectScalar<SqlDateTime>("SELECT '2025-03-14T13:59:26.5'")
          == SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 500ms });
    CHECK(stmt.ExecuteDirectScalar<SqlDateTime>("SELECT '2025-03-14 13:59'")
          == SqlDateTime { 2025y, March, 14d, 13h, 59min, 0s });
    CHECK(stmt.ExecuteDirectScalar<SqlDateTime>("SELECT '2025-03-14 13:59:26.123456789'")
          == SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 123'456'700ns });
    CHECK(stmt.ExecuteDirectScalar<SqlDateTime>("SELECT '2025-03-14'") == SqlDateTime { 2025y, March, 14d, 0h, 0min, 0s });
    CHECK(stmt.ExecuteDirectScalar<SqlDate>("SELECT '2025-03-14'") == SqlDate { 2025y, March, 14d });
    CHECK(stmt.ExecuteDirectScalar<SqlTime>("SELECT '13:59'") == SqlTime { 13h, 59min, 0s });
    // Whole seconds, as on the ODBC path (SQL_C_TYPE_TIME carries no fraction).
    CHECK(stmt.ExecuteDirectScalar<SqlTime>("SELECT '13:59:26.25'") == SqlTime { 13h, 59min, 26s });
    CHECK_FALSE(stmt.ExecuteDirectScalar<SqlTime>("SELECT NULL").has_value());
    CHECK(stmt.ExecuteDirectScalar<SqlDate>("SELECT '2024-02-29'") == SqlDate { 2024y, February, 29d }); // a leap year
    CHECK(stmt.ExecuteDirectScalar<SqlDate>("SELECT '2000-02-29'") == SqlDate { 2000y, February, 29d });
    CHECK(stmt.ExecuteDirectScalar<SqlDate>("SELECT '10000-03-14'") == SqlDate { 10000y, March, 14d });
    CHECK(stmt.ExecuteDirectScalar<SqlDate>("SELECT '0000-01-01'") == SqlDate { 0y, January, 1d });
    CHECK(stmt.ExecuteDirectScalar<SqlDateTime>("SELECT date('2025-03-14')")
          == SqlDateTime { 2025y, March, 14d, 0h, 0min, 0s });
}

namespace
{
/// A row of a batch with an optional date.
struct OptionalDatedRow
{
    std::int64_t id {};
    std::optional<SqlDate> date;
};
} // namespace

// A batch runs row by row natively (no parameter arrays); a negative year in any row, an engaged optional's included,
// refuses the whole batch before a row is written, as the ODBC parameter-array batch does.
TEST_CASE("Native: a batch with an optional date of a negative year writes nothing", "[Sqlite3Driver]")
{
    using namespace std::chrono;
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "t"("id" INTEGER, "d" DATE))");
    stmt.Prepare(R"(INSERT INTO "t" ("id", "d") VALUES (?, ?))");
    auto const rows = std::array { OptionalDatedRow { .id = 1, .date = SqlDate { 2024y, January, 2d } },
                                   OptionalDatedRow { .id = 2, .date = SqlDate { year { -1 }, January, 2d } },
                                   OptionalDatedRow { .id = 3, .date = std::nullopt } };
    auto const sqlState = [&]() -> std::string {
        try
        {
            (void) stmt.ExecuteBatch(
                std::span { rows },
                [](OptionalDatedRow const& row) -> std::int64_t const& { return row.id; },
                [](OptionalDatedRow const& row) -> std::optional<SqlDate> const& { return row.date; });
            return "no error";
        }
        catch (SqlException const& error)
        {
            return error.info().sqlState;
        }
    }();
    CHECK(sqlState == "22008");
    CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "t")").value_or(-1) == 0);
}

TEST_CASE("Native: a negative year is refused on write and read", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    using namespace std::chrono;
    stmt.Prepare("SELECT ?");
    CHECK_THROWS_AS(stmt.Execute(SqlDate { -1y, March, 14d }), SqlException);
    CHECK(stmt.LastError().sqlState == "22008");
    CHECK_THROWS_AS(stmt.Execute(SqlDateTime { -1y, March, 14d, 1h, 1min, 1s }), SqlException);
    CHECK(stmt.LastError().sqlState == "22008");
}

TEST_CASE("Native: a date or time field outside its range is refused on write", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    stmt.Prepare("SELECT ?");
    auto const requireRefused = [&](auto const& value) {
        CHECK_THROWS_AS(stmt.Execute(value), SqlException);
        CHECK(stmt.LastError().sqlState == "22008");
        CHECK(stmt.LastError().message == "date or time field out of range");
    };
    auto const dateOf = [](std::int16_t year, std::uint16_t month, std::uint16_t day) {
        auto date = SqlDate {};
        date.sqlValue = SqlDateStorage { .year = year, .month = month, .day = day };
        return date;
    };
    // Month 13, day 99, 30 February: what the reader would refuse with 22007 (and day 65535, whose text would not
    // even fit) is never stored.
    requireRefused(dateOf(2025, 13, 1));
    requireRefused(dateOf(2025, 3, 99));
    requireRefused(dateOf(2025, 2, 30));
    requireRefused(dateOf(2025, 0, 1));
    requireRefused(dateOf(2025, 3, 65535));
    struct TimeOfDay
    {
        std::uint16_t hour;
        std::uint16_t minute;
        std::uint16_t second;
    };
    auto const timeOf = [](TimeOfDay const& fields) {
        auto time = SqlTime {};
        time.sqlValue.hour = fields.hour;
        time.sqlValue.minute = fields.minute;
        time.sqlValue.second = fields.second;
        return time;
    };
    requireRefused(timeOf({ .hour = 24, .minute = 0, .second = 0 }));
    requireRefused(timeOf({ .hour = 13, .minute = 75, .second = 0 }));
    requireRefused(timeOf({ .hour = 13, .minute = 59, .second = 60 }));
    requireRefused(timeOf({ .hour = 100, .minute = 0, .second = 0 }));
    auto const timestampOf = [](SqlTimestampStorage const& storage) {
        auto timestamp = SqlDateTime {};
        timestamp.sqlValue = storage;
        return timestamp;
    };
    requireRefused(timestampOf({ .year = 2025, .month = 13, .day = 1, .hour = 0, .minute = 0, .second = 0, .fraction = 0 }));
    requireRefused(
        timestampOf({ .year = 2025, .month = 3, .day = 14, .hour = 13, .minute = 75, .second = 0, .fraction = 0 }));
    requireRefused(timestampOf(
        { .year = 2025, .month = 3, .day = 14, .hour = 13, .minute = 0, .second = 0, .fraction = 1'000'000'000 }));
    requireRefused(
        timestampOf({ .year = 32767, .month = 3, .day = 14, .hour = 100, .minute = 0, .second = 0, .fraction = 0 }));

    // The extremes that are valid are stored in full.
    using namespace std::chrono;
    CHECK(stmt.ExecuteDirectScalar<SqlDate>("SELECT '32767-12-31'") == SqlDate { 32767y, December, 31d });
    {
        stmt.Prepare("SELECT ?");
        auto cursor = stmt.Execute(SqlDateTime { 32767y, December, 31d, 23h, 59min, 59s, 999ms });
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<std::string>(1) == "32767-12-31 23:59:59.999");
    }
    stmt.Prepare("SELECT ?");
    auto cursor = stmt.Execute(SqlDate { 2024y, February, 29d });
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "2024-02-29");
}

TEST_CASE("Native: a std::chrono time_point is read from stored timestamp text", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    using namespace std::chrono;
    using TimePoint = system_clock::time_point;
    auto cursor = stmt.ExecuteDirect("SELECT '2025-03-14 13:59:26.5' UNION ALL SELECT NULL UNION ALL SELECT 'soon' "
                                     "UNION ALL SELECT 20250314");
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<TimePoint>(1) == TimePoint { sys_days { 2025y / March / 14d } + 13h + 59min + 26s + 500ms });
    REQUIRE(cursor.FetchRow());
    auto target = TimePoint { sys_days { 2000y / January / 1d } };
    CHECK_FALSE(cursor.GetColumn(1, &target));
    CHECK(target == TimePoint {}); // NULL makes the target its empty value, as on ODBC
    REQUIRE(cursor.FetchRow());
    CHECK_THROWS_AS(cursor.GetColumn<TimePoint>(1), SqlException);
    CHECK(stmt.LastError().sqlState == "22007");
    REQUIRE(cursor.FetchRow());
    CHECK_THROWS_AS(cursor.GetColumn<TimePoint>(1), SqlException);
    CHECK(stmt.LastError().sqlState == "22007");
}

TEST_CASE("Native: malformed date and time cells are 22007", "[Sqlite3Driver]")
{
    using namespace std::chrono;
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    // SqlDateTime accepts a date alone as midnight on purpose: that is what SQLite's date() function yields.
    for (auto const* literal: { "'yesterday'",
                                "''",
                                "' 2025-03-14'",
                                "' 2025-03-14 13:59'",
                                "'2025-03-32'",
                                "'2025-03-00'",
                                "'2025-03-14  13:59'",
                                "'2025-03-14T 13:59'",
                                "'2025--03-14'",
                                "'2025-03--14'",
                                "'2025-03-14 13::59'",
                                "'2025-02-29'",
                                "'2100-02-29'",
                                "'-001-03-14'",
                                "'100000-03-14'",
                                "'32768-03-14'",
                                "'02025-03-14'",
                                "'09999-03-14 13:59'",
                                "2460748.5",
                                "20250314",
                                "x'323032352d30332d3134'",
                                "'2025-03-14 '",
                                "'2025-03-14x'",
                                "'2025-3-14'",
                                "'2025-13-01'",
                                "'2025-02-30'",
                                "'2025-00-10'",
                                "'+025-03-14'",
                                "'2025-03-14T'",
                                "'2025-03-14 24:00'",
                                "'2025-03-14 13:60'",
                                "'2025-03-14 13:59:60'",
                                "'2025-03-14 13:59:26.'",
                                "'2025-03-14 13:59:26.1234567890'",
                                "'2025-03-14 13:59:26Z'",
                                "'2025-03-14 13:59 '" })
    {
        INFO(literal);
        CHECK_THROWS_AS(stmt.ExecuteDirectScalar<SqlDateTime>(std::format("SELECT {}", literal)), SqlException);
        CHECK(stmt.LastError().sqlState == "22007");
    }
    for (auto const* literal: { "'13:59:26.1234567890'",
                                "' 13:59'",
                                "'13::59'",
                                "'13:59::26'",
                                "'13:59:26..5'",
                                "'13:59:60'",
                                "'24:00'",
                                "'1:59'",
                                "'13:5'",
                                "'13'",
                                "'13:59:26.'",
                                "'13:59:26x'",
                                "5",
                                "'2025-03-14 13:59'" })
    {
        INFO(literal);
        CHECK_THROWS_AS(stmt.ExecuteDirectScalar<SqlTime>(std::format("SELECT {}", literal)), SqlException);
        CHECK(stmt.LastError().sqlState == "22007");
    }
    // A timestamp read as a date keeps its date, as the ODBC conversion rules prescribe and the ODBC path reads it.
    for (auto const* literal: { "'2025-03-14 13:59'", "'2025-03-14T13:59:26'", "'2025-03-14 13:59:26.5'" })
    {
        INFO(literal);
        CHECK(stmt.ExecuteDirectScalar<SqlDate>(std::format("SELECT {}", literal)) == SqlDate { 2025y, March, 14d });
    }
    for (auto const* literal: { "'2025-03-14 13:5'",
                                "'2025-03-14 x'",
                                "'13:59'",
                                "'2025-14-01'",
                                "7",
                                "' 2025-03-14'",
                                "'2025-03-14 '",
                                "'2025-03-32'",
                                "'2025-03-00'",
                                "'2025--03-14'",
                                "'2025-02-29'" })
    {
        INFO(literal);
        CHECK_THROWS_AS(stmt.ExecuteDirectScalar<SqlDate>(std::format("SELECT {}", literal)), SqlException);
        CHECK(stmt.LastError().sqlState == "22007");
    }
}

TEST_CASE("Native: bound date and time output columns read text and fail on malformed text", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    using namespace std::chrono;
    auto cursor =
        stmt.ExecuteDirect("SELECT '2025-03-14', '13:59:26', '2025-03-14 13:59:26.125' UNION ALL SELECT NULL, NULL, NULL "
                           "UNION ALL SELECT 'bad', '13:59:26', '2025-03-14'");
    auto date = SqlDate { 1y, January, 1d };
    auto time = SqlTime { 1h, 1min, 1s };
    auto dateTime = SqlDateTime { 2000y, May, 5d, 5h, 5min, 5s };
    cursor.BindOutputColumns(&date, &time, &dateTime);
    REQUIRE(cursor.FetchRow());
    CHECK(date == SqlDate { 2025y, March, 14d });
    CHECK(time == SqlTime { 13h, 59min, 26s });
    CHECK(dateTime == SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 125ms });
    cursor.BindOutputColumns(&date, &time, &dateTime);
    REQUIRE(cursor.FetchRow());
    // NULL makes each bound target its empty value, as through ODBC, not the previous row's value.
    CHECK(date == SqlDate {});
    CHECK(time == SqlTime {});
    CHECK(dateTime == SqlDateTime {});
    cursor.BindOutputColumns(&date, &time, &dateTime);
    CHECK_THROWS_AS(cursor.FetchRow(), SqlException);
    CHECK(stmt.LastError().sqlState == "22007");
}

TEST_CASE("Native: dates and times are bound as text that outlives the execute", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    using namespace std::chrono;
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "t"("d" TEXT, "t" TEXT, "ts" TEXT, "n" TEXT))");
    stmt.Prepare(R"(INSERT INTO "t" VALUES (?, ?, ?, ?))");
    (void) stmt.Execute(SqlDate { 2025y, March, 14d },
                        SqlTime { 13h, 59min, 26s },
                        SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 123ms },
                        std::optional<SqlDate> {});
    auto const matches = stmt.ExecuteDirectScalar<int>(
        R"(SELECT "d" = '2025-03-14' AND "t" = '13:59:26' AND "ts" = '2025-03-14 13:59:26.123')"
        R"( AND "n" IS NULL FROM "t")");
    CHECK(matches == 1);
}

TEST_CASE("Native: SqlTransaction commits, rolls back and accepts every isolation mode", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(a INTEGER)");
    for (auto const mode: { SqlIsolationMode::DriverDefault,
                            SqlIsolationMode::ReadUncommitted,
                            SqlIsolationMode::ReadCommitted,
                            SqlIsolationMode::RepeatableRead,
                            SqlIsolationMode::Serializable })
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK, mode };
        CHECK(connection.TransactionActive());
        (void) stmt.ExecuteDirect("INSERT INTO t VALUES (1)");
    }
    CHECK_FALSE(connection.TransactionActive());
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT count(*) FROM t") == 0);
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::COMMIT };
        (void) stmt.ExecuteDirect("INSERT INTO t VALUES (1)");
    }
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT count(*) FROM t") == 1);
    auto transaction = SqlTransaction { connection, SqlTransactionMode::NONE };
    auto cursor = stmt.ExecuteDirect("SELECT a FROM t");
    REQUIRE(cursor.FetchRow());
    CHECK(transaction.TryRollback());
    CHECK(connection.RollbackOpenTransaction());
}

TEST_CASE("Native: ReadUncommitted does not turn on PRAGMA read_uncommitted", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK, SqlIsolationMode::ReadUncommitted };
        CHECK(stmt.ExecuteDirectScalar<int>("PRAGMA read_uncommitted") == 0);
    }
    CHECK(stmt.ExecuteDirectScalar<int>("PRAGMA read_uncommitted") == 0);
}

TEST_CASE("Native: commit and rollback fail on a connection that is not open", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto transaction = SqlTransaction { connection, SqlTransactionMode::NONE };
    connection.Close();
    CHECK_FALSE(transaction.TryCommit());
    CHECK_FALSE(transaction.TryRollback());
}

#endif

// }}}

// {{{ Text and binary binders on the native driver

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

TEST_CASE("Sqlite3 binders: text and binary round-trip", "[Sqlite3Driver]")
{
    using namespace std::string_literals;
    auto db = NativeDb {};
    CHECK(RoundTripThroughBinder(db, "plain"s) == "plain"s);
    CHECK(RoundTripThroughBinder(db, ""s).empty());
    CHECK(RoundTripThroughBinder(db, "a\0b"s) == "a\0b"s);
    CHECK(RoundTripThroughBinder(db, u8"Grüße \U0001F600"s) == u8"Grüße \U0001F600"s);
    CHECK(RoundTripThroughBinder(db, u"Grüße \U0001F600"s) == u"Grüße \U0001F600"s);
    CHECK(RoundTripThroughBinder(db, u"a\0b"s) == u"a\0b"s);
    CHECK(RoundTripThroughBinder(db, U"Grüße \U0001F600"s) == U"Grüße \U0001F600"s);
    CHECK(RoundTripThroughBinder(db, L"Grüße"s) == L"Grüße"s);
    CHECK(RoundTripThroughBinder(db, SqlText { "text" }) == SqlText { "text" });
    CHECK(RoundTripThroughBinder(db, SqlAnsiString<8> { "abc" }) == SqlAnsiString<8> { "abc" });
    CHECK(RoundTripThroughBinder(db, SqlUtf16String<8> { u"äbc" }) == SqlUtf16String<8> { u"äbc" });
    CHECK(RoundTripThroughBinder(db, SqlUtf32String<8> { U"äbc" }) == SqlUtf32String<8> { U"äbc" });
    CHECK(RoundTripThroughBinder(db, SqlDynamicAnsiString<20> { "dynamic" }) == SqlDynamicAnsiString<20> { "dynamic" });
    CHECK(RoundTripThroughBinder(db, SqlDynamicUtf16String<20> { u"dynamisch" })
          == SqlDynamicUtf16String<20> { u"dynamisch" });
    CHECK(RoundTripThroughBinder(db, SqlBinary { 0x00, 0xFF, 0x00 }) == SqlBinary { 0x00, 0xFF, 0x00 });
    CHECK(RoundTripThroughBinder(db, SqlBinary {}).empty());
    CHECK(RoundTripThroughBinder(db, SqlDynamicBinary<8> { { 0x01, 0x00, 0x02 } })
          == SqlDynamicBinary<8> { { 0x01, 0x00, 0x02 } });
    CHECK(RoundTripThroughBinder(db, std::optional<std::string> {}) == std::nullopt);
    CHECK(RoundTripThroughBinder(db, std::optional<std::string> { "x" }) == std::optional<std::string> { "x" });
}

TEST_CASE("Sqlite3 binders: text and blobs of a write statement are bound by reference", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a, b, c)");
    auto narrow = std::string { "aaa" };
    auto wide = std::u16string { u"bbb" };
    auto bytes = SqlBinary { 0x01, 0x02 };
    auto callback = TestBinderCallback {};
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?, ?, ?)", true)));
    REQUIRE(Succeeded(SqlDataBinder<std::string>::InputParameter(db.stmt, 1, narrow, callback)));
    REQUIRE(Succeeded(SqlDataBinder<std::u16string>::InputParameter(db.stmt, 2, wide, callback)));
    REQUIRE(Succeeded(SqlDataBinder<SqlBinary>::InputParameter(db.stmt, 3, bytes, callback)));
    CHECK(callback.postExecute.empty()); // nothing converted, nothing to keep alive
    // Zero-copy: the driver reads the caller's UTF-8 and blob buffers when it executes, so a change made after the
    // bind is stored. UTF-16 is bound by reference as well (the buffer must stay alive and unchanged until Execute
    // returns, like every other); in this UTF-8 database SQLite happens to convert it inside sqlite3_bind_text16,
    // so here the value at bind time is stored, while a UTF-16 database keeps referencing the buffer.
    narrow[0] = 'x';
    wide[0] = u'y';
    bytes[0] = 0x7F;
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    db.Run("SELECT a || '|' || b || '|' || hex(c) FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto stored = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, stored, &indicator)));
    CHECK(stored == "xaa|bbb|7F02");
}

TEST_CASE("Sqlite3 binders: a converted UTF-32 parameter is owned until the statement has executed", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a)");
    auto callback = TestBinderCallback {};
    REQUIRE(Succeeded(Sq::Prepare(db.stmt, "INSERT INTO t VALUES (?)", true)));
    {
        auto const source = std::u32string { U"Grüße \U0001F600" }; // gone before Execute
        REQUIRE(Succeeded(SqlDataBinder<std::u32string>::InputParameter(db.stmt, 1, source, callback)));
    }
    CHECK(callback.postExecute.size() == 1); // the converted UTF-8 text
    REQUIRE(Succeeded(Sq::Execute(db.stmt)));
    callback.RunPostExecute();
    db.Run("SELECT a FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto stored = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, stored, &indicator)));
    CHECK(stored
          == "Gr\xC3\xBC\xC3\x9F"
             "e \xF0\x9F\x98\x80");
}

TEST_CASE("Sqlite3 binders: a NULL cell clears the string and reports NULL", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto const text = ReadLiteral<std::string>(db, "SELECT NULL", "poison");
    CHECK(text.result == SqlResult::Success);
    CHECK(text.indicator == SqlNullData);
    CHECK(text.value.empty());
    auto const wide = ReadLiteral<std::u16string>(db, "SELECT NULL", u"poison");
    CHECK(wide.indicator == SqlNullData);
    CHECK(wide.value.empty());
    auto const bytes = ReadLiteral<SqlBinary>(db, "SELECT NULL", SqlBinary { 0x01 });
    CHECK(bytes.indicator == SqlNullData);
    CHECK(bytes.value.empty());
}

// Review Focus 2
TEST_CASE("Native: a SELECT parameter may die as soon as Execute() returned", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(a INTEGER)");
    (void) stmt.ExecuteDirect("INSERT INTO t VALUES (1), (2), (3)");
    stmt.Prepare("SELECT ? FROM t ORDER BY a");
    auto cursor = [&] {
        auto parameter = std::string(64, 'p'); // heap storage, gone when the lambda returns
        auto executed = stmt.Execute(parameter);
        std::ranges::fill(parameter, '!');
        return executed;
    }();
    auto rows = 0;
    while (cursor.FetchRow())
    {
        CHECK(cursor.GetColumn<std::string>(1) == std::string(64, 'p'));
        ++rows;
    }
    CHECK(rows == 3);
}

// Bind once, fetch many: correct on the native driver by construction, as on ODBC, whose binders keep their post-fetch
// fix-ups for every row (the [BindOnce] tests). The native reader mechanism is new code, so this is pinned here.
TEST_CASE("Native: a string output column bound once stays correct across many rows", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    // lengths 0..39 after the prefix, growing and shrinking
    auto cursor = stmt.ExecuteDirect(
        "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 1000) SELECT i, printf('row-%d-%s', "
        "i, substr('0123456789012345678901234567890123456789', 1, i % 40)), length(printf('row-%d-', i)) + (i % 40) "
        "FROM n");
    auto id = 0;
    auto text = std::string {};
    auto expectedLength = 0;
    cursor.BindOutputColumns(&id, &text, &expectedLength);
    auto rows = 0;
    while (cursor.FetchRow())
    {
        ++rows;
        REQUIRE(id == rows);
        REQUIRE(text.size() == static_cast<std::size_t>(expectedLength));
        REQUIRE(text.starts_with(std::format("row-{}-", id)));
    }
    CHECK(rows == 1000);
}

TEST_CASE("Native: bound output columns for strings reuse their storage", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    auto cursor =
        stmt.ExecuteDirect("SELECT 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' UNION ALL SELECT 'bb' UNION ALL SELECT ''");
    auto text = std::string {};
    cursor.BindOutputColumns(&text);
    REQUIRE(cursor.FetchRow());
    CHECK(text.size() == 40);
    auto const* const storage = text.data();
    REQUIRE(cursor.FetchRow());
    CHECK(text == "bb");
    CHECK(text.data() == storage); // no allocation for a shorter row
    REQUIRE(cursor.FetchRow());
    CHECK(text.empty());
}

TEST_CASE("Native: bound output columns for wide strings and binaries across rows", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    auto cursor = stmt.ExecuteDirect("SELECT 'Grüße, Grüße, Grüße, Grüße', x'0102030405060708090A0B0C0D0E0F10', 'abcdefghij'"
                                     " UNION ALL SELECT 'x', x'01', 'ab  '"
                                     " UNION ALL SELECT NULL, NULL, NULL");
    auto wide = std::u16string {};
    auto bytes = SqlBinary {};
    auto fixed = SqlTrimmedFixedString<8> {};
    cursor.BindOutputColumns(&wide, &bytes, &fixed); // bound once
    REQUIRE(cursor.FetchRow());
    CHECK(wide == u"Grüße, Grüße, Grüße, Grüße");
    CHECK(bytes
          == SqlBinary { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10 });
    CHECK(fixed.str() == "abcdefgh");
    auto const* const wideStorage = wide.data();
    auto const* const byteStorage = bytes.data();
    REQUIRE(cursor.FetchRow());
    CHECK(wide == u"x");
    CHECK(wide.data() == wideStorage); // no allocation for a shorter row
    CHECK(bytes == SqlBinary { 0x01 });
    CHECK(bytes.data() == byteStorage);
    CHECK(fixed.str() == "ab");
    REQUIRE(cursor.FetchRow());
    CHECK(wide.empty());
    CHECK(bytes.empty());
    CHECK(fixed.empty());
}

#endif

// }}}

// {{{ Optional output columns and non-UTF-8 text on the native driver

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

// A bound-once optional column is read through the optional itself on every row: NULL disengages it, a value engages
// it again, and an engaged string keeps its storage for a value that fits.
TEST_CASE("Native: optional output columns bound once alternate between values and NULL", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(id INTEGER, s TEXT, i INTEGER, d TEXT, b BLOB)");
    auto const longText = [](char c, std::size_t n) {
        return std::string(n, c);
    };
    (void) stmt.ExecuteDirect(std::format("INSERT INTO t VALUES (1, '{}', 1, '2025-03-14 13:59:26.500', x'0102'),"
                                          " (2, NULL, NULL, NULL, NULL),"
                                          " (3, '{}', 3, '2025-03-15 00:00:00', x'03'),"
                                          " (4, '{}', 4, '2025-03-16 01:02:03', x''),"
                                          " (5, NULL, NULL, NULL, NULL),"
                                          " (6, '{}', 6, '2025-03-17 23:59:59', x'0405060708')",
                                          longText('a', 40),
                                          longText('b', 60),
                                          longText('c', 20),
                                          longText('d', 50)));
    auto cursor = stmt.ExecuteDirect("SELECT s, i, d, b FROM t ORDER BY id");
    auto text = std::optional<std::string> {};
    auto number = std::optional<int> {};
    auto dateTime = std::optional<SqlDateTime> {};
    auto bytes = std::optional<SqlBinary> {};
    cursor.BindOutputColumns(&text, &number, &dateTime, &bytes); // bound once
    using namespace std::chrono;

    REQUIRE(cursor.FetchRow());
    CHECK(text == longText('a', 40));
    CHECK(number == 1);
    CHECK(dateTime == SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 500ms });
    REQUIRE(bytes.has_value());
    CHECK(bytes.value_or(SqlBinary {}) == SqlBinary { 0x01, 0x02 }); // the expected bytes are not empty

    REQUIRE(cursor.FetchRow());
    CHECK_FALSE(text.has_value());
    CHECK_FALSE(number.has_value());
    CHECK_FALSE(dateTime.has_value());
    CHECK_FALSE(bytes.has_value());

    REQUIRE(cursor.FetchRow());
    CHECK(text == longText('b', 60));
    CHECK(number == 3);
    CHECK(dateTime == SqlDateTime { 2025y, March, 15d, 0h, 0min, 0s });
    REQUIRE(bytes.has_value());
    CHECK(bytes.value_or(SqlBinary {}) == SqlBinary { 0x03 }); // the expected bytes are not empty
    REQUIRE(text.has_value());
    auto const* const storage = UnwrapOptional(text).data();

    REQUIRE(cursor.FetchRow());
    CHECK(text == longText('c', 20));
    CHECK(UnwrapOptional(text).data() == storage); // an engaged string is read into in place
    CHECK(number == 4);
    CHECK(dateTime == SqlDateTime { 2025y, March, 16d, 1h, 2min, 3s });
    REQUIRE(bytes.has_value());
    CHECK((bytes.has_value() && bytes->empty()));

    REQUIRE(cursor.FetchRow());
    CHECK_FALSE(text.has_value());
    CHECK_FALSE(number.has_value());
    CHECK_FALSE(dateTime.has_value());
    CHECK_FALSE(bytes.has_value());

    REQUIRE(cursor.FetchRow());
    CHECK(text == longText('d', 50));
    CHECK(number == 6);
    CHECK(dateTime == SqlDateTime { 2025y, March, 17d, 23h, 59min, 59s });
    REQUIRE(bytes.has_value());
    CHECK(bytes.value_or(SqlBinary {}) == SqlBinary { 0x04, 0x05, 0x06, 0x07, 0x08 }); // the expected bytes are not empty

    CHECK_FALSE(cursor.FetchRow());
}

namespace
{

/// Reads the first column of @p sql on a native connection into a @p T through GetColumn.
template <typename T>
T ReadNative(SqlConnection& connection, std::string const& sql)
{
    auto stmt = SqlStatement { connection };
    auto cursor = stmt.ExecuteDirect(sql);
    REQUIRE(cursor.FetchRow());
    auto value = T {};
    REQUIRE(cursor.GetColumn(1, &value));
    return value;
}

} // namespace

// A UTF-32 target reads the code points of the UTF-16 text (what the ODBC UTF-32 binder reads too), with nothing
// dropped at the end or after a byte that is not UTF-8.
TEST_CASE("Native: UTF-32 targets read the code points of the UTF-16 text", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    for (auto const* const cell: {
             "'x' || char(65533)",         // a trailing U+FFFD
             "CAST(x'53DF65' AS TEXT)",    // a lead byte followed by a byte that does not continue it
             "CAST(x'41E282' AS TEXT)",    // a sequence truncated at the end
             "'a' || char(128512) || 'b'", // a supplementary-plane character
         })
    {
        INFO(cell);
        auto const sql = std::format("SELECT {}", cell);
        auto const utf16 = ReadNative<std::u16string>(connection, sql);
        auto const utf32 = ReadNative<std::u32string>(connection, sql);
        CHECK(utf32 == ToUtf32(utf16));
        CHECK(ReadNative<SqlUtf32String<8>>(connection, sql).str() == std::u32string_view { utf32 });
    }
    CHECK(ReadNative<std::u32string>(connection, "SELECT 'x' || char(65533)") == U"x�");
    CHECK(ReadNative<std::u32string>(connection, "SELECT CAST(x'53DF65' AS TEXT)") == U"S�e");
    CHECK(ReadNative<std::u32string>(connection, "SELECT 'a' || char(128512) || 'b'") == U"a\U0001F600b");
}

// A UTF-16 text with an unpaired surrogate is stored as the same text written as UTF-32 is: the library's converter
// makes each unpaired surrogate one U+FFFD (EF BF BD), for both widths. Well-formed UTF-16 is bound zero-copy and
// stored as the same UTF-8 too. (Bound straight through BindText16, SQLite's own UTF-16 translation would store
// something else for the unpaired surrogate; the binder no longer hands it such text.)
TEST_CASE("Native: a UTF-16 text with an unpaired surrogate is stored as its UTF-32 twin", "[Sqlite3Driver][Unicode]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(id INTEGER, v TEXT)");
    stmt.Prepare("INSERT INTO t VALUES (?, ?)");
    (void) stmt.Execute(1, std::u16string { u'a', char16_t { 0xD800 }, u'b' });  // unpaired high surrogate
    (void) stmt.Execute(2, std::u32string { U'a', char32_t { 0xD800 }, U'b' });  // the same code point
    (void) stmt.Execute(3, std::u16string { u'a', char16_t { 0xDC00 } });        // unpaired low, at the end
    (void) stmt.Execute(4, std::u16string { u"a\xD83D\xDE00z" });                // a well-formed pair
    (void) stmt.Execute(5, std::u32string { U'a', char32_t { 0x1F600 }, U'z' }); // its UTF-32 twin
    auto const hexOf = [&](int id) {
        return stmt.ExecuteDirectScalar<std::string>(std::format("SELECT hex(v) FROM t WHERE id = {}", id)).value_or("");
    };
    CHECK(hexOf(1) == "61EFBFBD62");
    CHECK(hexOf(2) == hexOf(1));
    CHECK(hexOf(3) == "61EFBFBD");
    CHECK(hexOf(4) == "61F09F98807A");
    CHECK(hexOf(5) == hexOf(4));
    CHECK(ReadNative<std::u16string>(connection, "SELECT v FROM t WHERE id = 1") == u"a�b");
}

// Bytes that are not UTF-8 (Windows-1252 text written through a narrow string) are stored unchanged and read back
// byte-exact into a narrow string, so the data stays recoverable; a UTF-16 target gets the library's decoding of the
// bytes (one U+FFFD per maximal ill-formed subpart) and keeps the bytes after it, a UTF-32 target the same code
// points. (The ODBC SQLite driver widens such bytes as Latin-1 instead: its artefact, see the cp1252 sections in
// DataBinderTests.cpp.)
TEST_CASE("Native: text that is not UTF-8 is stored unchanged and read as SQLite converts it", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(v VARCHAR(100))");
    auto const cp1252 = std::string { "Stra\xDF"
                                      "e mit H\xE4usern" };
    stmt.Prepare("INSERT INTO t VALUES (?)");
    (void) stmt.Execute(cp1252);
    CHECK(stmt.ExecuteDirectScalar<std::string>("SELECT hex(v) FROM t") == "53747261DF65206D69742048E4757365726E");
    CHECK(ReadNative<std::string>(connection, "SELECT v FROM t") == cp1252);
    CHECK(ReadNative<std::u16string>(connection, "SELECT v FROM t") == u"Stra�e mit H�usern");
    CHECK(ReadNative<std::u32string>(connection, "SELECT v FROM t") == U"Stra�e mit H�usern");
}

// A wide read decodes the stored bytes with the library's converters, one policy for every target: it equals
// ToUtf16 / ToUtf32 of the narrow read. SQLite's own UTF-16 conversion would read a lone continuation byte as
// U+0080..U+00BF, E2 82 41 as U+0082 'A', and accept an overlong form.
TEST_CASE("Native: a wide read of ill-formed UTF-8 is the library's decoding of the bytes", "[Sqlite3Driver][Unicode]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    struct Cell
    {
        std::string_view sql;      //!< The cell.
        std::u16string_view utf16; //!< What a UTF-16 read gives.
    };
    constexpr auto cells = std::array {
        Cell { .sql = "CAST(x'80' AS TEXT)", .utf16 = u"\uFFFD" },                 // a lone continuation byte
        Cell { .sql = "CAST(x'E28241' AS TEXT)", .utf16 = u"\uFFFDA" },            // a truncated sequence, then 'A'
        Cell { .sql = "CAST(x'F09F9841' AS TEXT)", .utf16 = u"\uFFFDA" },          // the same, four bytes long
        Cell { .sql = "CAST(x'E08282' AS TEXT)", .utf16 = u"\uFFFD\uFFFD\uFFFD" }, // an overlong form
    };
    for (auto const& cell: cells)
    {
        INFO(cell.sql);
        auto const sql = std::format("SELECT {}", cell.sql);
        auto const narrow = ReadNative<std::string>(connection, sql);
        auto const utf8 = std::u8string_view { reinterpret_cast<char8_t const*>(narrow.data()), narrow.size() };
        auto const utf16 = ReadNative<std::u16string>(connection, sql);
        CHECK(utf16 == cell.utf16);
        CHECK(utf16 == ToUtf16(utf8));
        CHECK(ReadNative<std::u32string>(connection, sql) == ToUtf32(utf8));
        CHECK(ReadNative<SqlUtf16String<8>>(connection, sql).str() == std::u16string_view { utf16 });
    }
}

#endif

// }}}

// {{{ DataMapper reads on the native driver

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

/// An ordinary all-fixed-width record (no staged column), the shape the DataMapper's row-wise fast path takes where
/// the driver has row arrays.
struct NativeLedgerEntry
{
    static constexpr std::string_view TableName = "NativeLedgerEntry";

    Field<std::int64_t, PrimaryKey::ServerSideAutoIncrement> Id;
    Field<std::int16_t> Account;
    Field<double> Amount;
};

// The native driver has no row arrays: All(), First(n) and Range() read an all-fixed-width record per row.
TEST_CASE("Native: DataMapper All, First and Range read ordinary records", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    {
        auto stmt = SqlStatement { connection };
        (void) stmt.ExecuteDirect(
            R"(CREATE TABLE "NativeLedgerEntry"("Id" INTEGER PRIMARY KEY, "Account" SMALLINT, "Amount" REAL))");
        (void) stmt.ExecuteDirect(
            R"(INSERT INTO "NativeLedgerEntry" VALUES (1, 10, 1.5), (2, 20, 2.5), (3, 30, 3.5), (4, -40, -4.5))");
    }
    auto dm = DataMapper { std::move(connection) };
    auto const accountsOf = [](std::vector<NativeLedgerEntry> const& entries) {
        auto accounts = std::vector<std::int16_t> {};
        for (auto const& entry: entries)
            accounts.push_back(entry.Account.Value());
        return accounts;
    };
    auto const all = dm.Query<NativeLedgerEntry>().OrderBy("Id").All();
    CHECK(accountsOf(all) == std::vector<std::int16_t> { 10, 20, 30, -40 });
    REQUIRE(all.size() == 4);
    CHECK(all[3].Amount.Value() == -4.5);
    CHECK(accountsOf(dm.Query<NativeLedgerEntry>().OrderBy("Id").First(2)) == std::vector<std::int16_t> { 10, 20 });
    CHECK(accountsOf(dm.Query<NativeLedgerEntry>().OrderBy("Id").Range(1, 2)) == std::vector<std::int16_t> { 20, 30 });
}

#endif

// }}}

// {{{ SqlVariant on the native driver

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

TEST_CASE("Native: expression columns fall back to the value's storage class", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    auto cursor = stmt.ExecuteDirect("SELECT 1 + 1, 1.5 * 2, 'a' || 'b', x'0102', NULL");
    REQUIRE(cursor.FetchRow());
    CHECK(std::holds_alternative<long long>(cursor.GetColumn<SqlVariant>(1).value));
    CHECK(std::holds_alternative<double>(cursor.GetColumn<SqlVariant>(2).value));
    CHECK(std::holds_alternative<std::string>(cursor.GetColumn<SqlVariant>(3).value));
    CHECK(std::holds_alternative<SqlBinary>(cursor.GetColumn<SqlVariant>(4).value));
    CHECK(cursor.GetColumn<SqlVariant>(5).IsNull());
    CHECK(cursor.ColumnSqlType(1).value() == SqlResultColumnType::BigInt);
    CHECK_FALSE(cursor.ColumnSqlType(6).has_value());
}

namespace
{

/// @return Whether @p variant holds alternative @p A with the value @p expected.
template <typename A>
bool Holds(SqlVariant const& variant, A const& expected)
{
    auto const* const held = std::get_if<A>(&variant.value);
    return held != nullptr && *held == expected;
}

} // namespace

// A column bound once as SqlVariant is read through the variant itself on every row: the alternative follows the
// value, and NULL reads as SqlNullValue.
TEST_CASE("Native: a SqlVariant output column bound once follows the values across rows", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(id INTEGER, i INTEGER, s VARCHAR(80), e)");
    (void) stmt.ExecuteDirect(std::format("INSERT INTO t VALUES (1, 7, '{}', 1.5), (2, NULL, NULL, NULL),"
                                          " (3, 9, '{}', x'0102'), (4, 10, '1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F', 'x')",
                                          std::string(60, 'a'),
                                          std::string(20, 'b')));
    auto cursor = stmt.ExecuteDirect("SELECT i, s, e FROM t ORDER BY id");
    auto number = SqlVariant {};
    auto text = SqlVariant {};
    auto any = SqlVariant {};
    cursor.BindOutputColumns(&number, &text, &any); // bound once

    REQUIRE(cursor.FetchRow());
    CHECK(Holds(number, 7));
    REQUIRE(std::holds_alternative<std::string>(text.value));
    CHECK(std::get<std::string>(text.value) == std::string(60, 'a'));
    CHECK(Holds(any, 1.5)); // no declared type: the storage class decides

    REQUIRE(cursor.FetchRow());
    CHECK(number.IsNull());
    CHECK(text.IsNull());
    CHECK(any.IsNull());

    REQUIRE(cursor.FetchRow());
    CHECK(Holds(number, 9));
    REQUIRE(std::holds_alternative<std::string>(text.value));
    CHECK(std::get<std::string>(text.value) == std::string(20, 'b'));
    REQUIRE(std::holds_alternative<SqlBinary>(any.value));
    CHECK(std::get<SqlBinary>(any.value) == SqlBinary { 0x01, 0x02 });

    REQUIRE(cursor.FetchRow());
    CHECK(Holds(number, 10));
    CHECK(Holds(text, SqlGuid::TryParse("1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F").value_or(SqlGuid {})));
    REQUIRE(std::holds_alternative<std::string>(any.value));
    CHECK(std::get<std::string>(any.value) == "x");

    CHECK_FALSE(cursor.FetchRow());
}

// A read before the first fetch (no current row) fails with 24000 and leaves the variant's string as it was; the read
// of the fetched row then replaces it. This covers the no-current-row path only: the read fails before an alternative
// is chosen. A failure after the choice (the string arm can fail only with HY001, out of memory) cannot be provoked
// through the public API.
TEST_CASE("Native: a SqlVariant read before the first fetch fails and keeps the string it held", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("SELECT 'short'");
    auto variant = SqlVariant { std::string(100, 'x') };
    auto indicator = SqlIndicator {};
    auto callback = TestBinderCallback {};
    CHECK(SqlDataBinder<SqlVariant>::GetColumn(db.stmt, 1, &variant, &indicator, callback) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "24000"); // the row is pending, not current yet
    CHECK(Holds(variant, std::string(100, 'x')));
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    CHECK(SqlDataBinder<SqlVariant>::GetColumn(db.stmt, 1, &variant, &indicator, callback) == SqlResult::Success);
    CHECK(Holds(variant, std::string { "short" }));
}

// A date, time or timestamp column holding text that is not one reads as that text: a variant follows the stored
// value. The typed binders keep refusing it with 22007.
TEST_CASE("Native: a SqlVariant reads unparsable text in a date or time column as text", "[Sqlite3Driver]")
{
    using namespace std::chrono;
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(id INTEGER, d DATE, t TIME, ts TIMESTAMP)");
    (void) stmt.ExecuteDirect("INSERT INTO t VALUES (1, 'n/a', 'n/a', 'n/a'), (2, '', '', ''),"
                              " (3, '2025-03-14', '13:59:26', '2025-03-14 13:59:26')");
    auto cursor = stmt.ExecuteDirect("SELECT d, t, ts FROM t ORDER BY id");
    auto const read = [&](SqlColumnIndex column) {
        return cursor.GetColumn<SqlVariant>(column);
    };
    for (auto const* const text: { "n/a", "" })
    {
        INFO(text);
        REQUIRE(cursor.FetchRow());
        CHECK(Holds(read(1), std::string { text }));
        CHECK(Holds(read(2), std::string { text }));
        CHECK(Holds(read(3), std::string { text }));
    }
    REQUIRE(cursor.FetchRow());
    CHECK(Holds(read(1), SqlDate { 2025y, March, 14d }));
    CHECK(Holds(read(2), SqlTime { 13h, 59min, 26s }));
    CHECK(Holds(read(3), SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s }));
    CHECK_FALSE(cursor.FetchRow());

    auto typed = stmt.ExecuteDirect("SELECT d FROM t WHERE id = 1");
    REQUIRE(typed.FetchRow());
    auto date = SqlDate {};
    auto indicator = SqlIndicator {};
    auto callback = TestBinderCallback {};
    stmt.VisitDriver("reading the date", [&](Sq::Statement& native) {
        CHECK(SqlDataBinder<SqlDate>::GetColumn(native, 1, &date, &indicator, callback) == SqlResult::Error);
        CHECK(Sq::Diagnose(native).sqlState == "22007");
    });
}

// ExecuteWithVariants binds each alternative through its own binder, text and bytes by reference to the variants in
// the caller's container (alive until Execute returns).
TEST_CASE("Native: ExecuteWithVariants binds every alternative", "[Sqlite3Driver]")
{
    using namespace std::chrono;
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(a, b, c, d, e, f, g, h)");
    stmt.Prepare("INSERT INTO t VALUES (?, ?, ?, ?, ?, ?, ?, ?)");
    auto const values = std::vector<SqlVariant> {
        SqlVariant { 42 },
        SqlVariant { std::string(40, 't') },
        SqlVariant { std::u16string { u"äöü" } },
        SqlVariant { SqlBinary { 0x00, 0x01, 0xFF } },
        SqlVariant { SqlNullValue },
        SqlVariant { 2.5 },
        SqlVariant { SqlDate { 2025y, March, 14d } },
        SqlVariant { SqlGuid::TryParse("1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F").value_or(SqlGuid {}) },
    };
    (void) stmt.ExecuteWithVariants(values);
    auto cursor = stmt.ExecuteDirect("SELECT typeof(a) || ':' || quote(a), typeof(b) || ':' || quote(b),"
                                     " typeof(c) || ':' || hex(c), typeof(d) || ':' || quote(d),"
                                     " typeof(e), typeof(f) || ':' || quote(f), typeof(g) || ':' || quote(g),"
                                     " typeof(h) || ':' || quote(h) FROM t");
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "integer:42");
    CHECK(cursor.GetColumn<std::string>(2) == std::format("text:'{}'", std::string(40, 't')));
    CHECK(cursor.GetColumn<std::string>(3) == "text:C3A4C3B6C3BC");
    CHECK(cursor.GetColumn<std::string>(4) == "blob:X'0001FF'");
    CHECK(cursor.GetColumn<std::string>(5) == "null");
    CHECK(cursor.GetColumn<std::string>(6) == "real:2.5");
    CHECK(cursor.GetColumn<std::string>(7) == "text:'2025-03-14'");
    CHECK(cursor.GetColumn<std::string>(8) == "text:'1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F'");
}

// Reading a SqlVariant without a current row, or of a column out of range, is the error the read reports, not NULL.
TEST_CASE("Native: a SqlVariant read without a row or out of range is an error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("SELECT 1");
    auto variant = SqlVariant { 5 };
    auto indicator = SqlIndicator {};
    auto callback = TestBinderCallback {};
    CHECK(SqlDataBinder<SqlVariant>::GetColumn(db.stmt, 1, &variant, &indicator, callback) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "24000");
    CHECK(Holds(variant, 5)); // a failed read leaves the target as it was
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    CHECK(SqlDataBinder<SqlVariant>::GetColumn(db.stmt, 2, &variant, &indicator, callback) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "07009");
    CHECK(Holds(variant, 5));
    CHECK(SqlDataBinder<SqlVariant>::GetColumn(db.stmt, 1, &variant, &indicator, callback) == SqlResult::Success);
    CHECK(Holds(variant, 1LL));
}

// A value whose storage class contradicts the declared type reads by its storage class, and an integer too wide for
// a narrow integer column as long long: the declared type's alternative would silently change or refuse it.
TEST_CASE("Native: a SqlVariant follows a stored value that contradicts the declared type", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(id INTEGER PRIMARY KEY, i INTEGER, s SMALLINT, b BOOLEAN, v VARCHAR(8),"
                              " d DATE, x DECIMAL(10, 2))");
    (void) stmt.ExecuteDirect("INSERT INTO t VALUES (1099511627776, 1.5, 70000, 'yes', x'0102', 20250314, 1.5)");
    (void) stmt.ExecuteDirect("INSERT INTO t VALUES (1099511627777, 'abc', -7, 1, 'text', '2025-03-14', 'n/a')");
    (void) stmt.ExecuteDirect("INSERT INTO t VALUES (1099511627778, 1099511627776, 7, 0, 'text', NULL, 42)");
    auto cursor = stmt.ExecuteDirect("SELECT id, i, s, b, v, d, x FROM t ORDER BY id");
    auto const read = [&](SqlColumnIndex column) {
        return cursor.GetColumn<SqlVariant>(column);
    };
    using namespace std::chrono;

    REQUIRE(cursor.FetchRow());
    CHECK(Holds(read(1), 1LL << 40)); // INTEGER PRIMARY KEY: a rowid wider than int
    CHECK(Holds(read(2), 1.5));
    CHECK(Holds(read(3), 70000LL));
    CHECK(Holds(read(4), std::string { "yes" }));
    CHECK(Holds(read(5), SqlBinary { 0x01, 0x02 }));
    CHECK(Holds(read(6), 20250314LL));
    CHECK(Holds(read(7), std::string { "1.5" })); // DECIMAL is text to ODBC; a number fits a text arm

    REQUIRE(cursor.FetchRow());
    CHECK(Holds(read(1), (1LL << 40) + 1));
    CHECK(Holds(read(2), std::string { "abc" }));
    CHECK(Holds(read(3), short { -7 })); // a value that fits keeps the declared type's alternative
    CHECK(Holds(read(4), true));
    CHECK(Holds(read(5), std::string { "text" }));
    CHECK(Holds(read(6), SqlDate { 2025y, March, 14d }));
    CHECK(Holds(read(7), std::string { "n/a" }));

    REQUIRE(cursor.FetchRow());
    CHECK(Holds(read(2), 1LL << 40));
    CHECK(Holds(read(3), short { 7 }));
    CHECK(Holds(read(4), false));
    CHECK(read(6).IsNull());
    CHECK(Holds(read(7), std::string { "42" }));
    CHECK_FALSE(cursor.FetchRow());
}

// A null target is refused when it is bound, with a diagnostic, for the composite binders as for the leaves.
TEST_CASE("Native: binding a null optional or variant target is an error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    db.Direct("SELECT 1");
    auto indicator = SqlIndicator {};
    auto callback = TestBinderCallback {};
    CHECK(SqlDataBinder<std::optional<int>>::OutputColumn(db.stmt, 1, nullptr, &indicator, callback) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "HY009");
    CHECK(SqlDataBinder<SqlVariant>::OutputColumn(db.stmt, 1, nullptr, &indicator, callback) == SqlResult::Error);
    CHECK(Sq::Diagnose(db.stmt).sqlState == "HY009");
}

// Optionals of bool, char and a fixed-capacity string bound once over NULL / NULL / value / NULL rows.
TEST_CASE("Native: optional bool, char and fixed string bound once over NULL and values", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(id INTEGER, b BOOLEAN, c CHAR(1), s VARCHAR(8))");
    (void) stmt.ExecuteDirect("INSERT INTO t VALUES (1, NULL, NULL, NULL), (2, NULL, NULL, NULL),"
                              " (3, 1, 'x', 'abc'), (4, NULL, NULL, NULL)");
    auto cursor = stmt.ExecuteDirect("SELECT b, c, s FROM t ORDER BY id");
    auto flag = std::optional<bool> { false };
    auto letter = std::optional<char> { '?' };
    auto fixed = std::optional<SqlAnsiString<8>> { SqlAnsiString<8> { "zzz" } };
    cursor.BindOutputColumns(&flag, &letter, &fixed); // bound once
    for ([[maybe_unused]] auto const row: std::views::iota(0, 2))
    {
        REQUIRE(cursor.FetchRow());
        CHECK_FALSE(flag.has_value());
        CHECK_FALSE(letter.has_value());
        CHECK_FALSE(fixed.has_value());
    }
    REQUIRE(cursor.FetchRow());
    CHECK(flag == true);
    CHECK(letter == 'x');
    REQUIRE(fixed.has_value());
    CHECK(fixed->str() == "abc");
    REQUIRE(cursor.FetchRow());
    CHECK_FALSE(flag.has_value());
    CHECK_FALSE(letter.has_value());
    CHECK_FALSE(fixed.has_value());
    CHECK_FALSE(cursor.FetchRow());
}

// A failing read of the value inside an optional fails the fetch with the value's diagnostic; the optional is left
// engaged with a defined value, and the statement stays usable.
TEST_CASE("Native: a failing read inside an optional fails the fetch and leaves the statement usable", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    {
        auto cursor = stmt.ExecuteDirect("SELECT 'not a date'");
        auto dateTime = std::optional<SqlDateTime> {};
        cursor.BindOutputColumns(&dateTime);
        auto const fetchFailure = [&] {
            try
            {
                (void) cursor.FetchRow();
            }
            catch (SqlException const& error)
            {
                return error.info().sqlState;
            }
            return std::string {};
        };
        CHECK(fetchFailure() == "22007");
        CHECK(dateTime == SqlDateTime {}); // engaged for the read, which failed: a defined (default) value
    }
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT 42") == 42);
}

#endif

// }}}

// {{{ A successful call clears the kept error on the native driver

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

TEST_CASE("Native: a successful Fetch clears the failure of the row before", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "t"("id" INTEGER, "d" TEXT))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "t" VALUES (1, '2025-01-01'), (2, 'x'), (3, '2025-01-03'))");
    auto date = SqlDate {};
    auto cursor = stmt.ExecuteDirect(R"(SELECT "d" FROM "t" ORDER BY "id")");
    cursor.BindOutputColumns(&date);
    CHECK(cursor.FetchRow());
    CHECK_THROWS_AS(std::ignore = cursor.FetchRow(), SqlException); // 'x' is no date: 22007 from the reader
    CHECK(stmt.LastError().sqlState == "22007");
    CHECK(cursor.FetchRow());           // row 3
    CHECK(IsNoError(stmt.LastError())); // Fetch cleared it
}

// (ODBC reports no diagnostic after the failed commit, see the [CrossDriver] auto-rollback test, hence native only)
TEST_CASE("Native: a successful rollback clears the failed Commit from the connection's LastError", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "t"("id" INTEGER PRIMARY KEY))");
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        (void) stmt.ExecuteDirect(R"(INSERT INTO "t" VALUES (1))");
        CHECK_THROWS(stmt.ExecuteDirect(R"(INSERT OR ROLLBACK INTO "t" VALUES (1))")); // SQLite ends the transaction
        CHECK_THROWS(transaction.Commit());
        CHECK(connection.LastError().sqlState == "25000");
    } // the destructor's rollback succeeds
    CHECK(IsNoError(connection.LastError()));
}

namespace
{

/// Makes @p db keep a failure on its connection: an isolation level that does not exist fails with HY024.
/// @param db The native connection and statement to fail.
void KeepConnectionError(NativeDb& db)
{
    REQUIRE_FALSE(Succeeded(Sq::SetIsolation(db.connection, static_cast<SqlIsolationMode>(99))));
    REQUIRE(Sq::LastError(db.connection).sqlState == "HY024");
}

} // namespace

// The remaining operations: each one, run after a failure was kept, leaves no error behind.
TEST_CASE("Sqlite3 driver: SetAutoCommit clears the kept connection error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    KeepConnectionError(db);
    CHECK(Succeeded(Sq::SetAutoCommit(db.connection, false)));
    CHECK(IsNoError(Sq::LastError(db.connection)));
}

TEST_CASE("Sqlite3 driver: SetIsolation clears the kept connection error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    REQUIRE(Succeeded(Sq::SetAutoCommit(db.connection, false)));
    KeepConnectionError(db);
    CHECK(Succeeded(Sq::SetIsolation(db.connection, SqlIsolationMode::Serializable)));
    CHECK(IsNoError(Sq::LastError(db.connection)));
}

TEST_CASE("Sqlite3 driver: RollbackOpenTransaction clears the kept connection error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    REQUIRE(Succeeded(Sq::SetAutoCommit(db.connection, false)));
    REQUIRE(Succeeded(Sq::SetIsolation(db.connection, SqlIsolationMode::Serializable)));
    KeepConnectionError(db);
    CHECK(Sq::RollbackOpenTransaction(db.connection));
    CHECK(IsNoError(Sq::LastError(db.connection)));
}

// Statement: a reader failure in the first result set is kept; MoreResults to the second one clears it.
TEST_CASE("Sqlite3 driver: MoreResults to the next result set clears the kept error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto date = SqlDate {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 'x'; SELECT 1", false)));
    REQUIRE(Succeeded(Sq::RegisterOutputColumn(db.stmt, 1, &date, &indicator)));
    REQUIRE_FALSE(Succeeded(Sq::Fetch(db.stmt))); // 'x' is no date: 22007
    REQUIRE(Sq::Diagnose(db.stmt).sqlState == "22007");
    REQUIRE(Succeeded(Sq::UnbindColumns(db.stmt)));
    CHECK(Succeeded(Sq::MoreResults(db.stmt)));
    CHECK(IsNoError(Sq::Diagnose(db.stmt)));
}

// The empty-tail path of MoreResults: the failure of the last result set's reader is kept, MoreResults ends the
// statement with NoData and clears it.
TEST_CASE("Sqlite3 driver: MoreResults at the end of the results clears the kept error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    auto date = SqlDate {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 'x'", false)));
    REQUIRE(Succeeded(Sq::RegisterOutputColumn(db.stmt, 1, &date, &indicator)));
    REQUIRE_FALSE(Succeeded(Sq::Fetch(db.stmt))); // 'x' is no date: 22007
    REQUIRE(Sq::Diagnose(db.stmt).sqlState == "22007");
    CHECK(Sq::MoreResults(db.stmt) == SqlResult::NoData);
    CHECK(IsNoError(Sq::Diagnose(db.stmt)));
}

// Commit and SetAutoCommit(true) on an open transaction succeed and clear the error a failure left on the connection.
TEST_CASE("Sqlite3 driver: a successful Commit clears the kept connection error", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    REQUIRE(Succeeded(Sq::SetAutoCommit(db.connection, false)));
    REQUIRE(Sq::TransactionActive(db.connection));
    KeepConnectionError(db);
    CHECK(Succeeded(Sq::Commit(db.connection)));
    CHECK(IsNoError(Sq::LastError(db.connection)));

    REQUIRE(Succeeded(Sq::SetAutoCommit(db.connection, false)));
    KeepConnectionError(db);
    CHECK(Succeeded(Sq::SetAutoCommit(db.connection, true)));
    CHECK(IsNoError(Sq::LastError(db.connection)));
}

// A failure kept between Execute and the first Fetch (here a ColumnType call with a bad index) is gone once that
// Fetch, taken from the PendingRow phase, succeeds.
TEST_CASE("Sqlite3 driver: the first Fetch clears an error kept since Execute", "[Sqlite3Driver]")
{
    auto db = NativeDb {};
    REQUIRE(Succeeded(Sq::ExecuteDirect(db.stmt, "SELECT 1", false)));
    REQUIRE_FALSE(Sq::ColumnType(db.stmt, 99).has_value());
    REQUIRE(Sq::Diagnose(db.stmt).sqlState == "07009");
    CHECK(Succeeded(Sq::Fetch(db.stmt)));
    CHECK(IsNoError(Sq::Diagnose(db.stmt)));
}

#endif

// }}}

// {{{ Batches, ODBC-only operations and the prepared-statement cache on the native driver

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

namespace
{
struct BatchRow
{
    int id;
    SqlAnsiString<20> name;
};
} // namespace

// Every ExecuteBatch overload taking typed ranges or rows runs bind/step/reset per row on the native driver: no
// native (parameter-array) batch is ever reported, also for column types that take the native batch on ODBC.
TEST_CASE("Native: ExecuteBatch takes the soft path, column-major and row-major", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(id INTEGER, name TEXT)");
    auto probe = FastPath::Probe {};
    auto stats = SqlStatisticsSnapshot {};
    {
        auto const statistics = FastPath::StatisticsScope {};
        auto const installed = ScopedSqlLogger { probe }; // the probe IS the logger for the rest of the scope
        stmt.Prepare("INSERT INTO t VALUES (?, ?)");
        auto const ids = std::vector { 1, 2, 3 }; // both columns native-batchable on ODBC
        auto const scores = std::vector { 1.5, 2.5, 3.5 };
        (void) stmt.ExecuteBatch(ids, scores);
        auto const rows = std::vector<BatchRow> { { .id = 4, .name = "four" }, { .id = 5, .name = "five" } };
        (void) stmt.ExecuteBatch(
            std::span { rows },
            [](BatchRow const& r) -> auto const& { return r.id; },
            [](BatchRow const& r) -> auto const& { return r.name; });
        stats = FastPath::StatisticsScope::Snapshot();
    }
    CHECK(probe.nativeBatches == 0);
    // The column-major soft path reports each row only to the statistics (one ExecuteBatch sample per row, where the
    // native path records one sample for the whole batch); the row-major soft path also logs each row's OnExecute,
    // which shows the probe was really installed.
    CHECK(stats[SqlStatisticsOperation::ExecuteBatch].Total() == 3);
    CHECK(stats[SqlStatisticsOperation::Execute].Total() == 2);
    CHECK(probe.executes == 2);
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT count(*) FROM t") == 5);
    CHECK(stmt.ExecuteDirectScalar<std::string>("SELECT name FROM t WHERE id = 5") == "five");
    CHECK(stmt.ExecuteDirectScalar<double>("SELECT name FROM t WHERE id = 3") == 3.5);
}

// The ODBC-only entry points fail on a native statement with the one unsupported-operation error, and leave the
// statement usable.
TEST_CASE("Native: ODBC-only operations fail with the one error", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(a INTEGER)");
    auto const notSupported = [](std::string_view operation) {
        return Catch::Matchers::Predicate<SqlException>([operation](SqlException const& e) {
            return e.info().sqlState == "IM001" && e.info().nativeErrorCode == 0
                   && e.info().message == std::format("{} is not supported by the SQLite3 driver", operation);
        });
    };
    auto const values = std::vector { 1, 2 };
    stmt.Prepare("INSERT INTO t VALUES (?)");
    CHECK_THROWS_MATCHES(stmt.ExecuteBatchNative(values), SqlException, notSupported("ExecuteBatchNative"));
    #if defined(LIGHTWEIGHT_DRIVER_ODBC)
    CHECK_THROWS_MATCHES(stmt.ExecuteBatchFetch("SELECT a FROM t", 16), SqlException, notSupported("ExecuteBatchFetch"));
    auto const raw = std::array<SqlRawColumn, 1> {};
    CHECK_THROWS_MATCHES(stmt.ExecuteBatch(std::span<SqlRawColumn const> { raw }, 1),
                         SqlException,
                         notSupported("ExecuteBatch(SqlRawColumn)"));
    #endif
    // ExecuteBatchNative checks its arguments before it refuses, as on ODBC: a column count that does not match the
    // parameters, uneven rows.
    CHECK_THROWS_AS(stmt.ExecuteBatchNative(values, values), std::invalid_argument);
    (void) stmt.ExecuteDirect("CREATE TABLE pairs(a INTEGER, b INTEGER)");
    stmt.Prepare("INSERT INTO pairs VALUES (?, ?)");
    CHECK_THROWS_AS(stmt.ExecuteBatchNative(values, std::vector { 1 }), std::invalid_argument);
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT count(*) FROM t") == 0); // and the statement still works
}

// Re-executing a write whose parameters were not bound again writes the values bound, as on ODBC, never NULLs. A number
// is copied when it is bound natively, so a change to the variable afterwards is not seen until it is bound again
// (through ODBC an int is bound by address and the change is seen: bind again after changing a value).
TEST_CASE("Native: re-executing a write without binding again writes the values bound", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(a INTEGER)");
    stmt.Prepare("INSERT INTO t VALUES (?)");
    auto value = 1;
    stmt.BindInputParameter(1, value);
    (void) stmt.Execute();
    value = 2;
    (void) stmt.Execute();
    stmt.BindInputParameter(1, value);
    (void) stmt.Execute();
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT count(*) FROM t WHERE a IS NULL") == 0);
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT sum(a) FROM t") == 4);
}

// The prepared-statement cache pools native handles (a hit per reuse), and the pooled handles die with the
// connection: the database file can be removed once the connection is gone.
TEST_CASE("Native: the prepared-statement cache reuses handles and dies with the connection", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("lightweight-native-cache", ".db");
    {
        auto connection = SqlConnection { SqliteConnectInfo { .database = Utf8Path(path) } };
        connection.SetPreparedStatementCacheCapacity(4);
        (void) SqlStatement { connection }.ExecuteDirect("CREATE TABLE t(a INTEGER)");
        for (auto const i: std::views::iota(0, 3))
        {
            auto stmt = SqlStatement { connection };
            stmt.Prepare("INSERT INTO t VALUES (?)");
            (void) stmt.Execute(i);
        } // each destructor pools its handle
        CHECK(connection.PreparedStatementCache().Stats().hits == 2);
        CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>("SELECT count(*) FROM t") == 3);
    }
    CHECK(std::filesystem::remove(path));
}

// A cache hit replaces the statement's handle. A handle that still holds the pending rest of a multi-statement text
// runs it first, as an uncached Prepare() does, rather than dropping it unrun with the handle.
TEST_CASE("Native: a prepared-statement cache hit runs the pending rest of an ExecuteDirect text", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    connection.SetPreparedStatementCacheCapacity(4);
    (void) SqlStatement { connection }.ExecuteDirect("CREATE TABLE t(a INTEGER)");
    {
        auto stmt = SqlStatement { connection };
        stmt.Prepare("SELECT count(*) FROM t");
    } // parks the prepared handle in the cache
    REQUIRE(connection.PreparedStatementCache().Size() == 1);

    auto stmt = SqlStatement { connection };
    auto cursor = stmt.ExecuteDirect("SELECT 1; INSERT INTO t VALUES (1)"); // the INSERT is pending
    REQUIRE(cursor.FetchRow());
    stmt.Prepare("SELECT count(*) FROM t"); // a cache hit
    CHECK(connection.PreparedStatementCache().Stats().hits == 1);
    auto counted = stmt.Execute();
    REQUIRE(counted.FetchRow());
    CHECK(counted.GetColumn<int>(1) == 1);
}

// Freeing a statement whose multi-statement text is not exhausted runs the rest of it, as DiscardResults does; a
// statement of the rest that fails stops it and is reported to the logger, since Free returns nothing.
TEST_CASE("Sqlite3 statement: freeing a statement runs its pending text and logs a failure of it", "[Sqlite3Driver]")
{
    auto captured = std::vector<std::string> {};
    auto& trace = SqlLogger::TraceLogger();
    auto* const previous = &SqlLogger::GetLogger();
    trace.SetLoggingSink([&](std::string message) { captured.push_back(std::move(message)); });
    SqlLogger::SetLogger(trace);
    auto const restore = detail::Finally([&] {
        SqlLogger::SetLogger(*previous);
        trace.SetLoggingSink({});
    });

    auto db = NativeDb {};
    db.Direct("CREATE TABLE t(a INTEGER PRIMARY KEY)");
    auto stmt = Sq::Statement {};
    REQUIRE(Succeeded(Sq::Allocate(db.connection, stmt)));
    REQUIRE(
        Succeeded(Sq::ExecuteDirect(stmt, "SELECT 1; INSERT INTO t VALUES (1); SELECT 2; INSERT INTO t VALUES (2)", true)));
    Sq::Free(stmt); // the rest of the text runs: both inserts
    REQUIRE(Succeeded(Sq::Allocate(db.connection, stmt)));
    REQUIRE(Succeeded(Sq::ExecuteDirect(stmt, "SELECT 1; INSERT INTO t VALUES (1); INSERT INTO t VALUES (3)", true)));
    Sq::Free(stmt); // the duplicate key fails and stops the text: 3 is not inserted, the failure is logged

    db.Direct("SELECT group_concat(a) FROM t");
    REQUIRE(Sq::Fetch(db.stmt) == SqlResult::Success);
    auto text = std::string_view {};
    auto indicator = SqlIndicator {};
    REQUIRE(Succeeded(Sq::ReadText(db.stmt, 1, text, &indicator)));
    CHECK(text == "1,2");
    CHECK(std::ranges::any_of(captured, [](std::string const& message) { return message.contains("23505"); }));
}

namespace
{

/// What @c Sqlite3ParseNumberText makes of @p text: "NULL", "int <n>", "real <x>" (as %.17g), "wide <n>" (an integer beyond
/// the signed range that fits 64 unsigned bits) or "wide" (one that does not).
std::string ParsedNumberText(std::string_view text)
{
    using Kind = detail::Sqlite3StoredNumber::Kind;
    auto const number = detail::Sqlite3ParseNumberText(text);
    switch (number.kind)
    {
        case Kind::Integer:
            return std::format("int {}", number.integer);
        case Kind::Real:
            return std::format("real {:.17g}", number.real); // C's %.17g: specified exactly
        case Kind::WideInteger:
            return number.fitsUnsigned ? std::format("wide {}", number.unsignedInteger) : std::string { "wide" };
        case Kind::Null:
            break;
    }
    return "NULL";
}

} // namespace

// The native text-to-number rule, as a pure function: the same answer on every platform, whatever std::from_chars or
// the strtod_l fallback would take on their own.
TEST_CASE("Native: Sqlite3ParseNumberText reads text that is wholly one finite number", "[Sqlite3Driver]")
{
    using namespace std::string_view_literals;
    struct Cell
    {
        std::string_view text;
        std::string_view parsed;
    };
    constexpr auto cells = std::array {
        Cell { .text = "12", .parsed = "int 12" },
        Cell { .text = "0", .parsed = "int 0" },
        Cell { .text = "0.0", .parsed = "real 0" },
        Cell { .text = "-0.0", .parsed = "real -0" },
        Cell { .text = "0009223372036854775808", .parsed = "wide 9223372036854775808" },
        Cell { .text = "12345678901234567890.0", .parsed = "real 1.2345678901234567e+19" },
        Cell { .text = "1e19", .parsed = "real 1e+19" },
        Cell { .text = "-0", .parsed = "int 0" },
        Cell { .text = "-9223372036854775808", .parsed = "int -9223372036854775808" },
        Cell { .text = "1e3", .parsed = "real 1000" },
        Cell { .text = "1.5", .parsed = "real 1.5" },
        Cell { .text = ".5", .parsed = "real 0.5" },
        Cell { .text = "-.5", .parsed = "real -0.5" },
        Cell { .text = "5.", .parsed = "real 5" },
        Cell { .text = "9223372036854775808", .parsed = "wide 9223372036854775808" },
        Cell { .text = "18446744073709551615", .parsed = "wide 18446744073709551615" },
        Cell { .text = "18446744073709551616", .parsed = "wide" },
        Cell { .text = "-9223372036854775809", .parsed = "wide" },
        Cell { .text = "1234567890123456789012345678901234567890", .parsed = "wide" },
        Cell { .text = "", .parsed = "NULL" },
        Cell { .text = "abc", .parsed = "NULL" },
        Cell { .text = "12abc", .parsed = "NULL" },
        Cell { .text = "-", .parsed = "NULL" },
        Cell { .text = "nan", .parsed = "NULL" },
        Cell { .text = "-nan", .parsed = "NULL" },
        Cell { .text = "INF", .parsed = "NULL" },
        Cell { .text = "-inf", .parsed = "NULL" },
        Cell { .text = " 5", .parsed = "NULL" },
        Cell { .text = "5 ", .parsed = "NULL" },
        Cell { .text = "+5", .parsed = "NULL" },
        Cell { .text = "0x10", .parsed = "NULL" },
        Cell { .text = "0X10", .parsed = "NULL" },
        Cell { .text = "1e400", .parsed = "NULL" },  // beyond the double range
        Cell { .text = "1e-400", .parsed = "NULL" }, // below it
        Cell { .text = "1e-310", .parsed = "NULL" }, // subnormal: refused, as the strtod_l fallback refuses it
        Cell { .text = "1\0"sv, .parsed = "NULL" },  // an embedded NUL
    };
    for (auto const& cell: cells)
    {
        INFO(std::format("text of {} bytes: {}", cell.text.size(), cell.text));
        CHECK(ParsedNumberText(cell.text) == cell.parsed);
    }
}

// Text that is an integer beyond the signed 64-bit range is never read rounded through a double into an integer: an
// unsigned 64-bit target takes it where it fits, any other integral target refuses it with 22003; a double target
// takes the double.
TEST_CASE("Native: an integer beyond the signed 64-bit range in text is read exactly or refused", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto const read = [&]<typename T>(std::string_view text, std::type_identity<T>) -> std::string {
        try
        {
            auto stmt = SqlStatement { connection };
            auto cursor = stmt.ExecuteDirect(std::format("SELECT '{}'", text));
            REQUIRE(cursor.FetchRow());
            auto const value = cursor.GetNullableColumn<T>(1);
            return value ? std::format("{}", *value) : "NULL";
        }
        catch (SqlException const& error)
        {
            return "error " + error.info().sqlState;
        }
    };
    // A double target is compared as a number, not as its formatting: the nearest double to the text.
    auto const readDouble = [&](std::string_view text) -> std::optional<double> {
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(std::format("SELECT '{}'", text));
        REQUIRE(cursor.FetchRow());
        return cursor.GetNullableColumn<double>(1);
    };
    constexpr auto asUint64 = std::type_identity<std::uint64_t> {};
    constexpr auto asInt64 = std::type_identity<std::int64_t> {};
    CHECK(read("12345678901234567890", asUint64) == "12345678901234567890");
    CHECK(read("12345678901234567890", asInt64) == "error 22003");
    CHECK(readDouble("12345678901234567890") == 12345678901234567890.0);
    CHECK(read("18446744073709551616", asUint64) == "error 22003");
    CHECK(read("-9223372036854775809", asInt64) == "error 22003");
    CHECK(read("-9223372036854775809", asUint64) == "error 22003");
    CHECK(readDouble("-9223372036854775809") == -9223372036854775809.0);
    CHECK(read("9223372036854775807", asInt64) == "9223372036854775807");
    // Text with a fraction or an exponent follows the real rule: the rounded double, truncated.
    CHECK(read("12345678901234567890.0", asUint64) == std::format("{}", static_cast<std::uint64_t>(12345678901234567890.0)));
}

// {{{ Bounded parameter slots of hand-bound executes

namespace
{

/// A value whose binder stages it, recording each staging slot it gets.
struct StagingProbe
{
    std::int64_t value;
};

/// The distinct staging slots handed to StagingProbe binds (a function-local static: no mutable global).
std::set<std::byte const*>& StagingProbeSlots()
{
    static auto slots = std::set<std::byte const*> {};
    return slots;
}

/// Reads column 1 of every row as a date and joins them as `YYYY-MM-DD`, separated by single blanks.
std::string ReadDates(SqlResultCursor cursor)
{
    auto text = std::string {};
    while (cursor.FetchRow())
    {
        auto const date = cursor.GetColumn<SqlDate>(1);
        if (!text.empty())
            text += ' ';
        auto const ymd = date.value();
        text += std::format("{:04}-{:02}-{:02}", int(ymd.year()), unsigned(ymd.month()), unsigned(ymd.day()));
    }
    return text;
}

} // namespace

template <>
struct Lightweight::SqlDataBinder<StagingProbe>
{
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    StagingProbe const& probe,
                                    SqlDataBinderCallback& cb)
    {
        StagingProbeSlots().insert(cb.ProvideBatchStagingBuffer(sizeof(std::int64_t)));
        return Driver::Sqlite3::BindInt64(stmt, column, probe.value);
    }
};

// A parameter bound by hand takes its slots from its own two banks: the bind fills the bank its binding does not read,
// and the bank it read is free once the bind succeeded. So a loop of bind + Execute() holds at most two bindings' slots
// per parameter, succeeding or failing alike, however many rounds it runs (as through ODBC, where the same
// SqlStatement code hands the slots out).
TEST_CASE("Native: hand-bound executes hold at most two bindings' slots per parameter", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "t"("a" INTEGER CHECK ("a" <> 50)))");
    stmt.Prepare(R"(INSERT INTO "t" VALUES (?))");
    StagingProbeSlots().clear();
    for (auto const i: std::views::iota(0, 100))
    {
        auto const probe = StagingProbe { .value = i };
        stmt.BindInputParameter(1, probe);
        if (i == 50)
            CHECK_THROWS_AS(stmt.Execute(), SqlException); // CHECK constraint: the failure path
        else
            (void) stmt.Execute();
    }
    CHECK(StagingProbeSlots().size() <= 2); // the parameter's two banks, not one slot per bind
    CHECK(stmt.ExecuteDirectScalar<std::int64_t>(R"(SELECT sum("a") FROM "t")") == 4900);

    // ExecuteWithVariants() without arguments runs the hand-bound parameters: their slots stay bounded the same way.
    stmt.Prepare(R"(INSERT INTO "t" VALUES (?))");
    StagingProbeSlots().clear();
    for (auto const i: std::views::iota(0, 10))
    {
        auto const probe = StagingProbe { .value = i };
        stmt.BindInputParameter(1, probe);
        (void) stmt.ExecuteWithVariants({});
    }
    CHECK(StagingProbeSlots().size() <= 2);

    // Execute() with arguments binds every parameter and reuses the bound bank in place.
    stmt.Prepare(R"(INSERT INTO "t" VALUES (?))");
    StagingProbeSlots().clear();
    for (auto const i: std::views::iota(0, 10))
        (void) stmt.Execute(StagingProbe { .value = 1000 + i });
    CHECK(StagingProbeSlots().size() == 1);
    CHECK(stmt.ExecuteDirectScalar<std::int64_t>(R"(SELECT count(*) FROM "t")") == 119);
}

// Execute() with arguments binds values that need not outlive the call. The first bind by hand after it resets that
// round's bindings, so a parameter not bound again fails the next Execute() with 07002 naming it, instead of reading a
// value that is gone; bound again, the statement executes as before.
TEST_CASE("Native: a bind by hand after an execute with arguments resets that round's bindings", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "t"("a" INTEGER, "b" TEXT))");
    stmt.Prepare(R"(INSERT INTO "t" VALUES (?, ?))");
    (void) stmt.Execute(1, std::string { "a temporary of the call" });

    auto const text = std::string { "bound by hand" };
    stmt.BindInputParameter(2, text);
    auto sqlState = std::string {};
    auto message = std::string {};
    try
    {
        (void) stmt.Execute();
    }
    catch (SqlException const& error)
    {
        sqlState = error.info().sqlState;
        message = error.info().message;
    }
    CHECK(sqlState == "07002");
    CHECK(message.contains("parameter 1 has no value"));

    // Parameter 1 bound again: both parameters are bound by hand and execute any number of times.
    auto const id = 2;
    stmt.BindInputParameter(1, id);
    (void) stmt.Execute();
    (void) stmt.Execute();
    auto reader = SqlStatement { connection };
    CHECK(reader.ExecuteDirectScalar<int>(R"(SELECT count(*) FROM "t")") == 3);
    CHECK(reader.ExecuteDirectScalar<int>(R"(SELECT count(*) FROM "t" WHERE "a" = 2 AND "b" = 'bound by hand')") == 2);
}

// A statement WITH result columns keeps its bindings (Sqlite3/Statement.hpp). Parameter 2 bound again alone takes its
// slots from its own other bank; parameter 1, not bound again, must still read its own value.
TEST_CASE("Native: a reading statement re-bound in part keeps its other parameter", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "t"("d" DATE))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "t" VALUES ('2025-03-14'), ('2026-01-01'), ('2027-07-07'))");
    stmt.Prepare(R"(SELECT "d" FROM "t" WHERE "d" = ? OR "d" = ? ORDER BY "d")");
    auto const first = SqlDate { std::chrono::year { 2025 }, std::chrono::March, std::chrono::day { 14 } };
    auto const second = SqlDate { std::chrono::year { 2026 }, std::chrono::January, std::chrono::day { 1 } };
    auto const third = SqlDate { std::chrono::year { 2027 }, std::chrono::July, std::chrono::day { 7 } };
    stmt.BindInputParameter(1, first);
    stmt.BindInputParameter(2, second);
    CHECK(ReadDates(stmt.Execute()) == "2025-03-14 2026-01-01");
    stmt.BindInputParameter(2, third);
    CHECK(ReadDates(stmt.Execute()) == "2025-03-14 2027-07-07"); // old #1, new #2
}

namespace
{

/// A text whose native binder binds a heap copy of it and hands the copy to the statement, as the converting binders
/// do, reporting the copy to @c observer.
struct ObservedText
{
    std::string value;
    std::weak_ptr<std::string const>* observer {};
};

} // namespace

template <>
struct Lightweight::SqlDataBinder<ObservedText>
{
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    ObservedText const& text,
                                    SqlDataBinderCallback& cb)
    {
        auto copy = std::make_shared<std::string const>(text.value);
        *text.observer = copy;
        return detail::KeepAliveIfBound(cb, column, copy, Driver::Sqlite3::BindText(stmt, column, *copy));
    }
};

// Parameters bound for a prepared query end with it when a direct query replaces it (series 1 of the #718 follow-ups):
// their copies are released, a direct query without parameters runs, and one with a parameter fails with 07002
// natively (the text is prepared afresh, see data-binder.md). The statement stays usable either way.
TEST_CASE("Native: a direct query after a bound prepared query releases its copies", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "t"("a" TEXT))");
    auto copy = std::weak_ptr<std::string const> {};
    auto const text = ObservedText { .value = "bound for the prepared query", .observer = &copy };
    stmt.Prepare(R"(INSERT INTO "t" VALUES (?))");
    stmt.BindInputParameter(1, text);
    REQUIRE_FALSE(copy.expired());
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT 42") == 42);
    CHECK(copy.expired());

    stmt.Prepare(R"(INSERT INTO "t" VALUES (?))");
    stmt.BindInputParameter(1, text);
    REQUIRE_FALSE(copy.expired());
    CHECK_THROWS_AS(stmt.ExecuteDirect("SELECT ?"), SqlException);
    CHECK(stmt.LastError().sqlState == "07002");
    CHECK(copy.expired());

    stmt.Prepare(R"(INSERT INTO "t" VALUES (?))");
    (void) stmt.Execute(text);
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT count(*) FROM "t")") == 1);
}

// A write statement re-bound in part keeps the other parameter's binding: the re-bound parameter takes a slot of its own
// rather than the one the other parameter still reads.
TEST_CASE("Native: a partly re-bound write statement keeps the other parameter", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "t"("a" INTEGER, "b" TEXT))");
    stmt.Prepare(R"(INSERT INTO "t" VALUES (?, ?))");
    auto const firstDate =
        SqlDate { std::chrono::year { 2025 }, std::chrono::March, std::chrono::day { 14 } }; // a staged type
    auto const secondDate = SqlDate { std::chrono::year { 2026 }, std::chrono::January, std::chrono::day { 1 } };
    auto const text = std::string { "first" };
    stmt.BindInputParameter(1, firstDate);
    stmt.BindInputParameter(2, text);
    (void) stmt.Execute();
    stmt.BindInputParameter(1, secondDate); // #2 not bound again
    (void) stmt.Execute();
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT count(*) FROM "t" WHERE "b" = 'first')") == 2);
    CHECK(stmt.ExecuteDirectScalar<std::string>(R"(SELECT "a" FROM "t" WHERE rowid = 2)") == "2026-01-01");
}

// }}}

#endif

// }}}

// {{{ A stale cached prepared statement on the native driver

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

namespace
{

/// The INSERT the stale-statement tests prepare twice, byte-identically, so that the second Prepare reuses the
/// handle's prepared statement.
constexpr auto StaleProbeInsert = std::string_view { R"(INSERT INTO "StaleProbe" ("a") VALUES (1))" };

/// Creates the table "StaleProbe" through @p stmt, then prepares and executes @ref StaleProbeInsert on it once.
/// @param stmt The statement, on a connection of its own.
/// @param column The column definition of "a".
void WarmUpStaleProbe(SqlStatement& stmt, std::string_view column)
{
    (void) stmt.ExecuteDirect(std::format(R"(CREATE TABLE "StaleProbe"("a" {}))", column));
    stmt.Prepare(StaleProbeInsert);
    (void) stmt.Execute();
}

/// @return The SQLSTATE of the SqlException @p stmt's Execute() throws; empty when it does not throw.
std::string ExecuteState(SqlStatement& stmt)
{
    try
    {
        (void) stmt.Execute();
        return {};
    }
    catch (SqlException const& e)
    {
        return e.info().sqlState;
    }
}

} // namespace

// SqlStatement::RetryStalePreparedStatement natively, without a fault seam: a cached prepared statement whose table was
// dropped fails its step with 42S02 (SQLite's "no such table"). The statement re-prepares once, announced by one
// warning; the re-prepare fails the same way, so the error reaches the caller, and no prepared text is left behind:
// once the table is back, the same text prepares and executes anew. (SQLite re-prepares a statement whose table was
// only re-created by itself, so natively the re-prepare never succeeds; through ODBC the fault seam pins that arm.)
TEST_CASE("Native: a cached prepared statement whose table was dropped is re-prepared once", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    WarmUpStaleProbe(stmt, "INTEGER");
    (void) SqlStatement { connection }.ExecuteDirect(R"(DROP TABLE "StaleProbe")");

    stmt.Prepare(StaleProbeInsert); // the same text: the handle's prepared statement is reused
    {
        auto const warnings = CapturingWarningLogger {};
        CHECK(ExecuteState(stmt) == "42S02");
        CHECK(warnings.CountWarningsContaining("Re-preparing statement after the server rejected the cached one (42S02)")
              == 1);
    }

    (void) SqlStatement { connection }.ExecuteDirect(R"(CREATE TABLE "StaleProbe"("a" INTEGER))");
    stmt.Prepare(StaleProbeInsert);
    CHECK(ExecuteState(stmt).empty());
    CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "StaleProbe")").value_or(-1) == 1);
}

// The complement: a failure that is not a stale statement (here a UNIQUE violation, 23505) leaves the cached prepared
// statement alone: no re-prepare, no warning.
TEST_CASE("Native: a cached prepared statement that fails for its data is not re-prepared", "[Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    WarmUpStaleProbe(stmt, "INTEGER UNIQUE");

    stmt.Prepare(StaleProbeInsert); // the same text: the handle's prepared statement is reused
    auto const warnings = CapturingWarningLogger {};
    CHECK(ExecuteState(stmt) == "23505");
    CHECK_FALSE(warnings.AnyWarningContains("Re-preparing statement"));
}

#endif

// }}}

// {{{ Connect retry on the native driver

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

namespace
{

/// Connect settings of the retry tests: no busy timeout (the retry loop is what waits) and WAL, which needs a write lock.
SqliteConnectInfo RetryTestConnectInfo(std::filesystem::path const& path)
{
    return SqliteConnectInfo { .database = Utf8Path(path),
                               .settings = SqliteConnectionSettings { .busyTimeout = std::chrono::milliseconds { 0 },
                                                                      .journalMode = SqliteJournalMode::Wal } };
}

/// Opens a database holding a write lock: a table with one row inserted inside an open BEGIN IMMEDIATE.
/// @param holder Receives the connection that holds the lock.
/// @param holderStmt Receives the statement whose transaction is open.
/// @param path The database file.
void HoldWriteLock(SqlConnection& holder, std::optional<SqlStatement>& holderStmt, std::filesystem::path const& path)
{
    REQUIRE(holder.Connect(SqliteConnectInfo { .database = Utf8Path(path) }));
    holderStmt.emplace(holder);
    (void) holderStmt->ExecuteDirect(R"(CREATE TABLE "t"("a" INTEGER))");
    (void) holderStmt->ExecuteDirect("BEGIN IMMEDIATE");
    (void) holderStmt->ExecuteDirect(R"(INSERT INTO "t" VALUES (1))");
}

} // namespace

// A native connect that finds its file locked applies PRAGMA journal_mode, gets SQLITE_BUSY -> 40001 (transient,
// class 40) and is retried by SqlConnection::Connect; the sleeper between the attempts releases the lock.
TEST_CASE("Native: Connect retries a busy database file until it is free", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("native-connect-retry", ".db");
    auto const files = ScopedDatabaseFile { path };
    auto holder = SqlConnection { std::nullopt };
    auto holderStmt = std::optional<SqlStatement> {};
    HoldWriteLock(holder, holderStmt, path);
    REQUIRE(holderStmt.has_value());
    if (!holderStmt.has_value())
        return;
    auto sleeper = RecordingRetrySleeper { 1, [holder = &*holderStmt] { (void) holder->ExecuteDirect("COMMIT"); } };
    auto connection = SqlConnection { std::nullopt };
    connection.SetConnectRetrySettings(SqlRetrySettings { .maxRetries = 2 }, &sleeper);
    REQUIRE(connection.Connect(RetryTestConnectInfo(path)));
    CHECK(sleeper.Calls() == 1); // attempt 1 failed busy, attempt 2 succeeded
    auto const count = SqlStatement { connection }.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "t")");
    CHECK(count.value_or(-1) == 1);
}

// A holder that never lets go: the connect is retried maxRetries times, then gives up with the transient busy state.
TEST_CASE("Native: Connect gives up when the busy database file stays locked", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("native-connect-giveup", ".db");
    auto const files = ScopedDatabaseFile { path };
    auto holder = SqlConnection { std::nullopt };
    auto holderStmt = std::optional<SqlStatement> {};
    HoldWriteLock(holder, holderStmt, path);
    auto sleeper = RecordingRetrySleeper {};
    auto connection = SqlConnection { std::nullopt };
    connection.SetConnectRetrySettings(SqlRetrySettings { .maxRetries = 2 }, &sleeper);
    CHECK_FALSE(connection.Connect(RetryTestConnectInfo(path)));
    CHECK(sleeper.Calls() == 2); // the first attempt and two retries
    CHECK(connection.LastError().sqlState == "40001");
}

// A permanent failure (the database cannot be opened) is not worth another attempt.
TEST_CASE("Native: Connect does not retry a database that cannot be opened", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("native-connect-missing-dir") / "no-such-directory" / "x.db";
    auto sleeper = RecordingRetrySleeper {};
    auto connection = SqlConnection { std::nullopt };
    connection.SetConnectRetrySettings(SqlRetrySettings { .maxRetries = 2 }, &sleeper);
    CHECK_FALSE(connection.Connect(RetryTestConnectInfo(path)));
    INFO("sqlstate " << connection.LastError().sqlState << ": " << connection.LastError().message);
    CHECK(sleeper.Calls() == 0);
}

// The native counterpart of the fault seam's "Connect retries a transient connect failure until it succeeds": the
// sleeper is handed the configured backoff (10 ms, doubling), and each retry is announced with a warning.
TEST_CASE("Native: Connect hands the sleeper the configured backoff delays", "[Sqlite3Driver]")
{
    auto const path = UniqueTempPath("native-connect-backoff", ".db");
    auto const files = ScopedDatabaseFile { path };
    auto holder = SqlConnection { std::nullopt };
    auto holderStmt = std::optional<SqlStatement> {};
    HoldWriteLock(holder, holderStmt, path);
    REQUIRE(holderStmt.has_value());
    if (!holderStmt.has_value())
        return;
    // Attempts 1 and 2 fail busy, attempt 3 succeeds.
    auto sleeper = RecordingRetrySleeper { 2, [holder = &*holderStmt] { (void) holder->ExecuteDirect("COMMIT"); } };
    auto const diagnostics = CapturingWarningLogger {};
    auto connection = SqlConnection { std::nullopt };
    connection.SetConnectRetrySettings(SqlRetrySettings { .maxRetries = 3,
                                                          .initialDelay = std::chrono::milliseconds { 10 },
                                                          .backoffMultiplier = 2.0,
                                                          .maxDelay = std::chrono::milliseconds { 1'000 },
                                                          .totalDelayBudget = std::chrono::milliseconds { 0 } },
                                       &sleeper);
    REQUIRE(connection.Connect(RetryTestConnectInfo(path)));
    CHECK(sleeper.Slept() == std::vector { std::chrono::milliseconds { 10 }, std::chrono::milliseconds { 20 } });
    CHECK(diagnostics.AnyWarningContains("retrying in 10 ms (1/3)"));
    CHECK(diagnostics.AnyWarningContains("retrying in 20 ms (2/3)"));
}

// The native counterpart of the fault seam's "Connect does not retry unless asked to": by default a busy file fails the
// connect at once.
TEST_CASE("Native: Connect does not retry a busy database file unless asked to", "[Sqlite3Driver]")
{
    REQUIRE(SqlConnection::DefaultConnectRetrySettings().maxRetries == 0);
    auto const path = UniqueTempPath("native-connect-no-retry", ".db");
    auto const files = ScopedDatabaseFile { path };
    auto holder = SqlConnection { std::nullopt };
    auto holderStmt = std::optional<SqlStatement> {};
    HoldWriteLock(holder, holderStmt, path);
    auto sleeper = RecordingRetrySleeper {};
    auto connection = SqlConnection { std::nullopt };
    CHECK(connection.ConnectRetrySettings().maxRetries == 0);
    connection.SetConnectRetrySettings(connection.ConnectRetrySettings(), &sleeper); // the default, observed
    CHECK_FALSE(connection.Connect(RetryTestConnectInfo(path)));
    CHECK(sleeper.Calls() == 0);
    CHECK(connection.LastError().sqlState == "40001");
}

#endif

// }}}
