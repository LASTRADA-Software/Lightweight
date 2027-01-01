// SPDX-License-Identifier: Apache-2.0
//
// Tests for MigrationManager::PlanDatabaseChanges, the steps behind `dbtool generate`.

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SchemaComparison.hpp>
#include <Lightweight/SqlMigration.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_range_equals.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <functional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace Lightweight;
using namespace Lightweight::SqlColumnTypeDefinitions;
using namespace Lightweight::SqlMigration;

namespace
{

using DatabaseChanges = MigrationManager::DatabaseChanges;

/// A migration that runs steps planned earlier.
class PlannedMigration final: public MigrationBase
{
  public:
    PlannedMigration(MigrationTimestamp timestamp, std::vector<SqlMigrationPlanElement> steps):
        MigrationBase { timestamp, "planned" },
        _steps { std::move(steps) }
    {
    }

    void Up(SqlMigrationQueryBuilder& plan) const override
    {
        // The builder has no way in for finished steps, so every step is declared as generated code declares it.
        for (auto const& step: _steps)
            std::visit([&plan](auto const& element) { Declare(plan, element); }, step);
    }

    void Down(SqlMigrationQueryBuilder& /*plan*/) const override {}

  private:
    static void Declare(SqlMigrationQueryBuilder& plan, SqlCreateTablePlan const& step)
    {
        auto table = plan.WithSchema(step.schemaName).CreateTable(step.tableName);
        for (auto const& column: step.columns)
            table.Column(column);
    }

    static void Declare(SqlMigrationQueryBuilder& plan, SqlDropTablePlan const& step)
    {
        plan.WithSchema(step.schemaName).DropTable(step.tableName);
    }

    static void Declare(SqlMigrationQueryBuilder& plan, SqlCreateIndexPlan const& step)
    {
        plan.WithSchema(step.schemaName).CreateIndex(step.indexName, step.tableName, step.columns, step.unique);
    }

    static void Declare(SqlMigrationQueryBuilder& plan, SqlAlterTablePlan const& step)
    {
        auto const isNamedDrop = [](SqlAlterTableCommand const& command) {
            auto const* const drop = std::get_if<SqlAlterTableCommands::DropIndex>(&command);
            return drop && !drop->indexName.empty();
        };
        if (std::ranges::all_of(step.commands, isNamedDrop))
        {
            for (auto const& command: step.commands)
                plan.WithSchema(step.schemaName)
                    .DropIndex(std::get<SqlAlterTableCommands::DropIndex>(command).indexName, step.tableName);
            return;
        }
        auto table = plan.WithSchema(step.schemaName).AlterTable(step.tableName);
        for (auto const& command: step.commands)
            std::visit([&table](auto const& alteration) { Declare(table, alteration); }, command);
    }

    template <typename Element>
    static void Declare(SqlMigrationQueryBuilder& /*plan*/, Element const& /*step*/)
    {
        FAIL("unexpected step");
    }

    static void Declare(SqlAlterTableQueryBuilder& table, SqlAlterTableCommands::AddColumn const& add)
    {
        if (add.nullable == SqlNullable::Null)
            table.AddNotRequiredColumn(add.columnName, add.columnType);
        else
            table.AddColumn(add.columnName, add.columnType);
    }

    static void Declare(SqlAlterTableQueryBuilder& table, SqlAlterTableCommands::AlterColumn const& alter)
    {
        table.AlterColumn(alter.columnName, alter.columnType, alter.nullable);
    }

    static void Declare(SqlAlterTableQueryBuilder& table, SqlAlterTableCommands::DropColumn const& drop)
    {
        table.DropColumn(drop.columnName);
    }

    static void Declare(SqlAlterTableQueryBuilder& table, SqlAlterTableCommands::DropIndex const& drop)
    {
        table.DropIndex(drop.columnName);
    }

    static void Declare(SqlAlterTableQueryBuilder& table, SqlAlterTableCommands::DropForeignKey const& drop)
    {
        table.DropForeignKey(drop.columnName);
    }

    static void Declare(SqlAlterTableQueryBuilder& table, SqlAlterTableCommands::AddForeignKey const& add)
    {
        table.AddForeignKey(add.columnName, add.referencedColumn);
    }

    static void Declare(SqlAlterTableQueryBuilder& table, SqlAlterTableCommands::AddCompositeForeignKey const& add)
    {
        table.AddCompositeForeignKey(add.columns, add.referencedTableName, add.referencedColumns);
    }

