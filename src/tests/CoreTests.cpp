// SPDX-License-Identifier: Apache-2.0

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <array>
#include <cstdlib>
#include <list>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <NoErrorDialogs.hpp>

// NOLINTBEGIN(readability-container-size-empty)

#if defined(_MSC_VER)
    // Disable the warning C4834: discarding return value of function with 'nodiscard' attribute.
    // Because we are simply testing and demonstrating the library and not using it in production code.
    #pragma warning(disable : 4834)
#endif

using namespace std::string_view_literals;

int main(int argc, char** argv)
{
    Lightweight::Tools::DisableErrorDialogs();

    auto result = SqlTestFixture::Initialize(argc, argv);
    if (auto const* exitCode = std::get_if<int>(&result))
        return *exitCode;

    std::tie(argc, argv) = std::get<SqlTestFixture::MainProgramArgs>(result);

    return Catch::Session().run(argc, argv);
}

TEST_CASE_METHOD(SqlTestFixture, "NameFormatting", "[Format]")
{

    std::array const inputNames = {
        "test"sv, "TEST_NR"sv, "TEST-NR"sv, "TEST NR"sv, "TESTNR"sv, "TestNr"sv,
    };
    std::array const expectedCamelCase = {
        "test"sv, "testNr"sv, "testNr"sv, "testNr"sv, "testnr"sv, "testnr"sv,
    };
    std::array const expectedSnakeCase = {
        "test"sv, "test_nr"sv, "test_nr"sv, "test_nr"sv, "testnr"sv, "testnr"sv,
    };

    for (size_t i = 0; i < inputNames.size(); ++i)
    {
        CHECK(FormatName(inputNames[i], Lightweight::FormatType::camelCase) == expectedCamelCase[i]);
        CHECK(FormatName(inputNames[i], Lightweight::FormatType::snakeCase) == expectedSnakeCase[i]);
        CHECK(FormatName(inputNames[i], Lightweight::FormatType::preserve) == inputNames[i]);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "UniqueNameBuilder", "[Utils]")
{
    Lightweight::UniqueNameBuilder uniqueNameBuilder;
    REQUIRE(!uniqueNameBuilder.IsColliding("foo"));
    REQUIRE(uniqueNameBuilder.DeclareName("foo") == "foo");
    REQUIRE(uniqueNameBuilder.IsColliding("foo"));
    REQUIRE(uniqueNameBuilder.DeclareName("foo") == "foo_2");
    REQUIRE(uniqueNameBuilder.IsColliding("foo"));

    REQUIRE(!uniqueNameBuilder.IsColliding("bar"));
    REQUIRE(uniqueNameBuilder.DeclareName("bar") == "bar");
    REQUIRE(uniqueNameBuilder.IsColliding("bar"));
    REQUIRE(uniqueNameBuilder.DeclareName("foo") == "foo_3");

    REQUIRE(uniqueNameBuilder.TryDeclareName("foo") == std::nullopt);
    REQUIRE(uniqueNameBuilder.TryDeclareName("baz").value_or("error") == "baz");
    REQUIRE(uniqueNameBuilder.TryDeclareName("baz") == std::nullopt);
}

struct QuotedFieldNameTestRecord
{
    Lightweight::Field<Lightweight::SqlAnsiString<30>> firstName;
    Lightweight::Field<Lightweight::SqlAnsiString<30>> lastName;
    Lightweight::Field<int> salary;
};

TEST_CASE_METHOD(SqlTestFixture, "detail::FullyQualifiedNamesOf", "[Utils]")
{
    static_assert(Lightweight::detail::FullyQualifiedNamesOf<Member(QuotedFieldNameTestRecord::firstName)>
                  == R"sql("QuotedFieldNameTestRecord"."firstName")sql");

    static_assert(Lightweight::detail::FullyQualifiedNamesOf<Member(QuotedFieldNameTestRecord::firstName),
                                                             Member(QuotedFieldNameTestRecord::lastName)>
                  == R"sql("QuotedFieldNameTestRecord"."firstName", "QuotedFieldNameTestRecord"."lastName")sql");

    static_assert(
        Lightweight::detail::FullyQualifiedNamesOf<Member(QuotedFieldNameTestRecord::firstName),
                                                   Member(QuotedFieldNameTestRecord::lastName),
                                                   Member(QuotedFieldNameTestRecord::salary)>
        == R"sql("QuotedFieldNameTestRecord"."firstName", "QuotedFieldNameTestRecord"."lastName", "QuotedFieldNameTestRecord"."salary")sql");
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
TEST_CASE_METHOD(SqlTestFixture, "SqlConnectionDataSource.FromConnectionString", "[SqlConnection]")
{
    auto const connectionString = Lightweight::SqlConnectionString { "Dsn=Test;UID=TestUser;Pwd=TestPassword;Timeout=10" };
    auto const dataSource = Lightweight::SqlConnectionDataSource::FromConnectionString(connectionString);
    CHECK(dataSource.datasource == "Test");
    CHECK(dataSource.username == "TestUser");
    CHECK(dataSource.password == "TestPassword");
    CHECK(dataSource.timeout.count() == std::chrono::seconds { 10 }.count());
}
#endif

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement: ctor std::nullopt")
{
    // Construct an empty SqlStatement, not referencing any SqlConnection.
    auto stmt = Lightweight::SqlStatement { std::nullopt };
    REQUIRE(!stmt.IsAlive());
    {
        // We expect an error to be logged, as stmt is not attached to any active connection,
        // so we actively ignore any SQL error being logged (to keep the executing output clean).
        auto const _ = ScopedSqlNullLogger {};
        CHECK_THROWS(!stmt.ExecuteDirectScalar<int>("SELECT 42").has_value());
    }

    // Get `stmt` valid by assigning it a valid SqlStatement
    stmt = Lightweight::SqlStatement {};
    REQUIRE(stmt.IsAlive());
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT 42").value_or(-1) == 42);
}

TEST_CASE_METHOD(SqlTestFixture, "select: get columns")
{
    auto stmt = Lightweight::SqlStatement {};
    auto cursor = stmt.ExecuteDirect("SELECT 42");
    (void) cursor.FetchRow();
    REQUIRE(cursor.GetColumn<int>(1) == 42);
    (void) cursor.FetchRow();
}

TEST_CASE_METHOD(SqlTestFixture, "move semantics", "[SqlConnection]")
{
    // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

    auto a = Lightweight::SqlConnection {};
    CHECK(a.IsAlive());

    auto b = std::move(a);
    CHECK(!a.IsAlive());
    CHECK(b.IsAlive());

    auto c = Lightweight::SqlConnection(std::move(b));
    CHECK(!a.IsAlive());
    CHECK(!b.IsAlive());
    CHECK(c.IsAlive());

    // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
}

TEST_CASE_METHOD(SqlTestFixture, "move semantics", "[SqlStatement]")
{
    // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

    auto conn = Lightweight::SqlConnection {};

    auto const TestRun = [](Lightweight::SqlStatement& stmt) {
        CHECK(stmt.ExecuteDirectScalar<int>("SELECT 42").value_or(-1) == 42);
    };

    auto a = Lightweight::SqlStatement { conn };
    CHECK(&conn == &a.Connection());
    CHECK(a.Connection().IsAlive());
    TestRun(a);

    auto b = std::move(a);
    CHECK(&conn == &b.Connection());
    CHECK(!a.IsAlive());
    CHECK(b.IsAlive());
    TestRun(b);

    auto c = Lightweight::SqlStatement(std::move(b));
    CHECK(&conn == &c.Connection());
    CHECK(!a.IsAlive());
    CHECK(!b.IsAlive());
    CHECK(c.IsAlive());
    TestRun(c);

    // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
}

TEST_CASE_METHOD(SqlTestFixture, "select: get column (invalid index)")
{
    auto stmt = Lightweight::SqlStatement {};
    auto cursor = stmt.ExecuteDirect("SELECT 42");
    (void) cursor.FetchRow();

    auto const _ = ScopedSqlNullLogger {}; // suppress the error message, we are testing for it

    CHECK_THROWS_AS(cursor.GetColumn<int>(2), std::invalid_argument);
    (void) cursor.FetchRow();
}

TEST_CASE_METHOD(SqlTestFixture, "execute bound parameters and select back: VARCHAR, INT")
{
    auto stmt = Lightweight::SqlStatement {};
    CreateEmployeesTable(stmt);

    REQUIRE(!stmt.IsPrepared());
    stmt.Prepare(R"(INSERT INTO "Employees" ("FirstName", "LastName", "Salary") VALUES (?, ?, ?))");
    REQUIRE(stmt.IsPrepared());

    (void) stmt.Execute("Alice", "Smith", 50'000);
    (void) stmt.Execute("Bob", "Johnson", 60'000);
    (void) stmt.Execute("Charlie", "Brown", 70'000);

    auto cursor = stmt.ExecuteDirect(R"(SELECT COUNT(*) FROM "Employees")");
    REQUIRE(!stmt.IsPrepared());
    REQUIRE(cursor.NumColumnsAffected() == 1);
    (void) cursor.FetchRow();
    REQUIRE(cursor.GetColumn<int>(1) == 3);
    REQUIRE(!cursor.FetchRow());

    stmt.Prepare(R"(SELECT "FirstName", "LastName", "Salary" FROM "Employees" WHERE "Salary" >= ?)");
    auto cursor2 = stmt.Execute(55'000);
    REQUIRE(cursor2.NumColumnsAffected() == 3);

    (void) cursor2.FetchRow();
    REQUIRE(cursor2.GetColumn<std::string>(1) == "Bob");
    REQUIRE(cursor2.GetColumn<std::string>(2) == "Johnson");
    REQUIRE(cursor2.GetColumn<int>(3) == 60'000);

    (void) cursor2.FetchRow();
    REQUIRE(cursor2.GetColumn<std::string>(1) == "Charlie");
    REQUIRE(cursor2.GetColumn<std::string>(2) == "Brown");
    REQUIRE(cursor2.GetColumn<int>(3) == 70'000);

    REQUIRE(!cursor2.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "transaction: auto-rollback")
{
    auto stmt = Lightweight::SqlStatement {};
    REQUIRE(stmt.Connection().TransactionsAllowed());
    CreateEmployeesTable(stmt);

    {
        auto transaction = Lightweight::SqlTransaction { stmt.Connection(), Lightweight::SqlTransactionMode::ROLLBACK };
        stmt.Prepare(R"(INSERT INTO "Employees" ("FirstName", "LastName", "Salary") VALUES (?, ?, ?))");
        (void) stmt.Execute("Alice", "Smith", 50'000);
        REQUIRE(stmt.Connection().TransactionActive());
    }
    // transaction automatically rolled back

    REQUIRE(!stmt.Connection().TransactionActive());
    auto cursor = stmt.ExecuteDirect("SELECT COUNT(*) FROM \"Employees\"");
    (void) cursor.FetchRow();
    REQUIRE(cursor.GetColumn<int>(1) == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "transaction: auto-commit")
{
    auto stmt = Lightweight::SqlStatement {};
    REQUIRE(stmt.Connection().TransactionsAllowed());
    CreateEmployeesTable(stmt);

    {
        auto transaction = Lightweight::SqlTransaction { stmt.Connection(), Lightweight::SqlTransactionMode::COMMIT };
        stmt.Prepare(R"(INSERT INTO "Employees" ("FirstName", "LastName", "Salary") VALUES (?, ?, ?))");
        (void) stmt.Execute("Alice", "Smith", 50'000);
        REQUIRE(stmt.Connection().TransactionActive());
    }
    // transaction automatically committed

    REQUIRE(!stmt.Connection().TransactionActive());
    auto cursor = stmt.ExecuteDirect("SELECT COUNT(*) FROM \"Employees\"");
    (void) cursor.FetchRow();
    REQUIRE(cursor.GetColumn<int>(1) == 1);
}

TEST_CASE_METHOD(SqlTestFixture, "execute binding output parameters (direct)")
{
    auto stmt = Lightweight::SqlStatement {};
    CreateEmployeesTable(stmt);
    FillEmployeesTable(stmt);

    std::string firstName(20, '\0'); // pre-allocation for output parameter strings is important
    std::string lastName(20, '\0');  // ditto
    unsigned int salary {};

    stmt.Prepare(R"(SELECT "FirstName", "LastName", "Salary" FROM "Employees" WHERE "Salary" = ?)");
    auto cursor = stmt.Execute(50'000);
    cursor.BindOutputColumns(&firstName, &lastName, &salary);

    (void) cursor.FetchRow();
    CHECK(firstName == "Alice");
    CHECK(lastName == "Smith");
    CHECK(salary == 50'000);

    REQUIRE(!cursor.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement.ExecuteBatch", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};

    CreateEmployeesTable(stmt);

    stmt.Prepare(R"(INSERT INTO "Employees" ("FirstName", "LastName", "Salary") VALUES (?, ?, ?))");

    // Ensure that the batch insert works with different types of containers
    // clang-format off
    auto const firstNames = std::array { "Alice"sv, "Bob"sv, "Charlie"sv }; // random access STL container (contiguous)
    auto const lastNames = std::list { "Smith"sv, "Johnson"sv, "Brown"sv }; // forward access STL container (non-contiguous)
    unsigned const salaries[3] = { 50'000, 60'000, 70'000 };                // C-style array
    // clang-format on

    (void) stmt.ExecuteBatch(firstNames, lastNames, salaries);

    auto cursor = stmt.ExecuteDirect(R"(SELECT "FirstName", "LastName", "Salary" FROM "Employees" ORDER BY "Salary" DESC)");

    REQUIRE(cursor.FetchRow());
    REQUIRE(cursor.GetColumn<std::string>(1) == "Charlie");
    REQUIRE(cursor.GetColumn<std::string>(2) == "Brown");
    REQUIRE(cursor.GetColumn<int>(3) == 70'000);

    REQUIRE(cursor.FetchRow());
    REQUIRE(cursor.GetColumn<std::string>(1) == "Bob");
    REQUIRE(cursor.GetColumn<std::string>(2) == "Johnson");
    REQUIRE(cursor.GetColumn<int>(3) == 60'000);

    REQUIRE(cursor.FetchRow());
    REQUIRE(cursor.GetColumn<std::string>(1) == "Alice");
    REQUIRE(cursor.GetColumn<std::string>(2) == "Smith");
    REQUIRE(cursor.GetColumn<int>(3) == 50'000);

    REQUIRE(!cursor.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement.ExecuteBatchNative", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};
    UNSUPPORTED_DRIVER(stmt, Lightweight::SqlDriverId::Sqlite3); // native ODBC parameter arrays

    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Test")
            .Column("A", Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 8 })
            .Column("B", Lightweight::SqlColumnTypeDefinitions::Real {})
            .Column("C", Lightweight::SqlColumnTypeDefinitions::Integer {});
    });

    stmt.Prepare(R"(INSERT INTO "Test" ("A", "B", "C") VALUES (?, ?, ?))");

    // Ensure that the batch insert works with different types of contiguous containers
    auto const first = std::array<Lightweight::SqlFixedString<8>, 3> { "Hello", "World", "!" };
    auto const second = std::vector { 1.3, 2.3, 3.3 };
    unsigned const third[3] = { 50'000, 60'000, 70'000 };

    (void) stmt.ExecuteBatchNative(first, second, third);

    auto cursor = stmt.ExecuteDirect(R"(SELECT "A", "B", "C" FROM "Test" ORDER BY "C" DESC)");

    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "!");
    CHECK_THAT(cursor.GetColumn<double>(2), Catch::Matchers::WithinAbs(3.3, 0.000'001));
    CHECK(cursor.GetColumn<int>(3) == 70'000);

    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "World");
    CHECK_THAT(cursor.GetColumn<double>(2), Catch::Matchers::WithinAbs(2.3, 0.000'001));
    CHECK(cursor.GetColumn<int>(3) == 60'000);

    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<std::string>(1) == "Hello");
    CHECK_THAT(cursor.GetColumn<double>(2), Catch::Matchers::WithinAbs(1.3, 0.000'001));
    CHECK(cursor.GetColumn<int>(3) == 50'000);

    REQUIRE(!cursor.FetchRow());
}

namespace
{
// All-fixed-width row: eligible for native zero-copy row-wise batch binding.
struct PlainBatchRow
{
    int64_t id {};
    double value {};
    int32_t count {};
};

// Fixed-width row with a nullable column. sizeof is a multiple of alignof(SqlIndicator), so the optional
// native row-wise path (with its row-strided indicator) applies.
struct NullableBatchRow
{
    int64_t id {};
    std::optional<int32_t> maybe {};
};
static_assert(sizeof(NullableBatchRow) % alignof(Lightweight::SqlIndicator) == 0);

// Row that contains a std::string column: always routed through the soft batch path.
struct StringBatchRow
{
    int32_t id {};
    std::string name;
    std::optional<int32_t> maybe {};
};
} // namespace

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement.ExecuteBatch: row-major native (all fixed)", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RowMajor")
            .Column("Id", Lightweight::SqlColumnTypeDefinitions::Bigint {})
            .Column("Value", Lightweight::SqlColumnTypeDefinitions::Real {})
            .Column("Count", Lightweight::SqlColumnTypeDefinitions::Integer {});
    });

    stmt.Prepare(R"(INSERT INTO "RowMajor" ("Id", "Value", "Count") VALUES (?, ?, ?))");

    auto const rows = std::array {
        PlainBatchRow { .id = 1, .value = 1.5, .count = 10 },
        PlainBatchRow { .id = 2, .value = 2.5, .count = 20 },
        PlainBatchRow { .id = 3, .value = 3.5, .count = 30 },
    };

    (void) stmt.ExecuteBatch(
        std::span { rows },
        [](PlainBatchRow const& r) -> int64_t const& { return r.id; },
        [](PlainBatchRow const& r) -> double const& { return r.value; },
        [](PlainBatchRow const& r) -> int32_t const& { return r.count; });

    auto cursor = stmt.ExecuteDirect(R"(SELECT "Id", "Value", "Count" FROM "RowMajor" ORDER BY "Id")");
    for (auto const& expected: rows)
    {
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int64_t>(1) == expected.id);
        CHECK_THAT(cursor.GetColumn<double>(2), Catch::Matchers::WithinAbs(expected.value, 0.000'001));
        CHECK(cursor.GetColumn<int>(3) == expected.count);
    }
    REQUIRE(!cursor.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement.ExecuteBatch: row-major native with optional", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RowMajorOpt")
            .Column("Id", Lightweight::SqlColumnTypeDefinitions::Bigint {})
            .Column("Maybe", Lightweight::SqlColumnTypeDefinitions::Integer {}); // nullable by default
    });

    stmt.Prepare(R"(INSERT INTO "RowMajorOpt" ("Id", "Maybe") VALUES (?, ?))");

    auto const rows = std::array {
        NullableBatchRow { .id = 1, .maybe = 100 },
        NullableBatchRow { .id = 2, .maybe = std::nullopt },
        NullableBatchRow { .id = 3, .maybe = 300 },
    };

    (void) stmt.ExecuteBatch(
        std::span { rows },
        [](NullableBatchRow const& r) -> int64_t const& { return r.id; },
        [](NullableBatchRow const& r) -> std::optional<int32_t> const& { return r.maybe; });

    auto cursor = stmt.ExecuteDirect(R"(SELECT "Id", "Maybe" FROM "RowMajorOpt" ORDER BY "Id")");
    for (auto const& expected: rows)
    {
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int64_t>(1) == expected.id);
        CHECK(cursor.GetColumn<std::optional<int>>(2) == expected.maybe);
    }
    REQUIRE(!cursor.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement.ExecuteBatch: row-major soft (string + optional)", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RowMajorStr")
            .Column("Id", Lightweight::SqlColumnTypeDefinitions::Integer {})
            .Column("Name", Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 64 })
            .Column("Maybe", Lightweight::SqlColumnTypeDefinitions::Integer {}); // nullable by default
    });

    stmt.Prepare(R"(INSERT INTO "RowMajorStr" ("Id", "Name", "Maybe") VALUES (?, ?, ?))");

    auto rows = std::vector<StringBatchRow> {};
    rows.push_back({ .id = 1, .name = "", .maybe = 11 }); // empty string
    rows.push_back({ .id = 2, .name = "Alice", .maybe = std::nullopt });
    rows.push_back({ .id = 3, .name = "a longer string value", .maybe = 33 });

    (void) stmt.ExecuteBatch(
        std::span<StringBatchRow const> { rows },
        [](StringBatchRow const& r) -> int32_t const& { return r.id; },
        [](StringBatchRow const& r) -> std::string const& { return r.name; },
        [](StringBatchRow const& r) -> std::optional<int32_t> const& { return r.maybe; });

    auto cursor = stmt.ExecuteDirect(R"(SELECT "Id", "Name", "Maybe" FROM "RowMajorStr" ORDER BY "Id")");
    for (auto const& expected: rows)
    {
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == expected.id);
        CHECK(cursor.GetColumn<std::string>(2) == expected.name);
        CHECK(cursor.GetColumn<std::optional<int>>(3) == expected.maybe);
    }
    REQUIRE(!cursor.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement.ExecuteBatch: row-major edge cases", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RowMajorEdge")
            .Column("Id", Lightweight::SqlColumnTypeDefinitions::Bigint {})
            .Column("Value", Lightweight::SqlColumnTypeDefinitions::Real {})
            .Column("Count", Lightweight::SqlColumnTypeDefinitions::Integer {});
    });
    stmt.Prepare(R"(INSERT INTO "RowMajorEdge" ("Id", "Value", "Count") VALUES (?, ?, ?))");

    auto const idOf = [](PlainBatchRow const& r) -> int64_t const& {
        return r.id;
    };
    auto const valueOf = [](PlainBatchRow const& r) -> double const& {
        return r.value;
    };
    auto const countOf = [](PlainBatchRow const& r) -> int32_t const& {
        return r.count;
    };

    SECTION("empty span is a no-op")
    {
        auto const empty = std::vector<PlainBatchRow> {};
        (void) stmt.ExecuteBatch(std::span<PlainBatchRow const> { empty }, idOf, valueOf, countOf);
        CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "RowMajorEdge")").value_or(-1) == 0);
    }

    SECTION("single-row batch")
    {
        auto const one = std::array { PlainBatchRow { .id = 7, .value = 7.5, .count = 70 } };
        (void) stmt.ExecuteBatch(std::span { one }, idOf, valueOf, countOf);
        CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "RowMajorEdge")").value_or(-1) == 1);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement.ExecuteBatch: native batch then single Execute reuse", "[SqlStatement]")
{
    // Regression: a native row-wise batch sets PARAMSET_SIZE / PARAM_BIND_TYPE on the handle; a
    // subsequent re-Prepare + single Execute on the same statement must not inherit that state.
    auto stmt = Lightweight::SqlStatement {};
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RowMajorReuse")
            .Column("Id", Lightweight::SqlColumnTypeDefinitions::Bigint {})
            .Column("Value", Lightweight::SqlColumnTypeDefinitions::Real {})
            .Column("Count", Lightweight::SqlColumnTypeDefinitions::Integer {});
    });

    stmt.Prepare(R"(INSERT INTO "RowMajorReuse" ("Id", "Value", "Count") VALUES (?, ?, ?))");
    auto const rows = std::array {
        PlainBatchRow { .id = 1, .value = 1.5, .count = 10 },
        PlainBatchRow { .id = 2, .value = 2.5, .count = 20 },
    };
    (void) stmt.ExecuteBatch(
        std::span { rows },
        [](PlainBatchRow const& r) -> int64_t const& { return r.id; },
        [](PlainBatchRow const& r) -> double const& { return r.value; },
        [](PlainBatchRow const& r) -> int32_t const& { return r.count; });

    // Re-prepare and execute a single row; must insert exactly one row (not 2).
    stmt.Prepare(R"(INSERT INTO "RowMajorReuse" ("Id", "Value", "Count") VALUES (?, ?, ?))");
    (void) stmt.Execute(int64_t { 99 }, 9.5, 90);

    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "RowMajorReuse")").value_or(-1) == 3);
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT "Count" FROM "RowMajorReuse" WHERE "Id" = 99)").value_or(-1) == 90);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement.ExecuteBatch: throwing native batch restores handle state", "[SqlStatement]")
{
    // Regression: if SQLExecute throws mid-batch, the row-wise PARAMSET_SIZE / PARAM_BIND_TYPE must still
    // be restored (via the scope guard), so a later single Execute() on the same handle — without
    // re-Prepare — inserts exactly one row instead of striding a single bind across rowCount param sets.
    auto stmt = Lightweight::SqlStatement {};
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("RowMajorThrow")
            .PrimaryKey("Id", Lightweight::SqlColumnTypeDefinitions::Bigint {})
            .Column("Value", Lightweight::SqlColumnTypeDefinitions::Real {})
            .Column("Count", Lightweight::SqlColumnTypeDefinitions::Integer {});
    });

    // Seed Id = 2 so the batch below collides on the primary key and SQLExecute fails.
    stmt.Prepare(R"(INSERT INTO "RowMajorThrow" ("Id", "Value", "Count") VALUES (?, ?, ?))");
    (void) stmt.Execute(int64_t { 2 }, 2.5, 20);

    stmt.Prepare(R"(INSERT INTO "RowMajorThrow" ("Id", "Value", "Count") VALUES (?, ?, ?))");
    auto const rows = std::array {
        PlainBatchRow { .id = 1, .value = 1.5, .count = 10 },
        PlainBatchRow { .id = 2, .value = 9.9, .count = 99 }, // duplicate primary key -> violation
        PlainBatchRow { .id = 3, .value = 3.5, .count = 30 },
    };
    auto const idOf = [](PlainBatchRow const& r) -> int64_t const& {
        return r.id;
    };
    auto const valueOf = [](PlainBatchRow const& r) -> double const& {
        return r.value;
    };
    auto const countOf = [](PlainBatchRow const& r) -> int32_t const& {
        return r.count;
    };
    CHECK_THROWS_AS((void) stmt.ExecuteBatch(std::span { rows }, idOf, valueOf, countOf), Lightweight::SqlException);

    // Same statement, still prepared; a single Execute WITHOUT re-Prepare must insert exactly one row.
    (void) stmt.Execute(int64_t { 7 }, 7.5, 70);
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "RowMajorThrow" WHERE "Id" = 7)").value_or(-1) == 1);
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT "Count" FROM "RowMajorThrow" WHERE "Id" = 7)").value_or(-1) == 70);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlConnection: manual connect", "[SqlConnection]")
{
    auto conn = Lightweight::SqlConnection { std::nullopt };
    REQUIRE(!conn.IsAlive());

    CHECK(conn.Connect(Lightweight::SqlConnection::DefaultConnectInfo()));
    CHECK(conn.IsAlive());
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
TEST_CASE_METHOD(SqlTestFixture, "SqlConnection: manual connect (invalid)", "[SqlConnection]")
{
    auto conn = Lightweight::SqlConnection { std::nullopt };
    REQUIRE(!conn.IsAlive());

    Lightweight::SqlConnectionDataSource const shouldNotExist { .datasource = "shouldNotExist",
                                                                .username = "shouldNotExist",
                                                                .password = "shouldNotExist" };

    auto const _ = ScopedSqlNullLogger {}; // suppress the error message, we are testing for it
    CHECK(!conn.Connect(shouldNotExist));
    CHECK(!conn.IsAlive());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlConnection: ctor throws SqlException on bad connection string", "[SqlConnection]")
{
    // Regression: the optional-ctor used to silently discard the `Connect()`
    // return value, so callers got an unconnected `SqlConnection` instead of
    // an exception. The downstream failure (e.g. `SqlStatement` allocating on
    // the unconnected handle) then reported an empty `(0) -` diagnostic
    // because the real DBC-handle error had been clobbered.
    auto const bad =
        Lightweight::SqlConnectionDataSource {
            .datasource = "shouldNotExist",
            .username = "shouldNotExist",
            .password = "shouldNotExist",
        }
            .ToConnectionString();

    auto const _ = ScopedSqlNullLogger {};
    CHECK_THROWS_AS((Lightweight::SqlConnection { std::optional { bad } }), Lightweight::SqlException);
}
#endif

TEST_CASE_METHOD(SqlTestFixture, "SqlConnection: reconnect after Close", "[SqlConnection]")
{
    // This test verifies that SqlConnection can be reused after Close() has been called.
    // Close() frees the ODBC handles, so Connect() must reallocate them before reconnecting.

    auto conn = Lightweight::SqlConnection { std::nullopt };
    REQUIRE(!conn.IsAlive());

    // Initial connect
    CHECK(conn.Connect(Lightweight::SqlConnection::DefaultConnectInfo()));
    REQUIRE(conn.IsAlive());

    // Verify the connection works
    auto stmt = Lightweight::SqlStatement { conn };
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT 42").value_or(-1) == 42);

    // Close the connection (this frees ODBC handles)
    conn.Close();
    REQUIRE(!conn.IsAlive());

    // Reconnect - this should reallocate handles and connect successfully
    CHECK(conn.Connect(Lightweight::SqlConnection::DefaultConnectInfo()));
    REQUIRE(conn.IsAlive());

    // Verify the reconnected connection works
    stmt = Lightweight::SqlStatement { conn };
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT 42").value_or(-1) == 42);

    // Test multiple close/reconnect cycles
    for (int i = 0; i < 3; ++i)
    {
        conn.Close();
        REQUIRE(!conn.IsAlive());
        CHECK(conn.Connect(Lightweight::SqlConnection::DefaultConnectInfo()));
        REQUIRE(conn.IsAlive());
        stmt = Lightweight::SqlStatement { conn };
        CHECK(stmt.ExecuteDirectScalar<int>("SELECT 42").value_or(-1) == 42);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "LastInsertId", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};

    CreateEmployeesTable(stmt);
    FillEmployeesTable(stmt);

    // 3 because we inserted 3 rows
    REQUIRE(stmt.LastInsertId("Employees") == 3);
}

TEST_CASE_METHOD(SqlTestFixture, "SELECT * FROM Table", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};
    CreateEmployeesTable(stmt);
    FillEmployeesTable(stmt);

    auto result = stmt.ExecuteDirect("SELECT * FROM \"Employees\"");

    REQUIRE(result.NumColumnsAffected() == 4);

    REQUIRE(result.FetchRow());
    CHECK(result.GetColumn<int>(1) == 1);
    CHECK(result.GetColumn<std::string>(2) == "Alice");
    CHECK(result.GetColumn<std::string>(3) == "Smith");
    CHECK(result.GetColumn<int>(4) == 50'000);

    REQUIRE(result.FetchRow());
    CHECK(result.GetColumn<int>(1) == 2);
    CHECK(result.GetColumn<std::string>(2) == "Bob");
    CHECK(result.GetColumn<std::string>(3) == "Johnson");
    CHECK(result.GetColumn<int>(4) == 60'000);

    REQUIRE(result.FetchRow());
    CHECK(result.GetColumn<int>(1) == 3);
    CHECK(result.GetColumn<std::string>(2) == "Charlie");
    CHECK(result.GetColumn<std::string>(3) == "Brown");
    CHECK(result.GetColumn<int>(4) == 70'000);

    REQUIRE(!result.FetchRow());
}

TEST_CASE_METHOD(SqlTestFixture, "GetNullableColumn", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Test")
            .Column("Remarks1", Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 50 })
            .Column("Remarks2", Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 50 });
    });
    stmt.Prepare(R"(INSERT INTO "Test" ("Remarks1", "Remarks2") VALUES (?, ?))");
    (void) stmt.Execute("Blurb", Lightweight::SqlNullValue);

    auto result = stmt.ExecuteDirect(R"(SELECT "Remarks1", "Remarks2" FROM "Test")");
    REQUIRE(result.FetchRow());
    auto const actual1 = result.GetNullableColumn<std::string>(1);
    auto const actual2 = result.GetNullableColumn<std::string>(2);
    CHECK(actual1.value_or("IS_NULL") == "Blurb");
    CHECK(!actual2.has_value());
}

TEST_CASE_METHOD(SqlTestFixture, "GetColumnOr", "[SqlStatement]")
{
    auto stmt = Lightweight::SqlStatement {};
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable("Test")
            .Column("Remarks1", Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 50 })
            .Column("Remarks2", Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 50 });
    });
    stmt.Prepare(R"(INSERT INTO "Test" ("Remarks1", "Remarks2") VALUES (?, ?))");
    (void) stmt.Execute("Blurb", Lightweight::SqlNullValue);

    auto result = stmt.ExecuteDirect(R"(SELECT "Remarks1", "Remarks2" FROM "Test")");
    REQUIRE(result.FetchRow());
    auto const actual1 = result.GetColumnOr<std::string>(1, "Foo");
    auto const actual2 = result.GetColumnOr<std::string>(2, "Bar");
    CHECK(actual1 == "Blurb");
    CHECK(actual2 == "Bar");
}

