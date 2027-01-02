// SPDX-License-Identifier: Apache-2.0

// Regression tests for the migration findings of the bug review (#732). The number in a test's comment is the
// finding's.

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SqlMigration.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

using namespace Lightweight;
using namespace Lightweight::SqlColumnTypeDefinitions;
using namespace Lightweight::SqlMigration;
using namespace std::string_literals;

namespace
{

class MigrationRegressionFixture: public SqlTestFixture
{
  public:
    MigrationRegressionFixture()
    {
        Manager().RemoveAllMigrations();
        Manager().RemoveAllReleases();
    }
    ~MigrationRegressionFixture() override
    {
        Manager().RemoveAllMigrations();
        Manager().CloseDataMapper();
    }
    MigrationRegressionFixture(MigrationRegressionFixture const&) = delete;
    MigrationRegressionFixture(MigrationRegressionFixture&&) = delete;
    MigrationRegressionFixture& operator=(MigrationRegressionFixture const&) = delete;
    MigrationRegressionFixture& operator=(MigrationRegressionFixture&&) = delete;

    static MigrationManager& Manager()
    {
        return MigrationManager::GetInstance();
    }

    [[nodiscard]] static SqlServerType Server()
    {
        return Manager().GetDataMapper().Connection().ServerType();
    }

    static void Execute(std::string_view sql)
    {
        auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
        (void) stmt.ExecuteDirect(sql);
    }

    template <typename T = int>
    [[nodiscard]] static T Scalar(std::string_view sql)
    {
        auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
        return stmt.ExecuteDirectScalar<T>(sql).value_or(T {});
    }

    [[nodiscard]] static bool Exists(std::string_view table)
    {
        auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
        auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), "");
        return std::ranges::any_of(tables, [&](SqlSchema::Table const& t) { return t.name == table; });
    }

    /// Reads one table of the default schema.
    [[nodiscard]] static SqlSchema::Table Read(std::string_view name)
    {
        auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
        auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), "");
        auto const found = std::ranges::find(tables, name, &SqlSchema::Table::name);
        REQUIRE(found != tables.end());
        return *found;
    }
};

/// Runs migrations one after another and checks that the schema computed from them is the one of the database.
void CheckFoldIsTheDatabase(std::function<void(SqlMigrationQueryBuilder&)> const& first,
                            std::function<void(SqlMigrationQueryBuilder&)> const& second)
{
    auto const one = Migration<20260101000001>("first", first);
    auto const two = Migration<20260101000002>("second", second);
    auto& manager = MigrationManager::GetInstance();
    REQUIRE(manager.ApplyPendingMigrations() == 2);
    for (auto const& difference: manager.CompareWithDatabase().differences)
        FAIL_CHECK(std::format("{}.{} column '{}' declared '{}' existing '{}'",
                               difference.table.schema,
                               difference.table.table,
                               difference.column,
                               difference.declared,
                               difference.existing));
}

/// Renders the steps @p build plans, one string each.
template <typename Build>
[[nodiscard]] std::vector<std::string> Plan(SqlQueryFormatter const& formatter, Build const& build)
{
    auto migration = SqlQueryBuilder(formatter).Migration();
    build(migration);
    return migration.GetPlan().ToSql();
}

[[nodiscard]] std::string Joined(std::vector<std::string> const& statements)
{
    auto result = std::string {};
    for (auto const& statement: statements)
        result += statement + "\n";
    return result;
}

} // namespace

// Finding 3
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "Reverting a migration that is not applied runs nothing",
                 "[SqlMigration][regression]")
{
    auto const migration = Migration<20260101000001>(
        "scale",
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("Prices").RequiredColumn("cents", Integer {});
            plan.Insert("Prices").Set("cents", 100);
        },
        [](SqlMigrationQueryBuilder& plan) { plan.RawSql(R"(UPDATE "Prices" SET "cents" = "cents" / 10)"); });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    Manager().RevertSingleMigration(migration);
    CHECK(Scalar(R"(SELECT "cents" FROM "Prices")") == 10);
    CHECK_THROWS(Manager().RevertSingleMigration(migration));
    CHECK(Scalar(R"(SELECT "cents" FROM "Prices")") == 10);
}

// Finding 8, 95, 96
TEST_CASE("Migration steps with a schema name it where the databases expect it", "[SqlMigration][regression]")
{
    for (auto const* const formatter: { &SqlQueryFormatter::PostgrSQL(), &SqlQueryFormatter::SqlServer() })
    {
        auto const drops = Joined(Plan(*formatter, [](SqlMigrationQueryBuilder& plan) {
            plan.WithSchema("sales");
            plan.DropTable("orders");
            plan.DropTableIfExists("lines");
            plan.CreateIndex("i", "orders", { "n" });
        }));
        CAPTURE(drops);
        CHECK(drops.contains(R"("sales"."orders")"));
        CHECK(drops.contains(R"("sales"."lines")"));
        CHECK_FALSE(drops.contains(R"("sales"."i")"));

        auto const references = Joined(Plan(*formatter, [](SqlMigrationQueryBuilder& plan) {
            plan.WithSchema("sales");
            plan.CreateTable("orders")
                .PrimaryKey("id", Integer {})
                .ForeignKey("customer",
                            Integer {},
                            SqlForeignKeyReferenceDefinition { .tableName = "customers", .columnName = "id" });
        }));
        CAPTURE(references);
        CHECK(references.contains(R"(REFERENCES "sales"."customers")"));
    }
}

// Finding 121
TEST_CASE("A second WithSchema leaves the earlier steps alone", "[SqlMigration][regression]")
{
    auto const statements = Plan(SqlQueryFormatter::PostgrSQL(), [](SqlMigrationQueryBuilder& plan) {
        plan.WithSchema("sales");
        plan.AlterTable("orders").DropColumn("x");
        plan.WithSchema("audit");
        plan.AlterTable("log").DropColumn("y");
    });
    auto const sql = Joined(statements);
    CHECK(sql.contains(R"("sales"."orders")"));
    CHECK(sql.contains(R"("audit"."log")"));
    CHECK_FALSE(sql.contains(R"("audit"."orders")"));
}

// Finding 169
TEST_CASE("Migration steps own the texts they are given", "[SqlMigration][regression]")
{
    auto migration = SqlQueryBuilder(SqlQueryFormatter::Sqlite()).Migration();
    {
        auto sql = "CREATE TABLE a_table_with_a_name_that_is_long_enough (id INTEGER PRIMARY KEY)"s;
        auto table = "a_table_with_a_name_that_is_long_enough_too"s;
        migration.RawSql(sql);
        migration.DropTable(table);
        migration.AlterTable(table).RenameTo(sql);
        std::ranges::fill(sql, '#');
        std::ranges::fill(table, '#');
    }
    CHECK_FALSE(Joined(migration.GetPlan().ToSql()).contains('#'));
}