    template <typename Command>
    static void Declare(SqlAlterTableQueryBuilder& /*table*/, Command const& /*command*/)
    {
        FAIL("unexpected command");
    }

    std::vector<SqlMigrationPlanElement> _steps;
};

class SchemaChangeStepsFixture: public SqlTestFixture
{
  public:
    SchemaChangeStepsFixture()
    {
        Manager().RemoveAllMigrations();
        Manager().RemoveAllReleases();
    }
    ~SchemaChangeStepsFixture() override
    {
        Manager().RemoveAllMigrations();
        Manager().CloseDataMapper();
    }
    SchemaChangeStepsFixture(SchemaChangeStepsFixture const&) = delete;
    SchemaChangeStepsFixture(SchemaChangeStepsFixture&&) = delete;
    SchemaChangeStepsFixture& operator=(SchemaChangeStepsFixture const&) = delete;
    SchemaChangeStepsFixture& operator=(SchemaChangeStepsFixture&&) = delete;

    static MigrationManager& Manager()
    {
        return MigrationManager::GetInstance();
    }

    static SqlQueryFormatter const& Formatter()
    {
        return Manager().GetDataMapper().Connection().QueryFormatter();
    }

    /// Changes the database, then checks that the planned steps declare the change: marked as applied in this database,
    /// they leave no difference, and neither do they in a new database that runs every migration.
    static DatabaseChanges PlanAndReplay(std::function<void(SqlMigrationQueryBuilder&)> const& declared,
                                         std::function<void(SqlMigrationQueryBuilder&)> const& byHand)
    {
        auto const create = Migration<20260101000001>("declared", declared);
        REQUIRE(Manager().ApplyPendingMigrations() == 1);

        // Runs as a migration, for what needs more than its SQL on SQLite, and is forgotten.
        {
            auto const change = Migration<20260101000002>("by hand", byHand);
            REQUIRE(Manager().ApplyPendingMigrations() == 1);
        }
        Execute(R"(DELETE FROM "schema_migrations" WHERE "version" = 20260101000002)");

        auto changes = Manager().PlanDatabaseChanges();
        REQUIRE(!changes.steps.empty());
        auto const planned = PlannedMigration { MigrationTimestamp { 20260101000003 }, changes.steps };
        Manager().MarkMigrationAsApplied(planned);
        CheckNoDifferences("in the changed database");

        (void) Manager().HardReset();
        Manager().CreateMigrationHistory();
        REQUIRE(Manager().ApplyPendingMigrations() == 2);
        CheckNoDifferences("in a new database");
        return changes;
    }

  private:
    static void Execute(std::string_view sql)
    {
        auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
        (void) stmt.ExecuteDirect(sql);
    }

    static void CheckNoDifferences(std::string_view where)
    {
        for (auto const& difference: Manager().CompareWithDatabase().differences)
        {
            INFO(where);
            INFO(difference.table.table << '.' << difference.column);
            INFO("declared: " << difference.declared);
            INFO("existing: " << difference.existing);
            CHECK(false);
        }
    }
};

/// The names of the tables the steps create, in order.
std::vector<std::string> CreatedTables(std::vector<SqlMigrationPlanElement> const& steps)
{
    auto names = std::vector<std::string> {};
    for (auto const& step: steps)
        if (auto const* create = std::get_if<SqlCreateTablePlan>(&step))
            names.push_back(create->tableName);
    return names;
}

bool Mentions(std::vector<std::string> const& sentences, std::string_view text)
{
    return std::ranges::any_of(sentences, [&](std::string const& sentence) { return sentence.contains(text); });
}

/// Plans without a database, as PostgreSQL has it.
DatabaseChanges Plan(MigrationManager::PlanFoldingResult const& fold, SqlSchema::TableList const& liveTables)
{
    auto const& formatter = SqlQueryFormatter::PostgrSQL();
    auto const index = Lightweight::detail::LiveSchemaIndex {
        liveTables, fold, formatter.IdentifiersAreCaseInsensitive(), std::vector<std::string> { "public" }
    };
    return Lightweight::detail::PlanSchemaChanges(fold, liveTables, index, formatter);
}

SqlSchema::Column LiveColumn(std::string name)
{
    auto column = SqlSchema::Column {};
    column.name = std::move(name);
    column.type = Integer {};
    return column;
}

SqlSchema::ForeignKeyConstraint LiveKey(SqlSchema::FullyQualifiedTableName from,
                                        std::vector<std::string> columns,
                                        SqlSchema::FullyQualifiedTableName to,
                                        std::vector<std::string> referencedColumns)
{
    return { .foreignKey = { .table = std::move(from), .columns = std::move(columns) },
             .primaryKey = { .table = std::move(to), .columns = std::move(referencedColumns) } };
}

} // namespace

