// SPDX-License-Identifier: Apache-2.0
//
// Tests backing the code examples in docs/sql-to-lightweight.md, docs/data-binder.md, docs/usage.md, docs/drivers.md,
// docs/logging.md, docs/async.md, docs/sql-migrations.md and docs/best-practices.md.
//
// Every fenced ```cpp block in that document is tagged with an
// `<!-- snippet: <id> -->` marker and mirrored here by a matching
// `//! [<id>]` ... `//! [<id>]` region. The script scripts/check-doc-snippets.py
// compares the two at CI time and fails on any drift, so the documentation can
// never show code that does not compile and pass here.
//
// Guidelines for editing:
//   * Keep the lines *between* the `//! [id]` markers byte-identical (modulo
//     common indentation) to the corresponding doc block.
//   * Put any setup the example relies on *before* the opening marker and any
//     assertions *after* the closing marker, so they stay out of the doc.

#include "Utils.hpp"

#include <Lightweight/Async/AsyncSqlTransaction.hpp>
#include <Lightweight/Async/ManualExecutor.hpp>
#include <Lightweight/Async/SyncWait.hpp>
#include <Lightweight/Async/ThreadPoolExecutor.hpp>
#include <Lightweight/DataMapper/QueryBuilders.hpp>
#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SqlMigration.hpp>
#include <Lightweight/SqlQuery/Core.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <print>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace Lightweight;
using namespace std::string_view_literals;

// Record types must have linkage (not in an anonymous namespace) for reflection-cpp,
// so the documentation entities live in a named namespace.
namespace docex
{

//! [doc-schema]
struct Employee; // forward declaration for the relationship below

struct Department
{
    static constexpr std::string_view TableName = "Departments";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<SqlAnsiString<40>> name;

    HasMany<Employee> employees {}; // one department, many employees
};

struct Employee
{
    static constexpr std::string_view TableName = "Employees";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<SqlAnsiString<30>> firstName;
    Field<SqlAnsiString<30>> lastName;
    Field<int> salary;
    Field<std::optional<int>> age {};

    // FK -> Departments.id. The inverse of Department::employees is matched by relationship
    // type, so the two members may be declared at any position in their records.
    BelongsTo<&Department::id, SqlRealName { "department_id" }, SqlNullable::Null> department {};
};
//! [doc-schema]

//! [doc-custom-result-struct]
struct DepartmentHeadcount
{
    SqlAnsiString<40> name;
    int headcount = 0;
};
//! [doc-custom-result-struct]

//! [doc-meeting-schema]
struct Meeting;
struct Attendance;

struct Human
{
    static constexpr std::string_view TableName = "Humans";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<SqlAnsiString<30>> name;

    // Two columns of Meetings point back here, so each relation names the one it means.
    HasMany<Meeting, SqlRealName { "organizer_id" }> organizedMeetings {};
    HasMany<Meeting, SqlRealName { "minute_taker_id" }> minutedMeetings {};

    // Attendance is a plain many-to-many, so no selector is needed here.
    HasManyThrough<Meeting, Through<Attendance>> attendedMeetings {};
};

struct Meeting
{
    static constexpr std::string_view TableName = "Meetings";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<SqlAnsiString<40>> topic;

    // Each foreign key names its own column - exactly as it would without the second one.
    BelongsTo<&Human::id, SqlRealName { "organizer_id" }> organizer;
    BelongsTo<&Human::id, SqlRealName { "minute_taker_id" }, SqlNullable::Null> minuteTaker {};

    // Any number of attendees, through the join record below.
    HasManyThrough<Human, Through<Attendance>> attendees {};
};

struct Attendance
{
    static constexpr std::string_view TableName = "Attendances";

    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    BelongsTo<&Meeting::id, SqlRealName { "meeting_id" }> meeting;
    BelongsTo<&Human::id, SqlRealName { "human_id" }> human;
};
//! [doc-meeting-schema]

// Record used by the conditional-WHERE example.
struct Events
{
    static constexpr std::string_view TableName = "Events";