// Finding 28
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "CreateTableIfNotExists with an index can run twice",
                 "[SqlMigration][regression]")
{
    auto stmt = SqlStatement {};
    for ([[maybe_unused]] auto const run: { 1, 2 })
        CHECK_NOTHROW(stmt.MigrateDirect([](SqlMigrationQueryBuilder& plan) {
            plan.CreateTableIfNotExists("Twice").PrimaryKey("id", Integer {}).RequiredColumn("v", Integer {}).Index();
        }));
}

// Finding 30
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "Folding follows dropped keys and existing tables",
                 "[SqlMigration][regression]")
{
    auto const first = Migration<20260101000001>("create", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("P").PrimaryKey("id", Integer {});
        plan.CreateTable("C")
            .PrimaryKey("id", Integer {})
            .ForeignKey("p", Integer {}, SqlForeignKeyReferenceDefinition { .tableName = "P", .columnName = "id" });
        plan.AlterTable("C").DropForeignKey("p");
        plan.AlterTable("P").AddColumn("extra", Integer {});
        plan.CreateTableIfNotExists("P").PrimaryKey("id", Integer {});
    });
    auto const fold = Manager().FoldRegisteredMigrations(SqlQueryFormatter::Sqlite());
    auto const& child = fold.tables.at({ .catalog = {}, .schema = {}, .table = "C" });
    CHECK(child.compositeForeignKeys.empty());
    CHECK(std::ranges::none_of(child.columns, [](auto const& column) { return column.foreignKey.has_value(); }));
    CHECK(fold.tables.at({ .catalog = {}, .schema = {}, .table = "P" }).columns.size() == 2);
}

// Finding 60
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "HardReset without the applied migrations is refused",
                 "[SqlMigration][regression]")
{
    {
        auto const migration = Migration<20260101000001>(
            "create", [](SqlMigrationQueryBuilder& plan) { plan.CreateTable("Kept").PrimaryKey("id", Integer {}); });
        REQUIRE(Manager().ApplyPendingMigrations() == 1);
    }
    Manager().RemoveAllMigrations();
    CHECK_THROWS((void) Manager().HardReset(ExecutionMode::Execute));
    CHECK(Manager().GetAppliedMigrationIds().size() == 1);
    CHECK(Exists("Kept"));
}

// Finding 124
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "HardReset drops what the applied migrations made",
                 "[SqlMigration][regression]")
{
    auto const applied = Migration<20260101000001>(
        "create", [](SqlMigrationQueryBuilder& plan) { plan.CreateTable("Made").PrimaryKey("id", Integer {}); });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    Execute(R"(CREATE TABLE "Mine" ("id" INT))");
    auto const pending = Migration<20260101000002>("rename", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("Made").RenameTo("Renamed");
        plan.CreateTable("Mine").PrimaryKey("id", Integer {});
    });
    (void) Manager().HardReset(ExecutionMode::Execute);
    CHECK_FALSE(Exists("Made"));
    CHECK(Exists("Mine"));
}

// Finding 81
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "The history of an older version is read and upgraded",
                 "[SqlMigration][regression]")
{
    auto const done = Migration<20260101000001>(
        "create", [](SqlMigrationQueryBuilder& plan) { plan.CreateTable("Old").PrimaryKey("id", Integer {}); });
    auto const* const type = Server() == SqlServerType::POSTGRESQL ? "TIMESTAMP" : "DATETIME";
    Execute(std::format(
        R"(CREATE TABLE "schema_migrations" ("version" BIGINT NOT NULL PRIMARY KEY, "checksum" VARCHAR(65), "applied_at" {}))",
        type));
    Execute(R"(INSERT INTO "schema_migrations" ("version") VALUES (20260101000001))");
    CHECK(Manager().GetPending().empty());
    Manager().CreateMigrationHistory();
    CHECK(Manager().GetPending().empty());

    auto const next = Migration<20260101000002>(
        "next", [](SqlMigrationQueryBuilder& plan) { plan.CreateTable("New").PrimaryKey("id", Integer {}); });
    CHECK(Manager().ApplyPendingMigrations() == 1);
}

// Finding 88
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "The overlay of applied migrations survives a failed run",
                 "[SqlMigration][regression]")
{
    auto const virtually =
        Migration<20260101000001>("legacy", [](SqlMigrationQueryBuilder& plan) { plan.RawSql("THIS MUST NOT RUN"); });
    auto const pending = Migration<20260101000002>("broken", [](SqlMigrationQueryBuilder& plan) { plan.RawSql("NO SQL"); });
    Manager().AddVirtualAppliedMigrations(std::array { MigrationTimestamp { 20260101000001 } });
    CHECK(Manager().GetPending().size() == 1);
    {
        auto const quiet = ScopedSqlNullLogger {};
        CHECK_THROWS((void) Manager().ApplyPendingMigrations());
    }
    CHECK(Manager().GetPending().size() == 1);
    Manager().ClearVirtualAppliedMigrations();
}

// Finding 125
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "A rollback respects the dependencies between migrations",
                 "[SqlMigration][regression]")
{
    auto const base = Migration<20260101000009>(
        "create A",
        [](SqlMigrationQueryBuilder& plan) { plan.CreateTable("A").PrimaryKey("id", Integer {}); },
        [](SqlMigrationQueryBuilder& plan) { plan.DropTable("A"); });
    auto const dependent = Migration<20260101000005>(
        "extend A",
        MigrationMetadata { .dependencies = { MigrationTimestamp { 20260101000009 } } },
        [](SqlMigrationQueryBuilder& plan) { plan.AlterTable("A").AddNotRequiredColumn("x", Integer {}); },
        [](SqlMigrationQueryBuilder& plan) { plan.AlterTable("A").DropColumn("x"); });
    REQUIRE(Manager().ApplyPendingMigrations() == 2);

    auto const refused = Manager().RevertToMigration(MigrationTimestamp { 20260101000006 });
    CHECK(refused.failedAt.has_value());
    CHECK(refused.revertedTimestamps.empty());
    CHECK(Exists("A"));

    auto const all = Manager().RevertToMigration(MigrationTimestamp { 0 });
    CHECK_FALSE(all.failedAt.has_value());
    CHECK(all.revertedTimestamps.size() == 2);
    CHECK_FALSE(Exists("A"));
}

// Finding 68
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "A rollback stops between two migrations when asked to",
                 "[SqlMigration][regression]")
{
    auto const nothing = [](SqlMigrationQueryBuilder& /*plan*/) {
    };
    auto const first = Migration<20260101000001>("first", nothing, nothing);
    auto const second = Migration<20260101000002>("second", nothing, nothing);
    REQUIRE(Manager().ApplyPendingMigrations() == 2);
    auto reverted = 0;
    auto const result = Manager().RevertToMigration(
        MigrationTimestamp { 0 },
        [&](MigrationBase const& /*migration*/, size_t /*index*/, size_t /*count*/) { ++reverted; },
        [&] { return reverted == 1; });
    CHECK(result.stopped);
    CHECK_FALSE(result.failedAt.has_value());
    CHECK(result.revertedTimestamps == std::vector { MigrationTimestamp { 20260101000002 } });
    CHECK(Manager().GetAppliedMigrationIds().size() == 1);
}

