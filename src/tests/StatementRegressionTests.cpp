// SPDX-License-Identifier: Apache-2.0

// Regression tests for the statement, connection, transaction, logger and data binder findings of the bug review
// (#732). The number in a test's comment is the finding's.

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <cstdint>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

using namespace Lightweight;
using namespace std::chrono_literals;
using namespace std::string_literals;
using namespace std::string_view_literals;

namespace
{

/// Creates `Numbers(id, v)` holding the ids @p ids, each with v = 0.
void CreateNumbers(SqlStatement& stmt, std::initializer_list<int> ids)
{
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Numbers")
            .PrimaryKey("id", SqlColumnTypeDefinitions::Integer {})
            .RequiredColumn("v", SqlColumnTypeDefinitions::Integer {});
    });
    stmt.Prepare(R"(INSERT INTO "Numbers" ("id", "v") VALUES (?, 0))");
    for (auto const id: ids)
        (void) stmt.Execute(id);
}

int CountOf(SqlStatement& stmt, std::string_view condition = "1 = 1")
{
    return stmt.ExecuteDirectScalar<int>(std::format(R"(SELECT COUNT(*) FROM "Numbers" WHERE {})", condition)).value_or(-1);
}

/// Runs the prepared statement with @p parameter and returns the number it selects.
[[nodiscard]] int FirstNumber(SqlStatement& stmt, auto const& parameter)
{
    auto cursor = stmt.Execute(parameter);
    REQUIRE(cursor.FetchRow());
    return cursor.template GetColumn<int>(1);
}

/// A logger that throws from the calls made while rows are fetched and cursors closed.
class ThrowingLogger final: public SqlLogger::Null
{
  public:
    void OnFetchRow() override
    {
        throw std::runtime_error { "the logger refuses a row" };
    }
    void OnFetchEnd() override
    {
        throw std::runtime_error { "the logger refuses the end" };
    }
};

} // namespace

// Finding 11
TEST_CASE_METHOD(SqlTestFixture,
                 "A column-wise batch update goes on over a row that matches nothing",
                 "[SqlStatement][regression]")
{
    auto stmt = SqlStatement {};
    CreateNumbers(stmt, { 1, 3 });
    stmt.Prepare(R"(UPDATE "Numbers" SET "v" = ? WHERE "id" = ?)");
    CHECK_NOTHROW((void) stmt.ExecuteBatch(std::vector { 10, 20, 30 }, std::vector { 1, 2, 3 }));
    CHECK(CountOf(stmt, R"("id" = 1 AND "v" = 10)") == 1);
    CHECK(CountOf(stmt, R"("id" = 3 AND "v" = 30)") == 1);
    // A batch that matches nothing at all is no error either.
    stmt.Prepare(R"(UPDATE "Numbers" SET "v" = ? WHERE "id" = ?)");
    CHECK_NOTHROW((void) stmt.ExecuteBatch(std::vector { 1, 2 }, std::vector { 77, 78 }));
}

// Finding 12
TEST_CASE_METHOD(SqlTestFixture, "An empty column-wise batch runs nothing", "[SqlStatement][regression]")
{
    auto stmt = SqlStatement {};
    CreateNumbers(stmt, {});
    auto ids = std::vector { 777 };
    ids.clear();
    stmt.Prepare(R"(INSERT INTO "Numbers" ("id", "v") VALUES (?, 5))");
    (void) stmt.ExecuteBatch(ids);
    CHECK(CountOf(stmt) == 0);
}

// Finding 35
TEST_CASE_METHOD(SqlTestFixture, "A batch reports the rows that the database rejected", "[SqlStatement][regression]")
{
    auto stmt = SqlStatement {};
    CreateNumbers(stmt, { 2 });
    auto const quiet = ScopedSqlNullLogger {};
    stmt.Prepare(R"(INSERT INTO "Numbers" ("id", "v") VALUES (?, ?))");
    CHECK_THROWS_AS((void) stmt.ExecuteBatch(std::vector { 1, 2, 3 }, std::vector { 1, 1, 1 }), SqlException);
}

// Finding 13
TEST_CASE_METHOD(SqlTestFixture, "Move assignment takes over the column count of a statement", "[SqlStatement][regression]")
{
    auto connection = SqlConnection {};
    connection.SetDefaultPrefetchDepth(1);
    auto stmt = SqlStatement { connection };
    {
        auto cursor = stmt.ExecuteDirect("SELECT 1");
        CHECK(cursor.NumColumnsAffected() == 1);
    }
    auto other = SqlStatement { connection };
    other.Prepare("SELECT 1, 2, 3, 4");
    stmt = std::move(other);
    auto cursor = stmt.Execute();
    CHECK(cursor.NumColumnsAffected() == 4);
    auto values = std::array<int, 4> {};
    cursor.BindOutputColumns(values.data(), &values[1], &values[2], &values[3]);
    REQUIRE(cursor.FetchRow());
    CHECK(values == std::array { 1, 2, 3, 4 });
}

