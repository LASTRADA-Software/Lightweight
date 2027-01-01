// SPDX-License-Identifier: Apache-2.0

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <algorithm>
#include <chrono>
#include <functional>
#include <ranges>
#include <set>
#include <source_location>

using namespace Lightweight;

struct QueryExpectations
{
    std::string_view sqlite;
    std::string_view postgres;
    std::string_view sqlServer;
    /// If not empty, SQL Server's text has to contain this instead of being `sqlServer`.
    std::string_view sqlServerPart {};

    static QueryExpectations All(std::string_view query)
    {
        // NOLINTNEXTLINE(modernize-use-designated-initializers)
        return { query, query, query, {} };
    }
};

auto EraseLinefeeds(std::string str) noexcept -> std::string
{
    // Remove all LFs from str:
    // str.erase(std::remove(str.begin(), str.end(), '\n'), str.end());
    str.erase(std::ranges::begin(std::ranges::remove(str, '\n')), std::end(str));
    return str;
}

template <typename TheSqlQuery>
    requires(std::is_invocable_v<TheSqlQuery, SqlQueryBuilder&>)
void CheckSqlQueryBuilder(TheSqlQuery const& sqlQueryBuilder,
                          QueryExpectations const& expectations,
                          std::function<void()> const& postCheck = {},
                          std::source_location const& location = std::source_location::current())
{
    INFO(std::format("Test source location: {}:{}", location.file_name(), location.line()));

    auto const checkOne = [&](SqlQueryFormatter const& formatter, std::string_view name, std::string_view query) {
        INFO("Testing " << name);
        auto sqliteQueryBuilder = SqlQueryBuilder(formatter);
        auto const sqlQuery = sqlQueryBuilder(sqliteQueryBuilder);
        auto const actual = NormalizeText(sqlQuery.ToSql());
        auto const expected = NormalizeText(query);
        REQUIRE(actual == expected);
        if (postCheck)
            postCheck();
    };

    checkOne(SqlQueryFormatter::Sqlite(), "SQLite", expectations.sqlite);
    checkOne(SqlQueryFormatter::PostgrSQL(), "Postgres", expectations.postgres);
    if (expectations.sqlServerPart.empty())
    {
        checkOne(SqlQueryFormatter::SqlServer(), "SQL Server", expectations.sqlServer);
        return;
    }
    auto sqlServerQueryBuilder = SqlQueryBuilder(SqlQueryFormatter::SqlServer());
    auto const sqlQuery = sqlQueryBuilder(sqlServerQueryBuilder);
    auto const sqlServerText = NormalizeText(sqlQuery.ToSql());
    CAPTURE(sqlServerText);
    CHECK(sqlServerText.contains(expectations.sqlServerPart));
}

struct QueryBuilderCheck
{
    std::function<SqlMigrationPlan(SqlMigrationQueryBuilder)> prepare = [](SqlMigrationQueryBuilder&& b) {
        // Do nothing by default
        return std::move(b).GetPlan();
    };

    std::function<SqlMigrationPlan(SqlMigrationQueryBuilder)> test {};

    std::function<void(SqlStatement&)> post = [](SqlStatement&) {
        // Do nothing by default
    };
};

void RunSqlQueryBuilder(QueryBuilderCheck const& info,
                        std::source_location const& location = std::source_location::current())
{
    INFO(std::format("Test source location: {}:{}", location.file_name(), location.line()));

    auto conn = SqlConnection {};
    auto stmt = SqlStatement { conn };

    if (info.prepare)
    {
        auto sqlPrepareStatements = info.prepare(conn.Migration()).ToSql();
        for (auto const& sql: sqlPrepareStatements)
            (void) stmt.ExecuteDirect(sql);
    }

    auto sqlTestStatements = info.test(conn.Migration()).ToSql();
    for (auto const& sql: sqlTestStatements)
        (void) stmt.ExecuteDirect(sql);

    if (info.post)
    {
        info.post(stmt);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Count", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder([](SqlQueryBuilder& q) { return q.FromTable("Table").Select().Count(); },
                         QueryExpectations::All("SELECT COUNT(*) FROM \"Table\""));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Count.GroupBy", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder([](SqlQueryBuilder& q) { return q.FromTable("Table").Select().GroupBy("a").Count(); },
                         QueryExpectations::All(R"(SELECT COUNT(*) FROM "Table"
                                                   GROUP BY "a")"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.First.GroupBy", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder([](SqlQueryBuilder& q) { return q.FromTable("That").Select().Field("a").GroupBy("a").First(); },
                         QueryExpectations {
                             .sqlite = R"(SELECT "a" FROM "That"
                         GROUP BY "a" LIMIT 1)",
                             .postgres = R"(SELECT "a" FROM "That"
                           GROUP BY "a" LIMIT 1)",
                             .sqlServer = R"(SELECT TOP 1 "a" FROM "That"
                            GROUP BY "a")",
                         });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.First.GroupBy.OrderBy", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Select().Field("a").GroupBy("a").OrderBy("a").First(3); },
        QueryExpectations {
            .sqlite = R"(SELECT "a" FROM "That"
                         GROUP BY "a"
                         ORDER BY "a" ASC LIMIT 3)",
            .postgres = R"(SELECT "a" FROM "That"
                           GROUP BY "a"
                           ORDER BY "a" ASC LIMIT 3)",
            .sqlServer = R"(SELECT TOP 3 "a" FROM "That"
                            GROUP BY "a"
                            ORDER BY "a" ASC)",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.All", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That").Select().Fields("a", "b").Field("c").GroupBy("a").OrderBy("b").All();
        },
        QueryExpectations::All(R"(
                               SELECT "a", "b", "c" FROM "That"
                               GROUP BY "a"
                               ORDER BY "b" ASC)"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Distinct.All", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That").Select().Distinct().Fields("a", "b").Field("c").GroupBy("a").OrderBy("b").All();
        },
        QueryExpectations::All(R"(
                               SELECT DISTINCT "a", "b", "c" FROM "That"
                               GROUP BY "a"
                               ORDER BY "b" ASC)"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Distinct.First", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Select().Distinct().Field("field1").OrderBy("id").First(); },
        QueryExpectations {
            .sqlite = R"(SELECT DISTINCT "field1" FROM "That"
                         ORDER BY "id" ASC LIMIT 1)",
            .postgres = R"(SELECT DISTINCT "field1" FROM "That"
                           ORDER BY "id" ASC LIMIT 1)",
            .sqlServer = R"(SELECT DISTINCT TOP 1 "field1" FROM "That"
                            ORDER BY "id" ASC)",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Distinct.Range", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That").Select().Distinct().Fields("foo", "bar").OrderBy("id").Range(200, 50);
        },
        QueryExpectations {
            .sqlite = R"(SELECT DISTINCT "foo", "bar" FROM "That"
                         ORDER BY "id" ASC LIMIT 50 OFFSET 200)",
            .postgres = R"(SELECT DISTINCT "foo", "bar" FROM "That"
                           ORDER BY "id" ASC LIMIT 50 OFFSET 200)",
            .sqlServer = R"(SELECT DISTINCT "foo", "bar" FROM "That"
                            ORDER BY "id" ASC OFFSET 200 ROWS FETCH NEXT 50 ROWS ONLY)",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.OrderBy fully qualified", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Fields("a", "b")
                .Field("c")
                .OrderBy(SqlQualifiedTableColumnName { .tableName = "That", .columnName = "b" },
                         SqlResultOrdering::DESCENDING)
                .All();
        },
        QueryExpectations::All(R"(
                               SELECT "a", "b", "c" FROM "That"
                               ORDER BY "That"."b" DESC)"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.First", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Select().Field("field1").OrderBy("id").First(); },
        QueryExpectations {
            .sqlite = R"(SELECT "field1" FROM "That"
                         ORDER BY "id" ASC LIMIT 1)",
            .postgres = R"(SELECT "field1" FROM "That"
                           ORDER BY "id" ASC LIMIT 1)",
            .sqlServer = R"(SELECT TOP 1 "field1" FROM "That"
                            ORDER BY "id" ASC)",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Range", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Select().Fields("foo", "bar").OrderBy("id").Range(200, 50); },
        QueryExpectations {
            .sqlite = R"(SELECT "foo", "bar" FROM "That"
                         ORDER BY "id" ASC LIMIT 50 OFFSET 200)",
            .postgres = R"(SELECT "foo", "bar" FROM "That"
                           ORDER BY "id" ASC LIMIT 50 OFFSET 200)",
            .sqlServer = R"(SELECT "foo", "bar" FROM "That"
                            ORDER BY "id" ASC OFFSET 200 ROWS FETCH NEXT 50 ROWS ONLY)",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Aggregate", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            // clang-format off
            return q.FromTable("Table")
                    .Select()
                    .Field(Aggregate::Min("field1")).As("aggregateValue")
                    .All();
            // clang-format on
        },
        QueryExpectations::All(R"(SELECT MIN("field1") AS "aggregateValue" FROM "Table")"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("Table")
                .Select()
                .Field(Aggregate::Max({ .tableName = "Table", .columnName = "field1" }))
                .As("aggregateValue")
                .All();
        },
        QueryExpectations::All(R"(SELECT MAX("Table"."field1") AS "aggregateValue" FROM "Table")"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Field qualified star and alias", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("Users")
                .Select()
                .Field(SqlQualifiedTableColumnName { .tableName = "Users", .columnName = "name" })
                .As("userName")
                .Field(SqlQualifiedTableColumnName { .tableName = "Users", .columnName = "*" })
                .All();
        },
        QueryExpectations::All(R"(SELECT "Users"."name" AS "userName", "Users".* FROM "Users")"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Fields from vector", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto const names = std::vector<std::string_view> { "id", "name" };
            return q.FromTable("Users").Select().Fields(names).Fields(names, "Users").All();
        },
        QueryExpectations::All(R"(SELECT "id", "name", "Users"."id", "Users"."name" FROM "Users")"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select const overloads", "[SqlQueryBuilder]")
{
    // The const-qualified builder methods delegate to their mutable counterparts
    // so query composition can flow through a const reference.
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto const names = std::vector<std::string_view> { "name" };
            auto const qualifiedNames = std::vector<SqlQualifiedTableColumnName> {
                { .tableName = "Users", .columnName = "region" },
            };
            auto starter = q.FromTable("Users").Select();
            auto& builder = starter.Field("id");
            return std::as_const(builder)
                .Field("email")
                .As("mail")
                .Field(SqlQualifiedTableColumnName { .tableName = "Users", .columnName = "city" })
                .Field(Aggregate::Min("age"))
                .As("minAge")
                .Fields(names)
                .Fields(names, "Users")
                .Fields({ "zip" }, "Users")
                .Fields(std::span<SqlQualifiedTableColumnName const> { qualifiedNames })
                .Fields({ SqlQualifiedTableColumnName { .tableName = "Users", .columnName = "state" } })
                .All();
        },
        QueryExpectations::All(R"(SELECT "id", "email" AS "mail", "Users"."city", MIN("age") AS "minAge", )"
                               R"("name", "Users"."name", "Users"."zip", "Users"."region", "Users"."state" FROM "Users")"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto starter = q.FromTable("Users").Select();
            auto& builder = starter.Field("id");
            return std::as_const(builder).Count();
        },
        QueryExpectations::All(R"(SELECT COUNT(*) FROM "Users")"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto starter = q.FromTable("Users").Select();
            auto& builder = starter.Field("id").OrderBy("id");
            return std::as_const(builder).First();
        },
        QueryExpectations {
            .sqlite = R"(SELECT "id" FROM "Users"
                         ORDER BY "id" ASC LIMIT 1)",
            .postgres = R"(SELECT "id" FROM "Users"
                           ORDER BY "id" ASC LIMIT 1)",
            .sqlServer = R"(SELECT TOP 1 "id" FROM "Users"
                            ORDER BY "id" ASC)",
        });

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto starter = q.FromTable("Users").Select();
            auto& builder = starter.Field("id").OrderBy("id");
            return std::as_const(builder).Range(10, 5);
        },
        QueryExpectations {
            .sqlite = R"(SELECT "id" FROM "Users"
                         ORDER BY "id" ASC LIMIT 5 OFFSET 10)",
            .postgres = R"(SELECT "id" FROM "Users"
                           ORDER BY "id" ASC LIMIT 5 OFFSET 10)",
            .sqlServer = R"(SELECT "id" FROM "Users"
                            ORDER BY "id" ASC OFFSET 10 ROWS FETCH NEXT 5 ROWS ONLY)",
        });
}

struct Users
{
    int id;
    std::string name;
    std::string address;
};

struct Orders
{
    int id;
    int userId;
    std::string comment;
};

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Fields", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder([](SqlQueryBuilder& q) { return q.FromTable("Users").Select().Fields<Users>().All(); },
                         QueryExpectations::All(R"(SELECT "id", "name", "address" FROM "Users")"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            // clang-format off
            return q.FromTable(RecordTableName<Users>)
                    .Select()
                    .Fields<Users, Orders>()
                    .LeftOuterJoin(RecordTableName<Orders>, "userId", "id")
                    .All();
            // clang-format onn
        },
        QueryExpectations::All(
            R"(SELECT "Users"."id", "Users"."name", "Users"."address", "Orders"."id", "Orders"."userId", "Orders"."comment" FROM "Users"
               LEFT OUTER JOIN "Orders" ON "Orders"."userId" = "Users"."id")"));
}

struct UsersFields
{
    Field<std::string, PrimaryKey::AutoAssign> name;
    Field<std::optional<std::string>> address;
};

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.FieldsForFieldMembers", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder([](SqlQueryBuilder& q) { return q.FromTable("Users").Select().Fields<UsersFields>().First(); },
                         QueryExpectations {
                             .sqlite = R"(SELECT "name", "address" FROM "Users" LIMIT 1)",
                             .postgres = R"(SELECT "name", "address" FROM "Users" LIMIT 1)",
                             .sqlServer = R"(SELECT TOP 1 "name", "address" FROM "Users")",
                         });
}

struct QueryBuilderTestEmail
{
    Field<std::string> email;
    BelongsTo<Member(UsersFields::name), SqlRealName{"user_id"} > user;
};

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.FieldsWithBelongsTo", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("QueryBuilderTestEmail").Select().Fields<QueryBuilderTestEmail>().First();
        },
        QueryExpectations {
            .sqlite = R"(SELECT "email", "user_id" FROM "QueryBuilderTestEmail" LIMIT 1)",
            .postgres = R"(SELECT "email", "user_id" FROM "QueryBuilderTestEmail" LIMIT 1)",
            .sqlServer = R"(SELECT TOP 1 "email", "user_id" FROM "QueryBuilderTestEmail")",
        });

}


struct QueryBuilderTestEmailWithAliases
{
    Field<std::string, SqlRealName { "FAX_ADRESS" }> email;
    BelongsTo<Member(UsersFields::name), SqlRealName{ "USER_REC" }> user;
};

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.FieldsWithBelongsToAndAliases", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("QueryBuilderTestEmail").Select().Fields<QueryBuilderTestEmailWithAliases>().First();
        },
        QueryExpectations {
            .sqlite = R"(SELECT "FAX_ADRESS", "USER_REC" FROM "QueryBuilderTestEmail" LIMIT 1)",
            .postgres = R"(SELECT "FAX_ADRESS", "USER_REC" FROM "QueryBuilderTestEmail" LIMIT 1)",
            .sqlServer = R"(SELECT TOP 1 "FAX_ADRESS", "USER_REC" FROM "QueryBuilderTestEmail")",
        });

}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.ComplexOR", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            using namespace std::string_view_literals;
            return q.FromTable("Table1")
                .Select()
                .Fields({ "id"sv, "name"sv }, "Table1")
                .LeftOuterJoin("Table2"sv, "id"sv, "id"sv)
                .RightOuterJoin("Table3"sv,
                                [](SqlJoinConditionBuilder q) {
                                    // clang-format off
                                    return q.On("id", { .tableName = "Table1", .columnName = "column1" })
                                            .OrOn("id", { .tableName = "Table1", .columnName = "column2" })
                                            .OrOn("id", { .tableName = "Table1", .columnName = "column3" })
                                            .OrOn("id", { .tableName = "Table1", .columnName = "column4" });
                                    // clang-format on
                                })
                .All();
        },
        QueryExpectations::All(R"(SELECT "Table1"."id", "Table1"."name" FROM "Table1"
                                 LEFT OUTER JOIN "Table2" ON "Table2"."id" = "Table1"."id"
                                 RIGHT OUTER JOIN "Table3" ON "Table3"."id" = "Table1"."column1" OR "Table3"."id" = "Table1"."column2" OR "Table3"."id" = "Table1"."column3" OR "Table3"."id" = "Table1"."column4")"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.WhereNotNull", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            // clang-format off
            return q.FromTable("Table")
                .Select()
                .WhereNotNull("Column1")
                .Count();
            // clang-format on
        },
        QueryExpectations::All(R"SQL(SELECT COUNT(*) FROM "Table"
                                     WHERE "Column1" IS NOT NULL)SQL"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.WhereNull", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            // clang-format off
            return q.FromTable("Table")
                .Select()
                .WhereNull("Column1")
                .Count();
            // clang-format on
        },
        QueryExpectations::All(R"SQL(SELECT COUNT(*) FROM "Table"
                                     WHERE "Column1" IS NULL)SQL"));
}