// Findings 85, 123
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "Foreign keys whose names collide are both created",
                 "[SqlMigration][regression]")
{
    auto const table = "a_table_with_quite_a_long_name_that_fills_the_identifier"s;
    auto const reference = SqlForeignKeyReferenceDefinition { .tableName = "Target", .columnName = "id" };
    auto const create = Migration<20260101000001>("create", [&](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("Target").PrimaryKey("id", Integer {});
        plan.CreateTable(table)
            .PrimaryKey("id", Integer {})
            .Column("reference_one", Integer {})
            .Column("reference_two", Integer {});
    });
    auto const refer = Migration<20260101000002>("refer", [&](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable(table).AddForeignKey("reference_one", reference).AddForeignKey("reference_two", reference);
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 2);
    CHECK(Read(table).foreignKeys.size() == 2);
}

// Finding 123
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "Keys and indexes are found by their column after a rename",
                 "[SqlMigration][regression]")
{
    auto const reference = SqlForeignKeyReferenceDefinition { .tableName = "Target", .columnName = "id" };
    auto const create = Migration<20260101000001>("create", [&](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("Target").PrimaryKey("id", Integer {});
        plan.CreateTable("Renames")
            .PrimaryKey("id", Integer {})
            .ForeignKey("a", Integer {}, reference)
            .Column("n", Integer {});
        plan.AlterTable("Renames").AddUniqueIndex("n");
    });
    auto const rename = Migration<20260101000002>("rename", [&](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("Renames").RenameColumn("a", "a_old").RenameColumn("n", "m");
        plan.AlterTable("Renames").AddNotRequiredColumn("a", Integer {});
    });
    auto const refer = Migration<20260101000003>("refer", [&](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("Renames").AddForeignKey("a", reference);
        plan.AlterTable("Renames").DropIndexIfExists("m");
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 3);
    auto const table = Read("Renames");
    CHECK(table.foreignKeys.size() == 2);
    CHECK(std::ranges::none_of(table.indexes, [](auto const& index) { return index.columns == std::vector { "m"s }; }));

    auto const drop = Migration<20260101000004>(
        "drop", [&](SqlMigrationQueryBuilder& plan) { plan.AlterTable("Renames").DropForeignKey("a"); });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    auto const after = Read("Renames");
    REQUIRE(after.foreignKeys.size() == 1);
    CHECK(after.foreignKeys.front().foreignKey.columns == std::vector { "a_old"s });
}

// ------------------------------------------------------------------------------------------------ SQLite only

// Findings 21, 54
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "A SQLite rebuild keeps views and the number of the last key",
                 "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("only SQLite rebuilds a table");
    auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("Rebuilt").PrimaryKeyWithAutoIncrement("id").Column("n", Varchar { .size = 20 });
    });
    for (auto const* const name: { "a", "b", "c" })
        Execute(std::format(R"(INSERT INTO "Rebuilt" ("n") VALUES ('{}'))", name));
    Execute(R"(DELETE FROM "Rebuilt" WHERE "id" = 3)");
    Execute(R"(CREATE VIEW "Shown" AS SELECT "n" FROM "Rebuilt")");

    auto const alter = Migration<20260101000001>("alter", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("Rebuilt").AlterColumn("n", Varchar { .size = 200 }, SqlNullable::Null);
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "Shown")") == 2);
    Execute(R"(INSERT INTO "Rebuilt" ("n") VALUES ('d'))");
    CHECK(Scalar(R"(SELECT MAX("id") FROM "Rebuilt")") == 4);
    Execute(R"(DROP VIEW "Shown")");
}

// Finding 55
TEST_CASE_METHOD(MigrationRegressionFixture, "A migration on SQLite leaves no orphans", "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("the other databases always enforce foreign keys");
    Execute("PRAGMA foreign_keys = ON");
    Execute(R"(CREATE TABLE "RP" ("id" INTEGER PRIMARY KEY))");
    Execute(R"(CREATE TABLE "RC" ("id" INTEGER PRIMARY KEY, "p" INTEGER REFERENCES "RP" ("id") ON DELETE CASCADE))");
    Execute(R"(INSERT INTO "RP" VALUES (1))");
    Execute(R"(INSERT INTO "RC" VALUES (1, 1), (2, 1))");
    auto const remove =
        Migration<20260101000001>("delete", [](SqlMigrationQueryBuilder& plan) { plan.Delete("RP").Where("id", "=", 1); });
    auto applied = false;
    try
    {
        auto const quiet = ScopedSqlNullLogger {};
        applied = Manager().ApplyPendingMigrations() == 1;
    }
    catch (std::exception const&) // NOLINT(bugprone-empty-catch)
    {
        // Refusing the migration is fine as well, as long as nothing is left without its parent.
    }
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "RC" WHERE "p" NOT IN (SELECT "id" FROM "RP"))") == 0);
    CHECK(applied);
}