TEST_CASE_METHOD(SchemaChangeStepsFixture,
                 "PlanDatabaseChanges: nothing to do without a difference",
                 "[SqlMigration][generate]")
{
    auto const create = Migration<20260101000001>(
        "create", [](SqlMigrationQueryBuilder& plan) { plan.CreateTable("users").PrimaryKey("id", Integer {}); });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);

    auto const changes = Manager().PlanDatabaseChanges();
    CHECK(changes.steps.empty());
    CHECK(changes.byHand.empty());
}

TEST_CASE_METHOD(SchemaChangeStepsFixture, "PlanDatabaseChanges: altered tables", "[SqlMigration][generate]")
{
    auto const changes = PlanAndReplay(
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("groups").PrimaryKey("id", Integer {});
            plan.CreateTable("users")
                .PrimaryKey("id", Integer {})
                .Column("name", Varchar { .size = 50 })
                .Column("email", Varchar { .size = 50 })
                .Index()
                .Column("nick", Varchar { .size = 20 })
                .Column("old_group", Integer {})
                .Column("group_id", Integer {});
            plan.AlterTable("users").AddForeignKey("old_group", { .tableName = "groups", .columnName = "id" });
        },
        [](SqlMigrationQueryBuilder& plan) {
            plan.AlterTable("users").DropForeignKey("old_group");
            plan.AlterTable("users")
                .AlterColumn("name", Varchar { .size = 80 }, SqlNullable::NotNull)
                .AddNotRequiredColumn("note", NVarchar { .size = 30 })
                .DropIndex("email")
                .DropColumn("nick")
                .AddUniqueIndex("name")
                .AddForeignKey("group_id",
                               { .tableName = "groups", .columnName = "id", .onDelete = SqlForeignKeyAction::Cascade });
            plan.CreateIndex("idx_users_by_group", "users", { "group_id", "name" });
        });
    CHECK(Mentions(changes.byHand, "RenameColumn"));
}

TEST_CASE_METHOD(SchemaChangeStepsFixture, "PlanDatabaseChanges: created and dropped tables", "[SqlMigration][generate]")
{
    auto const changes = PlanAndReplay(
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("kept").PrimaryKey("id", Integer {});
            plan.CreateTable("gone").PrimaryKey("id", Integer {});
            plan.CreateTable("gone_too")
                .PrimaryKey("id", Integer {})
                .ForeignKey("gone_id", Integer {}, { .tableName = "gone", .columnName = "id" });
        },
        [](SqlMigrationQueryBuilder& plan) {
            plan.DropTable("gone_too").DropTable("gone");
            // The catalog lists the tables by name, so "a_line" comes before the tables it refers to.
            plan.CreateTable("z_order")
                .PrimaryKeyWithAutoIncrement("id", Bigint {})
                .Column(SqlColumnDeclaration { .name = "state", .type = Varchar { .size = 10 }, .defaultValue = "'new'" })
                .Column(SqlColumnDeclaration { .name = "made", .type = DateTime {}, .defaultValue = "CURRENT_TIMESTAMP" })
                .RequiredColumn("code", Varchar { .size = 10 })
                .Unique()
                .Column("price", Decimal { .precision = 10, .scale = 2 })
                .Index();
            plan.CreateTable("a_line")
                .Column(SqlColumnDeclaration { .name = "line",
                                               .type = Integer {},
                                               .primaryKey = SqlPrimaryKeyType::MANUAL,
                                               .required = true,
                                               .primaryKeyIndex = 2 })
                .Column(SqlColumnDeclaration {
                    .name = "order_id",
                    .type = Bigint {},
                    .primaryKey = SqlPrimaryKeyType::MANUAL,
                    .foreignKey = SqlForeignKeyReferenceDefinition { .tableName = "z_order",
                                                                     .columnName = "id",
                                                                     .onDelete = SqlForeignKeyAction::Cascade },
                    .required = true,
                    .primaryKeyIndex = 1 })
                .Column("parent_id", Integer {})
                .ForeignKey("kept_id", Integer {}, { .tableName = "kept", .columnName = "id" });
            plan.CreateTable("b_part")
                .PrimaryKey("id", Integer {})
                .Column("order_id", Bigint {})
                .Column("line", Integer {})
                .ForeignKey({ "order_id", "line" }, "a_line", { "order_id", "line" });
        });
    CHECK_THAT(CreatedTables(changes.steps),
               Catch::Matchers::RangeEquals(std::vector<std::string> { "z_order", "a_line", "b_part" }));
    CHECK(Mentions(changes.byHand, "RenameTo"));
    auto const order = std::ranges::find_if(changes.steps, [](SqlMigrationPlanElement const& step) {
        auto const* const create = std::get_if<SqlCreateTablePlan>(&step);
        return create && create->tableName == "z_order";
    });
    REQUIRE(order != changes.steps.end());
    CHECK(std::get<SqlCreateTablePlan>(*order).columns.front().primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT);
}

