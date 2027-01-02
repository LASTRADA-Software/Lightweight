// SPDX-License-Identifier: Apache-2.0
//
// Tests for MigrationManager::CompareWithDatabase, the comparison behind `dbtool diff`.

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SchemaComparison.hpp>
#include <Lightweight/SqlMigration.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Lightweight;
using namespace Lightweight::SqlColumnTypeDefinitions;
using namespace Lightweight::SqlMigration;

namespace
{

using Difference = MigrationManager::SchemaDifference;
using Kind = Difference::Kind;
using Part = Difference::Part;

class SchemaComparisonFixture: public SqlTestFixture
{
  public:
    SchemaComparisonFixture()
    {
        Manager().RemoveAllMigrations();
        Manager().RemoveAllReleases();
    }
    ~SchemaComparisonFixture() override
    {
        Manager().RemoveAllMigrations();
        Manager().CloseDataMapper();
    }
    SchemaComparisonFixture(SchemaComparisonFixture const&) = delete;
    SchemaComparisonFixture(SchemaComparisonFixture&&) = delete;
    SchemaComparisonFixture& operator=(SchemaComparisonFixture const&) = delete;
    SchemaComparisonFixture& operator=(SchemaComparisonFixture&&) = delete;

    static MigrationManager& Manager()
    {
        return MigrationManager::GetInstance();
    }

    static SqlQueryFormatter const& Formatter()
    {
        return Manager().GetDataMapper().Connection().QueryFormatter();
    }

    static void Execute(std::string_view sql)
    {
        auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
        (void) stmt.ExecuteDirect(sql);
    }

    /// Changes the database behind the back of the migrations.
    static void Change(SqlMigrationPlanElement const& step)
    {
        for (auto const& sql: ToSql(Formatter(), step))
            Execute(sql);
    }
};

/// The differences, one per line, for messages.
std::string Listed(std::vector<Difference> const& differences)
{
    auto text = std::string {};
    for (auto const& difference: differences)
        text += std::format("kind {} part {} {}.{} column '{}' declared '{}' existing '{}'\n",
                            static_cast<int>(difference.kind),
                            static_cast<int>(difference.part),
                            difference.table.schema,
                            difference.table.table,
                            difference.column,
                            difference.declared,
                            difference.existing);
    return text;
}

/// The only difference of a kind in a part of the schema.
Difference const& Only(std::vector<Difference> const& differences, Kind kind, Part part)
{
    auto const matches = [&](Difference const& difference) {
        return difference.kind == kind && difference.part == part;
    };
    REQUIRE(std::ranges::count_if(differences, matches) == 1);
    return *std::ranges::find_if(differences, matches);
}

/// A live table with one column "id".
SqlSchema::Table LiveTable(std::string schema, std::string name)
{
    auto id = SqlSchema::Column {};
    id.name = "id";
    id.type = Integer {};
    return SqlSchema::Table { .schema = std::move(schema), .name = std::move(name), .columns = { id } };
}

/// Declared tables with one column "id" each.
MigrationManager::PlanFoldingResult Declared(std::vector<SqlSchema::FullyQualifiedTableName> const& names)
{
    auto fold = MigrationManager::PlanFoldingResult {};
    for (auto const& name: names)
    {
        fold.creationOrder.push_back(name);
        fold.tables[name].columns = { SqlColumnDeclaration { .name = "id", .type = Integer {} } };
    }
    return fold;
}

/// Compares without a database.
MigrationManager::SchemaComparison Compare(MigrationManager::PlanFoldingResult const& fold,
                                           SqlSchema::TableList const& liveTables,
                                           std::vector<std::string> resolutionSchemas,
                                           SqlQueryFormatter const& formatter = SqlQueryFormatter::PostgrSQL())
{
    auto const index = Lightweight::detail::LiveSchemaIndex {
        liveTables, fold, formatter.IdentifiersAreCaseInsensitive(), std::move(resolutionSchemas)
    };
    return Lightweight::detail::PlanSchemaChanges(fold, liveTables, index, formatter).comparison;
}

} // namespace