// Findings 70, 127
TEST_CASE_METHOD(MigrationRegressionFixture, "SQLite column changes find the whole column", "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("reads the text of sqlite_schema");
    Execute(R"(CREATE TABLE "Odd" ("id" INTEGER PRIMARY KEY, "x" DOUBLE PRECISION, "Email" VARCHAR(20)))");
    auto const change = Migration<20260101000001>("change", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("Odd").AlterColumn("x", Integer {}, SqlNullable::NotNull);
        plan.AlterTable("Odd").DropColumnIfExists("email");
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    auto const sql = Scalar<std::string>(R"(SELECT "sql" FROM sqlite_master WHERE "name" = 'Odd')");
    CAPTURE(sql);
    CHECK_FALSE(sql.contains("PRECISION"));
    CHECK_FALSE(sql.contains("Email"));
}

// Finding 122
TEST_CASE_METHOD(MigrationRegressionFixture, "SQLite drops the whole clause of a foreign key", "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("reads the text of sqlite_schema");
    Execute(R"(CREATE TABLE "P" ("id" INTEGER PRIMARY KEY))");
    Execute(R"(CREATE TABLE "Q" ("id" INTEGER PRIMARY KEY))");
    Execute(R"(CREATE TABLE "K" ("a" INTEGER, "b" INTEGER, "c" INTEGER, FOREIGN KEY ("a") REFERENCES "P"("id"),)"
            R"( FOREIGN KEY ("b") REFERENCES "Q" ON DELETE CASCADE, FOREIGN KEY ("c") REFERENCES "P"("id")))");
    auto const drop =
        Migration<20260101000001>("drop", [](SqlMigrationQueryBuilder& plan) { plan.AlterTable("K").DropForeignKey("b"); });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    auto const table = Read("K");
    REQUIRE(table.foreignKeys.size() == 2);
    CHECK(std::ranges::none_of(table.foreignKeys, [](auto const& key) { return key.foreignKey.columns.front() == "b"; }));
    CHECK(std::ranges::all_of(table.foreignKeys,
                              [](auto const& key) { return key.onDelete == SqlForeignKeyAction::NoAction; }));
}

TEST_CASE_METHOD(MigrationRegressionFixture, "An added foreign key keeps its name and actions", "[SqlMigration][regression]")
{
    using AddForeignKey = SqlAlterTableCommands::AddForeignKey;
    auto const plan = SqlAlterTablePlan {
        .schemaName = {},
        .tableName = "FC",
        .commands = { AddForeignKey { .columnName = "p",
                                      .referencedColumn = { .tableName = "FP",
                                                            .columnName = "id",
                                                            .onDelete = SqlForeignKeyAction::Cascade,
                                                            .onUpdate = SqlForeignKeyAction::Restrict },
                                      .constraintName = "FK_own" } },
    };
    auto const sql = Joined(ToSql(SqlQueryFormatter::SqlServer(), SqlMigrationPlanElement { plan }));
    CHECK(sql.contains("[FK_own]") != sql.contains("\"FK_own\""));
    CHECK(sql.contains("ON DELETE CASCADE"));
    CHECK_FALSE(sql.contains("RESTRICT")); // SQL Server does not know it

    Execute(R"(CREATE TABLE "FP" ("id" INTEGER NOT NULL PRIMARY KEY))");
    Execute(R"(CREATE TABLE "FC" ("p" INTEGER))");
    auto const& formatter = Manager().GetDataMapper().Connection().QueryFormatter();
    auto const add = Migration<20260101000001>("add", [&](SqlMigrationQueryBuilder& builder) {
        builder.RawSql(ToSql(formatter, SqlMigrationPlanElement { plan }).front());
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    auto const table = Read("FC");
    REQUIRE(table.foreignKeys.size() == 1);
    CHECK(table.foreignKeys.front().onDelete == SqlForeignKeyAction::Cascade);
    if (Server() == SqlServerType::SQLITE)
        CHECK(Scalar<std::string>(R"(SELECT "sql" FROM sqlite_master WHERE "name" = 'FC')").contains("\"FK_own\""));
}

// Findings 82, 128
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "The Unicode upgrade on SQLite keeps child rows and checks",
                 "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("only SQLite rebuilds a table");
    auto const declare = Migration<20260101000001>("declare", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("UP").PrimaryKey("id", Integer {}).Column("n", NVarchar { .size = 20 });
    });
    Manager().CreateMigrationHistory();
    Manager().MarkMigrationAsApplied(declare);
    Execute(R"(CREATE TABLE "UP" ("id" INTEGER CHECK ("n" <> ''), "n" VARCHAR(20), PRIMARY KEY ("id")))");
    Execute(R"(CREATE TABLE "UC" ("id" INTEGER PRIMARY KEY, "p" INTEGER REFERENCES "UP"("id") ON DELETE CASCADE))");
    Execute(R"(INSERT INTO "UP" VALUES (1, 'x'))");
    Execute(R"(INSERT INTO "UC" VALUES (1, 1), (2, 1))");
    Execute("PRAGMA foreign_keys = ON");
    auto const upgraded = Manager().UnicodeUpgradeTables(ExecutionMode::Execute);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "UC")") == 2);
    auto const sql = Scalar<std::string>(R"(SELECT "sql" FROM sqlite_master WHERE "name" = 'UP')");
    CAPTURE(sql);
    CHECK(sql.contains(R"(CHECK ("n" <> ''))"));
    // The native driver reads VARCHAR as a Unicode type, so there is nothing to upgrade.
    CHECK(sql.contains("NVARCHAR") == !upgraded.columns.empty());
}

// Finding 151
TEST_CASE("lup-truncate forgets the width of a column that becomes unlimited", "[SqlMigration][compat][regression]")
{
    auto migration = SqlQueryBuilder(SqlQueryFormatter::SqlServer()).Migration();
    migration.CreateTable("t").Column("note", NVarchar { .size = 20 }).Column("keep", NVarchar { .size = 20 });
    migration.AlterTable("t").AlterColumn("note", Text {}, SqlNullable::Null);
    migration.Insert("t").Set("note", "a note that is much longer than that").Set("keep", "abcdefghijklmnopqrstuvwxyz");
    auto context = MigrationRenderContext {};
    context.lupTruncate = true;
    auto sql = std::string {};
    for (auto const& step: migration.GetPlan().steps)
        sql += Joined(ToSql(SqlQueryFormatter::SqlServer(), step, context));
    CAPTURE(sql);
    CHECK(sql.contains("a note that is much longer than that"));
    CHECK_FALSE(sql.contains("uvwxyz"));
}

// The findings of the second bug review (#734) start here.

// Finding 31 of #734
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "Columns with a default and an index are changed and dropped",
                 "[SqlMigration][regression]")
{
    auto const create = Migration<20260101000001>("create", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("Kept")
            .PrimaryKey("id", Integer {})
            .Column(
                SqlColumnDeclaration { .name = "a", .type = Varchar { .size = 10 }, .defaultValue = "'x'", .index = true })
            .Column(SqlColumnDeclaration { .name = "b", .type = Integer {}, .defaultValue = "5", .index = true })
            .Column("c", Integer {})
            .Index();
    });
    auto const change = Migration<20260101000002>("change", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("Kept").AlterColumn("a", Varchar { .size = 30 }, SqlNullable::Null);
        plan.AlterTable("Kept").DropColumn("b");
        plan.AlterTable("Kept").DropColumnIfExists("c").DropColumnIfExists("never");
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 2);
    auto const table = Read("Kept");
    CHECK(table.columns.size() == 2);
    // The default and the index are still those of the changed column.
    REQUIRE(table.indexes.size() == 1);
    CHECK(table.indexes.front().columns == std::vector { "a"s });
    Execute(R"(INSERT INTO "Kept" ("id") VALUES (1))");
    CHECK(Scalar<std::string>(R"(SELECT "a" FROM "Kept")") == "x");
}