TEST_CASE_METHOD(SchemaChangeStepsFixture,
                 "PlanDatabaseChanges: every column type is reproduced",
                 "[SqlMigration][generate]")
{
    (void) PlanAndReplay([](SqlMigrationQueryBuilder& plan) { plan.CreateTable("kept").PrimaryKey("id", Integer {}); },
                         [](SqlMigrationQueryBuilder& plan) {
                             plan.CreateTable("types")
                                 .PrimaryKey("id", Guid {})
                                 .Column("c_bigint", Bigint {})
                                 .Column("c_binary", Binary { 20 })
                                 .Column("c_bool", Bool {})
                                 .Column("c_char", Char { 5 })
                                 .Column("c_date", Date {})
                                 .Column("c_datetime", DateTime {})
                                 .Column("c_decimal", Decimal { .precision = 12, .scale = 3 })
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
                                 .Column("c_varchar", Varchar { .size = 80 })
                                 .Column("c_varchar_long", Varchar { .size = 9000 });
                         });
}

TEST_CASE("PlanSchemaChanges: tables that refer to each other get their keys afterwards", "[SqlMigration][generate]")
{
    auto const a = SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = "public", .table = "a" };
    auto const b = SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = "public", .table = "b" };
    auto const changes =
        Plan({},
             { { .schema = "public",
                 .name = "a",
                 .columns = { LiveColumn("id"), LiveColumn("b_id") },
                 .foreignKeys = { LiveKey(a, { "b_id" }, b, { "id" }), LiveKey(a, { "id" }, a, { "id" }) } },
               { .schema = "public",
                 .name = "b",
                 .columns = { LiveColumn("id"), LiveColumn("a_id") },
                 .foreignKeys = { LiveKey(b, { "a_id" }, a, { "id" }) } } });

    REQUIRE(changes.steps.size() == 3);
    auto const& first = std::get<SqlCreateTablePlan>(changes.steps[0]);
    CHECK(first.schemaName.empty()); // unqualified names lead to "public"
    CHECK(first.columns[0].foreignKey.has_value());
    CHECK(!first.columns[1].foreignKey.has_value());
    CHECK(std::get<SqlCreateTablePlan>(changes.steps[1]).columns[1].foreignKey.has_value());
    auto const& last = std::get<SqlAlterTablePlan>(changes.steps[2]);
    CHECK(last.tableName == "a");
    REQUIRE(last.commands.size() == 1);
    auto const& key = std::get<SqlAlterTableCommands::AddForeignKey>(last.commands[0]);
    CHECK(key.columnName == "b_id");
    CHECK(key.referencedColumn.tableName == "b");
    CHECK(key.referencedColumn.schemaName.empty());
}

TEST_CASE("PlanSchemaChanges: schemas are named where unqualified names do not lead to them", "[SqlMigration][generate]")
{
    auto const other = SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = "other", .table = "known" };
    auto const fresh = SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = "public", .table = "fresh" };
    auto fold = MigrationManager::PlanFoldingResult {};
    fold.creationOrder = { other };
    fold.tables[other].columns = { SqlColumnDeclaration { .name = "id", .type = Integer {} } };
    auto const changes = Plan(fold,
                              { { .schema = "other", .name = "known", .columns = { LiveColumn("id"), LiveColumn("more") } },
                                { .schema = "public",
                                  .name = "fresh",
                                  .columns = { LiveColumn("known_id") },
                                  .foreignKeys = { LiveKey(fresh, { "known_id" }, other, { "id" }) } } });

    REQUIRE(changes.steps.size() == 2);
    auto const& create = std::get<SqlCreateTablePlan>(changes.steps[0]);
    CHECK(create.schemaName.empty());
    REQUIRE(create.columns.at(0).foreignKey.has_value());
    CHECK(create.columns.at(0).foreignKey.value_or(SqlForeignKeyReferenceDefinition {}).schemaName == "other");
    CHECK(std::get<SqlAlterTablePlan>(changes.steps[1]).schemaName == "other");
}