TEST_CASE_METHOD(SchemaComparisonFixture,
                 "CompareWithDatabase: every column type is found as declared",
                 "[SqlMigration][diff]")
{
    auto const create = Migration<20260101000001>("create", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("types")
            .PrimaryKey("id", Guid {})
            .Column("c_bigint", Bigint {})
            .Column("c_binary", Binary { 20 })
            .Column("c_bool", Bool {})
            .Column("c_char", Char { 5 })
            .Column("c_date", Date {})
            .Column("c_datetime", DateTime {})
            .Column("c_decimal", Decimal { .precision = 12, .scale = 3 })
            .Column("c_guid", Guid {})
            .Column("c_integer", Integer {})
            .Column("c_nchar", NChar { 6 })
            .Column("c_nvarchar", NVarchar { .size = 70 })
            .Column("c_nvarchar_max", NVarchar { .size = 0 })
            .Column("c_nvarchar_long", NVarchar { .size = 5000 })
            .Column("c_real", Real { .precision = 24 })
            .Column("c_double", Real { .precision = 53 })
            .Column("c_smallint", Smallint {})
            .Column("c_text", Text {})
            .Column("c_time", Time {})
            .Column("c_timestamp", Timestamp {})
            .Column("c_timestamp_3", Timestamp { .fractionDigits = 3 })
            .Column("c_timestamp_tz", Timestamp { .withTimeZone = true })
            .Column("c_tinyint", Tinyint {})
            .Column("c_varbinary", VarBinary { .size = 30 })
            .Column("c_varbinary_long", VarBinary { .size = 9000 })
            .Column("c_varchar", Varchar { .size = 80 })
            .Column("c_varchar_long", Varchar { .size = 9000 });
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);

    auto const comparison = Manager().CompareWithDatabase();
    INFO(Listed(comparison.differences));
    CHECK(comparison.differences.empty());
    CHECK(comparison.comparedMigrationCount == 1);
    CHECK(comparison.notCompared.empty());
    CHECK(comparison.pendingMigrations.empty());
}

TEST_CASE_METHOD(SchemaComparisonFixture,
                 "CompareWithDatabase: keys, indexes and defaults are found as declared",
                 "[SqlMigration][diff]")
{
    auto const create = Migration<20260101000001>("create", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("customers")
            .PrimaryKeyWithAutoIncrement("id", Bigint {})
            .RequiredColumn("email", Varchar { .size = 100 })
            .Unique()
            .Column("code", Varchar { .size = 10 })
            .UniqueIndex()
            .Column("city", NVarchar { .size = 50 })
            .Index()
            .Column(SqlColumnDeclaration { .name = "rank", .type = Integer {}, .defaultValue = "-1" })
            .Column(SqlColumnDeclaration { .name = "state", .type = Varchar { .size = 10 }, .defaultValue = "'New One'" })
            .Column(SqlColumnDeclaration { .name = "created", .type = DateTime {}, .defaultValue = "CURRENT_TIMESTAMP" })
            .Timestamps();
        plan.CreateTable("orders")
            .PrimaryKeyWithAutoIncrement("id", Integer {})
            .RequiredForeignKey("customer_id",
                                Bigint {},
                                { .tableName = "customers", .columnName = "id", .onDelete = SqlForeignKeyAction::Cascade })
            .Column("old_name", Varchar { .size = 20 });
        plan.CreateTable("order_lines")
            .Column(SqlColumnDeclaration { .name = "line",
                                           .type = Integer {},
                                           .primaryKey = SqlPrimaryKeyType::MANUAL,
                                           .required = true,
                                           .primaryKeyIndex = 2 })
            .Column(SqlColumnDeclaration { .name = "order_id",
                                           .type = Integer {},
                                           .primaryKey = SqlPrimaryKeyType::MANUAL,
                                           .required = true,
                                           .primaryKeyIndex = 1 })
            .Column("amount", Integer {});
        plan.CreateTable("shipments")
            .PrimaryKey("id", Integer {})
            .Column("order_id", Integer {})
            .Column("line", Integer {})
            .ForeignKey({ "order_id", "line" }, "order_lines", { "order_id", "line" });
        plan.CreateIndex("idx_lines", "order_lines", { "amount", "line" });
    });
    auto const alter = Migration<20260101000002>("alter", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("orders").AddColumn("note", Varchar { .size = 10 }).AddIndex("note");
        plan.AlterTable("orders").AlterColumn("note", Varchar { .size = 30 }, SqlNullable::Null);
        plan.AlterTable("orders").RenameColumn("old_name", "new_name");
        plan.AlterTable("order_lines").AddForeignKey("order_id", { .tableName = "orders", .columnName = "id" });
        plan.AlterTable("customers").RenameTo("clients");
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 2);

    auto const comparison = Manager().CompareWithDatabase();
    INFO(Listed(comparison.differences));
    CHECK(comparison.differences.empty());
    CHECK(comparison.comparedMigrationCount == 2);
}

