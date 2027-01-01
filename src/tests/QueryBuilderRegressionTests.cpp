// SPDX-License-Identifier: Apache-2.0

// Regression tests for the query builder and formatter findings of the bug review (#732). Each test names the
// behaviour it guards; the number in its comment is the finding's.

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <locale>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// NOLINTBEGIN(readability-container-size-empty)

using namespace Lightweight;
using namespace std::chrono_literals;
using namespace std::string_view_literals;

namespace
{

/// The SQL text one build function gives for each dialect, with whitespace normalised.
struct RenderedQuery
{
    std::string sqlite;
    std::string postgres;
    std::string sqlServer;
};

/// Puts @p sql on one line, with single spaces.
[[nodiscard]] std::string OneLine(std::string_view sql)
{
    auto text = NormalizeText(sql);
    std::ranges::replace(text, '\n', ' ');
    return text;
}

template <typename Build>
[[nodiscard]] RenderedQuery Render(Build const& build)
{
    auto const renderWith = [&](SqlQueryFormatter const& formatter) {
        auto builder = SqlQueryBuilder(formatter);
        auto query = build(builder);
        return OneLine(query.ToSql());
    };
    return { .sqlite = renderWith(SqlQueryFormatter::Sqlite()),
             .postgres = renderWith(SqlQueryFormatter::PostgrSQL()),
             .sqlServer = renderWith(SqlQueryFormatter::SqlServer()) };
}

/// Checks that every dialect renders @p expected.
template <typename Build>
void CheckEveryDialect(Build const& build, std::string_view expected)
{
    auto const rendered = Render(build);
    CHECK(rendered.sqlite == expected);
    CHECK(rendered.postgres == expected);
    CHECK(rendered.sqlServer == expected);
}

/// Groups the digits of a number, as many national locales do.
struct GroupingNumbers: std::numpunct<char>
{
    [[nodiscard]] char do_thousands_sep() const override
    {
        return ',';
    }
    [[nodiscard]] std::string do_grouping() const override
    {
        return "\3";
    }
};

/// Sets the global C++ locale and puts the old one back at the end of the scope.
class ScopedGlobalLocale
{
  public:
    explicit ScopedGlobalLocale(std::locale const& locale):
        _previous { std::locale::global(locale) }
    {
    }
    ~ScopedGlobalLocale()
    {
        std::locale::global(_previous);
    }
    ScopedGlobalLocale(ScopedGlobalLocale const&) = delete;
    ScopedGlobalLocale& operator=(ScopedGlobalLocale const&) = delete;
    ScopedGlobalLocale(ScopedGlobalLocale&&) = delete;
    ScopedGlobalLocale& operator=(ScopedGlobalLocale&&) = delete;

  private:
    std::locale _previous;
};

} // namespace

// Finding 2
TEST_CASE("Update with a join is refused instead of updating every row", "[SqlQueryBuilder][regression]")
{
    auto query =
        SqlQueryBuilder(SqlQueryFormatter::Sqlite()).FromTable("A").Update(nullptr).Set("v", 9).InnerJoin("B", "a_id", "id");
    CHECK_THROWS(query.ToSql());
}

// Finding 36
TEST_CASE("Update binds the SET values before those of the conditions in any call order", "[SqlQueryBuilder][regression]")
{
    auto bindings = std::vector<SqlVariant> {};
    auto query = SqlQueryBuilder(SqlQueryFormatter::Sqlite());
    auto const sql = OneLine(query.FromTable("T").Update(&bindings).Where("id", 1).Set("v", 9).Set("w", 8).ToSql());
    CHECK(sql == R"(UPDATE "T" SET "v" = ?, "w" = ? WHERE "id" = ?)");
    REQUIRE(bindings.size() == 3);
    CHECK(bindings[0] == SqlVariant { 9 });
    CHECK(bindings[1] == SqlVariant { 8 });
    CHECK(bindings[2] == SqlVariant { 1 });
}