TEST_CASE("PlanSchemaChanges: what the builders cannot express is left to the user", "[SqlMigration][generate]")
{
    auto const name = SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = {}, .table = "t" };
    auto fold = MigrationManager::PlanFoldingResult {};
    fold.creationOrder = { name };
    fold.tables[name].columns = {
        SqlColumnDeclaration { .name = "a", .type = Integer {}, .defaultValue = "1" },
        SqlColumnDeclaration { .name = "b", .type = Integer {}, .unique = true },
        SqlColumnDeclaration { .name = "gone", .type = Integer {} },
    };
    fold.tables[name].compositeForeignKeys = {
        { .columns = { "a", "b" }, .referencedTableName = "u", .referencedColumns = { "x", "y" } }
    };
    fold.indexes = {
        { .schemaName = {}, .indexName = "idx_named", .tableName = "t", .columns = { "a" } },
        { .schemaName = {}, .indexName = "idx_goes_along", .tableName = "t", .columns = { "a", "gone" } },
    };

    auto a = LiveColumn("a");
    a.defaultValue = "2";
    auto fresh = LiveColumn("fresh");
    fresh.defaultValue = "7";
    fresh.isNullable = false;
    auto cascading = LiveKey({ .catalog = {}, .schema = "public", .table = "t" },
                             { "a", "b" },
                             { .catalog = {}, .schema = "public", .table = "v" },
                             { "x", "y" });
    cascading.onDelete = SqlForeignKeyAction::Cascade;
    auto const changes =
        Plan(fold,
             { { .schema = "public",
                 .name = "t",
                 .columns = { a, LiveColumn("b"), fresh },
                 .foreignKeys = { cascading },
                 .primaryKeys = { "a" },
                 .indexes = { { .name = "partial", .columns = { "b" }, .isPartial = true },
                              { .name = "falling", .columns = { "b" }, .descendingColumns = { "b" } } } } });

    CHECK(Mentions(changes.byHand, "t: the default of the column a is now 2"));
    CHECK(Mentions(changes.byHand, "t: the primary key is now (a)"));
    CHECK(Mentions(changes.byHand, "t: the new column fresh has the default 7"));
    CHECK(Mentions(changes.byHand, "t: the new column fresh is NOT NULL"));
    CHECK(Mentions(changes.byHand, "t: the UNIQUE constraint on (b) is gone"));
    CHECK(!Mentions(changes.byHand, "idx_named"));
    CHECK(!Mentions(changes.byHand, "idx_goes_along"));
    CHECK(Mentions(changes.byHand, "t: the new index partial on (b) covers some of the rows only"));
    CHECK(Mentions(changes.byHand, "t: the new index falling on (b) has descending columns"));
    CHECK(Mentions(changes.byHand, "t: the new foreign key (a, b) -> v(x, y) has ON DELETE or ON UPDATE actions"));
    CHECK(Mentions(changes.byHand, "t: the foreign key on (a, b) to u is gone"));
    CHECK(changes.steps.size() == 3); // drops "idx_named" and "gone", and adds "fresh"
}

// ------------------------------------------------------------------------------------------------ issue #741

// Finding 29 of #741
TEST_CASE_METHOD(SchemaChangeStepsFixture, "PlanDatabaseChanges: a named index is dropped", "[SqlMigration][generate]")
{
    auto const changes = PlanAndReplay(
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("users").PrimaryKey("id", Integer {}).Column("a", Integer {}).Column("b", Integer {});
            plan.CreateIndex("by_both", "users", { "a", "b" });
        },
        [](SqlMigrationQueryBuilder& plan) { plan.DropIndex("by_both", "users"); });
    CHECK(changes.byHand.empty());
}