TEST_CASE_METHOD(SchemaComparisonFixture, "CompareWithDatabase: finds what was changed by hand", "[SqlMigration][diff]")
{
    auto const create = Migration<20260101000001>("create", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("groups").PrimaryKey("id", Integer {});
        plan.CreateTable("users")
            .PrimaryKey("id", Integer {})
            .Column("name", Varchar { .size = 50 })
            .Column("age", Integer {})
            .Column("group_id", Integer {});
        plan.CreateTable("logs").PrimaryKey("id", Integer {});
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    REQUIRE(Manager().CompareWithDatabase().differences.empty());

    Change(SqlDropTablePlan { .schemaName = {}, .tableName = "users" });
    Change(SqlDropTablePlan { .schemaName = {}, .tableName = "logs" });
    Change(SqlCreateTablePlan {
        .schemaName = {},
        .tableName = "users",
        .columns = {
            { .name = "id", .type = Integer {}, .primaryKey = SqlPrimaryKeyType::MANUAL, .required = true },
            { .name = "name", .type = Varchar { .size = 80 }, .required = true, .defaultValue = "'x'" },
            { .name = "group_id",
              .type = Integer {},
              .foreignKey = SqlForeignKeyReferenceDefinition { .tableName = "groups",
                                                               .columnName = "id",
                                                               .onDelete = SqlForeignKeyAction::Cascade } },
            { .name = "note", .type = Integer {} },
        },
        .foreignKeys = {},
    });
    Change(SqlCreateIndexPlan {
        .schemaName = {}, .indexName = "by_hand", .tableName = "users", .columns = { "note", "id" }, .unique = true });
    Change(SqlCreateTablePlan {
        .schemaName = {}, .tableName = "extra", .columns = { { .name = "id", .type = Integer {} } }, .foreignKeys = {} });

    auto const differences = Manager().CompareWithDatabase().differences;
    INFO(Listed(differences));
    REQUIRE(differences.size() == 7);

    CHECK(Only(differences, Kind::OnlyInDatabase, Part::Table).table.table == "extra");
    CHECK(Only(differences, Kind::OnlyInMigrations, Part::Table).table.table == "logs");

    auto const& changed = Only(differences, Kind::Changed, Part::Column);
    CHECK(changed.table.table == "users");
    CHECK(changed.column == "name");
    CHECK(changed.declared == "VARCHAR(50)");
    CHECK(changed.existing.starts_with("VARCHAR(80) NOT NULL DEFAULT "));

    auto const& added = Only(differences, Kind::OnlyInDatabase, Part::Column);
    CHECK(added.column == "note");
    CHECK(added.declared.empty());
    CHECK(added.existing == "INTEGER");
    CHECK(Only(differences, Kind::OnlyInMigrations, Part::Column).column == "age");

    CHECK(Only(differences, Kind::OnlyInDatabase, Part::Index).existing == "UNIQUE (note, id)");
    CHECK(Only(differences, Kind::OnlyInDatabase, Part::ForeignKey).existing
          == "(group_id) -> groups(id) ON DELETE CASCADE");
}

TEST_CASE_METHOD(SchemaComparisonFixture, "CompareWithDatabase: finds another primary key", "[SqlMigration][diff]")
{
    auto const create = Migration<20260101000001>("create", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("keyed").PrimaryKey("a", Integer {}).RequiredColumn("b", Integer {});
    });
    Manager().CreateMigrationHistory();
    Manager().MarkMigrationAsApplied(create);
    Execute(R"(CREATE TABLE "keyed" ("a" INTEGER NOT NULL, "b" INTEGER NOT NULL, PRIMARY KEY ("b", "a")))");

    auto const differences = Manager().CompareWithDatabase().differences;
    INFO(Listed(differences));
    REQUIRE(differences.size() == 1);
    CHECK(differences.front().part == Part::PrimaryKey);
    CHECK(differences.front().kind == Kind::Changed);
    CHECK(differences.front().declared == "(a)");
    CHECK(differences.front().existing == "(b, a)");
}