// Finding 31 of #734
TEST_CASE_METHOD(MigrationRegressionFixture, "SQL Server puts back an index as it was", "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::MICROSOFT_SQL)
        SKIP("the other databases keep the index of a column whose type changes");
    Execute("CREATE TABLE ix (id INT NOT NULL PRIMARY KEY, a VARCHAR(10), b INT, CONSTRAINT uq_a UNIQUE (a, id))");
    Execute("CREATE UNIQUE INDEX ix_a ON ix (a DESC, id) INCLUDE (b) WITH (IGNORE_DUP_KEY = ON, FILLFACTOR = 70)");
    // Only created with this setting, which the migration below then lacks.
    Execute("SET ANSI_WARNINGS ON");
    Execute("CREATE INDEX ix_filtered ON ix (a) WHERE b > 0");
    Execute("SET ANSI_WARNINGS OFF");
    Execute("CREATE INDEX ix_off ON ix (a)");
    Execute("ALTER INDEX ix_off ON ix DISABLE");
    auto const alter = Migration<20260101000001>("alter", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("ix").AlterColumn("a", Varchar { .size = 5 }, SqlNullable::NotNull);
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    CHECK(Scalar("SELECT COUNT(*) FROM sys.indexes WHERE object_id = OBJECT_ID('ix') AND name = 'ix_a' AND is_unique = 1 "
                 "AND ignore_dup_key = 1 AND fill_factor = 70")
          == 1);
    CHECK(Scalar("SELECT COUNT(*) FROM sys.indexes WHERE object_id = OBJECT_ID('ix') AND name = 'ix_filtered' "
                 "AND filter_definition = '([b]>(0))'")
          == 1);
    CHECK(Scalar("SELECT COUNT(*) FROM sys.index_columns AS c JOIN sys.indexes AS i ON i.object_id = c.object_id "
                 "AND i.index_id = c.index_id WHERE i.object_id = OBJECT_ID('ix') AND i.name = 'ix_a' "
                 "AND (c.is_descending_key = 1 OR c.is_included_column = 1)")
          == 2);
    CHECK(
        Scalar("SELECT COUNT(*) FROM sys.indexes WHERE object_id = OBJECT_ID('ix') AND name = 'ix_off' AND is_disabled = 1")
        == 1);
    CHECK(Scalar("SELECT COUNT(*) FROM sys.key_constraints WHERE name = 'uq_a' AND type = 'UQ'") == 1);
}

// Finding 35 of #734
TEST_CASE_METHOD(MigrationRegressionFixture, "A changed column keeps its collation", "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::MICROSOFT_SQL)
        SKIP("only SQL Server changes the collation along with the type");
    Execute("CREATE TABLE cs (id INT NOT NULL PRIMARY KEY, k VARCHAR(10) COLLATE Latin1_General_BIN2 NOT NULL UNIQUE)");
    Execute("INSERT INTO cs VALUES (1, 'a'), (2, 'A')");
    auto const* const collation = "SELECT collation_name FROM sys.columns WHERE object_id = OBJECT_ID('cs') AND name = 'k'";

    auto const alter = Migration<20260101000001>("alter", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("cs").AlterColumn("k", Varchar { .size = 20 }, SqlNullable::NotNull);
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    CHECK(Scalar<std::string>(collation) == "Latin1_General_BIN2");

    auto const declare = Migration<20260101000002>("declare", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("cs").PrimaryKey("id", Integer {}).RequiredColumn("k", NVarchar { .size = 20 });
    });
    Manager().MarkMigrationAsApplied(declare);
    CHECK(Manager().UnicodeUpgradeTables(ExecutionMode::Execute).columns.size() == 1);
    CHECK(Scalar<std::string>(collation) == "Latin1_General_BIN2");
    CHECK(Scalar<std::string>("SELECT TYPE_NAME(user_type_id) FROM sys.columns WHERE object_id = OBJECT_ID('cs') "
                              "AND name = 'k'")
          == "nvarchar");
}

// Findings 56, 57 of #734
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "The Unicode upgrade keeps index options and tells schemas apart",
                 "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::MICROSOFT_SQL)
        SKIP("this finding is about SQL Server");
    auto const dropAll = [] {
        Execute("DROP TABLE IF EXISTS lw_other.uu");
        Execute("DROP SCHEMA IF EXISTS lw_other");
    };
    dropAll();
    Execute("CREATE SCHEMA lw_other");
    for (auto const* const schema: { "dbo", "lw_other" })
    {
        // Constraints are named within their schema, so both tables can have the same ones.
        Execute(std::format("CREATE TABLE {}.uu (id INT NOT NULL CONSTRAINT pk_uu PRIMARY KEY, k VARCHAR(10) NOT NULL, "
                            "CONSTRAINT uq_uu UNIQUE (k) WITH (FILLFACTOR = 60))",
                            schema));
        Execute(std::format("CREATE UNIQUE INDEX ix_uu ON {}.uu (k) WITH (IGNORE_DUP_KEY = ON, FILLFACTOR = 70)", schema));
        Execute(std::format("CREATE INDEX ix_off ON {}.uu (k)", schema));
        Execute(std::format("ALTER INDEX ix_off ON {}.uu DISABLE", schema));
    }
    auto const declare = Migration<20260101000001>("declare", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("uu").PrimaryKey("id", Integer {}).RequiredColumn("k", NVarchar { .size = 10 });
        plan.WithSchema("lw_other")
            .CreateTable("uu")
            .PrimaryKey("id", Integer {})
            .RequiredColumn("k", NVarchar { .size = 10 });
    });
    Manager().CreateMigrationHistory();
    Manager().MarkMigrationAsApplied(declare);
    CHECK(Manager().UnicodeUpgradeTables(ExecutionMode::Execute).columns.size() == 2);
    auto const count = [](std::string_view condition) {
        return Scalar(std::format("SELECT COUNT(*) FROM sys.indexes WHERE object_id IN (OBJECT_ID('dbo.uu'), "
                                  "OBJECT_ID('lw_other.uu')) AND {}",
                                  condition));
    };
    CHECK(count("name = 'uq_uu' AND is_unique_constraint = 1 AND fill_factor = 60") == 2);
    CHECK(count("name = 'ix_uu' AND ignore_dup_key = 1 AND fill_factor = 70") == 2);
    CHECK(count("name = 'ix_off' AND is_disabled = 1") == 2);
    Execute("DROP TABLE dbo.uu");
    dropAll();
}