// Finding 15 of #741
TEST_CASE_METHOD(SchemaChangeStepsFixture,
                 "PlanDatabaseChanges: PostgreSQL's special indexes are noted",
                 "[SqlMigration][generate]")
{
    if (Manager().GetDataMapper().Connection().ServerType() != SqlServerType::POSTGRESQL)
        SKIP("The other databases have no such indexes, or report them otherwise");
    auto const create = Migration<20260101000001>("create", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("t").PrimaryKey("id", Integer {}).Column("a", Integer {}).Column("s", Varchar { .size = 20 });
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
    for (auto const* const sql: { R"(CREATE INDEX "plain" ON "t" ("a"))",
                                  R"(CREATE INDEX "hashed" ON "t" USING hash ("a"))",
                                  R"(CREATE INDEX "including" ON "t" ("a") INCLUDE ("s"))",
                                  R"(CREATE INDEX "nulls" ON "t" ("a" NULLS FIRST))",
                                  R"(CREATE INDEX "pattern" ON "t" ("s" varchar_pattern_ops))",
                                  R"(CREATE INDEX "expression" ON "t" ((lower("s"))))" })
        (void) stmt.ExecuteDirect(sql);

    auto const changes = Manager().PlanDatabaseChanges();
    CHECK(changes.steps.size() == 1); // the plain one, which none of the others stands for
    for (auto const* const text: { "hashed on (a) is a hash index",
                                   "has INCLUDE columns",
                                   "puts its NULLs elsewhere",
                                   "has an operator class",
                                   "is on an expression" })
    {
        CAPTURE(text);
        CHECK(Mentions(changes.byHand, text));
    }
    CHECK_FALSE(Mentions(changes.byHand, "covers some of the rows"));
}

// Finding 7, 19 and 24 of #741
TEST_CASE_METHOD(SchemaChangeStepsFixture,
                 "PlanDatabaseChanges: SQLite types of any spelling are known after they were marked as applied",
                 "[SqlMigration][generate]")
{
    if (Manager().GetDataMapper().Connection().ServerType() != SqlServerType::SQLITE)
        SKIP("The types of the other databases have one spelling");
    Manager().CreateMigrationHistory();
    auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
    (void) stmt.ExecuteDirect(
        R"(CREATE TABLE "t" ("id" INTEGER PRIMARY KEY AUTOINCREMENT, "a" INT, "b" DOUBLE, "c" DOUBLE PRECISION, "d" FLOAT,
           "e" NUMERIC(10,2), "f" NUMERIC, "g" VARCHAR, "h" CHARACTER(20), "i" CLOB, "j"))");
    auto const hasFullText =
        stmt.ExecuteDirectScalar<int>("SELECT sqlite_compileoption_used('ENABLE_FTS5')").value_or(0) != 0;
    if (hasFullText)
        (void) stmt.ExecuteDirect(R"(CREATE VIRTUAL TABLE "ft" USING fts5(body))");

    auto const changes = Manager().PlanDatabaseChanges();
    if (hasFullText)
        (void) stmt.ExecuteDirect(R"(DROP TABLE "ft")");
    REQUIRE(CreatedTables(changes.steps) == std::vector { std::string { "t" } });
    CHECK(Mentions(changes.byHand, "virtual") == hasFullText);
    auto const& columns = std::get<SqlCreateTablePlan>(changes.steps.front()).columns;
    CHECK(columns.at(0).primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT);
    CHECK(std::holds_alternative<Decimal>(columns.at(6).type));

    auto const planned = PlannedMigration { MigrationTimestamp { 20260101000003 }, changes.steps };
    Manager().MarkMigrationAsApplied(planned);
    for (auto const& difference: Manager().CompareWithDatabase().differences)
        FAIL_CHECK(difference.column << ": declared " << difference.declared << ", existing " << difference.existing);
}

// Finding 47 of #741
TEST_CASE_METHOD(SchemaChangeStepsFixture,
                 "PlanDatabaseChanges: the time a column with a time zone defaults to keeps its zone",
                 "[SqlMigration][generate]")
{
    auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
    auto const server = stmt.Connection().ServerType();
    if (server == SqlServerType::SQLITE)
        SKIP("SQLite has no time zones");
    Manager().CreateMigrationHistory();
    (void) stmt.ExecuteDirect(
        server == SqlServerType::MICROSOFT_SQL
            ? R"(CREATE TABLE "t" ("id" INT PRIMARY KEY, "at" DATETIMEOFFSET DEFAULT SYSDATETIMEOFFSET()))"
            : R"(CREATE TABLE "t" ("id" INT PRIMARY KEY, "at" TIMESTAMPTZ DEFAULT now()))");
    auto const changes = Manager().PlanDatabaseChanges();
    REQUIRE(changes.steps.size() == 1);
    CHECK(std::get<SqlCreateTablePlan>(changes.steps.front()).columns.at(1).defaultValue
          == (server == SqlServerType::MICROSOFT_SQL ? "SYSDATETIMEOFFSET()" : "CURRENT_TIMESTAMP"));
}