TEST_CASE_METHOD(SqlTestFixture, "Prepare and move", "[SqlStatement]")
{
    Lightweight::SqlStatement stmt;
    stmt = Lightweight::SqlStatement().Prepare("SELECT 42");
    auto cursor = stmt.Execute();
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<int>(1) == 42);
}

struct Simple1
{
    uint64_t pk;
    Lightweight::SqlAnsiString<30> c1;
    Lightweight::SqlAnsiString<30> c2;
};

struct Simple2
{
    uint64_t pk;
    Lightweight::SqlAnsiString<30> c1;
    Lightweight::SqlAnsiString<30> c2;
};

TEST_CASE_METHOD(SqlTestFixture, "SELECT into two structs", "[SqlStatement]")
{
    auto conn = Lightweight::SqlConnection {};
    auto stmt = Lightweight::SqlStatement { conn };

    GIVEN("two tables")
    {
        stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
            using namespace Lightweight::SqlColumnTypeDefinitions;
            migration.CreateTable(Lightweight::RecordTableName<Simple1>)
                .PrimaryKeyWithAutoIncrement("pk", Bigint {})
                .Column("c1", Varchar { .size = 30 })
                .Column("c2", Varchar { .size = 30 });
            migration.CreateTable(Lightweight::RecordTableName<Simple2>)
                .PrimaryKeyWithAutoIncrement("pk", Bigint {})
                .Column("c1", Varchar { .size = 30 })
                .Column("c2", Varchar { .size = 30 });
        });

        WHEN("inserting some data and getting it via multi struct query building")
        {
            (void) stmt.ExecuteDirect(
                conn.Query(Lightweight::RecordTableName<Simple1>).Insert().Set("c1", "a").Set("c2", "b"));
            (void) stmt.ExecuteDirect(
                conn.Query(Lightweight::RecordTableName<Simple2>).Insert().Set("c1", "a").Set("c2", "c"));

            // clang-format off
            stmt.Prepare(
                conn.Query(Lightweight::RecordTableName<Simple1>)
                    .Select()
                    .Fields<Simple1, Simple2>()
                    .LeftOuterJoin(Lightweight::RecordTableName<Simple2>, "c1", "c1").All());
            // clang-format on

            auto cursor = stmt.Execute();

            THEN("we can fetch the data using multi struct output binding")
            {
                auto s1 = Simple1 {};
                auto s2 = Simple2 {};
                cursor.BindOutputColumnsToRecord(&s1, &s2);

                REQUIRE(cursor.FetchRow());
                CHECK(s1.c1 == "a");
                CHECK(s1.c2 == "b");
                CHECK(s2.c1 == "a");
                CHECK(s2.c2 == "c");

                REQUIRE(!cursor.FetchRow());
            }
        }
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SELECT into SqlVariantRowIterator", "[SqlStatement]")
{
    auto conn = Lightweight::SqlConnection {};
    auto stmt = Lightweight::SqlStatement { conn };

    GIVEN("two tables")
    {
        stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
            using namespace Lightweight::SqlColumnTypeDefinitions;
            migration.CreateTable(Lightweight::RecordTableName<Simple1>)
                .PrimaryKeyWithAutoIncrement("pk", Bigint {})
                .Column("c1", Varchar { .size = 30 })
                .Column("c2", Varchar { .size = 30 });
        });

        WHEN("inserting some data and getting it via multi struct query building")
        {
            (void) stmt.ExecuteDirect(
                conn.Query(Lightweight::RecordTableName<Simple1>).Insert().Set("c1", "a").Set("c2", "b"));
            (void) stmt.ExecuteDirect(
                conn.Query(Lightweight::RecordTableName<Simple1>).Insert().Set("c1", "A").Set("c2", "B"));

            // clang-format off
            stmt.Prepare(
                conn.Query(Lightweight::RecordTableName<Simple1>)
                    .Select()
                    .Fields<Simple1>()
                    .All());
            // clang-format on

            auto cursor = stmt.Execute();

            THEN("we can fetch the data using SqlVariantRowIterator")
            {
                auto rowCount = 0;
                for (auto& row: Lightweight::SqlVariantRowCursor(std::move(cursor)))
                {
                    ++rowCount;
                    CAPTURE(rowCount);
                    CHECK(row.size() == 3);
                    if (rowCount == 1)
                    {
                        // NOLINTBEGIN(bugprone-unchecked-optional-access)
                        CHECK(row[0].TryGetULongLong().value() == 1);
                        CHECK(row[1].TryGetStringView().value() == "a");
                        CHECK(row[2].TryGetStringView().value() == "b");
                    }
                    else
                    {
                        CHECK(row[0].TryGetULongLong().value() == 2);
                        CHECK(row[1].TryGetStringView().value() == "A");
                        CHECK(row[2].TryGetStringView().value() == "B");
                        // NOLINTEND(bugprone-unchecked-optional-access)
                    }
                }
                CHECK(rowCount == 2);
            }
        }
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlDateTime conversion", "[SqlDateTime]")
{
    auto const nowDateTime = Lightweight::SqlDateTime::Now();
    REQUIRE(nowDateTime.Date() == Lightweight::SqlDate::Today());
    auto const nowTime = nowDateTime.Time().value();
    REQUIRE(nowTime.hours().count() == Lightweight::SqlDateTime::ConvertToSqlValue(nowDateTime.value()).hour);
    REQUIRE(nowTime.minutes().count() == Lightweight::SqlDateTime::ConvertToSqlValue(nowDateTime.value()).minute);
    REQUIRE(nowTime.seconds().count() == Lightweight::SqlDateTime::ConvertToSqlValue(nowDateTime.value()).second);
}