TEST_CASE_METHOD(SchemaComparisonFixture,
                 "CompareWithDatabase: compares the applied migrations only, and changes nothing",
                 "[SqlMigration][diff]")
{
    auto const first = Migration<20260101000001>("first", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("first").PrimaryKey("id", Integer {});
        plan.RawSql(R"(CREATE TABLE "raw" ("id" INTEGER))");
    });

    // Without a migration history: everything is pending, and the comparison does not create the history.
    auto const before = Manager().CompareWithDatabase();
    CHECK(before.differences.empty());
    CHECK(before.comparedMigrationCount == 0);
    CHECK(before.pendingMigrations == std::vector { MigrationTimestamp { 20260101000001 } });
    auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
    CHECK(SqlSchema::ReadAllTables(stmt, "", "").empty());

    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    auto const second = Migration<20260101000002>(
        "second", [](SqlMigrationQueryBuilder& plan) { plan.CreateTable("second").PrimaryKey("id", Integer {}); });
    auto const after = Manager().CompareWithDatabase();
    INFO(Listed(after.differences));
    CHECK(after.pendingMigrations == std::vector { MigrationTimestamp { 20260101000002 } });
    CHECK(after.rawSqlMigrations == std::vector { MigrationTimestamp { 20260101000001 } });
    // Only the database tells of a table that raw SQL made.
    REQUIRE(after.differences.size() == 1);
    CHECK(Only(after.differences, Kind::OnlyInDatabase, Part::Table).table.table == "raw");

    Manager().RemoveMigration(&first);
    auto const unregistered = Manager().CompareWithDatabase();
    CHECK(unregistered.unregisteredMigrations == std::vector { MigrationTimestamp { 20260101000001 } });
    CHECK(unregistered.differences.size() == 2);
}

TEST_CASE("CompareSchema: leaves out the tables of schemas no migration uses", "[SqlMigration][diff]")
{
    auto const fold =
        Declared({ { .catalog = {}, .schema = {}, .table = "a" }, { .catalog = {}, .schema = "sales", .table = "b" } });
    auto const live = SqlSchema::TableList {
        LiveTable("public", "a"),    LiveTable("sales", "b"), LiveTable("public", "extra"),
        LiveTable("sales", "extra"), LiveTable("other", "c"),
    };
    auto const comparison = Compare(fold, live, { "public" });
    INFO(Listed(comparison.differences));
    REQUIRE(comparison.differences.size() == 2);
    CHECK(comparison.differences[0].table.schema == "public");
    CHECK(comparison.differences[1].table.schema == "sales");
    CHECK(comparison.ignoredSchemas == std::vector<std::string> { "other" });
}

TEST_CASE("CompareSchema: refuses a declared name that several schemas hold", "[SqlMigration][diff]")
{
    auto const fold = Declared({ { .catalog = {}, .schema = {}, .table = "a" } });
    auto const live = SqlSchema::TableList { LiveTable("one", "a"), LiveTable("two", "a") };
    CHECK_THROWS_MATCHES(
        Compare(fold, live, { "public" }),
        std::runtime_error,
        Catch::Matchers::MessageMatches(Catch::Matchers::ContainsSubstring("the schemas one, two each hold one")));
}

TEST_CASE("CompareSchema: a foreign key to another schema names it", "[SqlMigration][diff]")
{
    auto fold =
        Declared({ { .catalog = {}, .schema = {}, .table = "a" }, { .catalog = {}, .schema = "sales", .table = "b" } });
    fold.tables.begin()->second.columns.front().foreignKey =
        SqlForeignKeyReferenceDefinition { .tableName = "b", .columnName = "id", .schemaName = "sales" };
    auto const live = SqlSchema::TableList { LiveTable("public", "a"), LiveTable("sales", "b") };
    auto const differences = Compare(fold, live, { "public" }).differences;
    INFO(Listed(differences));
    REQUIRE(differences.size() == 1);
    CHECK(differences.front().kind == Kind::OnlyInMigrations);
    CHECK(differences.front().declared == "(id) -> sales.b(id)");
}