// Finding 15
TEST_CASE("A char, an empty optional and a NULL variant are rendered as SQL", "[SqlQueryBuilder][regression]")
{
    CheckEveryDialect([](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").Where("flag", 'Y').All(); },
                      R"(SELECT "id" FROM "T" WHERE "flag" = 'Y')");
    CheckEveryDialect(
        [](SqlQueryBuilder& q) {
            return q.FromTable("T").Insert(nullptr).Set("ts", std::optional<SqlDateTime> {}).Set("n", 1);
        },
        R"(INSERT INTO "T" ("ts", "n") VALUES (NULL, 1))");
    CheckEveryDialect(
        [](SqlQueryBuilder& q) {
            return q.FromTable("T").Select().Field("id").Where("n", SqlVariant { SqlNullValue }).All();
        },
        R"(SELECT "id" FROM "T" WHERE "n" IS NULL)");
}

// Finding 22
TEST_CASE("An empty Where group leaves the connective of the next condition alone", "[SqlQueryBuilder][regression]")
{
    CheckEveryDialect(
        [](SqlQueryBuilder& q) {
            return q.FromTable("T")
                .Select()
                .Field("id")
                .Where("a", 1)
                .Where([](auto& group) -> auto& { return group; })
                .Where("b", 2)
                .All();
        },
        R"(SELECT "id" FROM "T" WHERE "a" = 1 AND "b" = 2)");
    CheckEveryDialect(
        [](SqlQueryBuilder& q) {
            return q.FromTable("T")
                .Select()
                .Field("id")
                .Where([](auto& group) -> auto& { return group; })
                .Where("b", 2)
                .All();
        },
        R"(SELECT "id" FROM "T" WHERE "b" = 2)");
}

// Finding 49
TEST_CASE("A first condition written with OrWhere starts the clause or the group", "[SqlQueryBuilder][regression]")
{
    CheckEveryDialect(
        [](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").OrWhere("a", 1).OrWhere("b", 2).All(); },
        R"(SELECT "id" FROM "T" WHERE "a" = 1 OR "b" = 2)");
    CheckEveryDialect(
        [](SqlQueryBuilder& q) {
            return q.FromTable("T")
                .Select()
                .Field("id")
                .Where("x", 1)
                .Where([](auto& group) -> auto& { return group.OrWhere("y", 2).OrWhere("z", 3); })
                .All();
        },
        R"(SELECT "id" FROM "T" WHERE "x" = 1 AND ("y" = 2 OR "z" = 3))");
}

// Finding 109
TEST_CASE("A skipped If().ThenWhere() drops the connective in front of it", "[SqlQueryBuilder][regression]")
{
    std::optional<int> const empty {};
    CheckEveryDialect(
        [&](SqlQueryBuilder& q) {
            return q.FromTable("T")
                .Select()
                .Field("id")
                .Where("tenant", 1)
                .Or()
                .If(empty)
                .ThenWhere("x")
                .Where("active", 1)
                .All();
        },
        R"(SELECT "id" FROM "T" WHERE "tenant" = 1 AND "active" = 1)");
    CheckEveryDialect(
        [&](SqlQueryBuilder& q) {
            return q.FromTable("T").Select().Field("id").Not().If(empty).ThenWhere("x").Where("active", 1).All();
        },
        R"(SELECT "id" FROM "T" WHERE "active" = 1)");
}

// Findings 45 and 47
TEST_CASE("Unbound dates and times are written as each database stores them", "[SqlQueryBuilder][regression]")
{
    auto const when =
        SqlDateTime { std::chrono::year { 2024 }, std::chrono::month { 1 }, std::chrono::day { 2 }, 3h, 4min, 5s };
    auto const dateTime =
        Render([&](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").Where("ts", when).All(); });
    CHECK(dateTime.sqlite == R"(SELECT "id" FROM "T" WHERE "ts" = '2024-01-02 03:04:05.000')");
    CHECK(dateTime.sqlServer == R"(SELECT "id" FROM "T" WHERE "ts" = '2024-01-02T03:04:05.000')");

    CheckEveryDialect(
        [&](SqlQueryBuilder& q) {
            auto const date = SqlDate { std::chrono::year { 2024 }, std::chrono::month { 1 }, std::chrono::day { 2 } };
            return q.FromTable("T").Select().Field("id").Where("d", SqlVariant { date }).All();
        },
        R"(SELECT "id" FROM "T" WHERE "d" = '2024-01-02')");
    CHECK(SqlVariant { SqlTime { 1h, 2min, 3s } }.ToString().starts_with("01:02:03"));
}

// Finding 45, against the database
TEST_CASE_METHOD(SqlTestFixture,
                 "An unbound date, time and timestamp match the stored ones",
                 "[SqlQueryBuilder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Stamps")
            .RequiredColumn("ts", SqlColumnTypeDefinitions::DateTime {})
            .RequiredColumn("t", SqlColumnTypeDefinitions::Time {})
            .RequiredColumn("d", SqlColumnTypeDefinitions::Date {});
    });
    // .500 is a fraction every database's column type holds.
    auto const when =
        SqlDateTime { std::chrono::year { 2024 }, std::chrono::month { 1 }, std::chrono::day { 2 }, 3h, 4min, 5s, 500ms };
    auto const time = SqlTime { 12h, 30min, 0s };
    auto const date = SqlDate { std::chrono::year { 2024 }, std::chrono::month { 1 }, std::chrono::day { 2 } };
    stmt.Prepare(R"(INSERT INTO "Stamps" ("ts", "t", "d") VALUES (?, ?, ?))");
    (void) stmt.Execute(when, time, date);

    auto const count = [&](auto query) {
        return stmt.ExecuteDirectScalar<int>(query.Count().ToSql());
    };
    CHECK(count(stmt.Query("Stamps").Select().Where("ts", when)) == 1);
    CHECK(count(stmt.Query("Stamps").Select().Where("t", time)) == 1);
    CHECK(count(stmt.Query("Stamps").Select().Where("d", date)) == 1);
    CHECK(count(stmt.Query("Stamps").Select().Where("ts", SqlVariant { when })) == 1);
    CHECK(count(stmt.Query("Stamps").Select().Where("d", SqlVariant { date })) == 1);
}

// Findings 9, 50, 51, 133 and 171
TEST_CASE("Literals follow the rules of their database", "[SqlQueryBuilder][SqlQueryFormatter][regression]")
{
    auto const flag =
        Render([](SqlQueryBuilder& q) { return q.FromTable("T").Update(nullptr).Set("flag", true).Where("id", 1); });
    CHECK(flag.sqlServer == R"(UPDATE "T" SET "flag" = 1 WHERE "id" = 1)");
    CHECK(flag.postgres.contains(R"("flag" = TRUE)"));

    auto const omega =
        Render([](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").Where("n", "\xCE\xA9"sv).All(); });
    CHECK(omega.sqlServer.contains("NCHAR(937)"));

    auto const backslash = Render(
        [](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").Where("n", R"(a\' OR 1=1 --)"sv).All(); });
    CHECK(backslash.sqlite.contains(R"('a\'' OR 1=1 --')"));
    CHECK(backslash.postgres.contains(R"(E'a\\'' OR 1=1 --')"));

    // Joining NVARCHAR parts cuts at 4000 characters unless one of them is NVARCHAR(MAX).
    auto const longText = std::string(5000, 'x') + "\xC3\xBC" + std::string(10, 'y');
    CHECK(SqlQueryFormatter::SqlServer().StringLiteral(longText).contains("NVARCHAR(MAX)"));
}

// Finding 9, against the database
TEST_CASE_METHOD(SqlTestFixture,
                 "A long literal with a non-ASCII character is stored whole",
                 "[SqlQueryBuilder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("LongTexts")
            .RequiredColumn("id", SqlColumnTypeDefinitions::Integer {})
            .RequiredColumn("t", SqlColumnTypeDefinitions::NVarchar { .size = 0 });
    });
    auto const text = std::string(5000, 'x') + "\xC3\xBC" + std::string(100, 'y');
    (void) stmt.ExecuteDirect(stmt.Query("LongTexts").Insert(nullptr).Set("id", 1).Set("t", text).ToSql());
    auto cursor = stmt.ExecuteDirect(R"(SELECT "t" FROM "LongTexts")");
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<SqlDynamicUtf16String<10000>>(1).ToString().size() == 5101);
}

// Finding 48
TEST_CASE("Joins, updates and deletes of an aliased table use the alias", "[SqlQueryBuilder][regression]")
{
    CheckEveryDialect(
        [](SqlQueryBuilder& q) { return q.FromTableAs("T", "x").Select().Field("id").InnerJoin("B", "id", "bid").All(); },
        R"(SELECT "id" FROM "T" AS "x" INNER JOIN "B" ON "B"."id" = "x"."bid")");
    CHECK(Render([](SqlQueryBuilder& q) { return q.FromTableAs("T", "x").Delete().Where("id", 1); }).sqlServer
          == R"(DELETE "x" FROM "T" AS "x" WHERE "id" = 1)");
}

// Finding 111
TEST_CASE("A join of a table in a schema names both tables as FROM does", "[SqlQueryBuilder][regression]")
{
    auto const rendered = Render([](SqlQueryBuilder& q) {
        return q.FromSchemaTable("dbo", "Users").Select().Field("id").InnerJoin("Orders", "user_id", "id").All();
    });
    auto const expected =
        R"(SELECT "id" FROM "dbo"."Users" INNER JOIN "Orders" ON "Orders"."user_id" = "dbo"."Users"."id")"sv;
    CHECK(rendered.sqlite == expected);
    CHECK(rendered.postgres == expected);
    CHECK(rendered.sqlServer
          == R"(SELECT "id" FROM [dbo].[Users] INNER JOIN "Orders" ON "Orders"."user_id" = [dbo].[Users]."id")");
}

// Finding 69
TEST_CASE("WhereIn refuses binary values it cannot write", "[SqlQueryBuilder][regression]")
{
    auto const values = std::vector<SqlBinary> { SqlBinary { 1, 2, 3 } };
    CHECK_THROWS(
        SqlQueryBuilder(SqlQueryFormatter::Sqlite()).FromTable("T").Select().Field("id").WhereIn("b", values).All().ToSql());
}

// Finding 149
TEST_CASE("Two sets of WhereIn stay within the parameters of a statement", "[SqlQueryBuilder][regression]")
{
    auto bindings = std::vector<SqlVariant> {};
    auto values = std::vector<int>(1500);
    std::ranges::generate(values, [next = 0]() mutable { return next++; });
    auto query = SqlQueryBuilder(SqlQueryFormatter::SqlServer());
    auto const sql = query.FromTable("T").Update(&bindings).Set("v", 1).WhereIn("a", values).WhereIn("b", values).ToSql();
    CHECK(bindings.size() == 1501);
    CHECK(std::ranges::count(sql, '?') == 1501);
}

// Finding 101
TEST_CASE_METHOD(SqlTestFixture, "Distinct().Count() counts the different rows", "[SqlQueryBuilder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Colours").RequiredColumn("name", SqlColumnTypeDefinitions::Varchar { .size = 20 });
    });
    stmt.Prepare(R"(INSERT INTO "Colours" ("name") VALUES (?))");
    for (auto const* const name: { "red", "red", "blue" })
        (void) stmt.Execute(std::string { name });
    auto const sql = stmt.Query("Colours").Select().Distinct().Field("name").Count().ToSql();
    CHECK(stmt.ExecuteDirectScalar<int>(sql) == 2);
}

