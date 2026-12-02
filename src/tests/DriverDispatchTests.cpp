// SPDX-License-Identifier: Apache-2.0
//
// Tests of the driver-neutral dispatch layer (Driver/Dispatch.hpp): the functions that take a tagged
// statement or connection handle and call the bound driver's operation.

#include "SchemaTestSupport.hpp"
#include "Utils.hpp"

#include <Lightweight/DataBinder/Core.hpp>
#include <Lightweight/DataBinder/Primitives.hpp>
#include <Lightweight/DataBinder/StdOptional.hpp>
#include <Lightweight/Driver/Dispatch.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlError.hpp>
#include <Lightweight/SqlErrorDetection.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>
#include <Lightweight/SqlTransaction.hpp>
#include <Lightweight/SqliteDeclaredTypes.hpp>
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include <Lightweight/Driver/Odbc/Statement.hpp>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_predicate.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>

using namespace Lightweight;

namespace
{

/// Whether the dispatch function Execute resolves for an argument of type @p T.
template <typename T>
concept ExecuteDispatchesFor = requires(T& argument) { Lightweight::Driver::Execute(argument); };

} // namespace

// A dispatch function accepts handles only; it must not resolve for anything else (no recursion trap).
static_assert(!ExecuteDispatchesFor<int>);
static_assert(ExecuteDispatchesFor<Lightweight::Driver::StatementHandle>);
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
static_assert(Lightweight::Driver::NameOf(Lightweight::SqlDriverId::Odbc) == "ODBC");
#else
static_assert(Lightweight::Driver::NameOf(Lightweight::SqlDriverId::Odbc) == "unknown");
#endif

TEST_CASE("NotSupportedByDriver builds the one error", "[DriverDispatch]")
{
    auto const error = Driver::NotSupportedByDriver(SqlDriverId::Odbc, "ExecuteBatchFetch");
    CHECK(error.sqlState == "IM001");
    CHECK(error.nativeErrorCode == 0);
    // "ODBC" in a build with ODBC (pinned by the static_assert on NameOf above), "unknown" without it.
    CHECK(error.message
          == std::format("ExecuteBatchFetch is not supported by the {} driver", Driver::NameOf(SqlDriverId::Odbc)));
    CHECK(IsNotSupportedByDriverError(error));
    CHECK_FALSE(IsBindClassError(error));
    CHECK_FALSE(IsTransientError(error));
}

// An id exists in every build; what it answers depends on the driver set.
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
static_assert(Lightweight::Driver::IsEnabled(Lightweight::SqlDriverId::Odbc));
#else
static_assert(!Lightweight::Driver::IsEnabled(Lightweight::SqlDriverId::Odbc));
#endif

TEST_CASE("A driver id that is not enabled has no name and no capability", "[DriverDispatch]")
{
    // Until the SQLite3 driver joins the enabled driver set, IsEnabled(SqlDriverId::Sqlite3) is false in every
    // build and this runs its "unknown" arm; from then on the dual build runs its "SQLite3" arm.
    constexpr auto id = SqlDriverId::Sqlite3;
    CHECK(Driver::NameOf(id) == (Driver::IsEnabled(id) ? "SQLite3" : "unknown"));
    CHECK_FALSE(Driver::SupportsParameterArrays(id)); // false when not enabled, and false by the SQLite driver's own tag
    CHECK_FALSE(Driver::SupportsRowArrayFetch(id));
    CHECK_FALSE(Driver::StatementsDieWithConnection(id));
    CHECK_FALSE(Driver::TranscodesNarrowText(id));
    CHECK(Driver::NotSupportedByDriver(id, "x").message
          == (Driver::IsEnabled(id) ? "x is not supported by the SQLite3 driver"
                                    : "x is not supported by the unknown driver"));
}

TEST_CASE_METHOD(SqlTestFixture, "AllocateStatement binds the statement to the connection's driver", "[DriverDispatch]")
{
    auto connection = SqlConnection {};
    auto statement = Driver::StatementHandle {};
    REQUIRE(Succeeded(Driver::AllocateStatement(connection.DriverHandle(), statement)));
    CHECK_FALSE(statement.IsEmpty());
    CHECK(statement.DriverId() == connection.DriverId());
    Driver::Free(statement);
    CHECK(statement.IsEmpty());
}