    Field<int> id;
    Field<int> userId;
    Field<SqlDateTime> createdAt;
};

inline std::optional<int> MaybeUserIdFromRequest()
{
    return 42;
}
inline std::optional<SqlDateTime> MaybeSinceFromRequest()
{
    return std::nullopt;
}
inline std::optional<SqlDateTime> MaybeUntilFromRequest()
{
    return std::nullopt;
}

// Seeds two departments and five employees and returns the departments (ids populated).
struct SeededCompany
{
    Department engineering;
    Department sales;
};

inline SeededCompany SeedCompany(DataMapper& dm)
{
    dm.CreateTables<Department, Employee>();

    auto engineering = Department { .name = "Engineering" };
    dm.Create(engineering);
    auto sales = Department { .name = "Sales" };
    dm.Create(sales);

    auto alice =
        Employee { .firstName = "Alice", .lastName = "Anders", .salary = 50'000, .age = 30, .department = engineering };
    dm.Create(alice);
    auto bob = Employee { .firstName = "Bob", .lastName = "Brown", .salary = 60'000, .age = 40, .department = engineering };
    dm.Create(bob);
    auto carol = Employee { .firstName = "Carol", .lastName = "Clark", .salary = 55'000, .age = 35, .department = sales };
    dm.Create(carol);
    auto dave = Employee { .firstName = "Dave", .lastName = "Davis", .salary = 70'000, .age = 50, .department = sales };
    dm.Create(dave);
    auto erin = Employee { .firstName = "Erin", .lastName = "Evans", .salary = 45'000, .department = engineering };
    dm.Create(erin);

    return { .engineering = engineering, .sales = sales };
}

} // namespace docex

using namespace docex;

TEST_CASE_METHOD(SqlTestFixture, "Doc.Select", "[DocExample]")
{
    auto dm = DataMapper();
    SeedCompany(dm);

    SECTION("select all")
    {
        //! [doc-select-all]
        // DataMapper — materialises Employee records (relations lazily configured)
        auto employees = dm.Query<Employee>().All();

        // Skip relationship loading when you only need the row's own columns
        auto rows = dm.Query<Employee, DataMapperOptions { .loadRelations = false }>().All();
        //! [doc-select-all]
        CHECK(employees.size() == 5);
        CHECK(rows.size() == 5);
    }

    SECTION("select columns")
    {
        //! [doc-select-columns]
        // Query builder
        auto query = dm.FromTable("Employees").Select().Fields("firstName", "lastName").All();

        // DataMapper — project to a subset of fields; All<>() returns just those values
        auto names = dm.Query<Employee, DataMapperOptions { .loadRelations = false }>()
                         .All<&Employee::firstName, &Employee::lastName>();
        //! [doc-select-columns]
        CHECK(query.ToSql().contains(R"("firstName")"));
        CHECK(names.size() == 5);
    }

    SECTION("where single")
    {
        //! [doc-where-single-datamapper]
        // DataMapper
        auto rows = dm.Query<Employee>().Where(FieldNameOf<&Employee::salary>, ">=", 55'000).All();
        //! [doc-where-single-datamapper]
        CHECK(rows.size() == 3);
    }

    SECTION("where and")
    {
        //! [doc-where-and]
        auto rows = dm.Query<Employee>()
                        .Where(FieldNameOf<&Employee::salary>, ">=", 55'000)
                        .And()
                        .Where(FieldNameOf<&Employee::age>, "<", 40)
                        .All();
        //! [doc-where-and]
        CHECK(rows.size() == 1);
    }

    SECTION("where in")
    {
        //! [doc-where-in]
        auto departmentIds = std::vector { 1, 2, 3 };
        auto rows = dm.Query<Employee>().WhereIn(FieldNameOf<&Employee::department>, departmentIds).All();
        //! [doc-where-in]
        CHECK(rows.size() == 5);
    }

    SECTION("where not null")
    {
        //! [doc-where-null]
        auto rows = dm.Query<Employee>().WhereNotNull(FieldNameOf<&Employee::age>).All();
        // WhereNull(...) emits IS NULL; WhereNotEqual(column, value) emits "<> ?"
        //! [doc-where-null]
        CHECK(rows.size() == 4);
    }

    SECTION("order by")
    {
        //! [doc-order-by]
        auto rows = dm.Query<Employee>().OrderBy(FieldNameOf<&Employee::lastName>, SqlResultOrdering::DESCENDING).All();
        // SqlResultOrdering::ASCENDING is the default when the ordering argument is omitted.
        //! [doc-order-by]
        CHECK(rows.size() == 5);
    }

    SECTION("limit first")
    {
        //! [doc-limit-first]
        // First() returns std::optional<Employee>; the formatter emits LIMIT 1 or TOP 1 per DBMS.
        auto highestPaid =
            dm.Query<Employee>().OrderBy(FieldNameOf<&Employee::salary>, SqlResultOrdering::DESCENDING).First();
        if (highestPaid)
            std::println("{}", highestPaid->lastName.Value());
        //! [doc-limit-first]
        REQUIRE(highestPaid.has_value());
        if (highestPaid)
            CHECK(highestPaid->salary.Value() == 70'000);
    }

    SECTION("pagination")
    {
        //! [doc-pagination-range]
        auto page = dm.Query<Employee>().OrderBy(FieldNameOf<&Employee::id>).Range(/*offset*/ 200, /*limit*/ 50);
        //! [doc-pagination-range]
        CHECK(page.size() <= 50);
    }

    SECTION("distinct")
    {
        //! [doc-distinct]
        auto query = dm.FromTable("Employees").Select().Distinct().Field("department_id").All();
        //! [doc-distinct]
        CHECK(query.ToSql().contains("DISTINCT"));
    }

    SECTION("count")
    {
        //! [doc-count-datamapper]
        // DataMapper — Count() is a finalizer
        auto n = dm.Query<Employee>().Where(FieldNameOf<&Employee::salary>, ">=", 55'000).Count();
        //! [doc-count-datamapper]
        CHECK(n == 3);

        //! [doc-count-raw]
        // Raw — a single scalar result
        auto stmt = SqlStatement { dm.Connection() };
        auto total = stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "Employees")"); // std::optional<int>
        //! [doc-count-raw]
        REQUIRE(total.has_value());
        CHECK(total == 5);
    }

    SECTION("aggregate")
    {
        //! [doc-aggregate-max]
        // Query builder — Aggregate::{Min,Max,Sum,Avg,Count}
        auto query = dm.FromTable("Employees").Select().Field(Aggregate::Max("salary")).As("maxSalary").All();
        //! [doc-aggregate-max]
        CHECK(query.ToSql().contains(R"(MAX("salary"))"));
    }

    SECTION("group by")
    {
        //! [doc-group-by]
        auto query = dm.FromTable("Employees")
                         .Select()
                         .Field("department_id")
                         .Field(Aggregate::Count("*"))
                         .As("headcount")
                         .GroupBy("department_id")
                         .All();
        //! [doc-group-by]
        CHECK(query.ToSql().contains("GROUP BY"));
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Select.Having", "[DocExample]")
{
    auto dm = DataMapper();
    auto const company = SeedCompany(dm);

    SECTION("having")
    {
        //! [doc-having]
        auto query = dm.FromTable("Employees")
                         .Select()
                         .Field("department_id")
                         .Field(Aggregate::Count("*"))
                         .As("headcount")
                         .GroupBy("department_id")
                         .Having(Aggregate::Count(), ">", 2)
                         .All();
        //! [doc-having]
        auto stmt = SqlStatement { dm.Connection() };
        auto cursor = stmt.ExecuteDirect(query.ToSql());
        REQUIRE(cursor.FetchRow());
        auto const department = cursor.GetColumn<uint64_t>(1);
        auto const headcount = cursor.GetColumn<int>(2);
        CHECK(department == company.engineering.id.Value());
        CHECK(headcount == 3);
        CHECK(!cursor.FetchRow());
    }

    SECTION("having with bound values")
    {
        //! [doc-having-bound]
        // WHERE values are bound ahead of HAVING values, whichever is called first.
        auto stmt = SqlStatement { dm.Connection() };
        std::vector<SqlVariant> bound;
        stmt.Prepare(dm.FromTable("Employees")
                         .Select(&bound)
                         .Field("department_id")
                         .Where("salary", ">", 50'000)
                         .GroupBy("department_id")
                         .Having(Aggregate::Sum("salary"), ">=", 100'000)
                         .All());
        auto cursor = stmt.ExecuteWithVariants(bound);
        //! [doc-having-bound]
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<uint64_t>(1) == company.sales.id.Value());
        CHECK(!cursor.FetchRow());
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Select.Raw", "[DocExample]")
{
    auto dm = DataMapper();
    SeedCompany(dm);

    SECTION("select all raw")
    {
        //! [doc-select-all-raw]
        // Raw SQL
        auto stmt = SqlStatement { dm.Connection() };
        auto cursor = stmt.ExecuteDirect(R"(SELECT "firstName", "lastName", "salary" FROM "Employees")");
        while (cursor.FetchRow())
        {
            auto firstName = cursor.GetColumn<std::string>(1); // columns are 1-based
            auto lastName = cursor.GetColumn<std::string>(2);
            auto salary = cursor.GetColumn<int>(3);
            std::println("{} {} {}", firstName, lastName, salary);
        }
        //! [doc-select-all-raw]
    }

    SECTION("where single raw")
    {
        //! [doc-where-single-raw]
        // Raw, prepared + parameter binding (use ? placeholders, never string concatenation)
        auto stmt = SqlStatement { dm.Connection() };
        stmt.Prepare(R"(SELECT "firstName", "lastName", "salary" FROM "Employees" WHERE "salary" >= ?)");
        auto cursor = stmt.Execute(55'000);
        while (cursor.FetchRow())
        {
            auto firstName = cursor.GetColumn<std::string>(1);
            std::println("{}", firstName);
        }
        //! [doc-where-single-raw]
    }

    SECTION("where single builder bound")
    {
        //! [doc-where-single-builder-bound]
        // Query builder — hand the WHERE value to the driver instead of writing it into the text.
        // Needed whenever the value must reach the database byte for byte (a narrow string in a
        // character set the driver does not read the statement in, for one).
        std::vector<SqlVariant> bound;
        auto stmt = SqlStatement { dm.Connection() };
        stmt.Prepare(dm.FromTable("Employees").Select(&bound).Field("lastName").Where("salary", ">=", 55'000).All());
        auto cursor = stmt.ExecuteWithVariants(bound);
        while (cursor.FetchRow())
            std::println("{}", cursor.GetColumn<std::string>(1));
        //! [doc-where-single-builder-bound]
        CHECK(bound.size() == 1);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.OptionalFilters", "[DocExample]")
{
    auto dm = DataMapper();

    //! [doc-optional-filters]
    std::optional<int> userId = MaybeUserIdFromRequest();
    std::optional<SqlDateTime> since = MaybeSinceFromRequest();
    std::optional<SqlDateTime> until = MaybeUntilFromRequest(); // empty -> skipped

    auto query = dm.FromTable("Events")
                     .Select()
                     .Field("id")
                     .If(userId)
                     .ThenWhere(FullyQualifiedNameOf<&Events::userId>)
                     .If(since)
                     .ThenWhere(FullyQualifiedNameOf<&Events::createdAt>, ">=")
                     .If(until)
                     .ThenWhere(FullyQualifiedNameOf<&Events::createdAt>, "<")
                     .OrderBy("id")
                     .All();
    //! [doc-optional-filters]
    CHECK(query.ToSql().contains(R"("Events"."userId")"));
    CHECK_FALSE(query.ToSql().contains(R"("Events"."createdAt")"));
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Join", "[DocExample]")
{
    auto dm = DataMapper();
    SeedCompany(dm);

    SECTION("inner join datamapper")
    {
        //! [doc-join-inner-datamapper]
        // DataMapper — the join columns are given as member pointers: <&Parent::pk, &Child::fk>
        auto rows = dm.Query<Employee, DataMapperOptions { .loadRelations = false }>()
                        .InnerJoin<&Department::id, &Employee::department>()
                        .All();
        //! [doc-join-inner-datamapper]
        CHECK(rows.size() == 5);
    }

    SECTION("inner join builder")
    {
        //! [doc-join-inner-builder]
        // Query builder — InnerJoin(otherTable, otherColumn, thisColumn)
        auto query = dm.FromTable("Employees")
                         .Select()
                         .Fields({ "firstName"sv, "lastName"sv }, "Employees")
                         .Field(SqlQualifiedTableColumnName { .tableName = "Departments", .columnName = "name" })
                         .InnerJoin("Departments", "id", "department_id")
                         .All();
        //! [doc-join-inner-builder]
        CHECK(query.ToSql().contains("INNER JOIN"));
    }

    SECTION("left outer join")
    {
        //! [doc-join-left]
        auto query = dm.FromTable("Employees")
                         .Select()
                         .Fields({ "firstName"sv, "lastName"sv }, "Employees")
                         .LeftOuterJoin("Departments", "id", "department_id")
                         .All();
        //! [doc-join-left]
        CHECK(query.ToSql().contains("LEFT OUTER JOIN"));
    }

    SECTION("multi-condition join")
    {
        //! [doc-join-multi]
        auto query = dm.FromTable("Table_A")
                         .Select()
                         .Fields({ "foo"sv, "bar"sv }, "Table_A")
                         .Fields({ "that_foo"sv, "that_id"sv }, "Table_B")
                         .InnerJoin("Table_B",
                                    [](SqlJoinConditionBuilder join) {
                                        return join.On("id", { .tableName = "Table_A", .columnName = "that_id" })
                                            .On("that_foo", { .tableName = "Table_A", .columnName = "foo" });
                                    })
                         .All();
        //! [doc-join-multi]
        CHECK(query.ToSql().contains("INNER JOIN"));
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Insert", "[DocExample]")
{
    auto dm = DataMapper();
    dm.CreateTables<Department, Employee>();

    SECTION("insert datamapper")
    {
        //! [doc-insert-datamapper]
        // DataMapper — populate a record and Create it; the auto-assigned id is written back.
        auto employee = Employee { .firstName = "Alice", .lastName = "Smith", .salary = 50'000 };
        dm.Create(employee);
        // employee.id is now set
        //! [doc-insert-datamapper]
        CHECK(employee.id.Value() != 0);
    }

    SECTION("insert raw")
    {
        //! [doc-insert-raw]
        // Raw — prepare once, execute per row
        auto stmt = SqlStatement { dm.Connection() };
        stmt.Prepare(R"(INSERT INTO "Employees" ("firstName", "lastName", "salary") VALUES (?, ?, ?))");
        std::ignore = stmt.Execute("Alice", "Smith", 50'000);
        std::ignore = stmt.Execute("Bob", "Johnson", 60'000);
        //! [doc-insert-raw]
        CHECK(dm.Query<Employee>().Count() == 2);
    }

    SECTION("insert builder")
    {
        //! [doc-insert-builder]
        // Query builder — captures the bound values for a later prepared execution
        std::vector<SqlVariant> bound;
        auto query = dm.FromTable("Employees")
                         .Insert(&bound)
                         .Set("firstName", "Alice")
                         .Set("lastName", "Smith")
                         .Set("salary", 50'000);
        //! [doc-insert-builder]
        CHECK(query.ToSql().contains("INSERT INTO"));
    }

    SECTION("bulk insert datamapper")
    {
        //! [doc-bulk-insert-datamapper]
        // DataMapper — one prepared statement for the whole batch (native ODBC array binding when possible)
        auto people = std::vector<Employee> {
            Employee { .firstName = "Alice", .lastName = "Smith", .salary = 50'000 },
            Employee { .firstName = "Bob", .lastName = "Johnson", .salary = 60'000 },
        };
        dm.CreateAll(people);
        //! [doc-bulk-insert-datamapper]
        CHECK(dm.Query<Employee>().Count() == 2);
    }

    SECTION("bulk insert raw")
    {
        //! [doc-bulk-insert-raw]
        // Raw — column-wise batch
        auto stmt = SqlStatement { dm.Connection() };
        stmt.Prepare(R"(INSERT INTO "Employees" ("firstName", "lastName", "salary") VALUES (?, ?, ?))");
        auto const firstNames = std::array { "Alice"sv, "Bob"sv, "Charlie"sv };
        auto const lastNames = std::array { "Smith"sv, "Johnson"sv, "Brown"sv };
        auto const salaries = std::array { 50'000, 60'000, 70'000 };
        std::ignore = stmt.ExecuteBatch(firstNames, lastNames, salaries);
        //! [doc-bulk-insert-raw]
        CHECK(dm.Query<Employee>().Count() == 3);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Update", "[DocExample]")
{
    auto dm = DataMapper();
    SeedCompany(dm);
    auto const employees = dm.Query<Employee>().All();
    REQUIRE(!employees.empty());
    auto const id = employees.front().id.Value();

    SECTION("update datamapper")
    {
        //! [doc-update-datamapper]
        // DataMapper — load, mutate, write back by primary key.
        // Only Field<>s you changed are written; the WHERE is the primary key.
        if (auto employee = dm.QuerySingle<Employee>(id))
        {
            employee->salary = 55'000;
            dm.Update(*employee);
        }
        //! [doc-update-datamapper]
        auto const updated = dm.QuerySingle<Employee>(id);
        REQUIRE(updated.has_value());
        if (updated)
            CHECK(updated->salary.Value() == 55'000);
    }

    SECTION("update builder")
    {
        //! [doc-update-builder]
        // Query builder — set/where, then prepare & execute with the captured bindings
        std::vector<SqlVariant> bound;
        auto query = dm.FromTable("Employees").Update(&bound).Set("salary", 55'000).Where("salary", 50'000);

        auto stmt = SqlStatement { dm.Connection() };
        stmt.Prepare(query);
        std::ignore = stmt.ExecuteWithVariants(bound);
        //! [doc-update-builder]
        CHECK(dm.Query<Employee>().Where(FieldNameOf<&Employee::salary>, 55'000).Count() >= 1);
    }

    SECTION("update raw")
    {
        //! [doc-update-raw]
        // Raw
        auto stmt = SqlStatement { dm.Connection() };
        stmt.Prepare(R"(UPDATE "Employees" SET "salary" = ? WHERE "salary" = ?)");
        auto cursor = stmt.Execute(55'000, 50'000);
        auto changed = cursor.NumRowsAffected();
        //! [doc-update-raw]
        CHECK(changed >= 1);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Delete", "[DocExample]")
{
    auto dm = DataMapper();
    SeedCompany(dm);

    SECTION("delete datamapper")
    {
        auto const employees = dm.Query<Employee>().All();
        REQUIRE(!employees.empty());
        auto const& employee = employees.front();
        //! [doc-delete-datamapper]
        // DataMapper — bulk delete by predicate
        dm.Query<Employee, DataMapperOptions { .loadRelations = false }>()
            .WhereIn(FieldNameOf<&Employee::department>, std::vector { 1, 2, 3 })
            .Delete();

        // Delete a single loaded record by its primary key
        dm.Delete(employee);
        //! [doc-delete-datamapper]
        CHECK(dm.Query<Employee>().Count() == 0);
    }

    SECTION("delete builder")
    {
        //! [doc-delete-builder]
        // Query builder
        auto query = dm.FromTable("Employees").Delete().WhereIn("department_id", std::vector { 1, 2, 3 });
        //! [doc-delete-builder]
        CHECK(query.ToSql().contains("DELETE FROM"));
    }

    SECTION("delete builder bound")
    {
        //! [doc-delete-builder-bound]
        // Query builder — same, with the WHERE values bound rather than written into the text
        std::vector<SqlVariant> bound;
        auto stmt = SqlStatement { dm.Connection() };
        stmt.Prepare(dm.FromTable("Employees").Delete(&bound).WhereIn("department_id", std::vector { 1, 2, 3 }));
        std::ignore = stmt.ExecuteWithVariants(bound);
        //! [doc-delete-builder-bound]
        CHECK(bound.size() == 3);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Relationships", "[DocExample]")
{
    auto dm = DataMapper();
    auto const company = SeedCompany(dm);
    auto const employees = dm.Query<Employee>().All();
    REQUIRE(!employees.empty());
    auto const id = employees.front().id.Value();
    auto const deptId = company.engineering.id.Value();

    //! [doc-relationships]
    if (auto employee = dm.QuerySingle<Employee>(id))
    {
        dm.ConfigureRelationAutoLoading(*employee);

        // BelongsTo: the parent record is fetched on demand. Record() yields a std::expected - the
        // record, or a RelationError saying why there is none; Unwrap turns the reference into a value.
        if (auto const dept = employee->department.Record().transform(Unwrap))
            std::println("Department: {}", dept->name.Value());
    }

    // HasMany: All() yields the collection, or a RelationError saying why it is unavailable
    if (auto department = dm.QuerySingle<Department>(deptId))
    {
        dm.ConfigureRelationAutoLoading(*department);
        if (auto const employees = department->employees.All())
        {
            std::println("{} employees", employees->get().size());
            for (auto const& emp: employees->get())
                std::println("  {}", emp->lastName.Value());
        }
    }
    //! [doc-relationships]

    auto reloaded = dm.QuerySingle<Department>(deptId);
    REQUIRE(reloaded.has_value());
    if (reloaded)
    {
        dm.ConfigureRelationAutoLoading(*reloaded);
        CHECK(reloaded->employees.Count().value() == 3);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Meetings", "[DocExample]")
{
    auto dm = DataMapper();

    //! [doc-meeting-create]
    dm.CreateTables<Human, Meeting, Attendance>();

    auto alice = Human { .name = "Alice" };
    auto bob = Human { .name = "Bob" };
    auto carol = Human { .name = "Carol" };
    for (auto* human: { &alice, &bob, &carol })
        dm.Create(*human);

    // Alice calls the planning meeting; Bob writes the minutes.
    auto planning = Meeting { .topic = "Planning", .organizer = alice, .minuteTaker = bob };
    dm.Create(planning);

    // All three of them attend it - one join row per attendee.
    for (auto const& attendee: { alice, bob, carol })
        dm.CreateExplicit(Attendance { .meeting = planning, .human = attendee });

    // Carol runs the retrospective, nobody takes minutes, and only Alice joins her.
    auto retro = Meeting { .topic = "Retrospective", .organizer = carol };
    dm.Create(retro);
    for (auto const& attendee: { carol, alice })
        dm.CreateExplicit(Attendance { .meeting = retro, .human = attendee });
    //! [doc-meeting-create]

    auto const planningId = planning.id.Value();
    auto const aliceId = alice.id.Value();

    //! [doc-meeting-read]
    // Read a meeting with everyone involved in it.
    if (auto meeting = dm.QuerySingle<Meeting>(planningId))
    {
        dm.ConfigureRelationAutoLoading(*meeting);

        // A mandatory BelongsTo dereferences straight through.
        std::println("{} - organized by {}", meeting->topic.Value(), meeting->organizer->name.Value());

        // Record() yields a std::expected instead: the record, or a RelationError saying why not.
        if (auto const scribe = meeting->minuteTaker.Record().transform(Unwrap))
            std::println("  minutes by {}", scribe->name.Value());

        if (auto const attendees = meeting->attendees.All())
        {
            std::println("  {} attendees:", attendees->get().size());
            for (auto const& attendee: attendees->get())
                std::println("    {}", attendee->name.Value());
        }
    }

    // And the same relationships read from the other side.
    if (auto human = dm.QuerySingle<Human>(aliceId))
    {
        dm.ConfigureRelationAutoLoading(*human);
        std::println("{} organized {}, minuted {} and attended {} meeting(s)",
                     human->name.Value(),
                     human->organizedMeetings.Count().value_or(0),
                     human->minutedMeetings.Count().value_or(0),
                     human->attendedMeetings.Count().value_or(0));
    }
    //! [doc-meeting-read]

    auto meeting = dm.QuerySingle<Meeting>(planningId);
    REQUIRE(meeting.has_value());
    if (meeting)
    {
        dm.ConfigureRelationAutoLoading(*meeting);
        CHECK(meeting->organizer->name.Value() == "Alice");
        CHECK(meeting->attendees.Count().value() == 3);

        auto const scribe = meeting->minuteTaker.Record().transform(Unwrap);
        REQUIRE(scribe.has_value());
        if (scribe)
            CHECK(scribe->name.Value() == "Bob");
    }

    // Alice organized "Planning", minuted nothing, and attended both meetings.
    auto human = dm.QuerySingle<Human>(aliceId);
    REQUIRE(human.has_value());
    if (human)
    {
        dm.ConfigureRelationAutoLoading(*human);
        CHECK(human->organizedMeetings.Count().value() == 1);
        CHECK(human->minutedMeetings.Count().value() == 0);
        CHECK(human->attendedMeetings.Count().value() == 2);
    }

    auto bobLoaded = dm.QuerySingle<Human>(bob.id.Value());
    REQUIRE(bobLoaded.has_value());
    if (bobLoaded)
    {
        dm.ConfigureRelationAutoLoading(*bobLoaded);
        CHECK(bobLoaded->organizedMeetings.Count().value() == 0);
        CHECK(bobLoaded->minutedMeetings.Count().value() == 1);
        CHECK(bobLoaded->attendedMeetings.Count().value() == 1);
    }

    // The retrospective has no minute taker - a NULL foreign key loads as an empty optional, and
    // does so without logging a failure.
    auto retroLoaded = dm.QuerySingle<Meeting>(retro.id.Value());
    REQUIRE(retroLoaded.has_value());
    if (retroLoaded)
    {
        dm.ConfigureRelationAutoLoading(*retroLoaded);
        CHECK(retroLoaded->attendees.Count().value() == 2);
        CHECK_FALSE(retroLoaded->minuteTaker.Record().transform(Unwrap).has_value());
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.DDL", "[DocExample]")
{
    auto dm = DataMapper();

    SECTION("create table datamapper")
    {
        //! [doc-create-table-datamapper]
        // Derive the schema from the record definitions, in dependency order.
        dm.CreateTables<Department, Employee>();
        //! [doc-create-table-datamapper]
        CHECK(dm.Query<Employee>().Count() == 0);
    }

    SECTION("create table migration")
    {
        //! [doc-create-table-migration]
        using namespace Lightweight::SqlColumnTypeDefinitions;

        auto migration = dm.Connection().Migration();
        migration.CreateTable("Appointment")
            .PrimaryKeyWithAutoIncrement("id")
            .RequiredColumn("date", DateTime {})
            .Column("comment", Varchar { .size = 80 })
            .ForeignKey(
                "physician_id", Guid {}, SqlForeignKeyReferenceDefinition { .tableName = "Physician", .columnName = "id" })
            .ForeignKey(
                "patient_id", Guid {}, SqlForeignKeyReferenceDefinition { .tableName = "Patient", .columnName = "id" });
        auto const plan = migration.GetPlan();
        //! [doc-create-table-migration]
        CHECK(!plan.ToSql().empty());
    }
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Transactions", "[DocExample]")
{
    auto dm = DataMapper();
    dm.CreateTables<Department, Employee>();

    //! [doc-transaction]
    auto stmt = SqlStatement { dm.Connection() };
    {
        // SqlTransactionMode::COMMIT auto-commits on scope exit; ROLLBACK auto-rolls back.
        auto tx = SqlTransaction { stmt.Connection(), SqlTransactionMode::COMMIT };
        stmt.Prepare(R"(INSERT INTO "Employees" ("firstName", "lastName", "salary") VALUES (?, ?, ?))");
        std::ignore = stmt.Execute("Eve", "Stone", 70'000);

        tx.Commit(); // or tx.Rollback(); explicit calls are also available
    }
    //! [doc-transaction]
    CHECK(dm.Query<Employee>().Count() == 1);
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.CustomResult", "[DocExample]")
{
    auto dm = DataMapper();
    SeedCompany(dm);

    //! [doc-custom-result-usage]
    auto query = dm.FromTable("Employees")
                     .Select()
                     .Field(SqlQualifiedTableColumnName { .tableName = "Departments", .columnName = "name" })
                     .Field(Aggregate::Count("*"))
                     .As("headcount")
                     .InnerJoin("Departments", "id", "department_id")
                     .GroupBy(SqlQualifiedTableColumnName { .tableName = "Departments", .columnName = "name" })
                     .All();

    for (auto const& row: dm.Query<DepartmentHeadcount>(query))
        std::println("{}: {}", row.name, row.headcount);
    //! [doc-custom-result-usage]

    CHECK(dm.Query<DepartmentHeadcount>(query).size() == 2);
}

// {{{ docs/data-binder.md: a composing binder

//! [doc-binder-composite]
struct Celsius
{
    double value {};
};

template <>
struct Lightweight::SqlDataBinder<Celsius>
{
    static constexpr auto ColumnType = SqlDataBinder<double>::ColumnType;

    // Each member is offered for exactly the statements SqlDataBinder<double> takes (the requires-clauses): in a build
    // with several drivers the library asks every binder about every driver's statement type.
    static SqlResult InputParameter(auto& stmt, SqlColumnIndex column, Celsius const& v, SqlDataBinderCallback& cb) noexcept
        requires requires { SqlDataBinder<double>::InputParameter(stmt, column, v.value, cb); }
    {
        return SqlDataBinder<double>::InputParameter(stmt, column, v.value, cb);
    }

    static SqlResult OutputColumn(
        auto& stmt, SqlColumnIndex column, Celsius* r, SqlIndicator* ind, SqlDataBinderCallback& cb) noexcept
        requires requires { SqlDataBinder<double>::OutputColumn(stmt, column, &r->value, ind, cb); }
    {
        return SqlDataBinder<double>::OutputColumn(stmt, column, &r->value, ind, cb);
    }

    static SqlResult GetColumn(
        auto& stmt, SqlColumnIndex column, Celsius* r, SqlIndicator* ind, SqlDataBinderCallback const& cb) noexcept
        requires requires { SqlDataBinder<double>::GetColumn(stmt, column, &r->value, ind, cb); }
    {
        return SqlDataBinder<double>::GetColumn(stmt, column, &r->value, ind, cb);
    }

    static std::string Inspect(Celsius const& v)
    {
        return std::format("{}", v.value);
    }
};
//! [doc-binder-composite]

TEST_CASE_METHOD(SqlTestFixture, "Doc.Binder.Composite", "[DocExample]")
{
    auto stmt = SqlStatement {};
    (void) stmt.ExecuteDirect("CREATE TABLE Temps (t DOUBLE PRECISION)");
    stmt.Prepare("INSERT INTO Temps (t) VALUES (?)");
    (void) stmt.Execute(Celsius { 21.5 });

    auto out = Celsius {};
    stmt.Prepare("SELECT t FROM Temps");
    auto cursor = stmt.Execute();
    cursor.BindOutputColumns(&out);
    REQUIRE(cursor.FetchRow());
    CHECK(out.value == 21.5);
    CHECK_FALSE(cursor.FetchRow());

    CHECK(stmt.ExecuteDirectScalar<Celsius>("SELECT t FROM Temps").value_or(Celsius {}).value == 21.5);
}

// }}}

// {{{ docs/data-binder.md: a leaf binder's SQLite3 overload

//! [doc-binder-sqlite3-overload]
struct RgbColor
{
    std::uint8_t red {};
    std::uint8_t green {};
    std::uint8_t blue {};

    bool operator==(RgbColor const&) const = default;
};

// Only a build with the SQLite3 driver declares Driver::Sqlite3.
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include <Lightweight/Driver/Sqlite3/Statement.hpp>

template <>
struct Lightweight::SqlDataBinder<RgbColor>
{
    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Integer {};

    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    RgbColor const& value,
                                    SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::BindInt64(stmt, column, (value.red * 65536) + (value.green * 256) + value.blue);
    }

    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  RgbColor* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        // Every fetched row runs GetColumn below for this column.
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               RgbColor* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        auto packed = std::int64_t {};
        auto const read = Driver::Sqlite3::ReadInt64(stmt, column, packed, indicator);
        if (!Succeeded(read) || (indicator && *indicator == SqlNullData))
            return read; // NULL leaves *result untouched
        if (packed < 0 || packed > 0xFFFFFF)
            return Driver::Sqlite3::Fail(stmt, "22003", "not an RGB color");
        *result = RgbColor { .red = static_cast<std::uint8_t>(packed / 65536),
                             .green = static_cast<std::uint8_t>((packed / 256) % 256),
                             .blue = static_cast<std::uint8_t>(packed % 256) };
        return read;
    }
};
#endif
//! [doc-binder-sqlite3-overload]

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

TEST_CASE_METHOD(SqlTestFixture, "Doc.Binder.Sqlite3Overload", "[DocExample]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE colors (c INTEGER)");
    stmt.Prepare("INSERT INTO colors VALUES (?)");
    (void) stmt.Execute(RgbColor { .red = 0x12, .green = 0x34, .blue = 0x56 });
    (void) stmt.ExecuteDirect("INSERT INTO colors VALUES (NULL)");
    CHECK(stmt.ExecuteDirectScalar<std::int64_t>("SELECT c FROM colors WHERE c IS NOT NULL") == 0x123456);
    CHECK(stmt.ExecuteDirectScalar<RgbColor>("SELECT c FROM colors WHERE c IS NOT NULL").value_or(RgbColor {})
          == RgbColor { .red = 0x12, .green = 0x34, .blue = 0x56 });

    // A bound output column is read on every fetch; a NULL makes the target its empty value, RgbColor {}, as a bound
    // column reads NULL through ODBC (GetColumn itself leaves it untouched; RegisterOutputColumn's reader resets it).
    auto cursor = stmt.ExecuteDirect("SELECT c FROM colors ORDER BY c IS NULL");
    auto color = RgbColor { .red = 1, .green = 2, .blue = 3 };
    cursor.BindOutputColumns(&color);
    REQUIRE(cursor.FetchRow());
    CHECK(color == RgbColor { .red = 0x12, .green = 0x34, .blue = 0x56 });
    REQUIRE(cursor.FetchRow());
    CHECK(color == RgbColor {});
    CHECK_FALSE(cursor.FetchRow());

    CHECK_THROWS_AS(stmt.ExecuteDirectScalar<RgbColor>("SELECT 16777216"), SqlException);
    CHECK(stmt.LastError().sqlState == "22003");

    // A statement of the ODBC driver has no overload to call: binding the type there is the one error, IM001.
    auto odbc = SqlConnection {};
    if (odbc.DriverId() != SqlDriverId::Odbc)
        return;
    auto odbcStmt = SqlStatement { odbc };
    odbcStmt.Prepare("SELECT ?");
    try
    {
        (void) odbcStmt.Execute(RgbColor {});
        FAIL("binding a type without an ODBC overload through ODBC did not throw");
    }
    catch (SqlException const& e)
    {
        CHECK(e.info().sqlState == "IM001");
    }
}

#endif

// The native SQLite3 driver keeps SQLite's default `synchronous` (FULL, 2); the post-connected hook of docs/drivers.md
// ("Durability: `synchronous`") lowers it to NORMAL (1) on every connection of that driver.
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

TEST_CASE_METHOD(SqlTestFixture, "Doc.Sqlite3.Synchronous", "[DocExample]")
{
    auto const synchronousOfNewConnection = [] {
        auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
        auto stmt = SqlStatement { connection };
        return stmt.ExecuteDirectScalar<int>("PRAGMA synchronous").value_or(-1);
    };
    CHECK(synchronousOfNewConnection() == 2);

    auto const connectInfo = SqliteConnectInfo { .database = ":memory:" };
    {
        //! [doc-sqlite-synchronous-connection]
        auto connection = SqlConnection { connectInfo }; // a SqliteConnectInfo
        auto stmt = SqlStatement { connection };
        (void) stmt.ExecuteDirect("PRAGMA synchronous = NORMAL");
        //! [doc-sqlite-synchronous-connection]
        CHECK(stmt.ExecuteDirectScalar<int>("PRAGMA synchronous").value_or(-1) == 1);
    }

    // Puts the fixture's hook back when the test ends, also when an assertion fails.
    auto const restoreHook = ScopedPostConnectedHook { &SqlTestFixture::PostConnectedHook };

    //! [doc-sqlite-synchronous]
    SqlConnection::SetPostConnectedHook([](SqlConnection& connection) {
        if (connection.DriverId() != SqlDriverId::Sqlite3)
            return;
        auto stmt = SqlStatement { connection };
        (void) stmt.ExecuteDirect("PRAGMA synchronous = NORMAL");
    });
    //! [doc-sqlite-synchronous]

    CHECK(synchronousOfNewConnection() == 1);
}

// MigrationManager::SetDefaultSchema installs a hook of its own, which a later SetPostConnectedHook replaces; the hook
// of docs/drivers.md then issues the default-schema statement itself, the way SetDefaultSchema's hook does.
TEST_CASE_METHOD(SqlTestFixture, "Doc.Sqlite3.SynchronousWithDefaultSchema", "[DocExample]")
{
    // Puts the fixture's hook back when the test ends, also when an assertion fails.
    auto const restoreHook = ScopedPostConnectedHook { &SqlTestFixture::PostConnectedHook };

    //! [doc-sqlite-synchronous-default-schema]
    SqlConnection::SetPostConnectedHook([](SqlConnection& connection) {
        // What MigrationManager::SetDefaultSchema("app") installs, which this hook replaces:
        auto const* formatter = SqlQueryFormatter::Get(connection.ServerType());
        auto const schemaStatement = formatter != nullptr ? formatter->SetDefaultSchemaStatement("app") : std::string {};
        if (!schemaStatement.empty())
            (void) SqlStatement { connection }.ExecuteDirect(schemaStatement);

        if (connection.DriverId() == SqlDriverId::Sqlite3)
            (void) SqlStatement { connection }.ExecuteDirect("PRAGMA synchronous = NORMAL");
    });
    //! [doc-sqlite-synchronous-default-schema]

    auto native = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    CHECK(SqlStatement { native }.ExecuteDirectScalar<int>("PRAGMA synchronous").value_or(-1) == 1);

    auto connection = SqlConnection {};
    if (connection.ServerType() == SqlServerType::POSTGRESQL)
        CHECK(SqlStatement { connection }
                  .ExecuteDirectScalar<std::string>("SHOW search_path")
                  .value_or("")
                  .starts_with("app"));
}

#endif

// }}}

// {{{ docs/drivers.md: opening a native connection, the default connect info, both drivers in one process

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

TEST_CASE_METHOD(SqlTestFixture, "Doc.Drivers.OpenNative", "[DocExample]")
{
    // Removes the files before the example creates them and once the connections below are closed.
    auto const inventoryFile = ScopedDatabaseFile { "inventory.sqlite" };
    {
        //! [doc-drivers-open-native]
        auto connection = SqlConnection { SqliteConnectInfo {
            .database = "inventory.sqlite", // a UTF-8 path; created when missing (the default flags)
            .settings = SqliteConnectionSettings { .busyTimeout = std::chrono::seconds { 5 } },
        } };
        auto stmt = SqlStatement { connection };
        (void) stmt.ExecuteDirect("CREATE TABLE IF NOT EXISTS items (id INTEGER PRIMARY KEY, name TEXT)");
        stmt.Prepare("INSERT INTO items (name) VALUES (?)");
        (void) stmt.Execute("bolt");
        //! [doc-drivers-open-native]
        CHECK(connection.DriverId() == SqlDriverId::Sqlite3);
        CHECK(connection.ServerType() == SqlServerType::SQLITE);
        CHECK(connection.SqliteSettings().busyTimeout == std::chrono::seconds { 5 });
        CHECK(stmt.ExecuteDirectScalar<std::string>("SELECT name FROM items").value_or("") == "bolt");
    }

    //! [doc-drivers-shared-memory]
    auto const shared = SqliteConnectInfo {
        .database = "file:inventory?mode=memory&cache=shared",
        .flags = SqliteOpenFlags::ReadWrite | SqliteOpenFlags::Create | SqliteOpenFlags::Uri,
    };
    auto first = SqlConnection { shared };
    auto second = SqlConnection { shared }; // the same database: it lives while one of them is open
    (void) SqlStatement { first }.ExecuteDirect("CREATE TABLE seen (id INTEGER)");
    (void) SqlStatement { second }.ExecuteDirect("INSERT INTO seen VALUES (1)");
    //! [doc-drivers-shared-memory]
    CHECK(SqlStatement { first }.ExecuteDirectScalar<int>("SELECT count(*) FROM seen").value_or(-1) == 1);
    CHECK_FALSE(std::filesystem::exists("inventory"));
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Drivers.DefaultNative", "[DocExample]")
{
    // The files are removed, and the fixture's default connect info put back, when the test ends, also when an
    // assertion fails; the default is restored first, the files removed after every connection to them is closed.
    auto const inventoryFile = ScopedDatabaseFile { "inventory.sqlite" };
    auto const archiveFile = ScopedDatabaseFile { "archive.sqlite" };
    auto const restoreDefault = ScopedDefaultConnectInfo {};

    //! [doc-drivers-default-native]
    SqlConnection::SetDefaultConnectInfo(SqliteConnectInfo { .database = "inventory.sqlite" });

    auto dm = DataMapper {};                                                          // the default: inventory.sqlite
    auto archive = DataMapper { SqliteConnectInfo { .database = "archive.sqlite" } }; // its own database
    //! [doc-drivers-default-native]

    CHECK(dm.Connection().DriverId() == SqlDriverId::Sqlite3);
    CHECK(archive.Connection().DriverId() == SqlDriverId::Sqlite3);
    (void) SqlStatement { dm.Connection() }.ExecuteDirect("CREATE TABLE only_in_inventory (id INTEGER)");
    auto fromDefault = SqlConnection {};
    CHECK(SqlStatement { fromDefault }
              .ExecuteDirectScalar<int>("SELECT count(*) FROM sqlite_schema WHERE name = 'only_in_inventory'")
              .value_or(-1)
          == 1);
    CHECK(SqlStatement { archive.Connection() }
              .ExecuteDirectScalar<int>("SELECT count(*) FROM sqlite_schema WHERE name = 'only_in_inventory'")
              .value_or(-1)
          == 0);
}

#endif

namespace docex
{

/// A record of the both-drivers example of docs/drivers.md.
struct Note
{
    Field<int64_t, PrimaryKey::ServerSideAutoIncrement> id;
    Field<SqlAnsiString<40>> text;
};

} // namespace docex

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

// The default connect info is the test environment's: an ODBC database in an ODBC environment (the example's case),
// native SQLite in sqlite3-native and in a build without ODBC, where both mappers are native.
TEST_CASE_METHOD(SqlTestFixture, "Doc.Drivers.Coexistence", "[DocExample]")
{
    auto const offlineFile = ScopedDatabaseFile { "offline.sqlite" };
    {
        auto setup = DataMapper {};
        setup.CreateTables<Note>();
    }

    //! [doc-drivers-coexistence]
    auto server = DataMapper {}; // the default connect info, for example an ODBC connection string
    auto offline = DataMapper { SqliteConnectInfo { .database = "offline.sqlite" } };
    offline.CreateTables<Note>();

    auto note = Note { .id = {}, .text = "written offline" };
    offline.Create(note);

    // Back online: what was read through one driver is written through the other.
    for (auto const& offlineNote: offline.Query<Note>().All())
    {
        auto copy = Note { .id = {}, .text = offlineNote.text.Value() };
        server.Create(copy);
    }
    //! [doc-drivers-coexistence]

    CHECK(offline.Connection().DriverId() == SqlDriverId::Sqlite3);
    CHECK(server.Query<Note>().Count() == 1);
    CHECK(server.Query<Note>().All().at(0).text.Value() == "written offline");
}

#endif

// }}}

// {{{ docs/logging.md: handing the previous logger back before main returns

TEST_CASE_METHOD(SqlTestFixture, "Doc.Logger.HandBack", "[DocExample]")
{
    auto& fixtureLogger = SqlLogger::GetLogger();
    auto appLogger = SqlLogger::Null {};
    auto const runApplication = [] {
        auto connection = SqlConnection {};
        return connection.IsAlive() ? EXIT_SUCCESS : EXIT_FAILURE;
    };

    //! [doc-logger-hand-back]
    auto& previousLogger = SqlLogger::GetLogger();
    SqlLogger::SetLogger(appLogger); // for example a static object of the executable
    auto const status = runApplication();
    SqlLogger::SetLogger(previousLogger); // before main returns
    //! [doc-logger-hand-back]

    CHECK(status == EXIT_SUCCESS);
    CHECK(&SqlLogger::GetLogger() == &fixtureLogger);
}

// }}}

// {{{ docs/async.md and docs/sql-migrations.md

namespace docex
{

/// Stands for the event loop of an application.
struct HostEventLoop
{
    std::vector<std::function<void()>> posted {};

    void Post(std::function<void()> work)
    {
        posted.push_back(std::move(work));
    }
};

//! [doc-async-host-loop]
// Adapter: resume Lightweight coroutines on the host GUI/event loop.
struct HostLoopScheduler final: Lightweight::Async::IResumeScheduler
{
    explicit HostLoopScheduler(HostEventLoop& loop):
        loop { loop }
    {
    }

    HostEventLoop& loop;
    void Resume(std::coroutine_handle<> handle) override
    {
        loop.Post([handle] { handle.resume(); }); // hop onto the host loop's thread
    }
};
//! [doc-async-host-loop]

} // namespace docex

TEST_CASE("Doc.Async.HostLoop", "[DocExample]")
{
    auto myLoop = docex::HostEventLoop {};
    auto resumeOnHostLoop = docex::HostLoopScheduler { myLoop };
    resumeOnHostLoop.Resume(std::noop_coroutine());
    REQUIRE(myLoop.posted.size() == 1);
    myLoop.posted.front()();
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Async.Cancellation", "[DocExample]")
{
    auto dbWorkers = Async::ThreadPoolExecutor { 1 };
    auto appLoop = Async::ManualExecutor {};
    auto connection = SqlConnection {};
    connection.EnableAsync(dbWorkers, appLoop);
    auto const begin = [&]() -> Async::Task<void> {
        //! [doc-async-cancellation]
        std::stop_source source;
        auto transaction = Async::AsyncSqlTransaction { connection };
        co_await transaction.BeginAsync(SqlTransactionMode::ROLLBACK, SqlIsolationMode::DriverDefault, source.get_token());
        // source.request_stop() cancels what has not started yet.
        //! [doc-async-cancellation]
        CHECK(connection.TransactionActive());
        co_await transaction.RollbackAsync();
    };
    Async::SyncWaitPumping(begin(), appLoop);
    CHECK_FALSE(connection.TransactionActive());
}

TEST_CASE_METHOD(SqlTestFixture, "Doc.Migration.Class", "[DocExample]")
{
    using namespace SqlColumnTypeDefinitions;
    auto& manager = SqlMigration::MigrationManager::GetInstance();
    manager.RemoveAllMigrations();
    auto const cleanup = Lightweight::detail::Finally([&] {
        manager.RemoveAllMigrations();
        manager.CloseDataMapper();
    });

    //! [doc-migration-class]
    static Lightweight::SqlMigration::Migration<20260126120000> const createUsersTable(
        "Create users table",
        // Up migration
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("users").PrimaryKeyWithAutoIncrement("id").RequiredColumn("email", Varchar(255)).Timestamps();
        },
        // Down migration (optional)
        [](SqlMigrationQueryBuilder& plan) { plan.DropTable("users"); });
    //! [doc-migration-class]

    CHECK(manager.ApplyPendingMigrations() == 1);
    manager.RevertSingleMigration(createUsersTable);
}

// }}}

namespace docex
{

//! [best-practices-bind-columns]
struct MixedNullRow
{
    Field<SqlGuid, PrimaryKey::AutoAssign> id {};
    Field<std::optional<SqlAnsiString<30>>> name {};
    Field<std::optional<int>> age {};
};

void ForEachData(SqlStatement& stmt, auto&& onRow)
{
    auto cursor =
        stmt.ExecuteDirect(stmt.Query(RecordTableName<MixedNullRow>).Select().Fields({ "id"sv, "name"sv, "age"sv }).All());

    auto currentRow = MixedNullRow {};

    // Bind the output columns once for the whole result set
    cursor.BindOutputColumns(&currentRow.id, &currentRow.name, &currentRow.age);

    while (cursor.FetchRow())
        onRow(currentRow);
}
//! [best-practices-bind-columns]

/// Makes the table that the examples of docs/usage.md read.
void CreateThat()
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        using namespace SqlColumnTypeDefinitions;
        migration.CreateTable("That").Column("a", Integer {}).Column("b", Integer {}).Column("c", Integer {});
    });
    (void) stmt.ExecuteDirect(R"(INSERT INTO "That" ("a", "b", "c") VALUES (1, 2, 3))");
}

} // namespace docex

TEST_CASE_METHOD(SqlTestFixture, "docs/usage.md: a raw query is read through its cursor", "[doc-examples]")
{
    docex::CreateThat();
    //! [usage-raw-select]
    auto stmt = SqlStatement {};
    auto cursor = stmt.ExecuteDirect(R"(SELECT "a", "b", "c" FROM "That" ORDER BY "That"."b" DESC)");
    while (cursor.FetchRow())
    {
        auto const a = cursor.GetColumn<int>(1);
        auto const b = cursor.GetColumn<int>(2);
        auto const c = cursor.GetColumn<int>(3);
        std::println("{}|{}|{}", a, b, c);
    }
    //! [usage-raw-select]
}

TEST_CASE_METHOD(SqlTestFixture, "docs/usage.md: a built query is read through its cursor", "[doc-examples]")
{
    docex::CreateThat();
    //! [usage-query-builder-select]
    auto stmt = SqlStatement {};
    auto const sqlQuery =
        stmt.Query("That")
            .Select()
            .Fields("a", "b")
            .Field("c")
            .OrderBy(SqlQualifiedTableColumnName { .tableName = "That", .columnName = "b" }, SqlResultOrdering::DESCENDING)
            .All();
    stmt.Prepare(sqlQuery);
    auto cursor = stmt.Execute();
    while (cursor.FetchRow())
    {
        auto const a = cursor.GetColumn<int>(1);
        auto const b = cursor.GetColumn<int>(2);
        auto const c = cursor.GetColumn<int>(3);
        std::println("{}|{}|{}", a, b, c);
    }
    //! [usage-query-builder-select]
}

TEST_CASE_METHOD(SqlTestFixture, "docs/best-practices.md: output columns are bound once", "[doc-examples]")
{
    auto dm = DataMapper {};
    dm.CreateTable<docex::MixedNullRow>();
    auto row = docex::MixedNullRow {};
    row.age = 42;
    dm.Create(row);

    auto count = 0;
    auto stmt = SqlStatement { dm.Connection() };
    docex::ForEachData(stmt, [&](docex::MixedNullRow const& read) {
        ++count;
        CHECK(read.age.Value() == 42);
        CHECK_FALSE(read.name.Value().has_value());
    });
    CHECK(count == 1);
}