// Finding 33
TEST_CASE("COUNT of a table's wildcard is refused", "[SqlQueryBuilder][regression]")
{
    // Only PostgreSQL has it, so it is refused where it is written rather than by the database.
    CHECK_THROWS_AS(Aggregate::Count(SqlQualifiedTableColumnName { .tableName = "Counted", .columnName = "*" }),
                    std::invalid_argument);
}

// Finding 108
TEST_CASE("A value in the join of a sub-select is bound behind the values of the outer query",
          "[SqlQueryBuilder][regression]")
{
    auto bindings = std::vector<SqlVariant> {};
    auto const& formatter = SqlQueryFormatter::Sqlite();
    auto outer = SqlQueryBuilder(formatter);
    auto update = outer.FromTable("A").Update(&bindings);
    update.Set("status", 5);
    auto subSelect = SqlQueryBuilder(formatter)
                         .FromTable("A")
                         .Select(&bindings)
                         .Field("id")
                         .InnerJoin("B",
                                    [](SqlJoinConditionBuilder join) {
                                        return join.On("id", { .tableName = "A", .columnName = "id" }).OnValue("k", 7);
                                    })
                         .All();
    auto const sql = NormalizeText(update.WhereIn("id", subSelect).ToSql());
    CHECK(sql.find(R"("status" = ?)") < sql.find(R"("k" = ?)"));
    REQUIRE(bindings.size() == 2);
    CHECK(bindings[0] == SqlVariant { 5 });
    CHECK(bindings[1] == SqlVariant { 7 });
}