TEST_CASE_METHOD(SqlTestFixture, "Diagnose reports the statement's own failure", "[DriverDispatch]")
{
    auto connection = SqlConnection {};
    auto statement = Driver::StatementHandle {};
    REQUIRE(Succeeded(Driver::AllocateStatement(connection.DriverHandle(), statement)));
    auto const result = Driver::ExecuteDirect(statement, "SELEC 1", connection.AcceptsWideQueryText());
    CHECK_FALSE(Succeeded(result));
    CHECK_FALSE(Driver::Diagnose(statement).message.empty());
    CHECK_FALSE(Driver::CheckResult(statement, result, std::source_location::current()));
    Driver::DiscardResults(statement); // leaves the handle reusable
    CHECK(Succeeded(Driver::ExecuteDirect(statement, "SELECT 1", connection.AcceptsWideQueryText())));
    Driver::Free(statement);
}

TEST_CASE("VisitIfSupported skips a callable the held driver cannot take; VisitRequired throws IM001", "[DriverDispatch]")
{
    struct NotADriverStruct
    {
    };
    auto statement = Driver::StatementHandle {};
    auto called = false;
    Driver::VisitIfSupported(statement, [&](NotADriverStruct&) { called = true; });
    CHECK_FALSE(called);
    // An empty handle holds the first enabled driver: ODBC where it is built, the SQLite3 driver otherwise. The
    // message names that driver.
    auto const expectedDriver = Driver::IsEnabled(SqlDriverId::Odbc) ? SqlDriverId::Odbc : SqlDriverId::Sqlite3;
    CHECK(statement.DriverId() == expectedDriver);
    auto const expected = std::format("probing is not supported by the {} driver", Driver::NameOf(expectedDriver));
    CHECK_THROWS_MATCHES(Driver::VisitRequired(statement, "probing", [](NotADriverStruct&) {}),
                         SqlException,
                         Catch::Matchers::Predicate<SqlException>([&expected](SqlException const& e) {
                             return e.info().sqlState == "IM001" && e.info().message == expected;
                         }));
}

namespace
{
struct NotBindable
{
};
struct NoSuchStatement
{
};
} // namespace

static_assert(SqlInputParameterBinder<int>);
static_assert(SqlInputParameterBinder<std::optional<int>>);
static_assert(!SqlInputParameterBinder<NotBindable>);
static_assert(!SqlInputParameterBinder<std::optional<NotBindable>>);
static_assert(!SqlOutputColumnBinder<std::optional<NotBindable>>);
static_assert(!SqlGetColumnNativeType<std::optional<NotBindable>>);
// A composite binder is not offered for a statement type its inner binder does not support. (A concept, not a
// bare requires-expression: outside a template an invalid requirement makes the program ill-formed.)
template <typename Stmt>
concept OptionalIntBindsOn = requires(Stmt& s, std::optional<int> const& v, SqlDataBinderCallback& cb) {
    SqlDataBinder<std::optional<int>>::InputParameter(s, SqlColumnIndex { 1 }, v, cb);
};
static_assert(!OptionalIntBindsOn<NoSuchStatement>);
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
static_assert(OptionalIntBindsOn<Driver::Odbc::Statement>);
#endif
// A type no enabled driver can bind is rejected at compile time by the constrained public entry points; the
// binder dispatch's run-time IM001 is only for a type another enabled driver binds. (The dispatch functions
// themselves static_assert that, which a requires-probe cannot observe without a hard error.)
template <typename T>
concept StatementBindsInput = requires(SqlStatement& s, T const& v) { s.BindInputParameter(1, v); };
template <typename T>
concept StatementBindsOutput = requires(SqlResultCursor& c, T* p) { c.BindOutputColumn(1, p); };
template <typename T>
concept StatementReadsColumn = requires(SqlResultCursor const& c) { c.GetColumn<T>(1); };
static_assert(StatementBindsInput<int>);
static_assert(StatementBindsOutput<int>);
static_assert(StatementReadsColumn<int>);
static_assert(!StatementBindsInput<NotBindable>);
static_assert(!StatementBindsOutput<NotBindable>);
static_assert(!StatementReadsColumn<NotBindable>);
static_assert(!StatementBindsInput<std::optional<NotBindable>>);

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
static_assert(Driver::SupportsParameterArrays(SqlDriverId::Odbc) && Driver::SupportsRowArrayFetch(SqlDriverId::Odbc));
static_assert(Driver::TranscodesNarrowText(SqlDriverId::Odbc));
static_assert(Lightweight::Driver::HasCatalogFunctions(Lightweight::SqlDriverId::Odbc));
#else
// An id no enabled driver has answers no capability.
static_assert(!Driver::SupportsParameterArrays(SqlDriverId::Odbc) && !Driver::SupportsRowArrayFetch(SqlDriverId::Odbc));
static_assert(!Driver::TranscodesNarrowText(SqlDriverId::Odbc));
static_assert(!Lightweight::Driver::HasCatalogFunctions(Lightweight::SqlDriverId::Odbc));
#endif
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
static_assert(!Lightweight::Driver::HasCatalogFunctions(Lightweight::SqlDriverId::Sqlite3));
#endif