TEST_CASE_METHOD(SqlTestFixture, "StringFormatting", "[Strings]")
{
    REQUIRE(std::format("{}", Lightweight::SqlAnsiString<30> { "Hello" }) == "Hello");
    REQUIRE(std::format("{}", Lightweight::SqlUtf16String<30> { u"Hello" }) == "Hello");
    REQUIRE(std::format("{}", Lightweight::SqlUtf32String<30> { U"Hello" }) == "Hello");
    REQUIRE(std::format("{}", Lightweight::SqlWideString<30> { L"Hello" }) == "Hello");
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
// `ParseConnectionString` had latent UB on connection strings ending in `;` —
// the trailing empty fragment from `views::split` made `&*pair_view.begin()`
// dereference end(). On clang-cl debug builds that wedged dbtool inside
// `EnsureSqliteDatabaseFileExists` against a LocalDB target on Windows-2025
// CI runners. Cover the trailing-semicolon, leading-semicolon, double-
// semicolon, and only-semicolons cases so the bug can't sneak back.
TEST_CASE("ParseConnectionString tolerates empty fragments", "[ConnectionString]")
{
    using Lightweight::ParseConnectionString;
    using Lightweight::SqlConnectionString;

    SECTION("trailing semicolon")
    {
        auto const m =
            ParseConnectionString(SqlConnectionString { "Driver={ODBC Driver 17 for SQL Server};Database=TestDB;" });
        CHECK(m.at("DRIVER") == "ODBC Driver 17 for SQL Server");
        CHECK(m.at("DATABASE") == "TestDB");
    }

    SECTION("leading semicolon")
    {
        auto const m = ParseConnectionString(SqlConnectionString { ";Driver=SQLite3;Database=t.db" });
        CHECK(m.at("DRIVER") == "SQLite3");
        CHECK(m.at("DATABASE") == "t.db");
    }

    SECTION("double semicolon mid-string")
    {
        auto const m = ParseConnectionString(SqlConnectionString { "Driver=SQLite3;;Database=t.db" });
        CHECK(m.at("DRIVER") == "SQLite3");
        CHECK(m.at("DATABASE") == "t.db");
    }

    SECTION("entirely empty")
    {
        auto const m = ParseConnectionString(SqlConnectionString { "" });
        CHECK(m.empty());
    }

    SECTION("only semicolons")
    {
        auto const m = ParseConnectionString(SqlConnectionString { ";;;" });
        CHECK(m.empty());
    }
}
#endif

// The starter type returned by Select() overrides All/First/Range as deducing-this
// member templates whose bodies are ill-formed via static_assert, asking the user
// to add a projection first. Those locals shadow the corresponding base methods
// at name lookup, so calling them without a projection (either inline
// `Select().All()` or via a named lvalue `auto q = Select(); q.All();`) fails to
// compile. Once `Field(...)` / `Fields(...)` returns a `SqlSelectQueryBuilder&`,
// the chain is back on the base type and the real finalizers are reachable.
//
// Verified by the build itself: if either pattern were to compile, the lines
// below — kept commented as documentation — would silently produce malformed
// `SELECT  FROM "Employees"` SQL at runtime.
//
//   auto queryIllFormed = dm.FromTable("Employees").Select();
//   auto const queryIllFormedComplete = queryIllFormed.All();  // compile error
//
//   auto const chained = dm.FromTable("Employees").Select().All();  // compile error

TEST_CASE_METHOD(SqlTestFixture, "Query building", "[SqlStatement]")
{
    auto stmt = Light::SqlStatement {};
    CreateEmployeesTable(stmt);
    FillEmployeesTable(stmt);

    auto dm = Light::DataMapper {};

    SECTION("Select().All()")
    {
        auto const query = dm.FromTable("Employees").Select().Field("*").All();

        auto res = stmt.ExecuteDirect(query);
        REQUIRE(res.FetchRow());
    }

    SECTION("Builder const")
    {
        auto const start = dm.FromTable("Employees").Select();
        auto const second = start.Field("*");
        auto const query = second.All();

        auto res = stmt.ExecuteDirect(query);
        REQUIRE(res.FetchRow());
    }
}

// NOLINTEND(readability-container-size-empty)