// Finding 115
TEST_CASE("The finishers of a const select builder leave it as it is", "[SqlQueryBuilder][regression]")
{
    auto query = SqlQueryBuilder(SqlQueryFormatter::Sqlite());
    auto const select = query.FromTable("T").Select().Field("id").Where("a", 1);
    auto const first = select.All().ToSql();
    CHECK(select.All().ToSql() == first);
    CHECK(select.Count().ToSql() == select.Count().ToSql());
    CHECK(NormalizeText(select.Range(0, 10).ToSql()).starts_with(R"(SELECT "id" FROM "T")"));
}

// Finding 158
TEST_CASE("A global locale does not change the numbers of a query", "[SqlQueryBuilder][regression]")
{
    auto const grouping = ScopedGlobalLocale { std::locale { std::locale::classic(), new GroupingNumbers } };
    auto const first = Render([](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").First(1000); });
    CHECK(first.sqlite.contains("LIMIT 1000"));
    CHECK(first.postgres.contains("LIMIT 1000"));
    CHECK(first.sqlServer.contains("TOP 1000"));
    auto const range =
        Render([](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").OrderBy("id").Range(12000, 1000); });
    CHECK(range.sqlite.contains("LIMIT 1000 OFFSET 12000"));
    CHECK(range.sqlServer.contains("12000"));
    CheckEveryDialect([](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").Where("a", 12345).All(); },
                      R"(SELECT "id" FROM "T" WHERE "a" = 12345)");
}

// Finding 172
TEST_CASE("A char buffer is taken up to its first NUL", "[SqlQueryBuilder][regression]")
{
    auto buffer = std::array<char, 64> { 'B', 'o', 'b', '\0', '?' };
    char name[64] = {};
    std::ranges::copy(buffer, std::ranges::begin(name));
    CheckEveryDialect(
        [&](SqlQueryBuilder& q) { return q.FromTable("T").Update(nullptr).Set("name", name).Where("n", name); },
        R"(UPDATE "T" SET "name" = 'Bob' WHERE "n" = 'Bob')");
}

// Finding 37
TEST_CASE_METHOD(SqlTestFixture, "A bound char is sent as text", "[SqlQueryBuilder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Flags")
            .RequiredColumn("id", SqlColumnTypeDefinitions::Integer {})
            .RequiredColumn("flag", SqlColumnTypeDefinitions::Varchar { .size = 4 });
    });
    (void) stmt.ExecuteDirect(R"(INSERT INTO "Flags" ("id", "flag") VALUES (1, 'N'))");

    auto bindings = std::vector<SqlVariant> {};
    auto const update = stmt.Query("Flags").Update(&bindings).Set("flag", 'Y').Where("flag", 'N').ToSql();
    stmt.Prepare(update);
    (void) stmt.ExecuteWithVariants(bindings);
    CHECK(stmt.ExecuteDirectScalar<std::string>(R"(SELECT "flag" FROM "Flags")") == "Y");
}

// The findings of the second bug review (#734) start here.

// Finding 28 of #734
TEST_CASE("A comparison with a NULL literal is IS NULL", "[SqlQueryBuilder][regression]")
{
    auto const* const isNull = R"(SELECT "id" FROM "T" WHERE "d" IS NULL)";
    CheckEveryDialect(
        [](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").Where("d", "=", std::nullopt).All(); },
        isNull);
    CheckEveryDialect(
        [](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").Where("d", "=", SqlNullValue).All(); },
        isNull);
    CheckEveryDialect(
        [](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("id").Where("d", "!=", std::nullopt).All(); },
        R"(SELECT "id" FROM "T" WHERE "d" IS NOT NULL)");
}

// Findings 47, 48, 49 of #734
TEST_CASE_METHOD(SqlTestFixture,
                 "Limits that no database takes as they are still select rows",
                 "[SqlQueryBuilder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Limited").PrimaryKey("id", SqlColumnTypeDefinitions::Integer {});
    });
    for (auto const id: { 1, 2, 3 })
    {
        stmt.Prepare(R"(INSERT INTO "Limited" ("id") VALUES (?))");
        (void) stmt.Execute(id);
    }
    auto const countRows = [&](auto const& query) {
        auto rows = 0;
        auto cursor = stmt.ExecuteDirect(query.ToSql());
        while (cursor.FetchRow())
            ++rows;
        return rows;
    };
    constexpr auto Unlimited = (std::numeric_limits<std::size_t>::max)();
    auto const select = [&] {
        return stmt.Query("Limited").Select().Field("id");
    };
    CHECK(countRows(select().OrderBy("id").Range(1, 0)) == 0);
    CHECK(countRows(select().Range(1, 1)) == 1);
    CHECK(countRows(select().First(Unlimited)) == 3);
    CHECK(countRows(select().OrderBy("id").Range(1, Unlimited)) == 2);
    CHECK(countRows(select().OrderBy("id").Range(Unlimited, 1)) == 0);
}

// Finding 30 of #734
TEST_CASE_METHOD(SqlTestFixture, "Distinct rows with two columns of one name are counted", "[SqlQueryBuilder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        using SqlColumnTypeDefinitions::Integer;
        migration.CreateTable("DA").PrimaryKey("id", Integer {}).Column("n", Integer {});
        migration.CreateTable("DB").PrimaryKey("id", Integer {}).Column("n", Integer {});
        for (auto const id: { 1, 2, 3 })
        {
            migration.Insert("DA").Set("id", id).Set("n", id / 2);
            migration.Insert("DB").Set("id", id).Set("n", id / 2);
        }
    });
    auto const sql = stmt.Query("DA")
                         .Select()
                         .Distinct()
                         .Field(SqlQualifiedTableColumnName { .tableName = "DA", .columnName = "n" })
                         .Field(SqlQualifiedTableColumnName { .tableName = "DB", .columnName = "n" })
                         .InnerJoin("DB", "id", "id")
                         .Count()
                         .ToSql();
    CAPTURE(sql);
    CHECK(stmt.ExecuteDirectScalar<int>(sql) == 2);
}