// Finding 32 of #734
TEST_CASE_METHOD(MigrationRegressionFixture, "Text becomes a number where it holds one", "[SqlMigration][regression]")
{
    auto const migration = Migration<20260101000001>("text to number", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("TN").PrimaryKey("id", Integer {}).Column("n", Varchar { .size = 10 });
        plan.Insert("TN").Set("id", 1).Set("n", "42");
        plan.AlterTable("TN").AlterColumn("n", Integer {}, SqlNullable::Null);
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    CHECK(Scalar(R"(SELECT "n" + 1 FROM "TN")") == 43);
}

// Findings 34, 55 of #734
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "Values a migration inserts are found by a bound one",
                 "[SqlMigration][regression]")
{
    using namespace std::chrono;
    using namespace std::chrono_literals;
    auto const at = SqlDateTime { 2024y, February, 29d, 1h, 2min, 3s, 120ms };
    auto const time = SqlTime { 1h, 2min, 3s };
    auto const migration = Migration<20260101000001>("seed", [&](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("Seeded")
            .PrimaryKey("id", Integer {})
            .Column("at", Timestamp {})
            .Column("t", Time {})
            .Column("price", Decimal { .precision = 10, .scale = 2 });
        plan.Insert("Seeded").Set("id", 1).Set("at", at).Set("t", time).Set("price", SqlNumeric<10, 2>(1.5));
        plan.Insert("Seeded").Set("id", 2).Set("at", at).Set("t", time).IfNotExists({ "id" });
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    auto stmt = SqlStatement { Manager().GetDataMapper().Connection() };
    stmt.Prepare(R"(INSERT INTO "Seeded" ("id", "at", "t") VALUES (3, ?, ?))");
    (void) stmt.Execute(at, time);
    // The same values, whoever wrote them.
    CHECK(Scalar(R"(SELECT COUNT(DISTINCT "at") FROM "Seeded")") == 1);
    CHECK(Scalar(R"(SELECT COUNT(DISTINCT "t") FROM "Seeded")") == 1);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "Seeded" WHERE "price" = 1.5)") == 1);
}

// Finding 58 of #734
TEST_CASE_METHOD(MigrationRegressionFixture, "Folding carries renames and drops over", "[SqlMigration][regression]")
{
    auto const create = Migration<20260101000001>("create", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("Old").PrimaryKey("id", Integer {}).Column("a", Integer {}).Column("b", Integer {});
        plan.CreateTable("Other").PrimaryKey("id", Integer {});
        plan.CreateIndex("ix_b", "Old", { "b" });
        plan.Insert("Old").Set("id", 1).Set("a", 7).Set("b", 8);
    });
    auto const change = Migration<20260101000002>("change", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("Old").RenameColumn("a", "c").DropColumn("b");
        plan.AlterTable("Old").RenameTo("New");
    });
    auto const folded = Manager().FoldRegisteredMigrations(SqlQueryFormatter::Sqlite());
    CHECK(folded.indexes.empty());
    REQUIRE(folded.dataSteps.size() == 1);
    auto const* const insert = std::get_if<SqlInsertDataPlan>(&folded.dataSteps.front().element);
    REQUIRE(insert != nullptr);
    CHECK(insert->tableName == "New");
    REQUIRE(insert->columns.size() == 2);
    CHECK(insert->columns.at(0).first == "id");
    CHECK(insert->columns.at(1).first == "c");
}

// Finding 59 of #734
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "SQLite rebuilds a table whose name is written in another case",
                 "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("only SQLite rebuilds a table");
    Execute(R"(CREATE TABLE "g_c" ("id" INTEGER PRIMARY KEY, "v" INTEGER))");
    auto const alter = Migration<20260101000001>("alter", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("G_C").AlterColumn("v", Varchar { .size = 10 }, SqlNullable::Null);
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    CHECK(Scalar<std::string>(R"(SELECT "sql" FROM sqlite_master WHERE "name" = 'g_c')").contains("VARCHAR(10)"));
}

// Finding 40 of #734
TEST_CASE("A plan made from a table keeps its schema and that of its keys", "[SqlSchema][regression]")
{
    auto table = SqlSchema::Table {};
    table.schema = "Sales";
    table.name = "Orders";
    table.columns = { SqlSchema::Column { .name = "id", .type = Integer {}, .isNullable = false, .isPrimaryKey = true },
                      SqlSchema::Column { .name = "c", .type = Integer {} } };
    table.primaryKeys = { "id" };
    table.foreignKeys = { SqlSchema::ForeignKeyConstraint {
        .foreignKey = { .table = { .catalog = {}, .schema = "Sales", .table = "Orders" }, .columns = { "c" } },
        .primaryKey = { .table = { .catalog = {}, .schema = "Core", .table = "Customer" }, .columns = { "id" } },
        .name = "fk" } };
    auto const sql = Joined(ToSql(SqlQueryFormatter::PostgrSQL(), SqlMigrationPlanElement { MakeCreateTablePlan(table) }));
    CAPTURE(sql);
    CHECK(sql.contains(R"("Sales"."Orders")"));
    CHECK(sql.contains(R"("Core"."Customer")"));
}

// ------------------------------------------------------------------------------------------------ issue #741

// Finding 4 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "An indexed text column of the same or a greater length becomes NOT NULL",
                 "[SqlMigration][regression]")
{
    CheckFoldIsTheDatabase(
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("T")
                .PrimaryKey("id", Integer {})
                .Column("c", Varchar { .size = 20 })
                .Index()
                .Column("d", Varchar { .size = 20 })
                .Index();
        },
        [](SqlMigrationQueryBuilder& plan) {
            plan.AlterTable("T").AlterColumn("c", Varchar { .size = 40 }, SqlNullable::NotNull);
            plan.AlterTable("T").AlterColumn("d", Varchar { .size = 20 }, SqlNullable::NotNull);
        });
}

// Finding 5 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "The fold finds names in another case where the database does",
                 "[SqlMigration][regression]")
{
    if (Server() == SqlServerType::POSTGRESQL)
        SKIP("PostgreSQL tells the case of names");
    CheckFoldIsTheDatabase(
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("Users").PrimaryKey("id", Integer {}).Column("Age", Integer {}).Column("Gone", Integer {});
            plan.CreateTable("Old").PrimaryKey("id", Integer {});
            plan.CreateTable("Dropped").PrimaryKey("id", Integer {});
        },
        [](SqlMigrationQueryBuilder& plan) {
            plan.AlterTable("users").AddNotRequiredColumn("note", Varchar { .size = 10 });
            plan.AlterTable("USERS").AlterColumn("age", Bigint {}, SqlNullable::Null);
            plan.AlterTable("users").DropColumn("gone");
            plan.AlterTable("old").RenameTo("Renamed");
            plan.DropTable("dropped");
        });
}

// Finding 6 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "The fold takes the default schema and none for the same",
                 "[SqlMigration][regression]")
{
    if (Server() == SqlServerType::SQLITE)
        SKIP("SQLite has no schemas");
    auto const* const schema = Server() == SqlServerType::POSTGRESQL ? "public" : "dbo";
    CheckFoldIsTheDatabase(
        [&](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("parent").PrimaryKey("id", Integer {});
            plan.WithSchema(schema)
                .CreateTable("child")
                .PrimaryKey("id", Integer {})
                .ForeignKey("parent_id", Integer {}, { .tableName = "parent", .columnName = "id" });
        },
        [&](SqlMigrationQueryBuilder& plan) {
            plan.WithSchema(schema).AlterTable("parent").AddNotRequiredColumn("note", Varchar { .size = 10 });
            plan.WithSchema("").AlterTable("parent").RenameTo("ancestor");
        });
}

// Finding 8 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "PostgreSQL drops the key with one of its columns, and so does the fold",
                 "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::POSTGRESQL)
        SKIP("The other databases refuse the migration");
    CheckFoldIsTheDatabase(
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("pair").PrimaryKey("a", Integer {}).PrimaryKey("b", Integer {});
        },
        [](SqlMigrationQueryBuilder& plan) { plan.AlterTable("pair").DropColumn("b"); });
    CHECK(Read("pair").primaryKeys.empty());
}