// Every built driver provides every operation the shared code calls: the catalog, column description and text-parameter
// operations included, with real data or the one not-supported answer.
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
static_assert(Lightweight::Driver::SqlDriver<Lightweight::Driver::Odbc::Driver>);
#endif
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
static_assert(Lightweight::Driver::SqlDriver<Lightweight::Driver::Sqlite3::Driver>);
#endif

// The long types, as the schema reader tells a legacy SQL Server large-object column by them.
static_assert(IsLongDataType(SqlResultColumnType::LongVarChar) && IsLongDataType(SqlResultColumnType::WLongVarChar)
              && IsLongDataType(SqlResultColumnType::LongVarBinary));
static_assert(!IsLongDataType(SqlResultColumnType::VarChar) && !IsLongDataType(SqlResultColumnType::WVarChar)
              && !IsLongDataType(SqlResultColumnType::VarBinary) && !IsLongDataType(SqlResultColumnType::Unknown));

TEST_CASE_METHOD(SqlTestFixture,
                 "Driver dispatch: the neutral catalog request reads the same tables as before",
                 "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::SQLITE || stmt.DriverId() != SqlDriverId::Odbc)
        SKIP("pins the SQLite ODBC driver's catalog functions");

    // The schema of CrossDriverSchemaTests' shadowing test. On ODBC SQLite it is read through the catalog functions
    // for the tables (SQLTables), the columns (SQLColumns), the incoming foreign keys (SQLForeignKeys) and the unique
    // columns and indexes (SQLStatistics); the primary keys and the outgoing foreign keys go through PRAGMA instead.
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "p" ("id" INTEGER PRIMARY KEY))");
    (void) stmt.ExecuteDirect(
        R"(CREATE TABLE "t" ("a" INTEGER PRIMARY KEY, "b" TEXT UNIQUE, "c" INT REFERENCES "p" ("id")))");
    (void) stmt.ExecuteDirect(R"(CREATE INDEX "t_c" ON "t" ("c"))");

    auto tables = SqlSchema::ReadAllTables(stmt, "", "");
    std::erase_if(tables, [](SqlSchema::Table const& table) { return table.name != "p" && table.name != "t"; });
    // What ODBC SQLite reported for this schema at 7c448579c, the commit before the catalog calls went through
    // SqlCatalogRequest (measured with that build).
    CHECK(SchemaTestSupport::SchemaSummary(tables)
          == "p: columns ['id'], primary keys ['id'], unique ['id'], indexes [], foreign keys [],"
             " external [..t(c) -> ..p(id)];"
             " t: columns ['a', 'b', 'c'], primary keys ['a'], unique ['a', 'b'],"
             " indexes [sqlite_autoindex_t_1(b) unique, t_c(c)], foreign keys [..t(c) -> ..p(id)], external []");
}