// Finding 29 of #734
TEST_CASE_METHOD(SqlTestFixture, "A long literal beyond ASCII reaches the database", "[SqlQueryBuilder][regression]")
{
    constexpr auto Count = 12000;
    auto text = std::string {};
    for ([[maybe_unused]] auto const _: std::views::iota(0, Count))
        text += "漢'x";
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([&](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("LongText").Column("v", SqlColumnTypeDefinitions::NVarchar { .size = 0 });
        migration.Insert("LongText").Set("v", text);
    });
    CHECK(stmt.ExecuteDirectScalar<std::u16string>(R"(SELECT "v" FROM "LongText")")
          == ToUtf16(std::u8string_view { reinterpret_cast<char8_t const*>(text.data()), text.size() }));
}

// Finding 33 of #734
TEST_CASE_METHOD(SqlTestFixture, "Long index names stay different", "[SqlQueryBuilder][Migration][regression]")
{
    auto const table = std::string(40, 't');
    auto const column = std::string(30, 'c');
    auto stmt = SqlStatement {};
    CHECK_NOTHROW(stmt.MigrateDirect([&](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable(table)
            .Column(column + "_first", SqlColumnTypeDefinitions::Integer {})
            .Index()
            .Column(column + "_second", SqlColumnTypeDefinitions::Integer {})
            .Index();
    }));
    CHECK_NOTHROW(stmt.MigrateDirect(
        [&](SqlMigrationQueryBuilder& migration) { migration.AlterTable(table).DropIndex(column + "_first"); }));
    stmt.MigrateDirect([&](SqlMigrationQueryBuilder& migration) { migration.DropTable(table); });
}