namespace
{
struct IfThenWhereTable
{
    Field<int> value;
};
} // namespace

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.IfThenWhere optional empty", "[SqlQueryBuilder]")
{
    std::optional<int> const empty {};
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) { return q.FromTable("Table").Select().Field("a").If(empty).ThenWhere("Column1").All(); },
        QueryExpectations::All(R"SQL(SELECT "a" FROM "Table")SQL"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.IfThenWhere optional populated", "[SqlQueryBuilder]")
{
    std::optional<int> const populated { 42 };
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTable("Table").Select().Field("a").If(populated).ThenWhere("Column1").All();
        },
        QueryExpectations::All(R"SQL(SELECT "a" FROM "Table"
                                     WHERE "Column1" = 42)SQL"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.IfThenWhere FullyQualifiedNameOf", "[SqlQueryBuilder]")
{
    std::optional<int> const populated { 7 };
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTable(RecordTableName<IfThenWhereTable>)
                .Select()
                .Field("a")
                .If(populated)
                .ThenWhere(FullyQualifiedNameOf<Member(IfThenWhereTable::value)>)
                .All();
        },
        QueryExpectations::All(R"SQL(SELECT "a" FROM "IfThenWhereTable"
                                     WHERE "IfThenWhereTable"."value" = 7)SQL"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.IfThenWhere with SqlDateTime", "[SqlQueryBuilder]")
{
    using namespace std::chrono_literals;

    std::optional<SqlDateTime> const empty {};
    std::optional<SqlDateTime> const populated { SqlDateTime {
        std::chrono::year { 2026 }, std::chrono::month { 5 }, std::chrono::day { 18 }, 12h, 30min, 45s } };

    // Empty optional => no WHERE
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTable("Events").Select().Field("id").If(empty).ThenWhere("createdAt").All();
        },
        QueryExpectations::All(R"SQL(SELECT "id" FROM "Events")SQL"));

    // Populated optional => WHERE with quoted ISO-8601 literal
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTable("Events").Select().Field("id").If(populated).ThenWhere("createdAt").All();
        },
        QueryExpectations {
            .sqlite = R"SQL(SELECT "id" FROM "Events"
                                     WHERE "createdAt" = '2026-05-18 12:30:45.000')SQL",
            .postgres = R"SQL(SELECT "id" FROM "Events"
                                     WHERE "createdAt" = '2026-05-18T12:30:45.000')SQL",
            .sqlServer = R"SQL(SELECT "id" FROM "Events"
                                     WHERE "createdAt" = '2026-05-18T12:30:45.000')SQL",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.IfThenWhere SqlDateTime range with operators", "[SqlQueryBuilder]")
{
    using namespace std::chrono_literals;

    std::optional<SqlDateTime> const since { SqlDateTime {
        std::chrono::year { 2026 }, std::chrono::month { 1 }, std::chrono::day { 1 }, 0h, 0min, 0s } };
    std::optional<SqlDateTime> const until { SqlDateTime {
        std::chrono::year { 2026 }, std::chrono::month { 5 }, std::chrono::day { 18 }, 12h, 30min, 45s } };
    std::optional<SqlDateTime> const empty {};

    // Both bounds present: combined `>=` and `<` filter (AND junctor between two If/ThenWhere)
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTable("Events")
                .Select()
                .Field("id")
                .If(since)
                .ThenWhere("createdAt", ">=")
                .If(until)
                .ThenWhere("createdAt", "<")
                .All();
        },
        QueryExpectations {
            .sqlite = R"SQL(SELECT "id" FROM "Events"
                                     WHERE "createdAt" >= '2026-01-01 00:00:00.000' AND "createdAt" < '2026-05-18 12:30:45.000')SQL",
            .postgres = R"SQL(SELECT "id" FROM "Events"
                                     WHERE "createdAt" >= '2026-01-01T00:00:00.000' AND "createdAt" < '2026-05-18T12:30:45.000')SQL",
            .sqlServer = R"SQL(SELECT "id" FROM "Events"
                                     WHERE "createdAt" >= '2026-01-01T00:00:00.000' AND "createdAt" < '2026-05-18T12:30:45.000')SQL",
        });

    // Only upper bound present: empty `since` is a no-op, only `<` filter is emitted
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTable("Events")
                .Select()
                .Field("id")
                .If(empty)
                .ThenWhere("createdAt", ">=")
                .If(until)
                .ThenWhere("createdAt", "<")
                .All();
        },
        QueryExpectations {
            .sqlite = R"SQL(SELECT "id" FROM "Events"
                                     WHERE "createdAt" < '2026-05-18 12:30:45.000')SQL",
            .postgres = R"SQL(SELECT "id" FROM "Events"
                                     WHERE "createdAt" < '2026-05-18T12:30:45.000')SQL",
            .sqlServer = R"SQL(SELECT "id" FROM "Events"
                                     WHERE "createdAt" < '2026-05-18T12:30:45.000')SQL",
        });

    // Both empty: no WHERE at all
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTable("Events")
                .Select()
                .Field("id")
                .If(empty)
                .ThenWhere("createdAt", ">=")
                .If(empty)
                .ThenWhere("createdAt", "<")
                .All();
        },
        QueryExpectations::All(R"SQL(SELECT "id" FROM "Events")SQL"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.IfThenWhere with std::string", "[SqlQueryBuilder]")
{
    std::optional<std::string> const empty {};
    std::optional<std::string> const populated { "Alice" };

    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) { return q.FromTable("Users").Select().Field("id").If(empty).ThenWhere("name").All(); },
        QueryExpectations::All(R"SQL(SELECT "id" FROM "Users")SQL"));

    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) { return q.FromTable("Users").Select().Field("id").If(populated).ThenWhere("name").All(); },
        QueryExpectations::All(R"SQL(SELECT "id" FROM "Users"
                                     WHERE "name" = 'Alice')SQL"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Update.Where with a boolean literal", "[SqlQueryBuilder]")
{
    // A boolean is the only WHERE literal that reaches the builder's formatter, and
    // SqlUpdateQueryBuilder used to name that accessor FormatterLocal. SqlWhereClauseBuilder reached
    // it through a same-named forwarder of its own, so the lookup landed back on the base and
    // recursed on every control path -- diagnosed by MSVC as C4717 and a stack overflow at run time.
    // The base now asks the derived type by a distinct name (DerivedFormatter), so a missing
    // Formatter() is a compile error; this case keeps the literal path instantiated regardless, since
    // every other literal either binds or formats itself.
    CheckSqlQueryBuilder([&](SqlQueryBuilder& q) { return q.FromTable("T").Update().Set("a", 1).Where("active", true); },
                         QueryExpectations {
                             .sqlite = R"SQL(UPDATE "T" SET "a" = 1
                                             WHERE "active" = TRUE)SQL",
                             .postgres = R"SQL(UPDATE "T" SET "a" = 1
                                               WHERE "active" = TRUE)SQL",
                             .sqlServer = R"SQL(UPDATE "T" SET "a" = 1
                                                WHERE "active" = 1)SQL",
                         });

    CheckSqlQueryBuilder([&](SqlQueryBuilder& q) { return q.FromTable("T").Delete().Where("active", false); },
                         QueryExpectations {
                             .sqlite = R"SQL(DELETE FROM "T"
                                             WHERE "active" = FALSE)SQL",
                             .postgres = R"SQL(DELETE FROM "T"
                                               WHERE "active" = FALSE)SQL",
                             .sqlServer = R"SQL(DELETE FROM "T"
                                                WHERE "active" = 0)SQL",
                         });

    // Select completes the set: all three builders inherit SqlWhereClauseBuilder and each provides
    // the Formatter() the base reaches through the derived type.
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) { return q.FromTable("T").Select().Field("a").Where("active", true).All(); },
        QueryExpectations {
            .sqlite = R"SQL(SELECT "a" FROM "T"
                                             WHERE "active" = TRUE)SQL",
            .postgres = R"SQL(SELECT "a" FROM "T"
                                               WHERE "active" = TRUE)SQL",
            .sqlServer = R"SQL(SELECT "a" FROM "T"
                                                WHERE "active" = 1)SQL",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.IfThenWhere on Update and Delete", "[SqlQueryBuilder]")
{
    std::optional<int> const empty {};
    std::optional<int> const populated { 5 };

    CheckSqlQueryBuilder([&](SqlQueryBuilder& q) { return q.FromTable("T").Update().Set("a", 1).If(empty).ThenWhere("id"); },
                         QueryExpectations::All(R"SQL(UPDATE "T" SET "a" = 1)SQL"));

    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) { return q.FromTable("T").Update().Set("a", 1).If(populated).ThenWhere("id"); },
        QueryExpectations::All(R"SQL(UPDATE "T" SET "a" = 1
                                     WHERE "id" = 5)SQL"));

    CheckSqlQueryBuilder([&](SqlQueryBuilder& q) { return q.FromTable("T").Delete().If(empty).ThenWhere("id"); },
                         QueryExpectations::All(R"SQL(DELETE FROM "T")SQL"));

    CheckSqlQueryBuilder([&](SqlQueryBuilder& q) { return q.FromTable("T").Delete().If(populated).ThenWhere("id"); },
                         QueryExpectations::All(R"SQL(DELETE FROM "T"
                                                      WHERE "id" = 5)SQL"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.Junctors", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            // clang-format off
            return q.FromTable("Table")
                .Select()
                .WhereRaw("a")
                .And().WhereRaw("b")
                .Or().WhereRaw("c")
                .And().WhereRaw("d")
                .And().Not().WhereRaw("e")
                .Count();
            // clang-format on
        },
        QueryExpectations::All(R"SQL(SELECT COUNT(*) FROM "Table"
                                     WHERE (a) AND (b) OR (c) AND (d) AND NOT (e))SQL"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.WhereIn", "[SqlQueryBuilder]")
{
    // Check functionality of container overloads for IN
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Delete().WhereIn("foo", std::vector { 1, 2, 3 }); },
        QueryExpectations::All(R"(DELETE FROM "That"
                                  WHERE "foo" IN (1, 2, 3))"));

    // Check functionality of an lvalue input range
    auto const values = std::set { 1, 2, 3 };
    CheckSqlQueryBuilder([&](SqlQueryBuilder& q) { return q.FromTable("That").Delete().WhereIn("foo", values); },
                         QueryExpectations::All(R"(DELETE FROM "That"
                                                   WHERE "foo" IN (1, 2, 3))"));

    // Check functionality of the initializer_list overload for IN
    CheckSqlQueryBuilder([](SqlQueryBuilder& q) { return q.FromTable("That").Delete().WhereIn("foo", { 1, 2, 3 }); },
                         QueryExpectations::All(R"(DELETE FROM "That"
                                                   WHERE "foo" IN (1, 2, 3))"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.WhereIn writes an oversized set as literals", "[SqlQueryBuilder]")
{
    // Drivers cap how many parameters one statement may carry, so past SqlMaxBoundSetSize the set
    // goes into the SQL text instead of becoming that many markers. Binding it would build a
    // statement the driver refuses outright -- MS SQL Server answers "07002 COUNT field incorrect".
    auto const buildSet = [](std::size_t count) {
        auto values = std::vector<int> {};
        values.reserve(count);
        for (auto const value: std::views::iota(std::size_t { 0 }, count))
            values.push_back(static_cast<int>(value));
        return values;
    };

    auto const renderWhereIn = [](std::vector<int> const& values, std::vector<SqlVariant>& inputBindings) {
        auto const& formatter = SqlQueryFormatter::Sqlite();
        auto queryBuilder = SqlQueryBuilder(formatter);
        return queryBuilder.FromTable("That").Update(&inputBindings).Set("a", 1).WhereIn("foo", values).ToSql();
    };

    SECTION("at the cap the values still bind")
    {
        std::vector<SqlVariant> inputBindings;
        auto const sql = renderWhereIn(buildSet(SqlMaxBoundSetSize), inputBindings);

        CHECK(std::ranges::count(sql, '?') == static_cast<std::ptrdiff_t>(SqlMaxBoundSetSize + 1));
        CHECK(inputBindings.size() == SqlMaxBoundSetSize + 1);
    }

    SECTION("one past the cap nothing of the set binds")
    {
        std::vector<SqlVariant> inputBindings;
        auto const sql = renderWhereIn(buildSet(SqlMaxBoundSetSize + 1), inputBindings);

        // Only the SET value is a parameter; the whole IN-set is spelled out.
        CHECK(std::ranges::count(sql, '?') == 1);
        CHECK(inputBindings.size() == 1);
        CHECK(sql.contains("IN (0, 1, 2,"));
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.WhereIn binds its values when bindings are requested", "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    // When the caller supplies a bindings vector, every literal must become a parameter marker —
    // otherwise the statement cannot be reused across differing IN-sets and the values bypass the
    // driver's own literal encoding.
    std::vector<SqlVariant> inputBindings;

    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            inputBindings.clear();
            return q.FromTable("That").Update(&inputBindings).Set("a", 1).WhereIn("foo", std::vector { 10, 20, 30 });
        },
        QueryExpectations::All(R"(UPDATE "That" SET "a" = ?
                                  WHERE "foo" IN (?, ?, ?))"),
        [&]() {
            // The SET value binds before the WHERE values, matching the order of the markers.
            REQUIRE(inputBindings.size() == 4);
            CHECK(std::get<int>(inputBindings[0].value) == 1);
            CHECK(std::get<int>(inputBindings[1].value) == 10);
            CHECK(std::get<int>(inputBindings[2].value) == 20);
            CHECK(std::get<int>(inputBindings[3].value) == 30);
        });

    // The initializer_list overload binds as well.
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            inputBindings.clear();
            return q.FromTable("That").Update(&inputBindings).Set("a", 1).WhereIn("foo", { 10, 20 });
        },
        QueryExpectations::All(R"(UPDATE "That" SET "a" = ?
                                  WHERE "foo" IN (?, ?))"),
        [&]() { REQUIRE(inputBindings.size() == 3); });

    // Strings are handed over verbatim rather than being escaped into the SQL text.
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            inputBindings.clear();
            return q.FromTable("That").Update(&inputBindings).Set("a", 1).WhereIn("foo", std::vector { "O'Brien"sv, "b"sv });
        },
        QueryExpectations::All(R"(UPDATE "That" SET "a" = ?
                                  WHERE "foo" IN (?, ?))"),
        [&]() {
            REQUIRE(inputBindings.size() == 3);
            CHECK(std::get<std::string_view>(inputBindings[1].value) == "O'Brien"sv);
            CHECK(std::get<std::string_view>(inputBindings[2].value) == "b"sv);
        });

    // String literals decay to `char const*` inside an initializer list, which SqlVariant cannot be
    // constructed from directly — they must still bind rather than fail to compile.
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            inputBindings.clear();
            return q.FromTable("That").Update(&inputBindings).Set("a", 1).WhereIn("foo", { "O'Brien", "b" });
        },
        QueryExpectations::All(R"(UPDATE "That" SET "a" = ?
                                  WHERE "foo" IN (?, ?))"),
        [&]() {
            REQUIRE(inputBindings.size() == 3);
            CHECK(std::get<std::string_view>(inputBindings[1].value) == "O'Brien"sv);
            CHECK(std::get<std::string_view>(inputBindings[2].value) == "b"sv);
        });

    // An empty IN-set still short-circuits to the always-false condition and binds nothing.
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            inputBindings.clear();
            return q.FromTable("That").Update(&inputBindings).Set("a", 1).WhereIn("foo", std::vector<int> {});
        },
        QueryExpectations::All(R"(UPDATE "That" SET "a" = ?
                                  WHERE (1 = 0))"),
        [&]() { REQUIRE(inputBindings.size() == 1); });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.WhereIn accepts a range without a member empty()", "[SqlQueryBuilder]")
{
    // A built-in array is an input_range but has no `.empty()` member, so the emptiness check must
    // go through std::ranges::empty rather than calling values.empty() directly.
    int const values[] = { 1, 2, 3 };
    CheckSqlQueryBuilder([&](SqlQueryBuilder& q) { return q.FromTable("That").Delete().WhereIn("foo", values); },
                         QueryExpectations::All(R"(DELETE FROM "That"
                                                   WHERE "foo" IN (1, 2, 3))"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.WhereIn with empty list matches nothing", "[SqlQueryBuilder]")
{
    // An empty IN-set means "match nothing". Emitting no condition at all would instead mean
    // "match everything" — turning `Delete().WhereIn(col, {})` into a full-table delete.
    CheckSqlQueryBuilder([](SqlQueryBuilder& q) { return q.FromTable("That").Delete().WhereIn("foo", std::vector<int> {}); },
                         QueryExpectations::All(R"(DELETE FROM "That"
                                                   WHERE (1 = 0))"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Delete().WhereIn("foo", std::initializer_list<int> {}); },
        QueryExpectations::All(R"(DELETE FROM "That"
                                  WHERE (1 = 0))"));

    // It composes with surrounding conditions rather than replacing them.
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Delete().Where("bar", 1).WhereIn("foo", std::vector<int> {}); },
        QueryExpectations::All(R"(DELETE FROM "That"
                                  WHERE "bar" = 1 AND (1 = 0))"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.WhereIn with strings", "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    // Check functionality of container overloads for IN
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That").Delete().WhereIn("foo", std::vector { "foo"sv, "bar"sv, "com"sv });
        },
        QueryExpectations::All(R"(DELETE FROM "That"
                                  WHERE "foo" IN ('foo', 'bar', 'com'))"));

    // Check functionality of an lvalue input range
    auto const values = std::set { "foo"sv, "bar"sv, "com"sv }; // will be alphabetically sorted on iteration
    CheckSqlQueryBuilder([&](SqlQueryBuilder& q) { return q.FromTable("That").Delete().WhereIn("foo", values); },
                         QueryExpectations::All(R"(DELETE FROM "That"
                                                   WHERE "foo" IN ('bar', 'com', 'foo'))"));

    // Check functionality of the initializer_list overload for IN
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Delete().WhereIn("foo", { "foo"sv, "bar"sv, "com"sv }); },
        QueryExpectations::All(R"(DELETE FROM "That"
                                                   WHERE "foo" IN ('foo', 'bar', 'com'))"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Join", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That").Select().Fields("foo", "bar").InnerJoin("Other", "id", "that_id").All();
        },
        QueryExpectations::All(
            R"(SELECT "foo", "bar" FROM "That"
               INNER JOIN "Other" ON "Other"."id" = "That"."that_id")"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That").Select().Fields("foo", "bar").LeftOuterJoin("Other", "id", "that_id").All();
        },
        QueryExpectations::All(
            R"(SELECT "foo", "bar" FROM "That"
               LEFT OUTER JOIN "Other" ON "Other"."id" = "That"."that_id")"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            using namespace std::string_view_literals;
            return q.FromTable("Table_A")
                .Select()
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .Fields({ "that_foo"sv, "that_id"sv }, "Table_B")
                .LeftOuterJoin("Table_B", "id", "that_id")
                .Where(SqlQualifiedTableColumnName { .tableName = "Table_A", .columnName = "foo" }, 42)
                .All();
        },
        QueryExpectations::All("SELECT \"Table_A\".\"foo\", \"Table_A\".\"bar\","
                               " \"Table_B\".\"that_foo\", \"Table_B\".\"that_id\""
                               " FROM \"Table_A\"\n"
                               " LEFT OUTER JOIN \"Table_B\" ON \"Table_B\".\"id\" = \"Table_A\".\"that_id\"\n"
                               " WHERE \"Table_A\".\"foo\" = 42"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            using namespace std::string_view_literals;
            return q.FromTable("Table_A")
                .Select()
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .Fields({ "that_foo"sv, "that_id"sv }, "Table_B")
                .InnerJoin("Table_B",
                           [](SqlJoinConditionBuilder q) {
                               // clang-format off
                               return q.On("id", { .tableName = "Table_A", .columnName = "that_id" })
                                       .On("that_foo", { .tableName = "Table_A", .columnName = "foo" });
                               // clang-format on
                           })
                .Where(SqlQualifiedTableColumnName { .tableName = "Table_A", .columnName = "foo" }, 42)
                .All();
        },
        QueryExpectations::All(
            R"(SELECT "Table_A"."foo", "Table_A"."bar", "Table_B"."that_foo", "Table_B"."that_id" FROM "Table_A"
               INNER JOIN "Table_B" ON "Table_B"."id" = "Table_A"."that_id" AND "Table_B"."that_foo" = "Table_A"."foo"
               WHERE "Table_A"."foo" = 42)"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            using namespace std::string_view_literals;
            return q.FromTable("Table_A")
                .Select()
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .Fields({ "that_foo"sv, "that_id"sv }, "Table_B")
                .LeftOuterJoin("Table_B",
                               [](SqlJoinConditionBuilder q) {
                                   // clang-format off
                               return q.On("id", { .tableName = "Table_A", .columnName = "that_id" })
                                       .On("that_foo", { .tableName = "Table_A", .columnName = "foo" });
                                   // clang-format on
                               })
                .Where(SqlQualifiedTableColumnName { .tableName = "Table_A", .columnName = "foo" }, 42)
                .All();
        },
        QueryExpectations::All(
            R"(SELECT "Table_A"."foo", "Table_A"."bar", "Table_B"."that_foo", "Table_B"."that_id" FROM "Table_A"
               LEFT OUTER JOIN "Table_B" ON "Table_B"."id" = "Table_A"."that_id" AND "Table_B"."that_foo" = "Table_A"."foo"
               WHERE "Table_A"."foo" = 42)"));
}

TEST_CASE_METHOD(SqlTestFixture, "Join ON clause: values, null tests and groups", "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    // A term that belongs in the ON clause of an outer join cannot be moved to the WHERE clause:
    // there it would discard the unmatched rows the outer join exists to keep.
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("Table_A")
                .Select()
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .LeftOuterJoin("Table_B",
                               [](SqlJoinConditionBuilder join) {
                                   return join.On("a_id", { .tableName = "Table_A", .columnName = "id" }).OnValue("kind", 7);
                               })
                .All();
        },
        QueryExpectations::All(R"(SELECT "Table_A"."foo", "Table_A"."bar" FROM "Table_A"
                                  LEFT OUTER JOIN "Table_B" ON "Table_B"."a_id" = "Table_A"."id" AND "Table_B"."kind" = 7)"));

    // An explicit operator, and a null test, which has no right-hand operand at all.
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("Table_A")
                .Select()
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .InnerJoin("Table_B",
                           [](SqlJoinConditionBuilder join) {
                               return join.On("a_id", { .tableName = "Table_A", .columnName = "id" })
                                   .OnValue("rank", "<=", 3)
                                   .OnNotNull("name");
                           })
                .All();
        },
        QueryExpectations::All(R"(SELECT "Table_A"."foo", "Table_A"."bar" FROM "Table_A"
                                  INNER JOIN "Table_B" ON "Table_B"."a_id" = "Table_A"."id" AND "Table_B"."rank" <= 3 AND "Table_B"."name" IS NOT NULL)"));

    // The grouping is the point: without the parentheses this reads as
    // (a_id = id AND archive IS NULL) OR archive <= 0, which matches rows of every table_A row.
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("Table_A")
                .Select()
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .InnerJoin(
                    "Table_B",
                    [](SqlJoinConditionBuilder join) {
                        return join.On("a_id", { .tableName = "Table_A", .columnName = "id" }).OnGroup([](auto& group) {
                            group.OnNull("archive").OrOnValue("archive", "<=", 0);
                        });
                    })
                .All();
        },
        QueryExpectations::All(R"(SELECT "Table_A"."foo", "Table_A"."bar" FROM "Table_A"
                                  INNER JOIN "Table_B" ON "Table_B"."a_id" = "Table_A"."id" AND ("Table_B"."archive" IS NULL OR "Table_B"."archive" <= 0))"));

    // A group that adds nothing leaves no "()" behind, which no dialect accepts.
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("Table_A")
                .Select()
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .InnerJoin("Table_B",
                           [](SqlJoinConditionBuilder join) {
                               return join.On("a_id", { .tableName = "Table_A", .columnName = "id" }).OnGroup([](auto&) {});
                           })
                .All();
        },
        QueryExpectations::All(R"(SELECT "Table_A"."foo", "Table_A"."bar" FROM "Table_A"
                                  INNER JOIN "Table_B" ON "Table_B"."a_id" = "Table_A"."id")"));
}