// Finding 14
TEST_CASE_METHOD(SqlTestFixture, "Bound output columns survive a move of their statement", "[SqlStatement][regression]")
{
    auto stmt = SqlStatement {};
    CreateNumbers(stmt, { 5 });
    auto id = 0;
    stmt.Prepare(R"(SELECT "id" FROM "Numbers")");
    {
        auto cursor = stmt.Execute();
        cursor.BindOutputColumns(&id);
        REQUIRE(cursor.FetchRow());
    }
    id = 0;
    auto moved = std::move(stmt);
    auto cursor = moved.Execute();
    REQUIRE(cursor.FetchRow());
    CHECK(id == 5);
}

// Finding 25
TEST_CASE_METHOD(SqlTestFixture, "Assigning over a result cursor closes the old one", "[SqlStatement][regression]")
{
    auto connection = SqlConnection {};
    auto first = SqlStatement { connection };
    CreateNumbers(first, { 1, 2 });
    auto second = SqlStatement { connection };
    first.Prepare(R"(SELECT "id" FROM "Numbers")");
    second.Prepare("SELECT 7");

    auto cursor = first.Execute();
    REQUIRE(cursor.FetchRow());
    while (cursor.FetchRow()) // SQL Server allows one open result set per connection.
        ;
    cursor = second.Execute();
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<int>(1) == 7);
    cursor = SqlResultCursor { second };
    CHECK_NOTHROW((void) first.Execute());
}

// Finding 129
TEST_CASE_METHOD(SqlTestFixture, "A logger that throws does not end the program during a fetch", "[SqlLogger][regression]")
{
    auto stmt = SqlStatement {};
    CreateNumbers(stmt, { 1 });
    auto throwing = ThrowingLogger {};
    auto rows = 0;
    {
        auto const scope = ScopedSqlLogger { throwing };
        auto cursor = stmt.ExecuteDirect(R"(SELECT "id" FROM "Numbers")");
        while (cursor.FetchRow())
            ++rows;
    }
    CHECK(rows == 1);
}

// Finding 132
TEST_CASE_METHOD(SqlTestFixture, "A statement can run its own prepared text", "[SqlStatement][regression]")
{
    auto connection = SqlConnection {};
    auto stmt = SqlStatement { connection };
    stmt.Prepare("SELECT 4711 AS a_name_that_does_not_fit_into_a_small_string");
    {
        auto cursor = stmt.ExecuteDirect(stmt.PreparedQuery());
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 4711);
    }

    stmt.Prepare("SELECT 4711 AS a_name_that_does_not_fit_into_a_small_string");
    auto const info = connection.ConnectInfo();
    connection.Close();
    REQUIRE(connection.Connect(info));
    stmt.Prepare(stmt.PreparedQuery());
    auto cursor = stmt.Execute();
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<int>(1) == 4711);
}

// Finding 83
TEST_CASE_METHOD(SqlTestFixture, "Assigning a new transaction keeps the connection in one", "[SqlTransaction][regression]")
{
    auto connection = SqlConnection {};
    auto stmt = SqlStatement { connection };
    CreateNumbers(stmt, {});
    try
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        (void) stmt.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (1, 1))");
        transaction.Rollback();
    }
    catch (std::exception const&) // NOLINT(bugprone-empty-catch)
    {
        // Refusing the second transaction is as good: what must not happen is a silent commit.
    }
    CHECK(CountOf(stmt) == 0);
}

// Finding 87
TEST_CASE_METHOD(SqlTestFixture, "Closing a connection inside a transaction ends its session", "[SqlConnection][regression]")
{
    auto setup = SqlStatement {};
    CreateNumbers(setup, {});
    {
        auto connection = SqlConnection {};
        auto transaction = SqlTransaction { connection, SqlTransactionMode::NONE };
        auto stmt = SqlStatement { connection };
        (void) stmt.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (1, 1))");
        connection.Close();
        // The lock is gone with the session, and the row with its transaction.
        CHECK_NOTHROW((void) setup.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (2, 2))"));
        CHECK(CountOf(setup) == 1);
    }
}

