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