// Runs on every database: the legacy in-box SQL Server driver (SQLSRV32.DLL) takes text only through the ANSI entry
// points, so its catalog functions are reached only if the request carries the connection's wideText as it is.
TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema: an ANSI-only connection still reads its catalog",
                 "[SqlSchema][LegacySqlServerDriver]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("AnsiCatalogParent").PrimaryKey("id", SqlColumnTypeDefinitions::Integer {});
        migration.CreateTable("AnsiCatalogChild")
            .PrimaryKey("id", SqlColumnTypeDefinitions::Integer {})
            .Column("label", SqlColumnTypeDefinitions::Varchar { .size = 20 })
            .ForeignKey("parent_id",
                        SqlColumnTypeDefinitions::Integer {},
                        SqlForeignKeyReferenceDefinition { .tableName = "AnsiCatalogParent", .columnName = "id" });
    });
    INFO(std::format("wide query text: {}", stmt.Connection().AcceptsWideQueryText()));

    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), "");
    auto const& child = SchemaTestSupport::TableNamed(tables, "AnsiCatalogChild");
    CHECK(SchemaTestSupport::NamesOf(child.columns) == std::vector<std::string> { "id", "label", "parent_id" });
    CHECK(child.primaryKeys == std::vector<std::string> { "id" });
    REQUIRE(child.foreignKeys.size() == 1);
    CHECK(child.foreignKeys[0].primaryKey.table.table == "AnsiCatalogParent");
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
TEST_CASE_METHOD(SqlTestFixture,
                 "Driver dispatch: the neutral description operations of the ODBC driver",
                 "[DriverDispatch]")
{
    auto stmt = SqlStatement {};
    UNSUPPORTED_DRIVER(stmt, SqlDriverId::Sqlite3);

    // The escape SQLGetInfo reports: some string (possibly empty), never the not-supported error.
    CHECK(Driver::SearchPatternEscape(stmt.Connection().DriverHandle()).has_value());

    stmt.Prepare("SELECT 42");
    auto cursor = stmt.Execute();
    auto description = Driver::SqlColumnDescription {};
    REQUIRE(Succeeded(Driver::DescribeColumn(stmt.DriverHandle(), 1, description)));
    // An integer type: the backends disagree on its width.
    CHECK((description.type == SqlResultColumnType::Integer || description.type == SqlResultColumnType::BigInt));
    auto const code = Driver::DescribeResultColumnSqlType(stmt.DriverHandle(), 1);
    REQUIRE(code.has_value());
    CHECK(Driver::Odbc::ToResultColumnType(code.value_or(0)) == description.type);
    CHECK(Driver::CatalogColumnType(stmt.DriverHandle(), code.value_or(0)) == description.type);
    CHECK(Driver::CatalogColumnType(stmt.DriverHandle(), SQL_LONGVARCHAR) == SqlResultColumnType::LongVarChar);
    CHECK(Driver::CatalogColumnType(stmt.DriverHandle(), 1 << 20) == SqlResultColumnType::Unknown); // not an SQLSMALLINT
    auto const size = Driver::DeclaredBoundColumnSize(stmt.DriverHandle(), 1, SqlOutputColumnLength::Octets);
    CHECK(size >= detail::DefaultBoundColumnSize);
    CHECK(size <= detail::MaxDeclaredBoundColumnSize);
}
#endif