// Finding 90
TEST_CASE_METHOD(SqlTestFixture, "The isolation level of a transaction ends with it", "[SqlTransaction][regression]")
{
    auto connection = SqlConnection {};
    auto stmt = SqlStatement { connection };
    if (connection.ServerType() == SqlServerType::SQLITE)
        SKIP("SQLite has one isolation level for a private cache");
    auto const level = [&] {
        if (connection.ServerType() == SqlServerType::POSTGRESQL)
            return stmt.ExecuteDirectScalar<std::string>("SELECT current_setting('transaction_isolation')").value_or("");
        return std::to_string(
            stmt.ExecuteDirectScalar<int>(
                    "SELECT transaction_isolation_level FROM sys.dm_exec_sessions WHERE session_id = @@SPID")
                .value_or(-1));
    };
    auto const before = level();
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK, SqlIsolationMode::Serializable };
        CHECK(level() != before);
    }
    CHECK(level() == before);
}

// Finding 104
TEST_CASE_METHOD(SqlTestFixture,
                 "A connection keeps its string truncation mode over a reconnect",
                 "[SqlConnection][regression]")
{
    auto connection = SqlConnection {};
    auto const other = connection.StringTruncationMode() == SqlStringTruncationMode::Error
                           ? SqlStringTruncationMode::Truncate
                           : SqlStringTruncationMode::Error;
    connection.SetStringTruncationMode(other);
    auto const info = connection.ConnectInfo();
    connection.Close();
    REQUIRE(connection.Connect(info));
    CHECK(connection.StringTruncationMode() == other);
}

// Finding 53
TEST_CASE("An empty logging sink restores the default one", "[SqlLogger][regression]")
{
    auto lines = 0;
    auto& logger = SqlLogger::StandardLogger();
    logger.SetLoggingSink([&](std::string_view) { ++lines; });
    logger.OnWarning("to the sink");
    CHECK(lines == 1);
    logger.SetLoggingSink({});
    CHECK_NOTHROW(logger.OnWarning("back on the default sink of the logger (expected in the output of this test)"));
    CHECK(lines == 1);
}

// ---------------------------------------------------------------------------------------------- data binders

// Finding 7
TEST_CASE_METHOD(SqlTestFixture,
                 "A numeric read elsewhere is stored with its value",
                 "[SqlDataBinder][SqlNumeric][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Amounts").RequiredColumn("a",
                                                        SqlColumnTypeDefinitions::Decimal { .precision = 10, .scale = 2 });
    });
    // What a PostgreSQL or SQL Server read leaves: only the driver's struct is filled.
    auto const fromStruct =
        SqlNumeric<10, 2> { SqlNumericStorage { .precision = 10, .scale = 2, .sign = 1, .val = { 0xD2, 0x04 } } };
    CHECK(fromStruct.ToString() == "12.34");
    // And what a SQLite read leaves: only the double is.
    auto fromDouble = SqlNumeric<10, 2> {};
    fromDouble.nativeValue = 56.78;

    stmt.Prepare(R"(INSERT INTO "Amounts" ("a") VALUES (?))");
    (void) stmt.Execute(fromStruct);
    (void) stmt.Execute(fromDouble);
    stmt.Prepare(R"(INSERT INTO "Amounts" ("a") VALUES (?))");
    (void) stmt.ExecuteBatch(std::vector { fromStruct, fromDouble });

    auto cursor = stmt.ExecuteDirect(R"(SELECT "a" FROM "Amounts" ORDER BY "a")");
    auto texts = std::vector<std::string> {};
    while (cursor.FetchRow())
        texts.emplace_back(cursor.GetColumn<SqlNumeric<10, 2>>(1).ToString());
    CHECK(texts == std::vector { "12.34"s, "12.34"s, "56.78"s, "56.78"s });
}

// Finding 86
TEST_CASE("Different numerics do not compare equal", "[SqlNumeric][regression]")
{
    CHECK(SqlNumeric<15, 2> { 1234567.89 } != SqlNumeric<15, 2> { 1234567.90 });
    CHECK(SqlNumeric<15, 2> { 1234567.89 } < SqlNumeric<15, 2> { 1234567.90 });
    CHECK(SqlNumeric<15, 2> { 1.5 } == SqlNumeric<10, 4> { 1.5 });
}

// Finding 107
TEST_CASE_METHOD(SqlTestFixture, "A numeric keeps its value when the result has another scale", "[SqlNumeric][regression]")
{
    auto stmt = SqlStatement {};
    CHECK(stmt.ExecuteDirectScalar<SqlNumeric<10, 2>>("SELECT CAST(5 AS DECIMAL(10, 0))")
              .value_or(SqlNumeric<10, 2> {})
              .ToString()
          == "5.00");
    CHECK(stmt.ExecuteDirectScalar<SqlNumeric<10, 2>>("SELECT 5").value_or(SqlNumeric<10, 2> {}).ToString() == "5.00");
    CHECK(stmt.ExecuteDirectScalar<SqlNumeric<10, 4>>("SELECT CAST(1.25 AS DECIMAL(10, 2))")
              .value_or(SqlNumeric<10, 4> {})
              .ToString()
          == "1.2500");
}