// Finding 10, 50 of #734
TEST_CASE_METHOD(SqlTestFixture, "Every integer type fits the column made for it", "[SqlQueryFormatter][regression]")
{
    using detail::SqlColumnTypeDefinitionOf;
    STATIC_CHECK(std::holds_alternative<SqlColumnTypeDefinitions::Tinyint>(
        SqlColumnTypeDefinition { SqlColumnTypeDefinitionOf<uint8_t>::value }));
    STATIC_CHECK(std::holds_alternative<SqlColumnTypeDefinitions::Smallint>(
        SqlColumnTypeDefinition { SqlColumnTypeDefinitionOf<int8_t>::value }));
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Unsigned")
            .Column("a", SqlColumnTypeDefinitionOf<uint8_t>::value)
            .Column("b", SqlColumnTypeDefinitionOf<uint16_t>::value)
            .Column("c", SqlColumnTypeDefinitionOf<uint32_t>::value);
    });
    stmt.Prepare(R"(INSERT INTO "Unsigned" ("a", "b", "c") VALUES (?, ?, ?))");
    (void) stmt.Execute(uint8_t { 255 }, uint16_t { 60000 }, uint32_t { 4000000000 });
    CHECK(stmt.ExecuteDirectScalar<int64_t>(R"(SELECT "a" FROM "Unsigned")") == 255);
    CHECK(stmt.ExecuteDirectScalar<int64_t>(R"(SELECT "b" FROM "Unsigned")") == 60000);
    CHECK(stmt.ExecuteDirectScalar<int64_t>(R"(SELECT "c" FROM "Unsigned")") == 4000000000);
}