TEST_CASE_METHOD(SqlTestFixture, "Join ON clause binds its values when bindings are requested", "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    std::vector<SqlVariant> inputBindings;

    // The ON value binds ahead of the WHERE value, because the JOIN clause comes first in the
    // statement -- and it does so even though the WHERE term was written first.
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            inputBindings.clear();
            return q.FromTable("Table_A")
                .Select(&inputBindings)
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .Where(SqlQualifiedTableColumnName { .tableName = "Table_A", .columnName = "foo" }, 42)
                .InnerJoin("Table_B",
                           [](SqlJoinConditionBuilder join) {
                               return join.On("a_id", { .tableName = "Table_A", .columnName = "id" }).OnValue("kind", 7);
                           })
                .All();
        },
        QueryExpectations::All(R"(SELECT "Table_A"."foo", "Table_A"."bar" FROM "Table_A"
                                  INNER JOIN "Table_B" ON "Table_B"."a_id" = "Table_A"."id" AND "Table_B"."kind" = ?
                                  WHERE "Table_A"."foo" = ?)"),
        [&]() {
            REQUIRE(inputBindings.size() == 2);
            CHECK(std::get<int>(inputBindings[0].value) == 7);
            CHECK(std::get<int>(inputBindings[1].value) == 42);
        });

    // Two joins keep their own order among themselves.
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            inputBindings.clear();
            return q.FromTable("Table_A")
                .Select(&inputBindings)
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .InnerJoin("Table_B",
                           [](SqlJoinConditionBuilder join) {
                               return join.On("a_id", { .tableName = "Table_A", .columnName = "id" }).OnValue("kind", 7);
                           })
                .InnerJoin("Table_C",
                           [](SqlJoinConditionBuilder join) {
                               return join.On("a_id", { .tableName = "Table_A", .columnName = "id" }).OnValue("kind", 9);
                           })
                .Where(SqlQualifiedTableColumnName { .tableName = "Table_A", .columnName = "foo" }, 42)
                .All();
        },
        QueryExpectations::All(R"(SELECT "Table_A"."foo", "Table_A"."bar" FROM "Table_A"
                                  INNER JOIN "Table_B" ON "Table_B"."a_id" = "Table_A"."id" AND "Table_B"."kind" = ?
                                  INNER JOIN "Table_C" ON "Table_C"."a_id" = "Table_A"."id" AND "Table_C"."kind" = ?
                                  WHERE "Table_A"."foo" = ?)"),
        [&]() {
            REQUIRE(inputBindings.size() == 3);
            CHECK(std::get<int>(inputBindings[0].value) == 7);
            CHECK(std::get<int>(inputBindings[1].value) == 9);
            CHECK(std::get<int>(inputBindings[2].value) == 42);
        });

    // A string reaches the driver verbatim rather than being escaped into the statement text --
    // the reason for binding an ON value at all.
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            inputBindings.clear();
            return q.FromTable("Table_A")
                .Select(&inputBindings)
                .Fields({ "foo"sv, "bar"sv }, "Table_A")
                .InnerJoin(
                    "Table_B",
                    [](SqlJoinConditionBuilder join) {
                        return join.On("a_id", { .tableName = "Table_A", .columnName = "id" }).OnValue("name", "O\'Brien"sv);
                    })
                .All();
        },
        QueryExpectations::All(R"(SELECT "Table_A"."foo", "Table_A"."bar" FROM "Table_A"
                                  INNER JOIN "Table_B" ON "Table_B"."a_id" = "Table_A"."id" AND "Table_B"."name" = ?)"),
        [&]() {
            REQUIRE(inputBindings.size() == 1);
            CHECK(std::get<std::string_view>(inputBindings[0].value) == "O\'Brien"sv);
        });
}

TEST_CASE_METHOD(SqlTestFixture, "Join with table aliasing", "[SqlQueryBuilder]")
{
    SECTION("simple case")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTable("That")
                    .Select()
                    .Fields("foo", "bar")
                    .InnerJoin(AliasedTableName { .tableName = "Other", .alias = "Aliased1" }, "id", "that_id")
                    .All();
            },
            QueryExpectations::All(
                R"(SELECT "foo", "bar" FROM "That"
                   INNER JOIN "Other" AS "Aliased1" ON "Aliased1"."id" = "That"."that_id")"));
    }

    SECTION("Join multiple times to self")
    {
        // clang-format off
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                using namespace std::string_view_literals;
                return q.FromTableAs("That", "A")
                        .Select()
                        .Fields({"foo"sv, "bar"sv}, "A")
                        .Fields({"foo"sv, "bar"sv}, "B")
                        .Fields({"foo"sv, "bar"sv}, "C")
                        .Fields({"foo"sv, "bar"sv}, "D")
                        .InnerJoin(AliasedTableName { .tableName = "That", .alias = "B" },
                                   "foo",
                                   SqlQualifiedTableColumnName { .tableName ="A", .columnName = "bar" })
                        .InnerJoin(AliasedTableName { .tableName = "That", .alias = "C" },
                                   "bar",
                                   QualifiedColumnName<"B.com">)
                        .InnerJoin(AliasedTableName { .tableName = "That", .alias = "D" },
                                   "com",
                                   QualifiedColumnName<"C.tar">)
                        .All();
            },
            QueryExpectations::All(
                R"(SELECT "A"."foo", "A"."bar", "B"."foo", "B"."bar", "C"."foo", "C"."bar", "D"."foo", "D"."bar" FROM "That" AS "A"
                   INNER JOIN "That" AS "B" ON "B"."foo" = "A"."bar"
                   INNER JOIN "That" AS "C" ON "C"."bar" = "B"."com"
                   INNER JOIN "That" AS "D" ON "D"."com" = "C"."tar"
                )"));
        // clang-format on
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Join with table aliasing and an ON clause builder", "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    std::vector<SqlVariant> inputBindings;

    SECTION("inner join: the builder qualifies the joined columns with the alias")
    {
        CheckSqlQueryBuilder(
            [&](SqlQueryBuilder& q) {
                inputBindings.clear();
                return q.FromTableAs("Table_A", "A")
                    .Select(&inputBindings)
                    .Fields({ "foo"sv, "bar"sv }, "B")
                    .InnerJoin(AliasedTableName { .tableName = "Table_B", .alias = "B" },
                               [](SqlJoinConditionBuilder join) {
                                   return join.On("a_id", { .tableName = "A", .columnName = "id" })
                                       .On("kind", { .tableName = "A", .columnName = "kind" })
                                       .OnValue("rank", 7);
                               })
                    .Where(SqlQualifiedTableColumnName { .tableName = "A", .columnName = "foo" }, 42)
                    .All();
            },
            QueryExpectations::All(
                R"(SELECT "B"."foo", "B"."bar" FROM "Table_A" AS "A"
                   INNER JOIN "Table_B" AS "B" ON "B"."a_id" = "A"."id" AND "B"."kind" = "A"."kind" AND "B"."rank" = ?
                   WHERE "A"."foo" = ?)"),
            [&]() {
                REQUIRE(inputBindings.size() == 2);
                CHECK(std::get<int>(inputBindings[0].value) == 7);
                CHECK(std::get<int>(inputBindings[1].value) == 42);
            });
    }

    SECTION("left outer join: without a bindings vector the value stays in the statement text")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTableAs("Table_A", "A")
                    .Select()
                    .Fields({ "foo"sv, "bar"sv }, "B")
                    .LeftOuterJoin(AliasedTableName { .tableName = "Table_B", .alias = "B" },
                                   [](SqlJoinConditionBuilder join) {
                                       return join.On("a_id", { .tableName = "A", .columnName = "id" })
                                           .On("kind", { .tableName = "A", .columnName = "kind" })
                                           .OnValue("rank", 7);
                                   })
                    .All();
            },
            QueryExpectations::All(
                R"(SELECT "B"."foo", "B"."bar" FROM "Table_A" AS "A"
                   LEFT OUTER JOIN "Table_B" AS "B" ON "B"."a_id" = "A"."id" AND "B"."kind" = "A"."kind" AND "B"."rank" = 7)"));
    }

    SECTION("left outer join with a table hint: the hint follows the alias")
    {
        CheckSqlQueryBuilder(
            [&](SqlQueryBuilder& q) {
                inputBindings.clear();
                return q.FromTableAs("Table_A", "A")
                    .Select(&inputBindings)
                    .ReadUncommitted()
                    .Fields({ "foo"sv, "bar"sv }, "B")
                    .LeftOuterJoin(AliasedTableName { .tableName = "Table_B", .alias = "B" },
                                   [](SqlJoinConditionBuilder join) {
                                       return join.On("a_id", { .tableName = "A", .columnName = "id" })
                                           .On("kind", { .tableName = "A", .columnName = "kind" })
                                           .OnValue("rank", 7);
                                   })
                    .All();
            },
            QueryExpectations {
                .sqlite = R"(SELECT "B"."foo", "B"."bar" FROM "Table_A" AS "A"
                             LEFT OUTER JOIN "Table_B" AS "B" ON "B"."a_id" = "A"."id" AND "B"."kind" = "A"."kind" AND "B"."rank" = ?)",
                .postgres = R"(SELECT "B"."foo", "B"."bar" FROM "Table_A" AS "A"
                               LEFT OUTER JOIN "Table_B" AS "B" ON "B"."a_id" = "A"."id" AND "B"."kind" = "A"."kind" AND "B"."rank" = ?)",
                .sqlServer = R"(SELECT "B"."foo", "B"."bar" FROM "Table_A" AS "A" WITH (READUNCOMMITTED)
                                LEFT OUTER JOIN "Table_B" AS "B" WITH (READUNCOMMITTED) ON "B"."a_id" = "A"."id" AND "B"."kind" = "A"."kind" AND "B"."rank" = ?)",
            },
            [&]() {
                REQUIRE(inputBindings.size() == 1);
                CHECK(std::get<int>(inputBindings[0].value) == 7);
            });
    }

    SECTION("inner join with a table hint")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTableAs("Table_A", "A")
                    .Select()
                    .ReadUncommitted()
                    .Fields({ "foo"sv, "bar"sv }, "B")
                    .InnerJoin(AliasedTableName { .tableName = "Table_B", .alias = "B" },
                               [](SqlJoinConditionBuilder join) {
                                   return join.On("a_id", { .tableName = "A", .columnName = "id" })
                                       .On("kind", { .tableName = "A", .columnName = "kind" })
                                       .OnValue("rank", 7);
                               })
                    .All();
            },
            QueryExpectations {
                .sqlite = R"(SELECT "B"."foo", "B"."bar" FROM "Table_A" AS "A"
                             INNER JOIN "Table_B" AS "B" ON "B"."a_id" = "A"."id" AND "B"."kind" = "A"."kind" AND "B"."rank" = 7)",
                .postgres = R"(SELECT "B"."foo", "B"."bar" FROM "Table_A" AS "A"
                               INNER JOIN "Table_B" AS "B" ON "B"."a_id" = "A"."id" AND "B"."kind" = "A"."kind" AND "B"."rank" = 7)",
                .sqlServer = R"(SELECT "B"."foo", "B"."bar" FROM "Table_A" AS "A" WITH (READUNCOMMITTED)
                                INNER JOIN "Table_B" AS "B" WITH (READUNCOMMITTED) ON "B"."a_id" = "A"."id" AND "B"."kind" = "A"."kind" AND "B"."rank" = 7)",
            });
    }

    SECTION("the same table joined twice under two aliases")
    {
        CheckSqlQueryBuilder(
            [&](SqlQueryBuilder& q) {
                inputBindings.clear();
                return q.FromTableAs("Table_A", "A")
                    .Select(&inputBindings)
                    .Field(SqlQualifiedTableColumnName { .tableName = "First", .columnName = "foo" })
                    .Field(SqlQualifiedTableColumnName { .tableName = "Second", .columnName = "foo" })
                    .InnerJoin(AliasedTableName { .tableName = "Table_B", .alias = "First" },
                               [](SqlJoinConditionBuilder join) {
                                   return join.On("a_id", { .tableName = "A", .columnName = "id" }).OnValue("kind", 1);
                               })
                    .LeftOuterJoin(AliasedTableName { .tableName = "Table_B", .alias = "Second" },
                                   [](SqlJoinConditionBuilder join) {
                                       return join.On("a_id", { .tableName = "A", .columnName = "id" }).OnValue("kind", 2);
                                   })
                    .Where(SqlQualifiedTableColumnName { .tableName = "A", .columnName = "foo" }, 42)
                    .All();
            },
            QueryExpectations::All(
                R"(SELECT "First"."foo", "Second"."foo" FROM "Table_A" AS "A"
                   INNER JOIN "Table_B" AS "First" ON "First"."a_id" = "A"."id" AND "First"."kind" = ?
                   LEFT OUTER JOIN "Table_B" AS "Second" ON "Second"."a_id" = "A"."id" AND "Second"."kind" = ?
                   WHERE "A"."foo" = ?)"),
            [&]() {
                REQUIRE(inputBindings.size() == 3);
                CHECK(std::get<int>(inputBindings[0].value) == 1);
                CHECK(std::get<int>(inputBindings[1].value) == 2);
                CHECK(std::get<int>(inputBindings[2].value) == 42);
            });
    }

    SECTION("right and full outer joins")
    {
        // Text only: SQLite's support for these join kinds is irrelevant here.
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTableAs("Table_A", "A")
                    .Select()
                    .Field(SqlQualifiedTableColumnName { .tableName = "B", .columnName = "foo" })
                    .Field(SqlQualifiedTableColumnName { .tableName = "C", .columnName = "foo" })
                    .RightOuterJoin(AliasedTableName { .tableName = "Table_B", .alias = "B" },
                                    [](SqlJoinConditionBuilder join) {
                                        return join.On("a_id", { .tableName = "A", .columnName = "id" });
                                    })
                    .FullOuterJoin(AliasedTableName { .tableName = "Table_B", .alias = "C" },
                                   [](SqlJoinConditionBuilder join) {
                                       return join.On("a_id", { .tableName = "A", .columnName = "id" });
                                   })
                    .All();
            },
            QueryExpectations {
                .sqlite = R"(SELECT "B"."foo", "C"."foo" FROM "Table_A" AS "A"
                             RIGHT OUTER JOIN "Table_B" AS "B" ON "B"."a_id" = "A"."id"
                             FULL OUTER JOIN "Table_B" AS "C" ON "C"."a_id" = "A"."id")",
                .postgres = R"(SELECT "B"."foo", "C"."foo" FROM "Table_A" AS "A"
                               RIGHT OUTER JOIN "Table_B" AS "B" ON "B"."a_id" = "A"."id"
                               FULL OUTER JOIN "Table_B" AS "C" ON "C"."a_id" = "A"."id")",
                .sqlServer = R"(SELECT "B"."foo", "C"."foo" FROM "Table_A" AS "A"
                                RIGHT OUTER JOIN "Table_B" AS "B" ON "B"."a_id" = "A"."id"
                                FULL OUTER JOIN "Table_B" AS "C" ON "C"."a_id" = "A"."id")",
            });
    }

    SECTION("a builder that adds no condition drops the aliased join")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTableAs("Table_A", "A")
                    .Select()
                    .Fields({ "foo"sv, "bar"sv }, "A")
                    .InnerJoin(AliasedTableName { .tableName = "Table_B", .alias = "B" },
                               [](SqlJoinConditionBuilder join) { return join; })
                    .All();
            },
            QueryExpectations::All(R"(SELECT "A"."foo", "A"."bar" FROM "Table_A" AS "A")"));
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Join with table aliasing and an ON clause builder executes", "[SqlQueryBuilder]")
{
    auto stmt = SqlStatement {};

    CreateEmployeesTable(stmt);
    FillEmployeesTable(stmt);

    auto const firstName = SqlQualifiedTableColumnName { .tableName = "E", .columnName = "FirstName" };
    auto const selfSalary = SqlQualifiedTableColumnName { .tableName = "Self", .columnName = "Salary" };
    auto const wellPaidSalary = SqlQualifiedTableColumnName { .tableName = "WellPaid", .columnName = "Salary" };

    // Each value is chosen so that binding them in any other order selects different rows.
    std::vector<SqlVariant> inputBindings;
    stmt.Prepare(stmt.QueryAs("Employees", "E")
                     .Select(&inputBindings)
                     .Field(firstName)
                     .Field(selfSalary)
                     .Field(wellPaidSalary)
                     .InnerJoin(AliasedTableName { .tableName = "Employees", .alias = "Self" },
                                [](SqlJoinConditionBuilder join) {
                                    return join.On("EmployeeID", { .tableName = "E", .columnName = "EmployeeID" })
                                        .On("LastName", { .tableName = "E", .columnName = "LastName" })
                                        .OnValue("Salary", "<=", 65'000);
                                })
                     .LeftOuterJoin(AliasedTableName { .tableName = "Employees", .alias = "WellPaid" },
                                    [](SqlJoinConditionBuilder join) {
                                        return join.On("EmployeeID", { .tableName = "E", .columnName = "EmployeeID" })
                                            .On("FirstName", { .tableName = "E", .columnName = "FirstName" })
                                            .OnValue("Salary", ">=", 55'000);
                                    })
                     .Where(SqlQualifiedTableColumnName { .tableName = "E", .columnName = "Salary" }, ">=", 45'000)
                     .OrderBy(firstName)
                     .All());

    REQUIRE(inputBindings.size() == 3);
    CHECK(std::get<int>(inputBindings[0].value) == 65'000);
    CHECK(std::get<int>(inputBindings[1].value) == 55'000);
    CHECK(std::get<int>(inputBindings[2].value) == 45'000);

    auto cursor = stmt.ExecuteWithVariants(inputBindings);

    // Read the columns in order, one statement each: SQL Server rejects out-of-order SQLGetData.
    REQUIRE(cursor.FetchRow());
    auto const aliceName = cursor.GetColumn<std::string>(1);
    auto const aliceSalary = cursor.GetColumn<int>(2);
    auto const aliceWellPaidSalary = cursor.GetColumn<std::optional<int>>(3);
    CHECK(aliceName == "Alice");
    CHECK(aliceSalary == 50'000);
    CHECK(aliceWellPaidSalary == std::nullopt);

    REQUIRE(cursor.FetchRow());
    auto const bobName = cursor.GetColumn<std::string>(1);
    auto const bobSalary = cursor.GetColumn<int>(2);
    auto const bobWellPaidSalary = cursor.GetColumn<std::optional<int>>(3);
    CHECK(bobName == "Bob");
    CHECK(bobSalary == 60'000);
    CHECK(bobWellPaidSalary == std::optional { 60'000 });

    CHECK(!cursor.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.ReadUncommitted", "[SqlQueryBuilder]")
{
    SECTION("FROM only")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTable("That").Select().ReadUncommitted().Field("NAME_NR").OrderBy("NAME_NR").All();
            },
            QueryExpectations {
                .sqlite = R"(SELECT "NAME_NR" FROM "That"
                             ORDER BY "NAME_NR" ASC)",
                .postgres = R"(SELECT "NAME_NR" FROM "That"
                               ORDER BY "NAME_NR" ASC)",
                .sqlServer = R"(SELECT "NAME_NR" FROM "That" WITH (READUNCOMMITTED)
                                ORDER BY "NAME_NR" ASC)",
            });
    }

    SECTION("aliased FROM table")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) { return q.FromTableAs("That", "T").Select().ReadUncommitted().Field("a").All(); },
            QueryExpectations {
                .sqlite = R"(SELECT "a" FROM "That" AS "T")",
                .postgres = R"(SELECT "a" FROM "That" AS "T")",
                .sqlServer = R"(SELECT "a" FROM "That" AS "T" WITH (READUNCOMMITTED))",
            });
    }

    SECTION("inner join")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTable("That")
                    .Select()
                    .ReadUncommitted()
                    .Fields("foo", "bar")
                    .InnerJoin("Other", "id", "that_id")
                    .Where("foo", 42)
                    .All();
            },
            QueryExpectations {
                .sqlite = R"(SELECT "foo", "bar" FROM "That"
                             INNER JOIN "Other" ON "Other"."id" = "That"."that_id"
                             WHERE "foo" = 42)",
                .postgres = R"(SELECT "foo", "bar" FROM "That"
                               INNER JOIN "Other" ON "Other"."id" = "That"."that_id"
                               WHERE "foo" = 42)",
                .sqlServer = R"(SELECT "foo", "bar" FROM "That" WITH (READUNCOMMITTED)
                                INNER JOIN "Other" WITH (READUNCOMMITTED) ON "Other"."id" = "That"."that_id"
                                WHERE "foo" = 42)",
            });
    }

    SECTION("left outer join with an ON clause builder")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTable("That")
                    .Select()
                    .ReadUncommitted()
                    .Fields("foo", "bar")
                    .LeftOuterJoin("Other",
                                   [](SqlJoinConditionBuilder join) {
                                       return join.On("id", { .tableName = "That", .columnName = "that_id" });
                                   })
                    .All();
            },
            QueryExpectations {
                .sqlite = R"(SELECT "foo", "bar" FROM "That"
                             LEFT OUTER JOIN "Other" ON "Other"."id" = "That"."that_id")",
                .postgres = R"(SELECT "foo", "bar" FROM "That"
                               LEFT OUTER JOIN "Other" ON "Other"."id" = "That"."that_id")",
                .sqlServer = R"(SELECT "foo", "bar" FROM "That" WITH (READUNCOMMITTED)
                                LEFT OUTER JOIN "Other" WITH (READUNCOMMITTED) ON "Other"."id" = "That"."that_id")",
            });
    }

    SECTION("aliased join")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTableAs("That", "A")
                    .Select()
                    .ReadUncommitted()
                    .Field(SqlQualifiedTableColumnName { .tableName = "B", .columnName = "foo" })
                    .LeftOuterJoin(AliasedTableName { .tableName = "That", .alias = "B" },
                                   "foo",
                                   SqlQualifiedTableColumnName { .tableName = "A", .columnName = "bar" })
                    .All();
            },
            QueryExpectations {
                .sqlite = R"(SELECT "B"."foo" FROM "That" AS "A"
                             LEFT OUTER JOIN "That" AS "B" ON "B"."foo" = "A"."bar")",
                .postgres = R"(SELECT "B"."foo" FROM "That" AS "A"
                               LEFT OUTER JOIN "That" AS "B" ON "B"."foo" = "A"."bar")",
                .sqlServer = R"(SELECT "B"."foo" FROM "That" AS "A" WITH (READUNCOMMITTED)
                                LEFT OUTER JOIN "That" AS "B" WITH (READUNCOMMITTED) ON "B"."foo" = "A"."bar")",
            });
    }

    SECTION("First(n) / TOP")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTable("That")
                    .Select()
                    .ReadUncommitted()
                    .Field("NAME_NR")
                    .OrderBy("NAME_NR", SqlResultOrdering::DESCENDING)
                    .First(1);
            },
            QueryExpectations {
                .sqlite = R"(SELECT "NAME_NR" FROM "That"
                             ORDER BY "NAME_NR" DESC LIMIT 1)",
                .postgres = R"(SELECT "NAME_NR" FROM "That"
                               ORDER BY "NAME_NR" DESC LIMIT 1)",
                .sqlServer = R"(SELECT TOP 1 "NAME_NR" FROM "That" WITH (READUNCOMMITTED)
                                ORDER BY "NAME_NR" DESC)",
            });
    }

    SECTION("Range")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTable("That").Select().ReadUncommitted().Field("foo").OrderBy("id").Range(20, 10);
            },
            QueryExpectations {
                .sqlite = R"(SELECT "foo" FROM "That"
                             ORDER BY "id" ASC LIMIT 10 OFFSET 20)",
                .postgres = R"(SELECT "foo" FROM "That"
                               ORDER BY "id" ASC LIMIT 10 OFFSET 20)",
                .sqlServer = R"(SELECT "foo" FROM "That" WITH (READUNCOMMITTED)
                                ORDER BY "id" ASC OFFSET 20 ROWS FETCH NEXT 10 ROWS ONLY)",
            });
    }

    SECTION("Count()")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                return q.FromTable("That").Select().ReadUncommitted().InnerJoin("Other", "id", "that_id").Count();
            },
            QueryExpectations {
                .sqlite = R"(SELECT COUNT(*) FROM "That"
                             INNER JOIN "Other" ON "Other"."id" = "That"."that_id")",
                .postgres = R"(SELECT COUNT(*) FROM "That"
                               INNER JOIN "Other" ON "Other"."id" = "That"."that_id")",
                .sqlServer = R"(SELECT COUNT(*) FROM "That" WITH (READUNCOMMITTED)
                                INNER JOIN "Other" WITH (READUNCOMMITTED) ON "Other"."id" = "That"."that_id")",
            });
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.ReadUncommitted executes", "[SqlQueryBuilder]")
{
    auto stmt = SqlStatement {};

    CreateEmployeesTable(stmt);
    FillEmployeesTable(stmt);

    auto const firstName = SqlQualifiedTableColumnName { .tableName = "Employees", .columnName = "FirstName" };
    auto const peerSalary = SqlQualifiedTableColumnName { .tableName = "Peer", .columnName = "Salary" };

    // A self-join exercises the hint on both the FROM table and an aliased joined table.
    auto const joinedQuery =
        stmt.Query("Employees")
            .Select()
            .ReadUncommitted()
            .Field(firstName)
            .Field(peerSalary)
            .InnerJoin(AliasedTableName { .tableName = "Employees", .alias = "Peer" }, "EmployeeID", "EmployeeID")
            .OrderBy(firstName)
            .All();
    {
        auto cursor = stmt.ExecuteDirect(joinedQuery);
        REQUIRE(cursor.FetchRow());
        // Read the columns in order, one statement each: SQL Server rejects out-of-order SQLGetData.
        auto const name = cursor.GetColumn<std::string>(1);
        auto const salary = cursor.GetColumn<int>(2);
        CHECK(name == "Alice");
        CHECK(salary == 50'000);
    }

    auto const topQuery = stmt.Query("Employees")
                              .Select()
                              .ReadUncommitted()
                              .Field("Salary")
                              .OrderBy("Salary", SqlResultOrdering::DESCENDING)
                              .First(1);
    {
        auto cursor = stmt.ExecuteDirect(topQuery);
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 70'000);
    }

    auto const countQuery = stmt.Query("Employees").Select().ReadUncommitted().Count();
    auto cursor = stmt.ExecuteDirect(countQuery);
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<int>(1) == 3);
}