TEST_CASE("CompareSchema: a declared schema does not count where the database has none", "[SqlMigration][diff]")
{
    auto fold =
        Declared({ { .catalog = {}, .schema = "sales", .table = "a" }, { .catalog = {}, .schema = "sales", .table = "b" } });
    fold.tables.begin()->second.columns.front().foreignKey =
        SqlForeignKeyReferenceDefinition { .tableName = "b", .columnName = "id" };
    auto live = SqlSchema::TableList { LiveTable("", "A"), LiveTable("", "b") };
    live.front().foreignKeys = {
        { .foreignKey = { .table = { .catalog = {}, .schema = {}, .table = "A" }, .columns = { "id" } },
          .primaryKey = { .table = { .catalog = {}, .schema = {}, .table = "b" }, .columns = { "id" } } }
    };
    for (auto& table: live)
        table.columns.front().dialectDependantTypeString = "integer";
    auto const differences = Compare(fold, live, {}, SqlQueryFormatter::Sqlite()).differences;
    INFO(Listed(differences));
    CHECK(differences.empty());
}

TEST_CASE("CreatedColumnType: the integer type of a column that counts itself up", "[SqlQueryFormatter]")
{
    auto const counting = [](SqlColumnTypeDefinition type) {
        return SqlColumnDeclaration { .name = "id", .type = type, .primaryKey = SqlPrimaryKeyType::AUTO_INCREMENT };
    };
    CHECK(SqlQueryFormatter::Sqlite().CreatedColumnType(counting(Bigint {})) == "INTEGER");
    CHECK(SqlQueryFormatter::SqlServer().CreatedColumnType(counting(Bigint {})) == "BIGINT");
    auto const& postgres = SqlQueryFormatter::PostgrSQL();
    CHECK(postgres.CreatedColumnType(counting(Bigint {})) == "BIGINT");
    CHECK(postgres.CreatedColumnType(counting(Tinyint {})) == "SMALLINT");
    CHECK(postgres.CreatedColumnType(counting(Varchar { .size = 5 })) == "INTEGER");
    CHECK(postgres.CreatedColumnType(
              { .name = "n", .type = Decimal { .precision = 18, .scale = 0 }, .identity = SqlIdentityDefinition {} })
          == "BIGINT");
}

// Finding 6 of #743
TEST_CASE("CompareSchema: a default that PostgreSQL converted is the declared one", "[SqlMigration][diff]")
{
    auto const isSame = [](SqlColumnTypeDefinition const& type, std::string const& declared, std::string const& existing) {
        CAPTURE(declared, existing);
        auto fold = Declared({ { .catalog = {}, .schema = {}, .table = "a" } });
        auto& column = fold.tables.begin()->second.columns.front();
        column.type = type;
        column.defaultValue = declared;
        auto live = SqlSchema::TableList { LiveTable("public", "a") };
        live.front().columns.front().type = type;
        live.front().columns.front().defaultValue = existing;
        return Compare(fold, live, { "public" }).differences.empty();
    };
    auto const decimal = Decimal { .precision = 12, .scale = 4 };
    CHECK(isSame(decimal, "1.50", "1.5000::numeric(12,4)"));
    CHECK(isSame(decimal, "-0.50", "'-0.5000'::numeric"));
    CHECK(isSame(decimal, "0", "0.0000"));
    CHECK(isSame(decimal, "+7", "7.0000"));
    CHECK(isSame(decimal, "009.99995", "10.0000"));
    CHECK_FALSE(isSame(decimal, "1.50", "1.5001"));
    CHECK_FALSE(isSame(decimal, "10", "1"));
    CHECK_FALSE(isSame(decimal, "-1", "1"));
    CHECK(isSame(Decimal {}, "1.50", "1.5"));
    CHECK_FALSE(isSame(Decimal {}, "1.51", "1.5"));
    CHECK(isSame(Integer {}, "1.50", "2"));
    CHECK(isSame(Integer {}, "-1.5", "'-2'::integer"));
    CHECK(isSame(Integer {}, "0.4", "0"));
    CHECK_FALSE(isSame(Integer {}, "100", "1"));
    CHECK(isSame(Real { .precision = 24 }, "1.50", "'1.5'::real"));
    CHECK_FALSE(isSame(Real { .precision = 24 }, "1.50", "'1.25'::real"));
    CHECK(isSame(DateTime {}, "'2024-05-06'", "'2024-05-06 00:00:00'::timestamp without time zone"));
    CHECK_FALSE(isSame(DateTime {}, "'2024-05-06'", "'2024-05-06 01:00:00'::timestamp without time zone"));
    CHECK(isSame(Guid {}, "'6F9619FF-8B86-D011-B42D-00C04FC964FF'", "'6f9619ff-8b86-d011-b42d-00c04fc964ff'::uuid"));
    CHECK_FALSE(isSame(Varchar { 5 }, "'A'", "'a'::character varying"));
}