TEST_CASE_METHOD(SqlTestFixture, "Connection capabilities combine driver and server type", "[DriverDispatch]")
{
    auto connection = SqlConnection {};
    auto const driver = connection.DriverId();
    auto const server = connection.ServerType();
    // The member's answer is the driver's capability AND the server-type table's — spelled out, not the same function twice.
    CHECK(connection.SupportsNativeRowArrayFetch()
          == (Driver::SupportsRowArrayFetch(driver) && SqlConnection::SupportsNativeRowArrayFetch(server)));
    CHECK(
        connection.SupportsNativeRowBatch()
        == (Driver::SupportsParameterArrays(driver) && server != SqlServerType::MYSQL && server != SqlServerType::UNKNOWN));
    CHECK(connection.RoundTripsNarrowTextByteExact()
          == (!Driver::TranscodesNarrowText(driver) || SqlConnection::RoundTripsNarrowTextByteExact(server)));
    // On ODBC the driver adds nothing: the answers are the server-type table's, as before. (A build without ODBC has
    // no ODBC driver to answer.)
    if (Driver::IsEnabled(SqlDriverId::Odbc))
    {
        CHECK(SqlConnection::SupportsNativeRowArrayFetch(SqlDriverId::Odbc, server)
              == SqlConnection::SupportsNativeRowArrayFetch(server));
        CHECK(SqlConnection::RoundTripsNarrowTextByteExact(SqlDriverId::Odbc, server)
              == SqlConnection::RoundTripsNarrowTextByteExact(server));
    }
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
// Holds in a build without the SQLite3 driver.
TEST_CASE_METHOD(SqlTestFixture,
                 "Connecting from a connect info whose driver is not built fails with the one error",
                 "[DriverDispatch]")
{
    if (Driver::IsEnabled(SqlDriverId::Sqlite3))
        SKIP("the SQLite3 driver is built");
    auto connection = SqlConnection { std::nullopt };
    CHECK_FALSE(connection.Connect(SqliteConnectInfo { .database = ":memory:" }));
    CHECK(connection.LastError().sqlState == "IM001");
    CHECK(connection.LastError().message == "connecting from a SqliteConnectInfo is not supported by the ODBC driver");
    CHECK_THROWS_AS(SqlConnection { SqliteConnectInfo { .database = ":memory:" } }, SqlException);
    CHECK(Sanitized(SqlConnectInfo { SqliteConnectInfo { .database = "x.db" } }) == "sqlite3:x.db");

    SECTION("an open connection is left exactly as it was")
    {
        auto live = SqlConnection {};
        REQUIRE(live.IsAlive());
        live.SetPreparedStatementCacheCapacity(4);
        {
            auto stmt = SqlStatement { live };
            stmt.Prepare("SELECT 1");
        }
        auto const connectInfoBefore = live.ConnectInfo();
        auto const settingsBefore = live.SqliteSettings();
        auto const cachedBefore = live.PreparedStatementCache().Size();

        CHECK_FALSE(live.Connect(
            SqliteConnectInfo { .database = ":memory:",
                                .settings = SqliteConnectionSettings { .busyTimeout = std::chrono::milliseconds { 1 },
                                                                       .journalMode = SqliteJournalMode::Off } }));
        CHECK(live.LastError().sqlState == "IM001");
        CHECK(live.IsAlive());
        CHECK(live.ConnectInfo() == connectInfoBefore);
        CHECK(live.ConnectionString() == SqlConnection::DefaultConnectionString());
        CHECK(live.SqliteSettings() == settingsBefore);
        CHECK(live.PreparedStatementCache().Size() == cachedBefore);
        CHECK(SqlStatement { live }.ExecuteDirectScalar<int>("SELECT 1").value_or(0) == 1);

        // The kept error lasts until the connection next calls into its driver: here a transaction.
        CHECK(live.LastError().sqlState == "IM001");
        {
            auto transaction = SqlTransaction { live };
            transaction.Commit();
        }
        CHECK(live.LastError().sqlState != "IM001");
    }

    SECTION("the kept error ends with the next transaction call, the pool's rollback included")
    {
        auto live = SqlConnection {};
        REQUIRE(live.IsAlive());
        auto transaction = SqlTransaction { live, SqlTransactionMode::NONE };
        REQUIRE(live.TransactionActive());
        CHECK_FALSE(live.Connect(SqliteConnectInfo { .database = ":memory:" }));
        CHECK(live.LastError().sqlState == "IM001");

        CHECK(live.RollbackOpenTransaction());
        CHECK_FALSE(live.TransactionActive());
        CHECK(live.LastError().sqlState != "IM001");
    }
}
#endif

// The declared-type lookup answers as the native driver always did; the catalog's fallback never fails.
static_assert(SqliteListedDeclaredType("DECIMAL(10, 2)")->type == SqlResultColumnType::WVarChar);
static_assert(SqliteListedDeclaredType(" varchar (20) ")->type == SqlResultColumnType::WVarChar);
static_assert(SqliteListedDeclaredType(" varchar (20) ")->size == 20);
static_assert(SqliteListedDeclaredType("Integer")->type == SqlResultColumnType::Integer);
static_assert(!SqliteListedDeclaredType("INT").has_value());
static_assert(!SqliteListedDeclaredType("").has_value());
static_assert(SqliteCatalogDeclaredType("INT").type == SqlResultColumnType::BigInt);
static_assert(SqliteCatalogDeclaredType("UNSIGNED BIG INT").type == SqlResultColumnType::BigInt); // unlisted, has INT
static_assert(SqliteCatalogDeclaredType("nvarchar2(7)").type == SqlResultColumnType::WVarChar);
static_assert(SqliteCatalogDeclaredType("nvarchar2(7)").size == 7);
static_assert(SqliteCatalogDeclaredType("CLOB").type == SqlResultColumnType::WLongVarChar);
static_assert(SqliteCatalogDeclaredType("blobby").type == SqlResultColumnType::LongVarBinary);
static_assert(SqliteCatalogDeclaredType("FLOAT8").type == SqlResultColumnType::Double);
static_assert(SqliteCatalogDeclaredType("").type == SqlResultColumnType::WLongVarChar);
static_assert(SqliteCatalogDeclaredType("STRING").type == SqlResultColumnType::Double); // NUMERIC affinity, no (p, s)
static_assert(SqliteCatalogDeclaredType("MONEY(19, 4)").type == SqlResultColumnType::Decimal);
static_assert(SqliteCatalogDeclaredType("MONEY(19, 4)").size == 19
              && SqliteCatalogDeclaredType("MONEY(19, 4)").decimalDigits == 4);
// An unlisted name falls back to a type with the default size the table lists for it; a declared "(n)" wins.
static_assert(SqliteCatalogDeclaredType("INT").size == 19);              // BIGINT's
static_assert(SqliteCatalogDeclaredType("UNSIGNED BIG INT").size == 19); // BIGINT's
static_assert(SqliteCatalogDeclaredType("MEDIUMINT(8)").size == 8);
static_assert(SqliteCatalogDeclaredType("FLOAT8").size == 53); // REAL's
static_assert(SqliteCatalogDeclaredType("STRING").size == 53); // REAL's
static_assert(SqliteCatalogDeclaredType("CLOB").size == 0);
static_assert(SqliteCatalogDeclaredType("blobby").size == 0);
static_assert(SqliteCatalogDeclaredType("").size == 0);

TEST_CASE("ColumnTypeDefinitionOf: fixed pins", "[DriverDispatch]")
{
    using namespace SqlColumnTypeDefinitions;
    CHECK(ColumnTypeDefinitionOf(SqlResultColumnType::Unknown, 0, 0) == std::nullopt);
    CHECK(ColumnTypeDefinitionOf(SqlResultColumnType::WVarChar, 30, 0)
          == SqlColumnTypeDefinition { NVarchar { .size = 30 } });
    CHECK(ColumnTypeDefinitionOf(SqlResultColumnType::WLongVarChar, 0, 0)
          == SqlColumnTypeDefinition { NVarchar { .size = 0 } });
    CHECK(ColumnTypeDefinitionOf(SqlResultColumnType::LongVarBinary, 0, 0)
          == SqlColumnTypeDefinition { VarBinary { .size = 0 } });
    CHECK(ColumnTypeDefinitionOf(SqlResultColumnType::Double, 0, 0) == SqlColumnTypeDefinition { Real { .precision = 53 } });
    CHECK(ColumnTypeDefinitionOf(SqlResultColumnType::Decimal, 10, 2)
          == SqlColumnTypeDefinition { Decimal { .precision = 10, .scale = 2 } });
    CHECK(ColumnTypeDefinitionOf(SqlResultColumnType::BigInt, 0, 0) == SqlColumnTypeDefinition { Bigint {} });
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
// The neutral mapping agrees with the ODBC one for every ODBC type MakeColumnTypeFromNative maps.
TEST_CASE("ColumnTypeDefinitionOf maps every type as MakeColumnTypeFromNative does", "[DriverDispatch]")
{
    constexpr auto codes = std::array<std::int16_t, 23> {
        SQL_BIGINT,    SQL_BINARY,  SQL_BIT,      SQL_CHAR,         SQL_TYPE_DATE,      SQL_DECIMAL,
        SQL_DOUBLE,    SQL_FLOAT,   SQL_GUID,     SQL_INTEGER,      SQL_LONGVARBINARY,  SQL_LONGVARCHAR,
        SQL_NUMERIC,   SQL_REAL,    SQL_SMALLINT, SQL_TYPE_TIME,    SQL_TYPE_TIMESTAMP, SQL_TINYINT,
        SQL_VARBINARY, SQL_VARCHAR, SQL_WCHAR,    SQL_WLONGVARCHAR, SQL_WVARCHAR,
    };
    for (auto const code: codes)
    {
        INFO(std::format("ODBC type {}", code));
        auto const type = Driver::Odbc::ToResultColumnType(code);
        REQUIRE(type != SqlResultColumnType::Unknown); // every one of these has an enumerator
        CHECK(ColumnTypeDefinitionOf(type, 20, 2) == MakeColumnTypeFromNative(code, 20, 2));
    }
}
#endif