struct JoinTestA
{
    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<int> value_a_first;
    Field<int> value_a_second;
    Field<int> value_a_third;
};

struct JoinTestB
{
    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<uint64_t> a_id;
    Field<uint64_t> c_id;
    Field<int> value_b_first;
    Field<int> value_b_second;
    Field<int> value_b_third;
};

struct JoinTestC
{
    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<int> value_c_first;
    Field<int> value_c_second;
    Field<int> value_c_third;
};

TEST_CASE_METHOD(SqlTestFixture, "Query Join", "[DataMapper]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            // clang-format off
            return q.FromTable(RecordTableName<JoinTestA>)
                    .Select()
                    .Fields<JoinTestA, JoinTestC>()
                    .InnerJoin<Member(JoinTestB::a_id), Member(JoinTestA::id)>()
                    .InnerJoin<Member(JoinTestC::id), Member(JoinTestB::c_id)>()
                    .All();
            // clang-format onn
        },
        QueryExpectations::All(R"(SELECT "JoinTestA"."id", "JoinTestA"."value_a_first", "JoinTestA"."value_a_second", "JoinTestA"."value_a_third", "JoinTestC"."id", "JoinTestC"."value_c_first", "JoinTestC"."value_c_second", "JoinTestC"."value_c_third" FROM "JoinTestA"
            INNER JOIN "JoinTestB" ON "JoinTestB"."a_id" = "JoinTestA"."id"
            INNER JOIN "JoinTestC" ON "JoinTestC"."id" = "JoinTestB"."c_id")"));

}


TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Field", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Select().Field("foo").Field("bar").All(); },
        QueryExpectations::All(R"(SELECT "foo", "bar" FROM "That")"));
}



TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.SelectAs", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromTable("That").Select().Field("foo").As("F").Field("bar").As("B").All(); },
        QueryExpectations::All(R"(SELECT "foo" AS "F", "bar" AS "B" FROM "That")"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.FromTableAs", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTableAs("Other", "O")
                .Select()
                .Field(SqlQualifiedTableColumnName { .tableName = "O", .columnName = "foo" })
                .Field({ .tableName = "O", .columnName = "bar" })
                .All();
        },
        QueryExpectations::All(R"(SELECT "O"."foo", "O"."bar" FROM "Other" AS "O")"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Fields.QualifiedColumns", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Fields(std::vector<SqlQualifiedTableColumnName> {
                    { .tableName = "That", .columnName = "foo" },
                    { .tableName = "That", .columnName = "bar" },
                })
                .All();
        },
        QueryExpectations::All(R"(SELECT "That"."foo", "That"."bar" FROM "That")"));
}


TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Fields.QualifiedColumns.InitailizerList", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Fields({
                    SqlQualifiedTableColumnName{ .tableName = "That", .columnName = "foo" },
                    SqlQualifiedTableColumnName{ .tableName = "That", .columnName = "bar" },
                })
                .All();
        },
        QueryExpectations::All(R"(SELECT "That"."foo", "That"."bar" FROM "That")"));
}


TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.FromSchemaTable.Select", "[SqlQueryBuilder]")
{
    // Test SELECT with schema-qualified table name
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromSchemaTable("myschema", "MyTable").Select().Field("foo").All(); },
        {
            .sqlite = R"(SELECT "foo" FROM "myschema"."MyTable")",
            .postgres = R"(SELECT "foo" FROM "myschema"."MyTable")",
            .sqlServer = R"(SELECT "foo" FROM [myschema].[MyTable])",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.FromSchemaTable.Select.Empty", "[SqlQueryBuilder]")
{
    // Test SELECT with empty schema (should just quote table name)
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) { return q.FromSchemaTable("", "MyTable").Select().Field("bar").All(); },
        {
            .sqlite = R"(SELECT "bar" FROM "MyTable")",
            .postgres = R"(SELECT "bar" FROM "MyTable")",
            .sqlServer = R"(SELECT "bar" FROM [MyTable])",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.FromSchemaTable.Select.Range", "[SqlQueryBuilder]")
{
    // Test SELECT with OFFSET/LIMIT and schema-qualified table
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromSchemaTable("dbo", "Users").Select().Field("id").Field("name").OrderBy("id").Range(10, 20);
        },
        {
            .sqlite = R"(SELECT "id", "name" FROM "dbo"."Users"
                         ORDER BY "id" ASC LIMIT 20 OFFSET 10)",
            .postgres = R"(SELECT "id", "name" FROM "dbo"."Users"
                           ORDER BY "id" ASC LIMIT 20 OFFSET 10)",
            .sqlServer = R"(SELECT "id", "name" FROM [dbo].[Users]
                            ORDER BY "id" ASC OFFSET 10 ROWS FETCH NEXT 20 ROWS ONLY)",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.QualifiedTableName", "[SqlQueryBuilder]")
{
    // Test the QualifiedTableName formatter method directly
    SECTION("SQLite")
    {
        auto const& formatter = SqlQueryFormatter::Sqlite();
        CHECK(formatter.QualifiedTableName("", "Table") == R"("Table")");
        CHECK(formatter.QualifiedTableName("schema", "Table") == R"("schema"."Table")");
    }
    SECTION("PostgreSQL")
    {
        auto const& formatter = SqlQueryFormatter::PostgrSQL();
        CHECK(formatter.QualifiedTableName("", "Table") == R"("Table")");
        CHECK(formatter.QualifiedTableName("public", "Users") == R"("public"."Users")");
    }
    SECTION("SQL Server")
    {
        auto const& formatter = SqlQueryFormatter::SqlServer();
        CHECK(formatter.QualifiedTableName("", "Table") == "[Table]");
        CHECK(formatter.QualifiedTableName("dbo", "Users") == "[dbo].[Users]");
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Insert", "[SqlQueryBuilder]")
{
    std::vector<SqlVariant> boundValues;
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTableAs("Other", "O")
                .Insert(&boundValues)
                .Set("foo", 42)
                .Set("bar", "baz")
                .Set("baz", SqlNullValue);
        },
        QueryExpectations::All(R"(INSERT INTO "Other" ("foo", "bar", "baz") VALUES (?, ?, NULL))"),
        [&]() {
            CHECK(boundValues.size() == 2);
            CHECK(std::get<int>(boundValues[0].value) == 42);
            CHECK(std::get<std::string_view>(boundValues[1].value) == "baz");
            boundValues.clear();
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Update", "[SqlQueryBuilder]")
{
    std::vector<SqlVariant> boundValues;
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTableAs("Other", "O").Update(&boundValues).Set("foo", 42).Set("bar", "baz").Where("id", 123);
        },
        QueryExpectations {
            .sqlite = R"(UPDATE "Other" AS "O" SET "foo" = ?, "bar" = ?
                                  WHERE "id" = ?)",
            .postgres = R"(UPDATE "Other" AS "O" SET "foo" = ?, "bar" = ?
                                  WHERE "id" = ?)",
            .sqlServer = R"(UPDATE "O" SET "foo" = ?, "bar" = ? FROM "Other" AS "O"
                                  WHERE "id" = ?)",
        },
        [&]() {
            CHECK(boundValues.size() == 3);
            CHECK(std::get<int>(boundValues[0].value) == 42);
            CHECK(std::get<std::string_view>(boundValues[1].value) == "baz");
            CHECK(std::get<int>(boundValues[2].value) == 123);
            boundValues.clear();
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Insert with a null SqlVariant writes a literal NULL", "[SqlQueryBuilder]")
{
    // A NULL passed as a runtime SqlVariant must render as the SQL literal NULL, exactly as a
    // compile-time SqlNullValue does, and must not become a bound parameter. A bound NULL leaves its
    // type for the driver to resolve, which MS SQL Server's SQLDescribeParam cannot always do (e.g.
    // for a statement touching a deprecated text/image column), and it then refuses a char-typed NULL
    // bound to a binary column.
    std::vector<SqlVariant> boundValues;
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTableAs("Other", "O").Insert(&boundValues).Set("foo", SqlVariant { 42 }).Set("bar", SqlVariant { SqlNullValue });
        },
        QueryExpectations::All(R"(INSERT INTO "Other" ("foo", "bar") VALUES (?, NULL))"),
        [&]() {
            CHECK(boundValues.size() == 1);
            CHECK(std::get<int>(boundValues[0].value) == 42);
            boundValues.clear();
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Update with a null SqlVariant writes a literal NULL", "[SqlQueryBuilder]")
{
    std::vector<SqlVariant> boundValues;
    CheckSqlQueryBuilder(
        [&](SqlQueryBuilder& q) {
            return q.FromTableAs("Other", "O")
                .Update(&boundValues)
                .Set("foo", SqlVariant { 42 })
                .Set("bar", SqlVariant { SqlNullValue })
                .Where("id", 123);
        },
        QueryExpectations {
            .sqlite = R"(UPDATE "Other" AS "O" SET "foo" = ?, "bar" = NULL
                                  WHERE "id" = ?)",
            .postgres = R"(UPDATE "Other" AS "O" SET "foo" = ?, "bar" = NULL
                                  WHERE "id" = ?)",
            .sqlServer = R"(UPDATE "O" SET "foo" = ?, "bar" = NULL FROM "Other" AS "O"
                                  WHERE "id" = ?)",
        },
        [&]() {
            CHECK(boundValues.size() == 2);
            CHECK(std::get<int>(boundValues[0].value) == 42);
            CHECK(std::get<int>(boundValues[1].value) == 123);
            boundValues.clear();
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Where.Lambda", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Field("foo")
                .Where("a", 1)
                .OrWhere([](auto& q) { return q.Where("b", 2).Where("c", 3); })
                .All();
        },
        QueryExpectations::All(R"(SELECT "foo" FROM "That"
                                  WHERE "a" = 1 OR ("b" = 2 AND "c" = 3))"));
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Where: SqlQualifiedTableColumnName OP SqlQualifiedTableColumnName",
                 "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Field("foo")
                .Where(SqlQualifiedTableColumnName { .tableName = "That", .columnName = "left" },
                       "=",
                       SqlQualifiedTableColumnName { .tableName = "That", .columnName = "right" })
                .All();
        },
        QueryExpectations::All(R"(SELECT "foo" FROM "That"
                                  WHERE "That"."left" = "That"."right")"));
}

TEST_CASE_METHOD(SqlTestFixture, "Where: left IS NULL", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Field("foo")
                .Where("Left1", SqlNullValue)
                .Where("Left2", std::nullopt)
                .All();
        },
        QueryExpectations::All(R"(SELECT "foo" FROM "That"
                                  WHERE "Left1" IS NULL AND "Left2" IS NULL)"));

    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            // clang-format off
            return q.FromTable("That")
                .Select()
                .Field("foo")
                .WhereNotEqual("Left1", SqlNullValue)
                .Or().WhereNotEqual("Left2", std::nullopt)
                .All();
            // clang-format on
        },
        QueryExpectations::All(R"(SELECT "foo" FROM "That"
                                  WHERE "Left1" IS NOT NULL OR "Left2" IS NOT NULL)"));
}

TEST_CASE_METHOD(SqlTestFixture, "Use SqlQueryBuilder for SqlStatement.ExecuteDirct", "[SqlQueryBuilder]")
{
    auto stmt = SqlStatement {};

    CreateEmployeesTable(stmt);
    FillEmployeesTable(stmt);

    auto cursor = stmt.ExecuteDirect(stmt.Connection().Query("Employees").Select().Fields("FirstName", "LastName").All());

    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "Alice");
}