// Finding 119
TEST_CASE_METHOD(SqlTestFixture, "A large BIGINT read as a numeric keeps its digits", "[SqlNumeric][regression]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::POSTGRESQL)
        SKIP("the other databases read a SqlNumeric as a double");
    for (auto const depth: { std::size_t { 1 }, std::size_t { 16 } })
    {
        CAPTURE(depth);
        stmt.Connection().SetDefaultPrefetchDepth(depth);
        auto reader = SqlStatement { stmt.Connection() };
        CHECK(reader.ExecuteDirectScalar<SqlNumeric<18, 0>>("SELECT CAST(9007199254740993 AS BIGINT)")
                  .value_or(SqlNumeric<18, 0> {})
                  .ToString()
              == "9007199254740993");
    }
}

// Findings 19, 23
TEST_CASE("SqlVariant accessors and equality keep the value", "[SqlVariant][regression]")
{
    auto const half =
        SqlDateTime { std::chrono::year { 2024 }, std::chrono::month { 1 }, std::chrono::day { 2 }, 10h, 0min, 0s, 500ms };
    CHECK(SqlVariant { half }.TryGetTime() == SqlTime { 10h, 0min, 0s, 500ms });

    CHECK_FALSE(SqlVariant { 5'000'000'000LL }.TryGetInt().has_value());
    CHECK(SqlVariant { 5'000'000'000LL }.TryGetLongLong() == 5'000'000'000LL);
    CHECK_FALSE(SqlVariant { -1 }.TryGetUInt().has_value());

    CHECK(SqlVariant { SqlNullValue } != SqlVariant { "NULL"s });
    CHECK(SqlVariant { SqlTime { 10h, 0min, 0s, 1ms } } != SqlVariant { SqlTime { 10h, 0min, 0s, 500ms } });
}

// Finding 46
TEST_CASE_METHOD(SqlTestFixture, "SqlVariant reads a wide value of a narrow SQLite column", "[SqlVariant][regression]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::SQLITE)
        SKIP("only SQLite stores values beyond the declared type");
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "Narrow" ("s" SMALLINT, "t" TINYINT))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "Narrow" VALUES (40000, 5000000000))");
    auto cursor = stmt.ExecuteDirect(R"(SELECT "s", "t" FROM "Narrow")");
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<SqlVariant>(1).TryGetLongLong() == 40000);
    CHECK(cursor.GetColumn<SqlVariant>(2).TryGetLongLong() == 5'000'000'000LL);
}

// Finding 24
TEST_CASE_METHOD(SqlTestFixture, "A dynamic string of capacity one reads its character", "[SqlDataBinder][regression]")
{
    auto stmt = SqlStatement {};
    auto cursor = stmt.ExecuteDirect("SELECT 'A'");
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<SqlDynamicString<1, char>>(1).ToStringView() == "A");
}

// Findings 32, 34
TEST_CASE("SqlFixedString stays terminated and within its bounds", "[SqlFixedString][regression]")
{
    auto text = SqlAnsiString<10> { "hello" };
    text.pop_back();
    CHECK(text.c_str() == "hell"sv);
    text.clear();
    CHECK(text.c_str() == ""sv);

    auto const hello = SqlAnsiString<10> { "hello" };
    CHECK(hello.substr(2, std::numeric_limits<std::size_t>::max() - 1) == "llo"sv);
    CHECK(hello.substr(2, 2) == "ll"sv);
}

// Findings 113, 117
TEST_CASE_METHOD(SqlTestFixture, "Views and arrays are bound with their whole text", "[SqlDataBinder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Texts")
            .RequiredColumn("id", SqlColumnTypeDefinitions::Integer {})
            .RequiredColumn("t", SqlColumnTypeDefinitions::NVarchar { .size = 0 });
    });
    auto const lengthOf = [&](int id) {
        auto cursor = stmt.ExecuteDirect(std::format(R"(SELECT "t" FROM "Texts" WHERE "id" = {})", id));
        REQUIRE(cursor.FetchRow());
        return cursor.GetColumn<std::u16string>(1).size();
    };
    auto constexpr Insert = R"(INSERT INTO "Texts" ("id", "t") VALUES (?, ?))";

    auto const narrow = std::string(9000, 'x');
    stmt.Prepare(Insert);
    (void) stmt.Execute(1, std::string_view { narrow });
    CHECK(lengthOf(1) == 9000);

    auto const wide = std::u32string(5000, U'y');
    stmt.Prepare(Insert);
    (void) stmt.Execute(2, std::u32string_view { wide });
    CHECK(lengthOf(2) == 5000);

    auto const utf16 = std::u16string(5000, u'z');
    stmt.Prepare(Insert);
    (void) stmt.Execute(3, std::u16string_view { utf16 });
    CHECK(lengthOf(3) == 5000);
}