// Finding 9 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "AlterColumn converts between numbers, texts and booleans, with a default",
                 "[SqlMigration][regression]")
{
    auto const withDefault = [](std::string name, SqlColumnTypeDefinition type, std::string value) {
        return SqlColumnDeclaration { .name = std::move(name), .type = type, .defaultValue = std::move(value) };
    };
    auto const create = Migration<20260101000001>("create", [&](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("conv")
            .PrimaryKey("id", Integer {})
            .Column("small_bool", Smallint {})
            .Column(withDefault("int_bool", Integer {}, "1"))
            .Column(withDefault("bool_int", Bool {}, Server() == SqlServerType::POSTGRESQL ? "true" : "1"))
            .Column(withDefault("text_int", Varchar { .size = 10 }, "'7'"))
            .Column(withDefault("text_dec", Varchar { .size = 10 }, "'7.5'"));
    });
    auto const alter = Migration<20260101000002>("alter", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("conv")
            .AlterColumn("small_bool", Bool {}, SqlNullable::Null)
            .AlterColumn("int_bool", Bool {}, SqlNullable::Null)
            .AlterColumn("bool_int", Integer {}, SqlNullable::Null)
            .AlterColumn("text_int", Integer {}, SqlNullable::Null)
            .AlterColumn("text_dec", Decimal { .precision = 10, .scale = 2 }, SqlNullable::Null);
    });
    Manager().CreateMigrationHistory();
    Manager().ApplySingleMigration(create);
    Execute(R"(INSERT INTO "conv" ("id", "small_bool") VALUES (1, 5))");
    Manager().ApplySingleMigration(alter);
    Execute(R"(INSERT INTO "conv" ("id") VALUES (2))");

    auto const count = [](std::string_view condition) {
        return Scalar(std::format(R"(SELECT COUNT(*) FROM "conv" WHERE {})", condition));
    };
    CHECK(count(R"("bool_int" = 1 AND "text_int" = 7 AND "text_dec" = 7.5)") == 2);
    if (Server() == SqlServerType::POSTGRESQL)
        CHECK(count(R"("id" = 1 AND "small_bool" AND "int_bool" OR "id" = 2 AND "int_bool")") == 2);
    else
        CHECK(count(R"("int_bool" = 1)") == 2);
}

// Finding 12 and 29 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "An index is dropped by its name, and DropIndex(column) leaves it alone",
                 "[SqlMigration][regression]")
{
    CheckFoldIsTheDatabase(
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("Users")
                .PrimaryKey("id", Integer {})
                .Column("age", Integer {})
                .Index()
                .Column("city", Integer {});
            plan.CreateIndex("custom", "Users", { "age" });
            plan.CreateIndex("by_city_and_age", "Users", { "city", "age" });
        },
        [](SqlMigrationQueryBuilder& plan) {
            plan.AlterTable("Users").DropIndex("age");
            plan.DropIndex("by_city_and_age", "Users");
            plan.DropIndexIfExists("by_city_and_age", "Users");
        });
    auto const indexes = Read("Users").indexes;
    CHECK(std::ranges::contains(indexes, "custom", &SqlSchema::IndexDefinition::name));
    CHECK_FALSE(std::ranges::contains(indexes, "by_city_and_age", &SqlSchema::IndexDefinition::name));
}

// Finding 13 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "The fold keeps a foreign key to a dropped table where the database does",
                 "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("Only SQLite drops a table that others refer to, and keeps their keys");
    CheckFoldIsTheDatabase(
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("parent").PrimaryKey("id", Integer {});
            plan.CreateTable("child")
                .PrimaryKey("id", Integer {})
                .ForeignKey("parent_id", Integer {}, { .tableName = "parent", .columnName = "id" });
        },
        [](SqlMigrationQueryBuilder& plan) { plan.DropTable("parent"); });
}

// Finding 14 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "A column is renamed in a condition that only contains the letters of SELECT",
                 "[SqlMigration][regression]")
{
    auto const migration = Migration<20260101000001>("rename", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("Items").PrimaryKey("id", Integer {}).Column("selected", Integer {});
        plan.CreateIndex("picked", "Items", { "id" }, SqlCreateIndexOptions { .whereExpression = R"("selected" = 1)" });
        plan.AlterTable("Items").RenameColumn("selected", "chosen");
    });
    auto const fold = Manager().FoldRegisteredMigrations(SqlQueryFormatter::Sqlite());
    REQUIRE(fold.indexes.size() == 1);
    CHECK(fold.indexes.front().whereExpression == R"("chosen" = 1)");
}

// Finding 20 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "PostgreSQL: a hard reset of one schema leaves the tables of another alone",
                 "[SqlMigration][HardReset][regression]")
{
    if (Server() != SqlServerType::POSTGRESQL)
        SKIP("Only PostgreSQL lets a connection choose its schema");
    auto const migration = Migration<20260101000001>(
        "create", [](SqlMigrationQueryBuilder& plan) { plan.CreateTable("shared_name").PrimaryKey("id", Integer {}); });
    REQUIRE(Manager().ApplyPendingMigrations() == 1); // in "public"
    Execute(R"(CREATE SCHEMA "lw_reset")");
    auto const cleanup = Lightweight::detail::Finally([] {
        Manager().CloseDataMapper();
        Manager().SetDefaultSchema("");
        auto stmt = SqlStatement {};
        (void) stmt.ExecuteDirect(R"(DROP SCHEMA "lw_reset" CASCADE)");
    });

    Manager().CloseDataMapper();
    Manager().SetDefaultSchema("lw_reset");
    // The history of "public" is not that of the schema.
    CHECK(Manager().HardReset().droppedTables.empty());
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "public"."schema_migrations")") == 1);
    Manager().CreateMigrationHistory();
    CHECK(Manager().GetPending().size() == 1);
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "lw_reset"."schema_migrations")") == 1);

    auto const result = Manager().HardReset();
    REQUIRE(result.droppedTables.size() == 1);
    CHECK(result.droppedTables.front().schema == "lw_reset");
    CHECK(result.schemaMigrationsDropped);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "public"."shared_name")") == 0);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "public"."schema_migrations")") == 1);

    Manager().CloseDataMapper();
    Manager().SetDefaultSchema("lw_no_such_schema");
    auto const quiet = ScopedSqlNullLogger {};
    CHECK_THROWS(Manager().GetDataMapper());
}