TEST_CASE_METHOD(SqlTestFixture, "Use SqlQueryBuilder for SqlStatement.Prepare", "[SqlQueryBuilder]")
{
    auto stmt = SqlStatement {};

    CreateEmployeesTable(stmt);
    FillEmployeesTable(stmt);

    std::vector<SqlVariant> inputBindings;

    auto const sqlQuery =
        stmt.Connection().Query("Employees").Update(&inputBindings).Set("Salary", 55'000).Where("Salary", 50'000);

    REQUIRE(inputBindings.size() == 2);
    CHECK(std::get<int>(inputBindings[0].value) == 55'000);
    CHECK(std::get<int>(inputBindings[1].value) == 50'000);

    stmt.Prepare(sqlQuery);
    (void) stmt.ExecuteWithVariants(inputBindings);

    auto cursor = stmt.ExecuteDirect(R"(SELECT "FirstName", "LastName", "Salary" FROM "Employees" WHERE "Salary" = 55000)");
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "Alice");
    CHECK(cursor.GetColumn<std::string>(2) == "Smith");
    CHECK(cursor.GetColumn<int>(3) == 55'000);
}

TEST_CASE_METHOD(SqlTestFixture, "Use SqlQueryBuilder for SqlStatement.Prepare: iterative", "[SqlQueryBuilder]")
{
    auto stmt = SqlStatement {};

    CreateLargeTable(stmt);

    // Prepare INSERT query
    auto insertQuery = stmt.Connection().Query("LargeTable").Insert(nullptr /* no auto-fill */);
    for (char c = 'A'; c <= 'Z'; ++c)
    {
        auto const columnName = std::string(1, c);
        insertQuery.Set(columnName, SqlWildcard);
    }
    stmt.Prepare(insertQuery);

    // Execute the same query 10 times

    for (int i = 0; i < 10; ++i)
    {
        // Prepare data (fill all columns naively)
        std::vector<SqlVariant> inputBindings;
        for (char c = 'A'; c <= 'Z'; ++c)
            inputBindings.emplace_back(std::string(1, c) + std::to_string(i));

        // Execute the query with the prepared data
        (void) stmt.ExecuteWithVariants(inputBindings);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder: sub select with Where", "[SqlQueryBuilder]")
{
    auto stmt = SqlStatement {};

    (void) stmt.ExecuteDirect(R"SQL(DROP TABLE IF EXISTS "Test")SQL");
    (void) stmt.ExecuteDirect(R"SQL(
        CREATE TABLE "Test" (
            "name" VARCHAR(20) NULL,
            "secret" INT NULL
        )
    )SQL");

    stmt.Prepare(R"SQL(INSERT INTO "Test" ("name", "secret") VALUES (?, ?))SQL");
    auto const names = std::vector<SqlFixedString<20>> { "Alice", "Bob", "Charlie", "David" };
    auto const secrets = std::vector<int> { 42, 43, 44, 45 };
    (void) stmt.ExecuteBatchSoft(names, secrets);

    auto const totalRecords = stmt.ExecuteDirectScalar<int>(R"SQL(SELECT COUNT(*) FROM "Test")SQL");
    REQUIRE(totalRecords.value_or(0) == 4);

    // clang-format off
    auto const subSelect = stmt.Query("Test")
                              .Select()
                              .Field("secret")
                              .Where("name", "Alice")
                              .All();
    auto const selectQuery = stmt.Query("Test")
                                 .Select()
                                 .Fields({ "name", "secret" })
                                 .Where("secret", subSelect)
                                 .All();
    // clang-format on
    stmt.Prepare(selectQuery);
    auto cursor = stmt.Execute();

    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "Alice");
    CHECK(cursor.GetColumn<int>(2) == 42);

    REQUIRE(!cursor.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder: sub select with WhereIn", "[SqlQueryBuilder]")
{
    auto stmt = SqlStatement {};

    (void) stmt.ExecuteDirect(R"SQL(DROP TABLE IF EXISTS "Test")SQL");
    (void) stmt.ExecuteDirect(R"SQL(
        CREATE TABLE "Test" (
            "name" VARCHAR(20) NULL,
            "secret" INT NULL
        )
    )SQL");

    stmt.Prepare(R"SQL(INSERT INTO "Test" ("name", "secret") VALUES (?, ?))SQL");
    auto const names = std::vector<SqlFixedString<20>> { "Alice", "Bob", "Charlie", "David" };
    auto const secrets = std::vector<int> { 42, 43, 44, 45 };
    (void) stmt.ExecuteBatchSoft(names, secrets);

    auto const totalRecords = stmt.ExecuteDirectScalar<int>("SELECT COUNT(*) FROM \"Test\"");
    REQUIRE(totalRecords.value_or(0) == 4);

    // clang-format off
    auto const subSelect = stmt.Query("Test")
                              .Select()
                              .Field("secret")
                              .Where("name", "Alice")
                              .OrWhere("name", "Bob").All();
    auto const selectQuery = stmt.Query("Test")
                                 .Select()
                                 .Fields({ "name", "secret" })
                                 .WhereIn("secret", subSelect)
                                 .All();
    // clang-format on
    stmt.Prepare(selectQuery);
    auto cursor = stmt.Execute();

    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "Alice");
    CHECK(cursor.GetColumn<int>(2) == 42);

    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "Bob");
    CHECK(cursor.GetColumn<int>(2) == 43);

    REQUIRE(!cursor.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "DropTable", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.DropTable("Table");
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(
                                   DROP TABLE "Table";
                               )sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "CreateTable with Column", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateTable("Test").Column("column", Varchar { .size = 255 });
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE TABLE "Test" (
                                        "column" VARCHAR(255)
                                    );
                               )sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "CreateTable with RequiredColumn", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateTable("Test").RequiredColumn("column", Varchar { .size = 255 });
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE TABLE "Test" (
                                        "column" VARCHAR(255) NOT NULL
                                     );
                               )sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "CreateTable with Column: Guid", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateTable("Test").RequiredColumn("column", Guid {});
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(CREATE TABLE "Test" (
                                "column" GUID NOT NULL
                            );
            )sql",
            .postgres = R"sql(CREATE TABLE "Test" (
                                "column" UUID NOT NULL
                            );
            )sql",
            .sqlServer = R"sql(CREATE TABLE "Test" (
                                "column" UNIQUEIDENTIFIER NOT NULL
                            );
            )sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "CreateTable with PrimaryKey", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateTable("Test").PrimaryKey("pk", Integer {});
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE TABLE "Test" (
                                        "pk" INTEGER NOT NULL,
                                        PRIMARY KEY ("pk")
                                     );
                               )sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "CreateTable with PrimaryKeyWithAutoIncrement", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateTable("Test").PrimaryKeyWithAutoIncrement("pk");
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(CREATE TABLE "Test" (
                                "pk" INTEGER NOT NULL PRIMARY KEY AUTOINCREMENT
                            );
                           )sql",
            // PrimaryKeyWithAutoIncrement defaults to Bigint, so PostgreSQL must emit the 64-bit
            // BIGSERIAL — plain SERIAL would silently cap the key at 2^31-1 (issue #521).
            .postgres = R"sql(CREATE TABLE "Test" (
                                "pk" BIGSERIAL NOT NULL PRIMARY KEY
                            );
                           )sql",
            .sqlServer = R"sql(CREATE TABLE "Test" (
                                "pk" BIGINT NOT NULL IDENTITY(1,1) PRIMARY KEY
                            );
                           )sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture,
                 "CreateTable with PrimaryKeyWithAutoIncrement honours the declared integer width",
                 "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;

    // The auto-increment column type must track the declared C++ field width on every DBMS.
    // SQLite is the documented exception: AUTOINCREMENT is only valid on an INTEGER PRIMARY KEY,
    // which is a 64-bit rowid alias there anyway.
    auto const check =
        [](SqlColumnTypeDefinition columnType, std::string_view postgresType, std::string_view sqlServerType) {
            auto const postgres = std::format(R"sql(CREATE TABLE "Test" (
                                                        "pk" {} NOT NULL PRIMARY KEY
                                                    );
                                              )sql",
                                              postgresType);
            auto const sqlServer = std::format(R"sql(CREATE TABLE "Test" (
                                                         "pk" {} NOT NULL IDENTITY(1,1) PRIMARY KEY
                                                     );
                                               )sql",
                                               sqlServerType);
            CheckSqlQueryBuilder(
                [columnType](SqlQueryBuilder& q) {
                    auto migration = q.Migration();
                    migration.CreateTable("Test").PrimaryKeyWithAutoIncrement("pk", columnType);
                    return migration.GetPlan();
                },
                QueryExpectations {
                    .sqlite = R"sql(CREATE TABLE "Test" (
                                        "pk" INTEGER NOT NULL PRIMARY KEY AUTOINCREMENT
                                    );
                                   )sql",
                    .postgres = postgres,
                    .sqlServer = sqlServer,
                });
        };

    SECTION("Bigint")
    {
        check(Bigint {}, "BIGSERIAL", "BIGINT");
    }

    SECTION("Integer")
    {
        check(Integer {}, "SERIAL", "INTEGER");
    }

    SECTION("Smallint")
    {
        check(Smallint {}, "SMALLSERIAL", "SMALLINT");
    }

    SECTION("Tinyint")
    {
        // PostgreSQL has no 1-byte integer type; SMALLSERIAL is the narrowest serial available.
        check(Tinyint {}, "SMALLSERIAL", "TINYINT");
    }
}

TEST_CASE_METHOD(SqlTestFixture, "CreateTable with Index", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateTable("Table").RequiredColumn("column", Integer {}).Index();
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE TABLE "Table" (
                                        "column" INTEGER NOT NULL
                                     );
                                     CREATE INDEX "Table_column_index" ON "Table" ("column");
                               )sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "CreateTable with foreign key", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateTable("Table").ForeignKey("other_id",
                                                      Integer {},
                                                      SqlForeignKeyReferenceDefinition {
                                                          .tableName = "OtherTable",
                                                          .columnName = "id",
                                                      });
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(CREATE TABLE "Table" (
                                   "other_id" INTEGER,
                                   CONSTRAINT "FK_Table_other_id" FOREIGN KEY ("other_id") REFERENCES "OtherTable"("id")
                                     );)sql",
            .postgres = R"sql(CREATE TABLE "Table" (
                                   "other_id" INTEGER,
                                   CONSTRAINT "FK_Table_other_id" FOREIGN KEY ("other_id") REFERENCES "OtherTable"("id")
                                     );)sql",
            .sqlServer = R"sql(CREATE TABLE "Table" (
                                   "other_id" INTEGER,
                                   CONSTRAINT "FK_Table_other_id" FOREIGN KEY ("other_id") REFERENCES "OtherTable"("id")
                                     );)sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "CreateTable complex demo", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            // clang-format off
            auto migration = q.Migration();
            migration.CreateTable("Test")
                .PrimaryKeyWithAutoIncrement("a", Bigint {})
                .RequiredColumn("b", Varchar { .size = 32 }).Unique()
                .Column("c", DateTime {}).Index()
                .Column("d", Varchar { .size = 255 }).UniqueIndex();;
            return migration.GetPlan();
            // clang-format on
        },
        QueryExpectations {
            .sqlite = R"sql(
                    CREATE TABLE "Test" (
                        "a" INTEGER NOT NULL PRIMARY KEY AUTOINCREMENT,
                        "b" VARCHAR(32) NOT NULL UNIQUE,
                        "c" DATETIME,
                        "d" VARCHAR(255)
                    );
                    CREATE INDEX "Test_c_index" ON "Test" ("c");
                    CREATE UNIQUE INDEX "Test_d_index" ON "Test" ("d");
                )sql",
            .postgres = R"sql(
                    CREATE TABLE "Test" (
                        "a" BIGSERIAL NOT NULL PRIMARY KEY,
                        "b" VARCHAR(32) NOT NULL UNIQUE,
                        "c" TIMESTAMP,
                        "d" VARCHAR(255)
                    );
                    CREATE INDEX "Test_c_index" ON "Test" ("c");
                    CREATE UNIQUE INDEX "Test_d_index" ON "Test" ("d");
                )sql",
            .sqlServer = R"sql(
                    CREATE TABLE "Test" (
                        "a" BIGINT NOT NULL IDENTITY(1,1) PRIMARY KEY,
                        "b" VARCHAR(32) NOT NULL UNIQUE,
                        "c" DATETIME,
                        "d" VARCHAR(255)
                    );
                    CREATE INDEX "Test_c_index" ON "Test" ("c");
                    CREATE UNIQUE INDEX "Test_d_index" ON "Test" ("d");
                )sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable AddColumn", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.AlterTable("Table").AddColumn("column", Bigint {});
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(ALTER TABLE "Table" ADD COLUMN "column" BIGINT NOT NULL;)sql",
            .postgres = R"sql(ALTER TABLE "Table" ADD COLUMN "column" BIGINT NOT NULL;)sql",
            .sqlServer = R"sql(ALTER TABLE "Table" ADD "column" BIGINT NOT NULL;)sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable AlterColumn", "[SqlQueryBuilder][Migration]")
{
    // SQLite does not support chaning the column type: https://www.sqlite.org/lang_altertable.html
    UNSUPPORTED_DATABASE(SqlStatement(), SqlServerType::SQLITE);

    using namespace SqlColumnTypeDefinitions;

    SECTION("change type")
    {
        RunSqlQueryBuilder(QueryBuilderCheck {
            .prepare = [](SqlMigrationQueryBuilder migration) -> SqlMigrationPlan {
                migration.CreateTable("Table").Column("column", Char { 10 });
                return migration.GetPlan();
            },
            .test = [](SqlMigrationQueryBuilder migration) -> SqlMigrationPlan {
                migration.AlterTable("Table").AlterColumn("column", Char { 20 }, SqlNullable::Null);
                return migration.GetPlan();
            },
        });
    }

    SECTION("change nullability")
    {
        RunSqlQueryBuilder(QueryBuilderCheck {
            .prepare = [](SqlMigrationQueryBuilder migration) -> SqlMigrationPlan {
                migration.CreateTable("Table").Column("column", Char { 10 });
                return migration.GetPlan();
            },
            .test = [](SqlMigrationQueryBuilder migration) -> SqlMigrationPlan {
                migration.AlterTable("Table").AlterColumn("column", Char { 10 }, SqlNullable::NotNull);
                migration.AlterTable("Table").AlterColumn("column", Char { 10 }, SqlNullable::Null);
                return migration.GetPlan();
            },
        });
    }
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable AlterColumn SQL", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;

    // SQLite has no `ALTER TABLE … ALTER COLUMN`, so the formatter emits an ALTER_COLUMN
    // sentinel that the migration executor turns into a table rebuild. The commented-out
    // MSSQL-style ALTER on the second line keeps dry-run output readable. MS SQL Server and
    // PostgreSQL alter the column in place.
    SECTION("widen to TEXT, stay nullable (the shape that regressed CI on SQLite)")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                auto migration = q.Migration();
                migration.AlterTable("Table").AlterColumn("column", Text {}, SqlNullable::Null);
                return migration.GetPlan();
            },
            QueryExpectations {
                .sqlite = R"sql(
                            -- LIGHTWEIGHT_SQLITE_GUARD: ALTER_COLUMN "Table" "column" "TEXT" "NULL"
                            -- ALTER TABLE "Table" ALTER COLUMN "column" TEXT NULL;
                        )sql",
                .postgres =
                    R"sql(ALTER TABLE "Table" ALTER COLUMN "column" TYPE TEXT, ALTER COLUMN "column" DROP NOT NULL;)sql",
                .sqlServer = {},
                .sqlServerPart = R"sql(N'ALTER TABLE "Table" ALTER COLUMN "column" VARCHAR(MAX)')sql",
            });
    }

    SECTION("change a parameterized type to NOT NULL")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                auto migration = q.Migration();
                migration.AlterTable("Table").AlterColumn("column", Varchar { .size = 200 }, SqlNullable::NotNull);
                return migration.GetPlan();
            },
            QueryExpectations {
                .sqlite = R"sql(
                            -- LIGHTWEIGHT_SQLITE_GUARD: ALTER_COLUMN "Table" "column" "VARCHAR(200)" "NOT NULL"
                            -- ALTER TABLE "Table" ALTER COLUMN "column" VARCHAR(200) NOT NULL;
                        )sql",
                .postgres =
                    R"sql(ALTER TABLE "Table" ALTER COLUMN "column" TYPE VARCHAR(200), ALTER COLUMN "column" SET NOT NULL;)sql",
                .sqlServer = {},
                .sqlServerPart = R"sql(N'ALTER TABLE "Table" ALTER COLUMN "column" VARCHAR(200)')sql",
            });
    }
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable multiple AddColumn calls", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.AlterTable("Table").AddColumn("column", Bigint {}).AddColumn("column2", Varchar { .size = 255 });
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(ALTER TABLE "Table" ADD COLUMN "column" BIGINT NOT NULL;
                             ALTER TABLE "Table" ADD COLUMN "column2" VARCHAR(255) NOT NULL;
                       )sql",
            .postgres = R"sql(ALTER TABLE "Table" ADD COLUMN "column" BIGINT NOT NULL;
                             ALTER TABLE "Table" ADD COLUMN "column2" VARCHAR(255) NOT NULL;
                       )sql",
            .sqlServer = R"sql(ALTER TABLE "Table" ADD "column" BIGINT NOT NULL;
                             ALTER TABLE "Table" ADD "column2" VARCHAR(255) NOT NULL;
                       )sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable RenameColumn", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.AlterTable("Table").RenameColumn("old", "new");
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(ALTER TABLE "Table" RENAME COLUMN "old" TO "new";
                               )sql",
            .postgres = R"sql(ALTER TABLE "Table" RENAME COLUMN "old" TO "new";
                               )sql",
            .sqlServer = R"sql(EXEC sp_rename N'[Table].[old]', N'new', N'COLUMN';
                               )sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable RenameTo", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.AlterTable("Table").RenameTo("NewTable");
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(ALTER TABLE "Table" RENAME TO "NewTable";)sql",
            .postgres = R"sql(ALTER TABLE "Table" RENAME TO "NewTable";)sql",
            .sqlServer = R"sql(EXEC sp_rename N'[Table]', N'NewTable';)sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable AddIndex", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.AlterTable("Table").AddIndex("column");
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE INDEX "Table_column_index" ON "Table" ("column");
                               )sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable AddUniqueIndex", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.AlterTable("Table").AddUniqueIndex("column");
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE UNIQUE INDEX "Table_column_index" ON "Table" ("column");
                               )sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable DropIndex", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.AlterTable("Table").DropIndex("column");
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(DROP INDEX "Table_column_index";)sql",
            .postgres = R"sql(DROP INDEX "Table_column_index";)sql",
            .sqlServer = R"sql(DROP INDEX "Table_column_index" ON "Table";)sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "CreateIndex single column", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateIndex("idx_user_email", "Users", { "email" });
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE INDEX "idx_user_email" ON "Users" ("email"))sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "CreateIndex multiple columns", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateIndex("idx_user_name", "Users", { "first_name", "last_name" });
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE INDEX "idx_user_name" ON "Users" ("first_name", "last_name"))sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "CreateUniqueIndex", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateUniqueIndex("idx_user_username", "Users", { "username" });
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE UNIQUE INDEX "idx_user_username" ON "Users" ("username"))sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "CreateIndex with options and no predicate", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateIndex("idx_user_username", "Users", { "username" }, { .type = IndexType::Unique });
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(CREATE UNIQUE INDEX "idx_user_username" ON "Users" ("username"))sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "CreateIndex partial unique", "[SqlQueryBuilder][Migration]")
{
    // SQLite and PostgreSQL call it a partial index, SQL Server a filtered index; all three
    // take the predicate after the column list.
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateIndex("idx_queue_key",
                                  "queue",
                                  { "dedup_key" },
                                  { .type = IndexType::Unique, .whereExpression = R"("dedup_key" <> '')" });
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(CREATE UNIQUE INDEX "idx_queue_key" ON "queue" ("dedup_key") WHERE "dedup_key" <> '')sql",
            .postgres = R"sql(CREATE UNIQUE INDEX "idx_queue_key" ON "queue" ("dedup_key") WHERE "dedup_key" <> '')sql",
            .sqlServer = R"sql(CREATE UNIQUE INDEX "idx_queue_key" ON "queue" ("dedup_key") WHERE "dedup_key" <> '')sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "CreateIndex partial non-unique multiple columns", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.CreateIndex("idx_open_orders",
                                  "orders",
                                  { "customer_id", "created_at" },
                                  { .whereExpression = R"("closed_at" IS NULL)" });
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite =
                R"sql(CREATE INDEX "idx_open_orders" ON "orders" ("customer_id", "created_at") WHERE "closed_at" IS NULL)sql",
            .postgres =
                R"sql(CREATE INDEX "idx_open_orders" ON "orders" ("customer_id", "created_at") WHERE "closed_at" IS NULL)sql",
            .sqlServer =
                R"sql(CREATE INDEX "idx_open_orders" ON "orders" ("customer_id", "created_at") WHERE "closed_at" IS NULL)sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable AddForeignKeyColumn", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.AlterTable("Table").AddForeignKeyColumn("other_id",
                                                              Integer {},
                                                              SqlForeignKeyReferenceDefinition {
                                                                  .tableName = "OtherTable",
                                                                  .columnName = "id",
                                                              });
            return migration.GetPlan();
        },
        QueryExpectations {
            // SQLite cannot `ALTER TABLE … ADD CONSTRAINT`; the formatter emits a
            // sentinel that the migration executor translates into a table rebuild.
            .sqlite = R"sql(
                        ALTER TABLE "Table" ADD COLUMN "other_id" INTEGER NOT NULL;
                        -- LIGHTWEIGHT_SQLITE_GUARD: ADD_FOREIGN_KEY "Table" "other_id" "OtherTable" "id"
                        -- ALTER TABLE "Table" ADD CONSTRAINT "FK_Table_other_id" FOREIGN KEY ("other_id") REFERENCES "OtherTable"("id");
                    )sql",
            .postgres = R"sql(
                        ALTER TABLE "Table" ADD COLUMN "other_id" INTEGER NOT NULL;
                        DO $$ BEGIN ALTER TABLE "Table" ADD CONSTRAINT "FK_Table_other_id" FOREIGN KEY ("other_id") REFERENCES "OtherTable"("id"); EXCEPTION WHEN duplicate_object THEN NULL; END $$;
                    )sql",
            .sqlServer = R"sql(
                        ALTER TABLE "Table" ADD "other_id" INTEGER NOT NULL;
                        IF NOT EXISTS (SELECT 1 FROM sys.foreign_keys WHERE name = N'FK_Table_other_id' AND parent_object_id = OBJECT_ID(N'"Table"')) ALTER TABLE "Table" ADD CONSTRAINT "FK_Table_other_id" FOREIGN KEY ("other_id") REFERENCES "OtherTable"("id");
                    )sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable AddCompositeForeignKey", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.AlterTable("OrderItems")
                .AddCompositeForeignKey({ "order_id", "product_id" }, "Catalog", { "oid", "pid" });
            return migration.GetPlan();
        },
        QueryExpectations {
            // SQLite cannot `ALTER TABLE … ADD CONSTRAINT`; the formatter emits a
            // sentinel that the migration executor translates into a table rebuild.
            .sqlite = R"sql(
                        -- LIGHTWEIGHT_SQLITE_GUARD: ADD_COMPOSITE_FOREIGN_KEY "OrderItems" "order_id,product_id" "Catalog" "oid,pid"
                        -- ALTER TABLE "OrderItems" ADD CONSTRAINT "FK_OrderItems_order_id_product_id" FOREIGN KEY ("order_id", "product_id") REFERENCES "Catalog"("oid", "pid");
                    )sql",
            // Constraint name now encodes every column so a composite FK whose first
            // column matches an existing single-column FK doesn't collide on name.
            .postgres =
                R"sql(ALTER TABLE "OrderItems" ADD CONSTRAINT "FK_OrderItems_order_id_product_id" FOREIGN KEY ("order_id", "product_id") REFERENCES "Catalog" ("oid", "pid");)sql",
            .sqlServer =
                R"sql(ALTER TABLE "OrderItems" ADD CONSTRAINT "FK_OrderItems_order_id_product_id" FOREIGN KEY ("order_id", "product_id") REFERENCES "Catalog" ("oid", "pid");)sql",
        });
}