// Finding 118
TEST_CASE_METHOD(SqlTestFixture, "A trimmed wide string is trimmed however it is read", "[SqlDataBinder][regression]")
{
    auto stmt = SqlStatement {};
    CHECK(stmt.ExecuteDirectScalar<SqlTrimmedWideFixedString<10>>("SELECT 'ab   '")
              .value_or(SqlTrimmedWideFixedString<10> {})
              .size()
          == 2);
}

TEST_CASE_METHOD(SqlTestFixture, "Long text of a code page is read whole, row by row", "[SqlDataBinder][regression]")
{
    // SQL Server counts a character of its code page as one byte, whereas UTF-8 has two for this one.
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::MICROSOFT_SQL)
        SKIP("this is about text that the server keeps in a code page");

    // Narrow text is in the code page of the process: UTF-8 elsewhere, but often another one on Windows. So a short
    // text, which is never read in parts, says how the character arrives.
    auto const umlaut = stmt.ExecuteDirectScalar<std::string>("SELECT CHAR(228)").value_or("");
#if defined(_WIN32)
    REQUIRE(!umlaut.empty());
#else
    REQUIRE(umlaut == "\xC3\xA4");
#endif
    auto umlauts = std::string {};
    for ([[maybe_unused]] auto const i: std::views::iota(0, 9000))
        umlauts += umlaut;
    auto cursor = stmt.ExecuteDirect("SELECT 1, REPLICATE(CAST(CHAR(228) AS varchar(max)), 9000) "
                                     "UNION ALL SELECT 2, REPLICATE(CAST('a' AS varchar(max)), 9000) + CHAR(228) "
                                     "UNION ALL SELECT 3, REPLICATE('b', 14) UNION ALL SELECT 4, 'c' ORDER BY 1");
    for (auto const& expected: { umlauts, std::string(9000, 'a') + umlaut, std::string(14, 'b'), std::string { "c" } })
    {
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) > 0);
        CHECK(cursor.GetColumn<std::string>(2) == expected);
    }
}

// The findings of the second bug review (#734) start here.

// Finding 9 of #734
TEST_CASE_METHOD(SqlTestFixture, "A date-time finds the row it was stored in", "[SqlDataBinder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Moments").Column("at", detail::SqlColumnTypeDefinitionOf<SqlDateTime>::value);
    });
    auto const at =
        SqlDateTime { std::chrono::year { 2024 }, std::chrono::month { 2 }, std::chrono::day { 29 }, 1h, 2min, 3s, 123ms };
    stmt.Prepare(R"(INSERT INTO "Moments" ("at") VALUES (?))");
    (void) stmt.Execute(at);
    stmt.Prepare(R"(SELECT COUNT(*) FROM "Moments" WHERE "at" = ?)");
    CHECK(FirstNumber(stmt, at) == 1);
}

// Findings 22, 23 of #734
TEST_CASE_METHOD(SqlTestFixture, "Bound text keeps its characters and compares", "[SqlDataBinder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Wide")
            .PrimaryKey("id", SqlColumnTypeDefinitions::Integer {})
            .Column("v", SqlColumnTypeDefinitions::NVarchar { .size = 0 })
            .Column("n", SqlColumnTypeDefinitions::Varchar { .size = 0 });
    });
    auto const text = "é漢😀"s;
    stmt.Prepare(R"(INSERT INTO "Wide" ("id", "v") VALUES (?, ?))");
    (void) stmt.Execute(1, text);
    (void) stmt.Execute(2, SqlVariant { text });
    (void) stmt.Execute(3, SqlText { text });
    for (auto const id: { 1, 2, 3 })
    {
        CAPTURE(id);
        CHECK(stmt.ExecuteDirectScalar<std::string>(std::format(R"(SELECT "v" FROM "Wide" WHERE "id" = {})", id)) == text);
    }
    // A variant that was read can be written back.
    auto const read = stmt.ExecuteDirectScalar<SqlVariant>(R"(SELECT "v" FROM "Wide" WHERE "id" = 1)");
    REQUIRE_FALSE(read.IsNull());
    stmt.Prepare(R"(UPDATE "Wide" SET "v" = ? WHERE "id" = 3)");
    (void) stmt.Execute(read);
    CHECK(stmt.ExecuteDirectScalar<std::string>(R"(SELECT "v" FROM "Wide" WHERE "id" = 3)") == text);

    auto const longText = std::string(9000, 'x');
    auto const longWideText = std::u16string(9000, u'x');
    stmt.Prepare(R"(INSERT INTO "Wide" ("id", "v", "n") VALUES (4, ?, ?))");
    (void) stmt.Execute(longWideText, longText);
    stmt.Prepare(R"(SELECT COUNT(*) FROM "Wide" WHERE "v" = ?)");
    CHECK(FirstNumber(stmt, longWideText) == 1);
    CHECK(FirstNumber(stmt, longText) == 1);
    stmt.Prepare(R"(SELECT COUNT(*) FROM "Wide" WHERE "n" = ?)");
    CHECK(FirstNumber(stmt, longText) == 1);
}