// ------------------------------------------------------------------------------------------------ issue #741

// Finding 25 of #741
TEST_CASE("Delete with a join is refused where the database has none", "[SqlQueryBuilder][regression]")
{
    auto const joined = [](SqlQueryFormatter const& formatter) {
        return SqlQueryBuilder(formatter).FromTable("A").Delete().InnerJoin("B", "a_id", "id").Where("x", 1).ToSql();
    };
    CHECK_THROWS_AS((void) joined(SqlQueryFormatter::Sqlite()), std::logic_error);
    CHECK_THROWS_AS((void) joined(SqlQueryFormatter::PostgrSQL()), std::logic_error);
    CHECK(OneLine(joined(SqlQueryFormatter::SqlServer())).starts_with(R"(DELETE "A" FROM "A" INNER JOIN "B" ON)"));
}

// Finding 42 of #741
TEST_CASE("WhereRaw() does not join its OR with the other conditions", "[SqlQueryBuilder][regression]")
{
    CheckEveryDialect(
        [](auto& builder) {
            return builder.FromTable("T").Delete().Where("tenant", 1).WhereRaw("a = 1 OR a = 2").Where("b", 3);
        },
        R"(DELETE FROM "T" WHERE "tenant" = 1 AND (a = 1 OR a = 2) AND "b" = 3)");
}

// Finding 28 of #741
TEST_CASE_METHOD(SqlTestFixture, "A qualified table name stands in front of columns, too", "[SqlQueryBuilder][regression]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Qualified").Column("id", SqlColumnTypeDefinitions::Integer {});
    });
    (void) stmt.ExecuteDirect(R"(INSERT INTO "Qualified" VALUES (1))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "Qualified" VALUES (2))");

    auto const schema = [&] {
        switch (stmt.Connection().ServerType())
        {
            case SqlServerType::SQLITE:
                return "main"sv;
            case SqlServerType::POSTGRESQL:
                return "public"sv;
            default:
                return "dbo"sv;
        }
    }();
    auto const name = stmt.Connection().QueryFormatter().QualifiedTableName(schema, "Qualified");
    auto const id = SqlQualifiedTableColumnName { .tableName = name, .columnName = "id" };
    auto query = stmt.Query(name).Select().Field(id).Where(id, ">", 1).OrderBy(id).All();
    CAPTURE(query.ToSql());
    CHECK(stmt.ExecuteDirectScalar<int>(query.ToSql()) == 2);
    auto sum = stmt.Query(name).Select().Field(Aggregate::Sum(id)).GroupBy(id).Where(id, 1).All();
    CAPTURE(sum.ToSql());
    CHECK(stmt.ExecuteDirectScalar<int>(sum.ToSql()) == 1);
    auto fields = stmt.Query(name).Select().Fields(std::vector { "id"sv }, name).Field(id).As("again").Where(id, 1).All();
    CAPTURE(fields.ToSql());
    CHECK(stmt.ExecuteDirectScalar<int>(fields.ToSql()) == 1);
}

// Finding 28 of #741
TEST_CASE("A quoted name is told from a plain one", "[SqlQueryFormatter][regression]")
{
    CHECK(SqlQueryFormatter::QuoteTableOfColumn(R"("s"."t")") == R"("s"."t")");
    CHECK(SqlQueryFormatter::QuoteTableOfColumn("[s].[t]]x]") == "[s].[t]]x]");
    CHECK(SqlQueryFormatter::QuoteTableOfColumn("t") == R"("t")");
    CHECK(SqlQueryFormatter::QuoteTableOfColumn(R"("s".t)") == R"("""s"".t")");
    CHECK(SqlQueryFormatter::QuoteTableOfColumn(R"("s".)") == R"("""s"".")");
}

// NOLINTEND(readability-container-size-empty)