TEST_CASE("MSSQL StringLiteral encodes UTF-8 via NCHAR concatenation", "[SqlQueryFormatter][MSSQL]")
{
    auto const& formatter = SqlQueryFormatter::SqlServer();

    // ASCII content rendered as a single `N'...'` run.
    CHECK(formatter.StringLiteral("hello") == "N'hello'");
    // Empty literal.
    CHECK(formatter.StringLiteral("") == "N''");
    // Single-quote escaping inside an ASCII run still uses doubled `''`.
    CHECK(formatter.StringLiteral("it's") == "N'it''s'");
    // Multi-byte UTF-8 content (German umlaut) is split out as `NCHAR(N)` so MSSQL's
    // narrow-codepage parser doesn't decode the UTF-8 bytes as separate Latin-1
    // characters. `ü` = U+00FC = 252 decimal.
    CHECK(formatter.StringLiteral("für") == "N'f' + NCHAR(252) + N'r'");
    // Single-char overload also goes through the encoder.
    CHECK(formatter.StringLiteral('x') == "N'x'");
    CHECK(formatter.StringLiteral('\'') == "N''''");
    // Pure non-ASCII codepoint renders as a bare `NCHAR()` (no surrounding empty `N''`).
    CHECK(formatter.StringLiteral("ü") == "NCHAR(252)");
}

// Sanity check: SQLite and PostgreSQL still emit plain `'...'` literals.
TEST_CASE("Non-MSSQL StringLiteral has no N prefix", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().StringLiteral("hi") == "'hi'");
    CHECK(SqlQueryFormatter::PostgrSQL().StringLiteral("hi") == "'hi'");
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Update.Set escapes string literals", "[SqlQueryBuilder]")
{
    // Without a bindings vector the value is inlined, so it must go through the formatter's TextLiteral() rather
    // than bare '...' quoting. SQL Server gets no N prefix for ASCII text, which would stop index seeks on VARCHAR.
    CheckSqlQueryBuilder([](SqlQueryBuilder& q) { return q.FromTable("T").Update().Set("name", "O'Brien").Where("id", 1); },
                         QueryExpectations {
                             .sqlite = R"sql(UPDATE "T" SET "name" = 'O''Brien'
                                             WHERE "id" = 1)sql",
                             .postgres = R"sql(UPDATE "T" SET "name" = 'O''Brien'
                                               WHERE "id" = 1)sql",
                             .sqlServer = R"sql(UPDATE "T" SET "name" = 'O''Brien'
                                                WHERE "id" = 1)sql",
                         });
}

TEST_CASE_METHOD(SqlTestFixture, "Migration Insert", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.Insert("Users").Set("name", "John").Set("age", 30).Set("active", true);
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(INSERT INTO "Users" ("name", "age", "active") VALUES ('John', 30, TRUE))sql",
            .postgres = R"sql(INSERT INTO "Users" ("name", "age", "active") VALUES ('John', 30, TRUE))sql",
            // MSSQL string literals are emitted with the `N'...'` prefix so the parser
            // treats them as Unicode regardless of the column collation. See
            // `SqlServerQueryFormatter::StringLiteral` for rationale.
            .sqlServer = R"sql(INSERT INTO "Users" ("name", "age", "active") VALUES (N'John', 30, 1))sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "Migration Insert IfNotExists", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.Insert("Categories").Set("Id", 200).Set("Name", "Books").IfNotExists({ "Id" });
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite =
                R"sql(INSERT INTO "Categories" ("Id", "Name") SELECT 200, 'Books' WHERE NOT EXISTS (SELECT 1 FROM "Categories" WHERE "Id" = 200))sql",
            .postgres =
                R"sql(INSERT INTO "Categories" ("Id", "Name") SELECT 200, 'Books' WHERE NOT EXISTS (SELECT 1 FROM "Categories" WHERE "Id" = 200))sql",
            .sqlServer =
                R"sql(INSERT INTO "Categories" ("Id", "Name") SELECT 200, N'Books' WHERE NOT EXISTS (SELECT 1 FROM "Categories" WHERE "Id" = 200))sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Migration Insert IfNotExists with composite key and schema",
                 "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.WithSchema("sales");
            migration.Insert("Codes").Set("Kind", "O'Brien").Set("Id", 7).Set("Value", 1.5).IfNotExists({ "Kind", "Id" });
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite =
                R"sql(INSERT INTO "sales"."Codes" ("Kind", "Id", "Value") SELECT 'O''Brien', 7, 1.5 WHERE NOT EXISTS (SELECT 1 FROM "sales"."Codes" WHERE "Kind" = 'O''Brien' AND "Id" = 7))sql",
            .postgres =
                R"sql(INSERT INTO "sales"."Codes" ("Kind", "Id", "Value") SELECT 'O''Brien', 7, 1.5 WHERE NOT EXISTS (SELECT 1 FROM "sales"."Codes" WHERE "Kind" = 'O''Brien' AND "Id" = 7))sql",
            .sqlServer =
                R"sql(INSERT INTO "sales"."Codes" ("Kind", "Id", "Value") SELECT N'O''Brien', 7, 1.5 WHERE NOT EXISTS (SELECT 1 FROM "sales"."Codes" WHERE "Kind" = N'O''Brien' AND "Id" = 7))sql",
        });
}

TEST_CASE("Migration Insert IfNotExists rejects an invalid key", "[SqlQueryBuilder][Migration]")
{
    auto const render = [](auto const& build) {
        auto migration = SqlQueryBuilder(SqlQueryFormatter::Sqlite()).Migration();
        build(migration);
        return migration.GetPlan().ToSql();
    };

    SECTION("empty key list")
    {
        auto migration = SqlQueryBuilder(SqlQueryFormatter::Sqlite()).Migration();
        CHECK_THROWS_AS(migration.Insert("T").Set("Id", 1).IfNotExists({}), std::invalid_argument);
    }

    SECTION("key column that is not a Set column")
    {
        CHECK_THROWS_AS(render([](SqlMigrationQueryBuilder& m) { m.Insert("T").Set("Id", 1).IfNotExists({ "Code" }); }),
                        std::invalid_argument);
    }

    SECTION("NULL key value")
    {
        CHECK_THROWS_AS(render([](SqlMigrationQueryBuilder& m) {
                            m.Insert("T").Set("Id", SqlNullValue).Set("Name", "x").IfNotExists({ "Id" });
                        }),
                        std::invalid_argument);
    }

    SECTION("key given before its Set column")
    {
        auto const sql = render([](SqlMigrationQueryBuilder& m) { m.Insert("T").IfNotExists({ "Id" }).Set("Id", 1); });
        REQUIRE(sql.size() == 1);
        CHECK(sql[0] == R"(INSERT INTO "T" ("Id") SELECT 1 WHERE NOT EXISTS (SELECT 1 FROM "T" WHERE "Id" = 1))");
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Migration Update", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.Update("Config").Set("value", 100).Where("key", "=", "timeout");
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(UPDATE "Config" SET "value" = 100 WHERE "key" = 'timeout')sql",
            .postgres = R"sql(UPDATE "Config" SET "value" = 100 WHERE "key" = 'timeout')sql",
            .sqlServer = R"sql(UPDATE "Config" SET "value" = 100 WHERE "key" = N'timeout')sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "Migration Update multiple columns", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.Update("Users").Set("name", "Jane").Set("age", 25).Where("id", "=", 1);
            return migration.GetPlan();
        },
        QueryExpectations {
            .sqlite = R"sql(UPDATE "Users" SET "name" = 'Jane', "age" = 25 WHERE "id" = 1)sql",
            .postgres = R"sql(UPDATE "Users" SET "name" = 'Jane', "age" = 25 WHERE "id" = 1)sql",
            .sqlServer = R"sql(UPDATE "Users" SET "name" = N'Jane', "age" = 25 WHERE "id" = 1)sql",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "Migration Delete", "[SqlQueryBuilder][Migration]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            auto migration = q.Migration();
            migration.Delete("TempData").Where("id", "=", 5);
            return migration.GetPlan();
        },
        QueryExpectations::All(R"sql(DELETE FROM "TempData" WHERE "id" = 5)sql"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder: SqlDateTime formatting", "[SqlQueryBuilder]")
{

    auto const tp_micros = time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
    auto const sqlDateTime = SqlDateTime { tp_micros };

    // ensure that the formatting of sqlDateTime is correct and matches the ISO 8601 format
    // with the only difference that the Z is not in the format
    CHECK(std::format("{}Z", sqlDateTime) == std::format("{:%FT%TZ}", tp_micros));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder: construct string out of query", "[SqlQueryBuilder]")
{
    auto dm = DataMapper {};

    SECTION("Select with specific fields")
    {
        auto const query = dm.FromTable("Employees").Select().Fields("FirstName", "LastName").All();

        auto queryString = query.ToSql();

        CHECK(queryString == R"(SELECT "FirstName", "LastName" FROM "Employees")");
    }
}

// A C++ float maps to a 32-bit column, a double to a 64-bit one.
static_assert(detail::SqlColumnTypeDefinitionOf<float>::value == SqlColumnTypeDefinitions::Real { .precision = 24 });
static_assert(detail::SqlColumnTypeDefinitionOf<double>::value == SqlColumnTypeDefinitions::Real { .precision = 53 });

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryFormatter.ColumnType per dialect", "[SqlQueryFormatter]")
{
    using namespace SqlColumnTypeDefinitions;

    struct ColumnTypeExpectation
    {
        SqlColumnTypeDefinition type;
        std::string_view sqlite;
        std::string_view postgres;
        std::string_view sqlServer;
    };

    static auto const expectations = std::array {
        ColumnTypeExpectation { .type = Bigint {}, .sqlite = "BIGINT", .postgres = "BIGINT", .sqlServer = "BIGINT" },
        ColumnTypeExpectation { .type = Binary { 16 }, .sqlite = "BLOB", .postgres = "BYTEA", .sqlServer = "VARBINARY(16)" },
        ColumnTypeExpectation { .type = Binary { 0 }, .sqlite = "BLOB", .postgres = "BYTEA", .sqlServer = "VARBINARY(MAX)" },
        ColumnTypeExpectation { .type = Bool {}, .sqlite = "BOOLEAN", .postgres = "BOOLEAN", .sqlServer = "BIT" },
        ColumnTypeExpectation { .type = Char { 10 }, .sqlite = "CHAR(10)", .postgres = "CHAR(10)", .sqlServer = "CHAR(10)" },
        ColumnTypeExpectation { .type = Date {}, .sqlite = "DATE", .postgres = "DATE", .sqlServer = "DATE" },
        ColumnTypeExpectation {
            .type = DateTime {}, .sqlite = "DATETIME", .postgres = "TIMESTAMP", .sqlServer = "DATETIME" },
        ColumnTypeExpectation { .type = Decimal { .precision = 10, .scale = 2 },
                                .sqlite = "DECIMAL(10, 2)",
                                .postgres = "DECIMAL(10, 2)",
                                .sqlServer = "DECIMAL(10, 2)" },
        ColumnTypeExpectation { .type = Guid {}, .sqlite = "GUID", .postgres = "UUID", .sqlServer = "UNIQUEIDENTIFIER" },
        ColumnTypeExpectation { .type = Integer {}, .sqlite = "INTEGER", .postgres = "INTEGER", .sqlServer = "INTEGER" },
        ColumnTypeExpectation { .type = NChar { 5 }, .sqlite = "NCHAR(5)", .postgres = "CHAR(5)", .sqlServer = "NCHAR(5)" },
        ColumnTypeExpectation { .type = NVarchar { .size = 50 },
                                .sqlite = "NVARCHAR(50)",
                                .postgres = "VARCHAR(50)",
                                .sqlServer = "NVARCHAR(50)" },
        ColumnTypeExpectation {
            .type = NVarchar { .size = 0 }, .sqlite = "NVARCHAR(0)", .postgres = "TEXT", .sqlServer = "NVARCHAR(MAX)" },
        ColumnTypeExpectation { .type = Real {}, .sqlite = "REAL", .postgres = "REAL", .sqlServer = "REAL" },
        ColumnTypeExpectation {
            .type = Real { .precision = 24 }, .sqlite = "REAL", .postgres = "REAL", .sqlServer = "REAL" },
        ColumnTypeExpectation {
            .type = Real { .precision = 53 }, .sqlite = "REAL", .postgres = "DOUBLE PRECISION", .sqlServer = "FLOAT(53)" },
        ColumnTypeExpectation { .type = Smallint {}, .sqlite = "SMALLINT", .postgres = "SMALLINT", .sqlServer = "SMALLINT" },
        ColumnTypeExpectation { .type = Text {}, .sqlite = "TEXT", .postgres = "TEXT", .sqlServer = "VARCHAR(MAX)" },
        ColumnTypeExpectation { .type = Time {}, .sqlite = "TIME", .postgres = "TIME", .sqlServer = "TIME" },
        ColumnTypeExpectation {
            .type = Timestamp {}, .sqlite = "TIMESTAMP", .postgres = "TIMESTAMP", .sqlServer = "DATETIME2" },
        ColumnTypeExpectation { .type = Tinyint {}, .sqlite = "TINYINT", .postgres = "SMALLINT", .sqlServer = "TINYINT" },
        ColumnTypeExpectation { .type = VarBinary { .size = 100 },
                                .sqlite = "VARBINARY(100)",
                                .postgres = "BYTEA",
                                .sqlServer = "VARBINARY(100)" },
        ColumnTypeExpectation {
            .type = Varchar { .size = 80 }, .sqlite = "VARCHAR(80)", .postgres = "VARCHAR(80)", .sqlServer = "VARCHAR(80)" },
        ColumnTypeExpectation {
            .type = Varchar { .size = 0 }, .sqlite = "VARCHAR(0)", .postgres = "TEXT", .sqlServer = "VARCHAR(MAX)" },
        // What a SQL Server backup records for a (max) column: wider than PostgreSQL's VARCHAR(n) can be.
        ColumnTypeExpectation { .type = Varchar { .size = 2147483647 },
                                .sqlite = "VARCHAR(2147483647)",
                                .postgres = "TEXT",
                                .sqlServer = "VARCHAR(MAX)" },
        ColumnTypeExpectation { .type = NVarchar { .size = 1073741823 },
                                .sqlite = "NVARCHAR(1073741823)",
                                .postgres = "TEXT",
                                .sqlServer = "NVARCHAR(MAX)" },
        // The widest VARCHAR(n) PostgreSQL accepts, and the first width it does not.
        ColumnTypeExpectation { .type = Varchar { .size = 10485760 },
                                .sqlite = "VARCHAR(10485760)",
                                .postgres = "VARCHAR(10485760)",
                                .sqlServer = "VARCHAR(MAX)" },
        ColumnTypeExpectation { .type = Varchar { .size = 10485761 },
                                .sqlite = "VARCHAR(10485761)",
                                .postgres = "TEXT",
                                .sqlServer = "VARCHAR(MAX)" },
        // Legacy LOB flag only affects SQL Server.
        ColumnTypeExpectation { .type = Varchar { .size = 0, .legacyLob = true },
                                .sqlite = "VARCHAR(0)",
                                .postgres = "TEXT",
                                .sqlServer = "TEXT" },
        // The size a live TEXT, NTEXT or IMAGE column is read with.
        ColumnTypeExpectation { .type = Varchar { .size = 2147483647, .legacyLob = true },
                                .sqlite = "VARCHAR(2147483647)",
                                .postgres = "TEXT",
                                .sqlServer = "TEXT" },
        ColumnTypeExpectation { .type = NVarchar { .size = 1073741823, .legacyLob = true },
                                .sqlite = "NVARCHAR(1073741823)",
                                .postgres = "TEXT",
                                .sqlServer = "NTEXT" },
        ColumnTypeExpectation { .type = VarBinary { .size = 2147483647, .legacyLob = true },
                                .sqlite = "VARBINARY(2147483647)",
                                .postgres = "BYTEA",
                                .sqlServer = "IMAGE" },
        ColumnTypeExpectation { .type = NVarchar { .size = 0, .legacyLob = true },
                                .sqlite = "NVARCHAR(0)",
                                .postgres = "TEXT",
                                .sqlServer = "NTEXT" },
        ColumnTypeExpectation { .type = VarBinary { .size = 0, .legacyLob = true },
                                .sqlite = "VARBINARY(0)",
                                .postgres = "BYTEA",
                                .sqlServer = "IMAGE" },
    };

    for (auto const& expectation: expectations)
    {
        CHECK(SqlQueryFormatter::Sqlite().ColumnType(expectation.type) == expectation.sqlite);
        CHECK(SqlQueryFormatter::PostgrSQL().ColumnType(expectation.type) == expectation.postgres);
        CHECK(SqlQueryFormatter::SqlServer().ColumnType(expectation.type) == expectation.sqlServer);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryFormatter.SetDefaultSchemaStatement and QueryServerVersion", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::PostgrSQL().SetDefaultSchemaStatement("app") == R"(SET search_path TO "app", public)");
    CHECK(SqlQueryFormatter::PostgrSQL().SetDefaultSchemaStatement("").empty());

    CHECK(SqlQueryFormatter::Sqlite().QueryServerVersion() == "SELECT sqlite_version()");
    CHECK(SqlQueryFormatter::PostgrSQL().QueryServerVersion() == "SELECT version()");
    CHECK(SqlQueryFormatter::SqlServer().QueryServerVersion() == "SELECT @@VERSION");
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable foreign keys and IfExists guards SQL", "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;

    SECTION("AddForeignKey")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                auto migration = q.Migration();
                migration.AlterTable("Orders").AddForeignKey(
                    "user_id", SqlForeignKeyReferenceDefinition { .tableName = "Users", .columnName = "id" });
                return migration.GetPlan();
            },
            QueryExpectations {
                .sqlite = R"sql(
                    -- LIGHTWEIGHT_SQLITE_GUARD: ADD_FOREIGN_KEY "Orders" "user_id" "Users" "id"
                    -- ALTER TABLE "Orders" ADD CONSTRAINT "FK_Orders_user_id" FOREIGN KEY ("user_id") REFERENCES "Users"("id");
                )sql",
                .postgres = R"sql(DO $$ BEGIN ALTER TABLE "Orders" ADD CONSTRAINT "FK_Orders_user_id" )sql"
                            R"sql(FOREIGN KEY ("user_id") REFERENCES "Users"("id"); )sql"
                            R"sql(EXCEPTION WHEN duplicate_object THEN NULL; END $$;)sql",
                .sqlServer =
                    R"sql(IF NOT EXISTS (SELECT 1 FROM sys.foreign_keys WHERE name = N'FK_Orders_user_id' AND parent_object_id = OBJECT_ID(N'"Orders"')) )sql"
                    R"sql(ALTER TABLE "Orders" ADD CONSTRAINT "FK_Orders_user_id" )sql"
                    R"sql(FOREIGN KEY ("user_id") REFERENCES "Users"("id");)sql",
            });
    }

    SECTION("DropForeignKey")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                auto migration = q.Migration();
                migration.AlterTable("Orders").DropForeignKey("user_id");
                return migration.GetPlan();
            },
            QueryExpectations {
                .sqlite = R"sql(
                    -- LIGHTWEIGHT_SQLITE_GUARD: DROP_FOREIGN_KEY "Orders" "user_id"
                    -- ALTER TABLE "Orders" DROP CONSTRAINT "FK_Orders_user_id";
                )sql",
                .postgres = R"sql(ALTER TABLE "Orders" DROP CONSTRAINT "FK_Orders_user_id";)sql",
                .sqlServer = R"sql(ALTER TABLE "Orders" DROP CONSTRAINT "FK_Orders_user_id";)sql",
            });
    }

    SECTION("AddColumnIfNotExists and DropColumnIfExists")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                auto migration = q.Migration();
                migration.AlterTable("Orders")
                    .AddColumnIfNotExists("note", Varchar { .size = 50 })
                    .DropColumnIfExists("legacy");
                return migration.GetPlan();
            },
            QueryExpectations {
                .sqlite = R"sql(
                    -- LIGHTWEIGHT_SQLITE_GUARD: ADD_COLUMN_IF_NOT_EXISTS "Orders" "note"
                    ALTER TABLE "Orders" ADD COLUMN "note" VARCHAR(50) NOT NULL;
                    -- LIGHTWEIGHT_SQLITE_GUARD: DROP_COLUMN_IF_EXISTS "Orders" "legacy"
                    ALTER TABLE "Orders" DROP COLUMN "legacy";
                )sql",
                .postgres = R"sql(
                    ALTER TABLE "Orders" ADD COLUMN IF NOT EXISTS "note" VARCHAR(50) NOT NULL;
                    ALTER TABLE "Orders" DROP COLUMN IF EXISTS "legacy";
                )sql",
                .sqlServer = {},
                .sqlServerPart = R"sql(ALTER TABLE "Orders" DROP COLUMN IF EXISTS "legacy";)sql",
            });
    }

    SECTION("DropIndex and DropIndexIfExists")
    {
        CheckSqlQueryBuilder(
            [](SqlQueryBuilder& q) {
                auto migration = q.Migration();
                migration.AlterTable("Orders").DropIndex("user_id").DropIndexIfExists("email");
                return migration.GetPlan();
            },
            QueryExpectations {
                .sqlite = R"sql(
                    DROP INDEX "Orders_user_id_index";
                    DROP INDEX IF EXISTS "Orders_email_index";
                )sql",
                .postgres = R"sql(
                    DROP INDEX "Orders_user_id_index";
                    DROP INDEX IF EXISTS "Orders_email_index";
                )sql",
                .sqlServer = "DROP INDEX \"Orders_user_id_index\" ON \"Orders\";\n"
                             "IF EXISTS (SELECT * FROM sys.indexes WHERE name = N'Orders_email_index' AND object_id = "
                             "OBJECT_ID(N'\"Orders\"'))\n"
                             "DROP INDEX \"Orders_email_index\" ON \"Orders\";",
            });
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlServer StringLiteral encodes non-ASCII via NCHAR expressions", "[SqlQueryFormatter]")
{
    auto const& formatter = SqlQueryFormatter::SqlServer();

    CHECK(formatter.StringLiteral("ä").contains("NCHAR(228)"));  // 2-byte UTF-8 sequence
    CHECK(formatter.StringLiteral("€").contains("NCHAR(8364)")); // 3-byte UTF-8 sequence

    // Supplementary-plane codepoints render as a UTF-16 surrogate pair.
    auto const emoji = formatter.StringLiteral("\U0001F600");
    CHECK(emoji.contains("NCHAR(55357)"));
    CHECK(emoji.contains("NCHAR(56832)"));

    // A stray continuation byte must not derail the encoder.
    CHECK_FALSE(formatter.StringLiteral("\x80").empty());
}