// Issue #737
TEST_CASE_METHOD(SqlTestFixture,
                 "A variant read from a Unicode column is written back unchanged",
                 "[SqlVariant][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Wide")
            .PrimaryKey("id", SqlColumnTypeDefinitions::Integer {})
            .Column("v", SqlColumnTypeDefinitions::NVarchar { .size = 50 })
            .Column("m", SqlColumnTypeDefinitions::NVarchar { .size = 0 });
    });
    // UTF-16 on both ends, so that the test sees the characters in the column whatever the code page is.
    auto const text = u"é漢😀"s;
    stmt.Prepare(R"(INSERT INTO "Wide" ("id", "v", "m") VALUES (?, ?, ?))");
    (void) stmt.Execute(1, text, text);
    (void) stmt.Execute(2, text, text);

    auto const writeBack = [&](SqlVariant const& v, SqlVariant const& m) {
        CHECK(v.ToString() == "é漢😀");
        CHECK(m.ToString() == "é漢😀");
        stmt.Prepare(R"(UPDATE "Wide" SET "v" = ?, "m" = ?)");
        (void) stmt.Execute(v, m);
        for (auto const* const column: { "v", "m" })
        {
            CAPTURE(column);
            stmt.Prepare(std::format(R"(SELECT COUNT(*) FROM "Wide" WHERE "{}" = ?)", column));
            CHECK(FirstNumber(stmt, text) == 2);
            CHECK(FirstNumber(stmt, v) == 2);
        }
    };

    SECTION("read one by one")
    {
        writeBack(stmt.ExecuteDirectScalar<SqlVariant>(R"(SELECT "v" FROM "Wide" WHERE "id" = 1)"),
                  stmt.ExecuteDirectScalar<SqlVariant>(R"(SELECT "m" FROM "Wide" WHERE "id" = 1)"));
    }

    SECTION("read row by row")
    {
        auto values = std::vector<SqlVariant> {};
        {
            auto cursor = stmt.ExecuteDirect(R"(SELECT "v" FROM "Wide" ORDER BY "id")");
            while (cursor.FetchRow())
                values.emplace_back(cursor.GetColumn<SqlVariant>(1));
        }
        REQUIRE(values.size() == 2);
        writeBack(values[0], values[1]);
    }

    SECTION("held by an optional")
    {
        auto const read = std::optional { stmt.ExecuteDirectScalar<SqlVariant>(R"(SELECT "v" FROM "Wide" WHERE "id" = 1)") };
        writeBack(SqlVariant { read }, SqlVariant { read });
    }
}

// Issue #737
TEST_CASE("A new value of a variant is not taken for text of a Unicode column", "[SqlVariant][regression]")
{
    auto const read = [] {
        auto variant = SqlVariant { "é"s };
        variant.isUtf8Text = true;
        return variant;
    }();
    CHECK(SqlVariant { std::optional { read } }.isUtf8Text);
    CHECK_FALSE(SqlVariant { std::optional<SqlVariant> {} }.isUtf8Text);
    CHECK_FALSE(SqlVariant { "é"s }.isUtf8Text);

    auto variant = read;
    CHECK(variant.isUtf8Text);
    variant = SqlVariant::InnerType { "é"s };
    CHECK_FALSE(variant.isUtf8Text);

    variant = read;
    auto const value = SqlVariant::InnerType { "é"s };
    variant = value;
    CHECK_FALSE(variant.isUtf8Text);

    variant = read;
    variant = 'e';
    CHECK_FALSE(variant.isUtf8Text);
}