// Finding 26 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "A hard reset lists the views and foreign keys that go with the tables",
                 "[SqlMigration][HardReset][regression]")
{
    auto const migration = Migration<20260101000001>(
        "create", [](SqlMigrationQueryBuilder& plan) { plan.CreateTable("owned").PrimaryKey("id", Integer {}); });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    Execute(R"(CREATE TABLE "mine" ("id" INTEGER PRIMARY KEY, "owned_id" INTEGER REFERENCES "owned" ("id")))");
    Execute(R"(CREATE VIEW "owned_view" AS SELECT "id" FROM "owned")");

    auto const planned = Manager().HardReset(ExecutionMode::DryRun);
    auto const done = Manager().HardReset();
    // Before the checks, or the next test meets a view without its table.
    if (Server() != SqlServerType::POSTGRESQL)
        Execute(R"(DROP VIEW "owned_view")");
    Execute(R"(DROP TABLE "mine")");

    for (auto const& result: { planned, done })
    {
        CHECK(result.droppedViews.size() == (Server() == SqlServerType::POSTGRESQL ? 1 : 0));
        CHECK(result.droppedForeignKeys.size() == (Server() == SqlServerType::SQLITE ? 0 : 1));
        if (!result.droppedForeignKeys.empty())
            CHECK(result.droppedForeignKeys.front().foreignKey.table.table == "mine");
    }
}

// Finding 27 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "SQLite: a column declared as wide text needs no Unicode upgrade",
                 "[SqlMigration][UnicodeUpgrade][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("The other databases report the type a column has");
    auto const migration = Migration<20260101000001>("create", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("wide")
            .PrimaryKey("code", NVarchar { .size = 20 })
            .Column("note", NChar { 5 })
            .ForeignKey("parent", NVarchar { .size = 20 }, { .tableName = "wide", .columnName = "code" });
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    CHECK(Manager().UnicodeUpgradeTables(ExecutionMode::DryRun).columns.empty());
}

// Finding 40, 44 of #741
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "Several conditions of a data step all hold, and NULL is a value to look for",
                 "[SqlMigration][regression]")
{
    auto const migration = Migration<20260101000001>("data", [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("Users")
            .PrimaryKey("id", Integer {})
            .Column("status", Varchar { .size = 10 })
            .Column("n", Integer {});
        plan.Insert("Users").Set("id", 1).Set("status", "deleted");
        plan.Insert("Users").Set("id", 200).Set("status", "deleted");
        plan.Insert("Users").Set("id", 300).Set("status", "active");
        plan.Insert("Users").Set("id", 400);
        plan.Delete("Users").Where("status", "=", "deleted").Where("id", ">", 100);
        plan.Update("Users").Set("n", 5).Where("status", "=", SqlNullValue);
        plan.Update("Users").Set("n", 6).Where("status", "<>", SqlNullValue).WhereExpression(R"("id" > 100)");
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "Users")") == 3);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "Users" WHERE "id" = 1 AND "n" IS NULL)") == 1);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "Users" WHERE "id" = 300 AND "n" = 6)") == 1);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "Users" WHERE "id" = 400 AND "n" = 5)") == 1);
}

// Finding 5 of #743
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "Dropping a column drops its unique constraint on SQLite",
                 "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("the constraints are written as SQLite keeps them");
    Execute(
        R"(CREATE TABLE "Uq" ("id" INTEGER PRIMARY KEY, "a" INTEGER CONSTRAINT "named" UNIQUE ON CONFLICT IGNORE NOT NULL,)"
        R"( "b" VARCHAR(20) UNIQUE, "c, d" INTEGER DEFAULT (5) UNIQUE, "e" INTEGER, "f" INTEGER UNIQUE,)"
        R"( CONSTRAINT "pair" UNIQUE ("e", "f"), UNIQUE ("f", "id")))");
    Execute(R"(CREATE TABLE "Child" ("id" INTEGER PRIMARY KEY, "uq" INTEGER REFERENCES "Uq"("id") ON DELETE CASCADE))");
    Execute(R"(INSERT INTO "Uq" ("id", "a", "b", "e", "f") VALUES (1, 10, 'x', 3, 4))");
    Execute(R"(INSERT INTO "Child" VALUES (1, 1))");
    auto const drop = Migration<20260101000001>("drop", [](SqlMigrationQueryBuilder& plan) {
        plan.AlterTable("Uq").DropColumn("a");
        plan.AlterTable("Uq").DropColumnIfExists("B");
        plan.AlterTable("Uq").DropColumnIfExists("nope");
        plan.AlterTable("Uq").DropColumn("c, d");
        plan.AlterTable("Uq").DropColumn("e");
    });
    REQUIRE(Manager().ApplyPendingMigrations() == 1);
    auto const sql = Scalar<std::string>(R"(SELECT "sql" FROM sqlite_master WHERE "name" = 'Uq')");
    CAPTURE(sql);
    CHECK_FALSE(sql.contains("named"));
    CHECK_FALSE(sql.contains("pair"));
    CHECK(sql.contains(R"(UNIQUE ("f", "id"))"));
    CHECK(Read("Uq").columns.size() == 2);
    // The rows, and those that refer to them, are still there, and so is the constraint of the column that stays.
    CHECK(Scalar(R"(SELECT "f" FROM "Uq")") == 4);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "Child")") == 1);
    CHECK_THROWS(Execute(R"(INSERT INTO "Uq" VALUES (2, 4))"));
}

TEST_CASE_METHOD(MigrationRegressionFixture, "Dropping a unique column that was declared so", "[SqlMigration][regression]")
{
    if (Server() != SqlServerType::SQLITE)
        SKIP("the other databases have a constraint to drop first");
    CheckFoldIsTheDatabase(
        [](SqlMigrationQueryBuilder& plan) {
            plan.CreateTable("A").PrimaryKey("id", Integer {}).Column("x", Integer {}).Unique().Column("y", Integer {});
        },
        [](SqlMigrationQueryBuilder& plan) { plan.AlterTable("A").DropColumn("x"); });
}

// Finding 6 of #743
TEST_CASE_METHOD(MigrationRegressionFixture,
                 "The default of a column that changed its type is found as declared",
                 "[SqlMigration][diff][regression]")
{
    auto const check = [](SqlColumnTypeDefinition const& from, std::string const& value, SqlColumnTypeDefinition const& to) {
        CAPTURE(value);
        CheckFoldIsTheDatabase(
            [=](SqlMigrationQueryBuilder& plan) {
                plan.CreateTable("T")
                    .PrimaryKey("id", Integer {})
                    .Column(SqlColumnDeclaration { .name = "c", .type = from, .defaultValue = value });
            },
            [=](SqlMigrationQueryBuilder& plan) { plan.AlterTable("T").AlterColumn("c", to, SqlNullable::Null); });
    };
    auto const decimal = Decimal { .precision = 10, .scale = 2 };
    SECTION("more decimals")
    {
        check(decimal, "1.50", Decimal { .precision = 12, .scale = 4 });
    }
    SECTION("decimal to integer")
    {
        check(decimal, "-1.50", Integer {});
    }
    SECTION("decimal to double")
    {
        check(decimal, "1.50", Real { .precision = 53 });
    }
    SECTION("date to date and time")
    {
        check(Date {}, "'2024-05-06'", DateTime {});
    }
    SECTION("text to UUID")
    {
        check(Varchar { .size = 40 }, "'6F9619FF-8B86-D011-B42D-00C04FC964FF'", Guid {});
    }
}