TEST_CASE_METHOD(SqlTestFixture, "AlterTable index commands honour schema qualification", "[SqlQueryFormatter]")
{
    auto const commands = std::vector<SqlAlterTableCommand> {
        SqlAlterTableCommands::AddIndex { .columnName = "c", .unique = true },
        SqlAlterTableCommands::DropIndex { .columnName = "c" },
        SqlAlterTableCommands::DropIndexIfExists { .columnName = "c" },
    };

    // SQLite has no schema-qualified DDL; it must still emit statements without
    // choking on the schema argument. PostgreSQL and SQL Server must qualify.
    auto const sqliteSqls = SqlQueryFormatter::Sqlite().AlterTable("myschema", "T", commands);
    REQUIRE(!sqliteSqls.empty());

    for (auto const* formatter: { &SqlQueryFormatter::PostgrSQL(), &SqlQueryFormatter::SqlServer() })
    {
        auto const sqls = formatter->AlterTable("myschema", "T", commands);
        REQUIRE(!sqls.empty());
        for (auto const& sql: sqls)
            CHECK(sql.contains("myschema"));
    }
}

// ================================================================================================
// Named column access — the projected-name mapping recorded by the SELECT query builder (#341)
// ================================================================================================

// Materializes the projected-name span so it can be compared against an expected vector.
static std::vector<std::string> ProjectedNamesOf(auto const& query)
{
    auto const names = query.ProjectedFieldNames();
    return std::vector<std::string> { names.begin(), names.end() };
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSelectQueryBuilder records projected field names", "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    auto queryBuilder = SqlQueryBuilder(SqlQueryFormatter::Sqlite());

    SECTION("bare field names are recorded as spelled")
    {
        auto const query = queryBuilder.FromTable("Employees").Select().Fields({ "FirstName"sv, "Salary"sv }).All();
        CHECK(ProjectedNamesOf(query) == std::vector<std::string> { "FirstName", "Salary" });
        CHECK_FALSE(query.ProjectionHasWildcard());
    }

    SECTION("qualified field names are recorded as table.column")
    {
        auto const query = queryBuilder.FromTable("Employees")
                               .Select()
                               .Field(SqlQualifiedTableColumnName { .tableName = "Employees", .columnName = "FirstName" })
                               .Fields({ "a"sv, "b"sv }, "OTHER"sv)
                               .All();
        CHECK(ProjectedNamesOf(query) == std::vector<std::string> { "Employees.FirstName", "OTHER.a", "OTHER.b" });
    }

    SECTION("an alias replaces the name of the projection it follows")
    {
        auto const query = queryBuilder.FromTable("Employees")
                               .Select()
                               .Field("FirstName"sv)
                               .Field(SqlQualifiedTableColumnName { .tableName = "Employees", .columnName = "Salary" })
                               .As("MonthlyPay"sv)
                               .All();
        CHECK(ProjectedNamesOf(query) == std::vector<std::string> { "FirstName", "MonthlyPay" });
    }

    SECTION("an un-aliased aggregate holds its position without a name")
    {
        auto const query =
            queryBuilder.FromTable("Employees").Select().Field(Aggregate::Count("EmployeeID"sv)).Field("Salary"sv).All();
        CHECK(ProjectedNamesOf(query) == std::vector<std::string> { "", "Salary" });
    }

    SECTION("an aliased aggregate is addressable by its alias")
    {
        auto const query =
            queryBuilder.FromTable("Employees").Select().Field(Aggregate::Count("EmployeeID"sv)).As("HeadCount"sv).All();
        CHECK(ProjectedNamesOf(query) == std::vector<std::string> { "HeadCount" });
    }

    SECTION("a wildcard disables the mapping")
    {
        auto const query = queryBuilder.FromTable("Employees").Select().Field("FirstName"sv).Field("*"sv).All();
        CHECK(query.ProjectedFieldNames().empty());
        CHECK(query.ProjectionHasWildcard());
    }

    SECTION("fields projected after a wildcard do not resurrect the mapping")
    {
        auto const query = queryBuilder.FromTable("Employees").Select().Field("*"sv).Field("FirstName"sv).All();
        CHECK(query.ProjectedFieldNames().empty());
        CHECK(query.ProjectionHasWildcard());
    }

    SECTION("a qualified wildcard disables the mapping")
    {
        auto const query = queryBuilder.FromTable("Employees")
                               .Select()
                               .Field(SqlQualifiedTableColumnName { .tableName = "Employees", .columnName = "*" })
                               .All();
        CHECK(query.ProjectedFieldNames().empty());
        CHECK(query.ProjectionHasWildcard());
    }

    SECTION("the Count finalizer discards the projection's names")
    {
        auto const query = queryBuilder.FromTable("Employees").Select().Field("FirstName"sv).Count();
        CHECK(query.ProjectedFieldNames().empty());
    }

    SECTION("the variadic Fields overload records every field")
    {
        auto const query =
            queryBuilder.FromTable("Employees").Select().Fields("FirstName"sv, "LastName"sv, "Salary"sv).All();
        CHECK(ProjectedNamesOf(query) == std::vector<std::string> { "FirstName", "LastName", "Salary" });
    }
}

/// Runs @p check against every dialect the suite supports, so a query-builder assertion that holds
/// only for SQLite cannot pass unnoticed.
template <typename Check>
void ForEachQueryFormatter(Check const& check)
{
    {
        INFO("Testing SQLite");
        check(SqlQueryFormatter::Sqlite());
    }
    {
        INFO("Testing Postgres");
        check(SqlQueryFormatter::PostgrSQL());
    }
    {
        INFO("Testing SQL Server");
        check(SqlQueryFormatter::SqlServer());
    }
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlQueryBuilder.Select binds its WHERE values when bindings are requested",
                 "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    // A value written into the query text has to survive being parsed back out of it, and a string
    // in a character set the driver does not read the statement in does not. Binding hands such a
    // value over unchanged without the caller having to place a SqlWildcard per value, so a SELECT
    // has to offer it exactly as INSERT and UPDATE do.

    SECTION("with a bindings vector every WHERE value becomes a parameter")
    {
        ForEachQueryFormatter([](SqlQueryFormatter const& formatter) {
            std::vector<SqlVariant> inputBindings;
            auto queryBuilder = SqlQueryBuilder(formatter);
            auto const sql = queryBuilder.FromTable("Employees")
                                 .Select(&inputBindings)
                                 .Field("FirstName"sv)
                                 .Where("LastName"sv, "Sm'ith"sv)
                                 .Where("Salary"sv, ">=", 50000)
                                 .All()
                                 .ToSql();

            CHECK(std::ranges::count(sql, '?') == 2);
            REQUIRE(inputBindings.size() == 2);
            CHECK(std::get<std::string_view>(inputBindings[0].value) == "Sm'ith"sv);
            CHECK(std::get<int>(inputBindings[1].value) == 50000);

            // And neither value is anywhere in the text, quoting included -- that is the point.
            CHECK(!sql.contains("Sm'ith"));
            CHECK(!sql.contains("50000"));
        });
    }

    SECTION("without one the values stay in the query text, as before")
    {
        ForEachQueryFormatter([](SqlQueryFormatter const& formatter) {
            auto queryBuilder = SqlQueryBuilder(formatter);
            auto const sql = queryBuilder.FromTable("Employees")
                                 .Select()
                                 .Field("FirstName"sv)
                                 .Where("LastName"sv, "Smith"sv)
                                 .All()
                                 .ToSql();

            CHECK(std::ranges::count(sql, '?') == 0);
            CHECK(sql.contains("'Smith'"));
        });
    }

    SECTION("every finalizer keeps the bindings the WHERE clause collected")
    {
        // Each finalizer moves the composed query out of the builder. The values are already in the
        // caller's vector by then, so the marker count has to keep matching it whichever one runs.
        auto const checkFinalizer = [](auto const& finalize) {
            ForEachQueryFormatter([&](SqlQueryFormatter const& formatter) {
                std::vector<SqlVariant> inputBindings;
                auto queryBuilder = SqlQueryBuilder(formatter);
                auto starter = queryBuilder.FromTable("Employees").Select(&inputBindings);
                auto& query = starter.Field("FirstName"sv);
                std::ignore = query.Where("Salary"sv, 50000);
                // SqlServerFormatter::SelectRange asserts on an empty ORDER BY, so Range() needs one.
                std::ignore = query.OrderBy("Salary"sv);

                auto const sql = finalize(query).ToSql();

                CHECK(std::ranges::count(sql, '?') == 1);
                REQUIRE(inputBindings.size() == 1);
                CHECK(std::get<int>(inputBindings[0].value) == 50000);
            });
        };

        checkFinalizer([](SqlSelectQueryBuilder& query) { return query.All(); });
        checkFinalizer([](SqlSelectQueryBuilder& query) { return query.First(1); });
        checkFinalizer([](SqlSelectQueryBuilder& query) { return query.Range(0, 10); });
        checkFinalizer([](SqlSelectQueryBuilder& query) { return query.Count(); });
    }
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlQueryBuilder.Delete binds its WHERE values when bindings are requested",
                 "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    SECTION("with a bindings vector every WHERE value becomes a parameter")
    {
        ForEachQueryFormatter([](SqlQueryFormatter const& formatter) {
            std::vector<SqlVariant> inputBindings;
            auto queryBuilder = SqlQueryBuilder(formatter);
            auto const sql =
                queryBuilder.FromTable("Employees").Delete(&inputBindings).Where("LastName"sv, "Smith"sv).ToSql();

            CHECK(std::ranges::count(sql, '?') == 1);
            REQUIRE(inputBindings.size() == 1);
            CHECK(std::get<std::string_view>(inputBindings[0].value) == "Smith"sv);
            CHECK(!sql.contains("Smith"));
        });
    }

    SECTION("without one the values stay in the query text, as before")
    {
        ForEachQueryFormatter([](SqlQueryFormatter const& formatter) {
            auto queryBuilder = SqlQueryBuilder(formatter);
            auto const sql = queryBuilder.FromTable("Employees").Delete().Where("LastName"sv, "Smith"sv).ToSql();

            CHECK(std::ranges::count(sql, '?') == 0);
            CHECK(sql.contains("'Smith'"));
        });
    }
}