// Finding 24 of #734
TEST_CASE_METHOD(SqlTestFixture, "A numeric that does not fit is not cut", "[SqlNumeric][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Prices").Column("v", SqlColumnTypeDefinitions::Decimal { .precision = 5, .scale = 2 });
    });
    stmt.Prepare(R"(INSERT INTO "Prices" ("v") VALUES (?))");
    auto const quiet = ScopedSqlNullLogger {};
    try
    {
        (void) stmt.Execute(SqlNumeric<5, 2>(1234.5));
    }
    catch (std::exception const&)
    {
        SUCCEED("the value is refused");
    }
    CHECK(SqlStatement {}.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "Prices" WHERE "v" = 234.5)") == 0);
}

// Finding 25 of #734
TEST_CASE_METHOD(SqlTestFixture, "SqlVariant reads the types only SQL Server has", "[SqlVariant][regression]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::MICROSOFT_SQL)
        SKIP("this finding is about SQL Server");
    (void) stmt.ExecuteDirect("CREATE TABLE odd (o DATETIMEOFFSET, x XML, h HIERARCHYID, v SQL_VARIANT, g GEOGRAPHY)");
    (void) stmt.ExecuteDirect("INSERT INTO odd VALUES ('2024-01-02 03:04:05 +05:30', N'<a>1</a>', '/1/', 42, "
                              "geography::Point(1, 2, 4326)), (NULL, NULL, NULL, NULL, NULL)");
    auto cursor = stmt.ExecuteDirect("SELECT * FROM odd ORDER BY CASE WHEN o IS NULL THEN 1 ELSE 0 END");
    REQUIRE(cursor.FetchRow());
    for (auto const column: std::views::iota(1, 6))
    {
        CAPTURE(column);
        CHECK_FALSE(cursor.GetColumn<SqlVariant>(static_cast<SqlColumnIndex>(column)).IsNull());
    }
    REQUIRE(cursor.FetchRow());
    for (auto const column: std::views::iota(1, 6))
    {
        CAPTURE(column);
        CHECK(cursor.GetColumn<SqlVariant>(static_cast<SqlColumnIndex>(column)).IsNull());
    }
}

// Finding 53 of #734
TEST_CASE("UTF-8 text becomes a wide string of the same characters", "[UnicodeConverter][regression]")
{
#if !defined(_WIN32) // where narrow text is in the code page of the system
    CHECK(ToStdWideString("ä漢"s) == L"ä漢");
    CHECK(ToStdWideString("ä漢"s).size() == 2);
#endif
    CHECK(ToStdWideString("abc"s) == L"abc");
    CHECK(ToStdWideString(""s).empty());
}

// Finding 60 of #734
TEST_CASE_METHOD(SqlTestFixture, "A cached SELECT * sees a column that was added", "[SqlStatement][regression]")
{
    auto connection = SqlConnection {};
    connection.SetPreparedStatementCacheCapacity(8);
    auto const select = [&] {
        auto stmt = SqlStatement { connection };
        stmt.Prepare(R"(SELECT * FROM "Growing")");
        auto cursor = stmt.Execute();
        REQUIRE(cursor.FetchRow());
        return cursor.NumColumnsAffected();
    };
    {
        auto stmt = SqlStatement { connection };
        (void) stmt.ExecuteDirect(R"(CREATE TABLE "Growing" ("a" INTEGER, "b" INTEGER))");
        (void) stmt.ExecuteDirect(R"(INSERT INTO "Growing" VALUES (1, 2))");
    }
    CHECK(select() == 2);
    (void) SqlStatement { connection }.ExecuteDirect(R"(ALTER TABLE "Growing" ADD "c" INTEGER)");
    // The SQLite ODBC driver answers from the old statement once more, and refused to run it from then on.
    (void) select();
    CHECK(select() == 3);
}

// Finding 61 of #734
TEST_CASE_METHOD(SqlTestFixture, "A commit of a transaction the server ended fails", "[SqlTransaction][regression]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::MICROSOFT_SQL)
        SKIP("only SQL Server ends a transaction by itself");
    CreateNumbers(stmt, {});
    auto connection = SqlConnection {};
    auto worker = SqlStatement { connection };
    (void) worker.ExecuteDirect("SET XACT_ABORT ON");
    auto const quiet = ScopedSqlNullLogger {};
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        (void) worker.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (1, 0))");
        CHECK_THROWS(worker.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (1, 0))"));
        CHECK_FALSE(transaction.TryCommit());
    }
    CHECK(CountOf(stmt) == 0);
    // The connection is as good as before.
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        (void) worker.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (2, 0))");
        CHECK(transaction.TryCommit());
    }
    CHECK(CountOf(stmt) == 1);

    // A text that is no number ends the transaction, too, whatever the setting; a duplicate key then does not.
    (void) worker.ExecuteDirect("SET XACT_ABORT OFF");
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        (void) worker.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (3, 0))");
        CHECK_THROWS(worker.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (4, 'x'))"));
        CHECK_FALSE(transaction.TryCommit());
    }
    CHECK(CountOf(stmt) == 1);
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        (void) worker.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (3, 0))");
        CHECK_THROWS(worker.ExecuteDirect(R"(INSERT INTO "Numbers" ("id", "v") VALUES (3, 0))"));
        CHECK(transaction.TryCommit());
    }
    CHECK(CountOf(stmt) == 2);
}