TEST_CASE_METHOD(SqlTestFixture, "A bound SELECT and DELETE execute against the driver", "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    // Rendering the markers is only half of it: the values still have to reach the driver in the
    // right order and match the same rows the inline spelling would have matched.
    auto stmt = SqlStatement {};

    CreateEmployeesTable(stmt);
    FillEmployeesTable(stmt);

    SECTION("the SELECT finds the row its bound value names")
    {
        std::vector<SqlVariant> inputBindings;
        stmt.Prepare(stmt.Connection()
                         .Query("Employees")
                         .Select(&inputBindings)
                         .Fields("FirstName", "LastName")
                         .Where("Salary", 60'000)
                         .All());
        REQUIRE(inputBindings.size() == 1);

        auto cursor = stmt.ExecuteWithVariants(inputBindings);
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<std::string>(1) == "Bob");
        CHECK(cursor.GetColumn<std::string>(2) == "Johnson");
        CHECK(!cursor.FetchRow());
    }

    SECTION("the DELETE removes exactly the row its bound value names")
    {
        std::vector<SqlVariant> inputBindings;
        stmt.Prepare(stmt.Connection().Query("Employees").Delete(&inputBindings).Where("LastName", "Brown"));
        REQUIRE(inputBindings.size() == 1);

        std::ignore = stmt.ExecuteWithVariants(inputBindings);

        auto cursor = stmt.ExecuteDirect(R"(SELECT "LastName" FROM "Employees" ORDER BY "LastName")");
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<std::string>(1) == "Johnson");
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<std::string>(1) == "Smith");
        CHECK(!cursor.FetchRow());
    }
}
TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Having renders between GROUP BY and ORDER BY", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Field("a")
                .Where("b", 2)
                .GroupBy("a")
                .Having(Aggregate::Count(), ">", 1)
                .OrderBy("a")
                .All();
        },
        QueryExpectations::All(R"(SELECT "a" FROM "That"
                                  WHERE "b" = 2
                                  GROUP BY "a"
                                  HAVING COUNT(*) > 1
                                  ORDER BY "a" ASC)"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Having with First", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Field("a")
                .GroupBy("a")
                .Having(Aggregate::Count(), ">", 1)
                .OrderBy("a")
                .First(3);
        },
        QueryExpectations {
            .sqlite = R"(SELECT "a" FROM "That"
                         GROUP BY "a"
                         HAVING COUNT(*) > 1
                         ORDER BY "a" ASC LIMIT 3)",
            .postgres = R"(SELECT "a" FROM "That"
                           GROUP BY "a"
                           HAVING COUNT(*) > 1
                           ORDER BY "a" ASC LIMIT 3)",
            .sqlServer = R"(SELECT TOP 3 "a" FROM "That"
                            GROUP BY "a"
                            HAVING COUNT(*) > 1
                            ORDER BY "a" ASC)",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Having with Range", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Field("a")
                .GroupBy("a")
                .Having(Aggregate::Count(), ">", 1)
                .OrderBy("a")
                .Range(10, 5);
        },
        QueryExpectations {
            .sqlite = R"(SELECT "a" FROM "That"
                         GROUP BY "a"
                         HAVING COUNT(*) > 1
                         ORDER BY "a" ASC LIMIT 5 OFFSET 10)",
            .postgres = R"(SELECT "a" FROM "That"
                           GROUP BY "a"
                           HAVING COUNT(*) > 1
                           ORDER BY "a" ASC LIMIT 5 OFFSET 10)",
            .sqlServer = R"(SELECT "a" FROM "That"
                            GROUP BY "a"
                            HAVING COUNT(*) > 1
                            ORDER BY "a" ASC OFFSET 10 ROWS FETCH NEXT 5 ROWS ONLY)",
        });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Having with Count", "[SqlQueryBuilder]")
{
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That").Select().GroupBy("a").Having(Aggregate::Count(), ">", 1).Count();
        },
        QueryExpectations::All(R"(SELECT COUNT(*) FROM "That"
                                  GROUP BY "a"
                                  HAVING COUNT(*) > 1)"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Having composes conditions", "[SqlQueryBuilder]")
{
    auto const check = [](auto const& addHaving, std::string_view expectedHaving) {
        auto const expected = std::format("SELECT \"a\" FROM \"That\"\n GROUP BY \"a\"\n {}", expectedHaving);
        CheckSqlQueryBuilder(
            [&](SqlQueryBuilder& q) {
                auto starter = q.FromTable("That").Select();
                auto& query = starter.Field("a");
                std::ignore = query.GroupBy("a");
                return addHaving(query).All();
            },
            QueryExpectations::All(expected));
    };

    SECTION("every aggregate factory")
    {
        check([](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& { return q.Having(Aggregate::Count("b"), ">", 1); },
              R"(HAVING COUNT("b") > 1)");
        check([](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& { return q.Having(Aggregate::Sum("b"), ">=", 2); },
              R"(HAVING SUM("b") >= 2)");
        check([](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& { return q.Having(Aggregate::Min("b"), "<", 3); },
              R"(HAVING MIN("b") < 3)");
        check([](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& { return q.Having(Aggregate::Max("b"), "<=", 4); },
              R"(HAVING MAX("b") <= 4)");
        check([](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& { return q.Having(Aggregate::Avg("b"), "!=", 5); },
              R"(HAVING AVG("b") != 5)");
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q.Having(
                    Aggregate::Sum(SqlQualifiedTableColumnName { .tableName = "That", .columnName = "b" }), ">", 6);
            },
            R"(HAVING SUM("That"."b") > 6)");
    }

    SECTION("consecutive terms are AND-ed, OrHaving OR-s")
    {
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q.Having(Aggregate::Count(), ">", 1)
                    .Having(Aggregate::Sum("b"), "<", 2)
                    .OrHaving(Aggregate::Max("b"), "=", 3);
            },
            R"(HAVING COUNT(*) > 1 AND SUM("b") < 2 OR MAX("b") = 3)");
    }

    SECTION("And(), Or() and Not() apply to the next HAVING term, as they do to the next WHERE term")
    {
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q.Having(Aggregate::Count(), ">", 1)
                    .Or()
                    .Having(Aggregate::Sum("b"), "<", 2)
                    .And()
                    .Not()
                    .Having(Aggregate::Max("b"), "=", 3);
            },
            R"(HAVING COUNT(*) > 1 OR SUM("b") < 2 AND NOT MAX("b") = 3)");
    }

    SECTION("a raw condition is written as given")
    {
        check([](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& { return q.Having("COUNT(*) > 1"); },
              "HAVING COUNT(*) > 1");
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q.Having(Aggregate::Sum("b"), ">", 1).OrHaving("COUNT(*) > 2");
            },
            R"(HAVING SUM("b") > 1 OR COUNT(*) > 2)");
    }

    SECTION("a nested group is parenthesized")
    {
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q.Having(Aggregate::Count(), ">", 1)
                    .Having([](SqlSelectQueryBuilder& group) -> SqlSelectQueryBuilder& {
                        return group.Having(Aggregate::Sum("b"), "<", 2).OrHaving(Aggregate::Max("b"), "=", 3);
                    });
            },
            R"(HAVING COUNT(*) > 1 AND (SUM("b") < 2 OR MAX("b") = 3))");
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q
                    .Having([](SqlSelectQueryBuilder& group) -> SqlSelectQueryBuilder& {
                        return group.Having(Aggregate::Sum("b"), "<", 2);
                    })
                    .OrHaving([](SqlSelectQueryBuilder& group) -> SqlSelectQueryBuilder& {
                        return group.Having(Aggregate::Max("b"), "=", 3);
                    });
            },
            R"(HAVING (SUM("b") < 2) OR (MAX("b") = 3))");
    }

    SECTION("an empty group adds nothing")
    {
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q.Having([](SqlSelectQueryBuilder& group) -> SqlSelectQueryBuilder& { return group; })
                    .Having(Aggregate::Count(), ">", 1)
                    .OrHaving([](SqlSelectQueryBuilder& group) -> SqlSelectQueryBuilder& { return group; })
                    .Having(Aggregate::Count(), "<", 9);
            },
            "HAVING COUNT(*) > 1 AND COUNT(*) < 9");
    }

    SECTION("values without a bindings vector go into the text, spelled as Where() spells them")
    {
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& { return q.Having(Aggregate::Min("b"), "=", "O'Brien"); },
            R"(HAVING MIN("b") = 'O''Brien')");
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q.Having(Aggregate::Min("b"), "=", std::string_view { "x" });
            },
            R"(HAVING MIN("b") = 'x')");
        check([](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& { return q.Having(Aggregate::Avg("b"), ">", 1.5); },
              R"(HAVING AVG("b") > 1.5)");
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q.Having(Aggregate::Sum("b"), ">", SqlWildcard);
            },
            R"(HAVING SUM("b") > ?)");
        check(
            [](SqlSelectQueryBuilder& q) -> SqlSelectQueryBuilder& {
                return q.Having(Aggregate::Max("b"), "IS", SqlNullValue);
            },
            R"(HAVING MAX("b") IS NULL)");
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Having consumes a pending junctor", "[SqlQueryBuilder]")
{
    // A pending And()/Or()/Not() must end with the HAVING term it was called for. Otherwise the
    // next Where() starts with AND or OR instead of WHERE, which no dialect parses.
    CheckSqlQueryBuilder(
        [](SqlQueryBuilder& q) {
            return q.FromTable("That")
                .Select()
                .Field("a")
                .GroupBy("a")
                .Having(Aggregate::Count(), ">", 1)
                .And()
                .Having(Aggregate::Count(), "<", 9)
                .Where("b", 2)
                .Or()
                .Where("c", 3)
                .All();
        },
        QueryExpectations::All(R"(SELECT "a" FROM "That"
                                  WHERE "b" = 2 OR "c" = 3
                                  GROUP BY "a"
                                  HAVING COUNT(*) > 1 AND COUNT(*) < 9)"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Having usage errors", "[SqlQueryBuilder]")
{
    auto queryBuilder = SqlQueryBuilder(SqlQueryFormatter::Sqlite());

    SECTION("Having without a preceding GroupBy")
    {
        auto starter = queryBuilder.FromTable("That").Select();
        auto& query = starter.Field("a");
        CHECK_THROWS_AS(std::ignore = query.Having(Aggregate::Count(), ">", 1), std::logic_error);
        CHECK_THROWS_AS(std::ignore = query.Having("COUNT(*) > 1"), std::logic_error);
        CHECK_THROWS_AS(std::ignore =
                            query.Having([](SqlSelectQueryBuilder& group) -> SqlSelectQueryBuilder& { return group; }),
                        std::logic_error);
    }

    SECTION("GroupBy after Having")
    {
        auto starter = queryBuilder.FromTable("That").Select();
        auto& query = starter.Field("a");
        std::ignore = query.GroupBy("a").Having(Aggregate::Count(), ">", 1);
        CHECK_THROWS_AS(query.GroupBy("b"), std::logic_error);
        CHECK_THROWS_AS(query.GroupBy(SqlQualifiedTableColumnName { .tableName = "That", .columnName = "b" }),
                        std::logic_error);
    }

    SECTION("An empty group has not started the clause, so GroupBy stays allowed")
    {
        auto starter = queryBuilder.FromTable("That").Select();
        auto& query = starter.Field("a");
        std::ignore =
            query.GroupBy("a").Having([](SqlSelectQueryBuilder& group) -> SqlSelectQueryBuilder& { return group; });
        CHECK_NOTHROW(query.GroupBy("b"));
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlQueryBuilder.Select.Having keeps bindings in statement order", "[SqlQueryBuilder]")
{
    using namespace std::string_view_literals;

    // Whatever order the caller builds in, the vector must read JOIN, WHERE, HAVING, because that
    // is the order of the markers in the statement.
    auto const checkOrder = [](auto const& build) {
        ForEachQueryFormatter([&](SqlQueryFormatter const& formatter) {
            std::vector<SqlVariant> inputBindings;
            auto queryBuilder = SqlQueryBuilder(formatter);
            auto starter = queryBuilder.FromTable("T").Select(&inputBindings);
            auto& query = starter.Field("a");
            build(query);
            auto const sql = query.All().ToSql();

            CHECK(std::ranges::count(sql, '?') == 4);
            REQUIRE(inputBindings.size() == 4);
            CHECK(std::get<int>(inputBindings[0].value) == 1); // ON
            CHECK(std::get<int>(inputBindings[1].value) == 2); // WHERE
            CHECK(std::get<int>(inputBindings[2].value) == 3); // WHERE
            CHECK(std::get<int>(inputBindings[3].value) == 4); // HAVING
            CHECK(sql.find("HAVING") > sql.rfind("WHERE"));
        });
    };

    auto const addJoin = [](SqlSelectQueryBuilder& query) {
        std::ignore = query.InnerJoin("U", [](SqlJoinConditionBuilder join) { return join.OnValue("x", "=", 1); });
    };

    SECTION("join, then where, then having")
    {
        checkOrder([&](SqlSelectQueryBuilder& query) {
            addJoin(query);
            std::ignore = query.Where("b", 2).Where("c", 3).GroupBy("a").Having(Aggregate::Count(), ">", 4);
        });
    }

    SECTION("having, then where")
    {
        checkOrder([&](SqlSelectQueryBuilder& query) {
            addJoin(query);
            std::ignore = query.GroupBy("a").Having(Aggregate::Count(), ">", 4).Where("b", 2).Where("c", 3);
        });
    }

    SECTION("having, then where in")
    {
        checkOrder([&](SqlSelectQueryBuilder& query) {
            addJoin(query);
            std::ignore = query.GroupBy("a").Having(Aggregate::Count(), ">", 4).WhereIn("b", std::array { 2, 3 });
        });
    }

    SECTION("having, then join")
    {
        checkOrder([&](SqlSelectQueryBuilder& query) {
            std::ignore = query.GroupBy("a").Having(Aggregate::Count(), ">", 4).Where("b", 2);
            addJoin(query);
            std::ignore = query.Where("c", 3);
        });
    }
}

TEST_CASE_METHOD(SqlTestFixture, "A bound HAVING executes against the driver", "[SqlQueryBuilder]")
{
    auto stmt = SqlStatement {};

    CreateEmployeesTable(stmt);
    stmt.Prepare(stmt.Query("Employees")
                     .Insert()
                     .Set("FirstName", SqlWildcard)
                     .Set("LastName", SqlWildcard)
                     .Set("Salary", SqlWildcard));
    (void) stmt.Execute("a", "Smith", 10);
    (void) stmt.Execute("b", "Smith", 20);
    (void) stmt.Execute("c", "Smith", 30);
    (void) stmt.Execute("d", "Jones", 100);
    (void) stmt.Execute("e", "Jones", 200);
    (void) stmt.Execute("f", "Brown", 1000);

    auto const lastNamesOf = [&](std::vector<SqlVariant> const& inputBindings) {
        auto names = std::vector<std::string> {};
        auto cursor = stmt.ExecuteWithVariants(inputBindings);
        while (cursor.FetchRow())
            names.emplace_back(cursor.GetColumn<std::string>(1));
        return names;
    };

    // Salary > 20 leaves Smith 1 row, Jones 2 rows and Brown 1 row, so "COUNT(*) = 1" names Brown and
    // Smith. Swapped, the statement says Salary > 1 and COUNT(*) = 20, which selects nothing.
    auto const expected = std::vector<std::string> { "Brown", "Smith" };

    SECTION("WHERE before HAVING")
    {
        std::vector<SqlVariant> inputBindings;
        stmt.Prepare(stmt.Query("Employees")
                         .Select(&inputBindings)
                         .Field("LastName")
                         .Where("Salary", ">", 20)
                         .GroupBy("LastName")
                         .Having(Aggregate::Count(), "=", 1)
                         .OrderBy("LastName")
                         .All());
        CHECK(lastNamesOf(inputBindings) == expected);
    }

    SECTION("WHERE after HAVING")
    {
        std::vector<SqlVariant> inputBindings;
        stmt.Prepare(stmt.Query("Employees")
                         .Select(&inputBindings)
                         .Field("LastName")
                         .GroupBy("LastName")
                         .Having(Aggregate::Count(), "=", 1)
                         .Where("Salary", ">", 20)
                         .OrderBy("LastName")
                         .All());
        CHECK(lastNamesOf(inputBindings) == expected);
    }

    SECTION("WHERE IN after HAVING")
    {
        std::vector<SqlVariant> inputBindings;
        stmt.Prepare(stmt.Query("Employees")
                         .Select(&inputBindings)
                         .Field("LastName")
                         .GroupBy("LastName")
                         .Having(Aggregate::Sum("Salary"), ">", 25)
                         .WhereIn("Salary", std::array { 10, 30, 1000 })
                         .OrderBy("LastName")
                         .All());
        // Smith keeps 10 and 30, which sum to 40; Brown keeps 1000; Jones is filtered out entirely.
        CHECK(lastNamesOf(inputBindings) == expected);
    }

    SECTION("every aggregate binds")
    {
        auto const namesFor = [&](SqlFieldExpression const& aggregate, std::string_view op, int value) {
            std::vector<SqlVariant> inputBindings;
            stmt.Prepare(stmt.Query("Employees")
                             .Select(&inputBindings)
                             .Field("LastName")
                             .GroupBy("LastName")
                             .Having(aggregate, op, value)
                             .OrderBy("LastName")
                             .All());
            return lastNamesOf(inputBindings);
        };

        CHECK(namesFor(Aggregate::Count(), ">=", 3) == std::vector<std::string> { "Smith" });
        CHECK(namesFor(Aggregate::Count("FirstName"), "=", 2) == std::vector<std::string> { "Jones" });
        CHECK(namesFor(Aggregate::Sum("Salary"), "<", 100) == std::vector<std::string> { "Smith" });
        CHECK(namesFor(Aggregate::Min("Salary"), ">", 50) == std::vector<std::string> { "Brown", "Jones" });
        CHECK(namesFor(Aggregate::Max("Salary"), "<=", 200) == std::vector<std::string> { "Jones", "Smith" });
        CHECK(namesFor(Aggregate::Avg("Salary"), ">", 500) == std::vector<std::string> { "Brown" });
    }

    SECTION("a bound string compares against the value it names")
    {
        std::vector<SqlVariant> inputBindings;
        stmt.Prepare(stmt.Query("Employees")
                         .Select(&inputBindings)
                         .Field("LastName")
                         .GroupBy("LastName")
                         .Having(Aggregate::Min("FirstName"), "=", "d")
                         .All());
        CHECK(lastNamesOf(inputBindings) == std::vector<std::string> { "Jones" });
    }

    SECTION("a nested group binds in order")
    {
        std::vector<SqlVariant> inputBindings;
        stmt.Prepare(stmt.Query("Employees")
                         .Select(&inputBindings)
                         .Field("LastName")
                         .GroupBy("LastName")
                         .Having(Aggregate::Min("Salary"), ">", 50)
                         .Having([](SqlSelectQueryBuilder& group) -> SqlSelectQueryBuilder& {
                             return group.Having(Aggregate::Count(), "=", 2).OrHaving(Aggregate::Max("Salary"), "=", 5);
                         })
                         .Where("Salary", ">", 0)
                         .All());
        CHECK(lastNamesOf(inputBindings) == std::vector<std::string> { "Jones" });
    }

    SECTION("First and Range")
    {
        std::vector<SqlVariant> firstBindings;
        stmt.Prepare(stmt.Query("Employees")
                         .Select(&firstBindings)
                         .Field("LastName")
                         .GroupBy("LastName")
                         .Having(Aggregate::Count(), ">", 1)
                         .OrderBy("LastName")
                         .First());
        CHECK(lastNamesOf(firstBindings) == std::vector<std::string> { "Jones" });

        std::vector<SqlVariant> rangeBindings;
        stmt.Prepare(stmt.Query("Employees")
                         .Select(&rangeBindings)
                         .Field("LastName")
                         .GroupBy("LastName")
                         .Having(Aggregate::Count(), ">", 1)
                         .OrderBy("LastName")
                         .Range(1, 5));
        CHECK(lastNamesOf(rangeBindings) == std::vector<std::string> { "Smith" });
    }

    SECTION("Count yields one row per surviving group")
    {
        std::vector<SqlVariant> inputBindings;
        stmt.Prepare(
            stmt.Query("Employees").Select(&inputBindings).GroupBy("LastName").Having(Aggregate::Count(), "=", 3).Count());
        auto cursor = stmt.ExecuteWithVariants(inputBindings);
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 3);
        CHECK(!cursor.FetchRow());
    }

    SECTION("without a bindings vector the value is written into the text and still runs")
    {
        auto cursor = stmt.ExecuteDirect(stmt.Query("Employees")
                                             .Select()
                                             .Field("LastName")
                                             .GroupBy("LastName")
                                             .Having(Aggregate::Min("FirstName"), "=", "f")
                                             .All()
                                             .ToSql());
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<std::string>(1) == "Brown");
        CHECK(!cursor.FetchRow());
    }
}

namespace
{

/// Table and column names that end a naively quoted identifier or string literal on every supported database.
struct QuoteHoldingNames
{
    std::string table = "Qb\"T'];--x";
    std::string other = "Qb\"O'];--x";
    std::string id = "i\"d'";
    std::string value = "v]a\"l';";
    std::string added = "a\"d]'";
    std::string renamed = "r\"n]'";
};

/// Executes every statement of @p plan on @p stmt.
void ExecutePlan(SqlStatement& stmt, SqlMigrationPlan const& plan)
{
    for (auto const& sql: plan.ToSql())
        (void) stmt.ExecuteDirect(sql);
}

/// Creates the table of @p names through the migration builder, then adds, renames and indexes a column.
void CreateQuoteHoldingTable(SqlStatement& stmt, QuoteHoldingNames const& names)
{
    using namespace SqlColumnTypeDefinitions;
    auto migration = stmt.Connection().Migration();
    migration.CreateTable(names.table).PrimaryKey(names.id, Integer()).Column(names.value, Varchar(30));
    migration.AlterTable(names.table).AddNotRequiredColumn(names.added, Integer());
    migration.AlterTable(names.table).RenameColumn(names.added, names.renamed);
    migration.AlterTable(names.table).AddIndex(names.value);
    ExecutePlan(stmt, migration.GetPlan());
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlQueryBuilder: table and column names holding quotes reach the database intact",
                 "[SqlQueryBuilder][Migration]")
{
    auto stmt = SqlStatement {};
    auto const names = QuoteHoldingNames {};
    CreateQuoteHoldingTable(stmt, names);
    auto const query = [&] {
        return stmt.Connection().Query(names.table);
    };

    (void) stmt.ExecuteDirect(query().Insert().Set(names.id, 1).Set(names.value, "one").Set(names.renamed, 7));
    (void) stmt.ExecuteDirect(query().Insert().Set(names.id, 2).Set(names.value, "two").Set(names.renamed, 8));
    (void) stmt.ExecuteDirect(query().Update().Set(names.value, "uno").Where(names.id, 1));
    (void) stmt.ExecuteDirect(query().Delete().Where(names.id, 2));

    {
        auto cursor = stmt.ExecuteDirect(
            query().Select().Field(names.id).Field(names.value).Field(names.renamed).OrderBy(names.id).All());
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 1);
        CHECK(cursor.GetColumn<std::string>(2) == "uno");
        CHECK(cursor.GetColumn<int>(3) == 7);
        CHECK_FALSE(cursor.FetchRow());
    }

    auto migration = stmt.Connection().Migration();
    migration.AlterTable(names.table).DropIndex(names.value);
    migration.AlterTable(names.table).DropColumn(names.renamed);
    migration.AlterTable(names.table).RenameTo(names.other);
    ExecutePlan(stmt, migration.GetPlan());
    CHECK_THROWS_AS((void) stmt.ExecuteDirect(query().Select().Field(names.id).All()), SqlException);
    CHECK(stmt.ExecuteDirectScalar<int>(stmt.Connection().Query(names.other).Select().Count()).value_or(0) == 1);

    auto dropMigration = stmt.Connection().Migration();
    dropMigration.DropTable(names.other);
    ExecutePlan(stmt, dropMigration.GetPlan());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlQueryBuilder: joins and migration data steps quote names holding quotes",
                 "[SqlQueryBuilder][Migration]")
{
    using namespace SqlColumnTypeDefinitions;
    auto stmt = SqlStatement {};
    auto const names = QuoteHoldingNames {};
    CreateQuoteHoldingTable(stmt, names);
    {
        auto migration = stmt.Connection().Migration();
        migration.CreateTable(names.other).PrimaryKey(names.id, Integer()).Column(names.value, Varchar(30));
        migration.Insert(names.table).Set(names.id, 1).Set(names.value, "one").Set(names.renamed, 1);
        migration.Insert(names.other).Set(names.id, 1).Set(names.value, "first");
        migration.Insert(names.other).Set(names.id, 2).Set(names.value, "second");
        migration.Update(names.other).Set(names.value, "eins").Where(names.id, "=", 1);
        migration.Delete(names.other).Where(names.id, "=", 2);
        ExecutePlan(stmt, migration.GetPlan());
    }

    auto cursor =
        stmt.ExecuteDirect(stmt.Connection()
                               .Query(names.table)
                               .Select()
                               .Field(SqlQualifiedTableColumnName { .tableName = names.other, .columnName = names.value })
                               .InnerJoin(std::string_view { names.other }, names.id, names.renamed)
                               .All());
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "eins");
    CHECK_FALSE(cursor.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlQueryBuilder reads a bracketed table name as the same table on SQLite",
                 "[SqlQueryFormatter]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::SQLITE)
        SKIP("SQLite-only: the dialect whose bracketed names go in double-quoted");
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BrT" ("id" INTEGER PRIMARY KEY))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "BrT" ("id") VALUES (1), (2))");
    auto const query = SqlQueryBuilder(stmt.Connection().QueryFormatter()).FromTable("[BrT]").Select().Count();
    CHECK(stmt.ExecuteDirectScalar<int>(query.ToSql()).value_or(0) == 2);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlQueryBuilder reads a table named like an escape sequence through its bracketed name on SQLite",
                 "[SqlQueryFormatter]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::SQLITE)
        SKIP("SQLite-only: the dialect whose bracketed names go in double-quoted");
    // The driver rewrote {fn in a bracketed name; it leaves the double-quoted form alone.
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "{fn" ("id" INTEGER PRIMARY KEY))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "{fn" ("id") VALUES (1), (2), (3))");
    auto const query = SqlQueryBuilder(stmt.Connection().QueryFormatter()).FromTable("[{fn]").Select().Count();
    CHECK(stmt.ExecuteDirectScalar<int>(query.ToSql()).value_or(0) == 3);
    (void) stmt.ExecuteDirect(R"(DROP TABLE "{fn")");
}