// Finding 64 of #734
TEST_CASE("A binary value can be formatted", "[SqlBinary][regression]")
{
    CHECK(std::format("{}", SqlBinary { 0x01, 0xAB }) == std::format("{}", SqlDynamicBinary<8> { 0x01, 0xAB }));
}

// ------------------------------------------------------------------------------------------------ issue #741

// Finding 2 of #741
TEST_CASE_METHOD(SqlTestFixture, "A string view and a literal with non-ASCII text are bound", "[SqlStatement][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Names").RequiredColumn("name", SqlColumnTypeDefinitions::NVarchar { .size = 20 });
    });
    stmt.Prepare(R"(INSERT INTO "Names" ("name") VALUES (?))");
    (void) stmt.Execute("\303\244\303\266"sv);
    (void) stmt.Execute("\303\274");
    stmt.Prepare(R"(SELECT COUNT(*) FROM "Names" WHERE "name" = ?)");
    CHECK(FirstNumber(stmt, "\303\244\303\266"sv) == 1);
    CHECK(FirstNumber(stmt, "\303\274"s) == 1);
}

// Finding 36 of #741
TEST_CASE_METHOD(SqlTestFixture, "A long binary value can be compared", "[SqlDataBinder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Blobs").RequiredColumn("v", SqlColumnTypeDefinitions::VarBinary { .size = 20000 });
    });
    auto const size =
        GENERATE(std::size_t { 0 }, std::size_t { 1 }, std::size_t { 8000 }, std::size_t { 8001 }, std::size_t { 20000 });
    CAPTURE(size);
    auto const bytes = std::vector<std::uint8_t>(size, std::uint8_t { 7 });
    auto const dynamic = SqlDynamicBinary<20000> { bytes.data(), bytes.data() + bytes.size() };
    auto const binary = SqlBinary(bytes.begin(), bytes.end());
    stmt.Prepare(R"(INSERT INTO "Blobs" ("v") VALUES (?))");
    (void) stmt.Execute(dynamic);
    (void) stmt.Execute(binary);
    stmt.Prepare(R"(SELECT COUNT(*) FROM "Blobs" WHERE "v" = ?)");
    CHECK(FirstNumber(stmt, dynamic) == 2);
    CHECK(FirstNumber(stmt, binary) == 2);
}

// Finding 43 of #741
TEST_CASE_METHOD(SqlTestFixture, "NumRowsAffected() after a batch counts all of its rows", "[SqlStatement][regression]")
{
    auto stmt = SqlStatement {};
    CreateNumbers(stmt, {});
    stmt.Prepare(R"(INSERT INTO "Numbers" ("id", "v") VALUES (?, ?))");
    CHECK(stmt.ExecuteBatch(std::vector { 1, 2, 3 }, std::vector { 1, 1, 1 }).NumRowsAffected() == 3);
    CHECK(stmt.ExecuteBatchSoft(std::vector { 4, 5 }, std::vector { 1, 1 }).NumRowsAffected() == 2);
    // The sum is that of the batch only.
    CHECK(stmt.Execute(6, 1).NumRowsAffected() == 1);
}

// Finding 23 of #741
TEST_CASE_METHOD(SqlTestFixture, "An error of a later statement of one text is seen", "[SqlStatement][regression]")
{
    auto stmt = SqlStatement {};
    CreateNumbers(stmt, {});
    auto const quiet = ScopedSqlNullLogger {};
    CHECK_THROWS_AS(stmt.ExecuteDirect(R"(INSERT INTO "Numbers" VALUES (1, 0); INSERT INTO "Numbers" VALUES (1, 0))")
                        .ConsumePendingResults(),
                    SqlException);
}

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
// Finding 18 of #741
TEST_CASE("The native driver closes a connection that used a full-text table", "[Sqlite3][regression]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    if (stmt.ExecuteDirectScalar<int>("SELECT sqlite_compileoption_used('ENABLE_FTS5')").value_or(0) == 0)
        SKIP("This SQLite has no FTS5");
    (void) stmt.ExecuteDirect(R"(CREATE VIRTUAL TABLE "ft" USING fts5(body))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "ft" VALUES ('some words'))");
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "ft" WHERE "ft" MATCH 'words')") == 1);
}
#endif
