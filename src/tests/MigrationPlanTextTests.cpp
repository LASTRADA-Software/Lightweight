// SPDX-License-Identifier: Apache-2.0
//
// Tests for the text that migration checksums are computed from.

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SqlMigration.hpp>
#include <Lightweight/SqlQuery/MigrationPlanText.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Lightweight;
using namespace Lightweight::SqlColumnTypeDefinitions;
using namespace std::string_literals;
using namespace std::string_view_literals;

namespace
{

/// The text of a migration, declared through the builder of the given database.
std::string TextOf(auto const& up, SqlQueryFormatter const& formatter = SqlQueryFormatter::Sqlite())
{
    auto builder = SqlMigrationQueryBuilder { formatter };
    up(builder);
    auto const plan = std::move(builder).GetPlan();
    return detail::DescribeMigrationSteps(plan.steps);
}

std::string TextOfStep(SqlMigrationPlanElement step)
{
    return detail::DescribeMigrationSteps(std::vector { std::move(step) });
}

std::string TextOfValue(auto value)
{
    return TextOfStep(SqlInsertDataPlan {
        .schemaName = {}, .tableName = "t", .columns = { { "c", SqlVariant { std::move(value) } } }, .keyColumns = {} });
}

std::string TextOfColumn(SqlColumnDeclaration column)
{
    return TextOfStep(
        SqlCreateTablePlan { .schemaName = {}, .tableName = "t", .columns = { std::move(column) }, .foreignKeys = {} });
}

std::string TextOfCommand(SqlAlterTableCommand command)
{
    return TextOfStep(SqlAlterTablePlan { .schemaName = {}, .tableName = "t", .commands = { std::move(command) } });
}

/// Checks that no two of the texts are the same.
void CheckAllDiffer(std::vector<std::string> const& texts)
{
    auto seen = std::set<std::string> {};
    for (auto const& text: texts)
    {
        INFO(text);
        CHECK(seen.insert(text).second);
    }
}

/// One migration with every kind of step.
void DeclareShop(SqlMigrationQueryBuilder& plan)
{
    plan.WithSchema("shop");
    plan.CreateTable("orders")
        .PrimaryKeyWithAutoIncrement("id")
        .RequiredColumn("title", NVarchar { .size = 40 })
        .UniqueIndex()
        .ForeignKey("customer", Bigint {}, { .tableName = "customers", .columnName = "id" });
    plan.AlterTable("orders").AddNotRequiredColumn("total", Decimal { .precision = 10, .scale = 2 }).DropColumn("title");
    plan.CreateIndex("orders_total", "orders", { "total" });
    plan.Insert("orders").Set("id", 1).Set("total", SqlNullValue).IfNotExists({ "id" });
    plan.Update("orders").Set("total", 2.5).Where("id", "=", 1);
    plan.Delete("orders").Where("id", ">", 9);
    plan.RawSql("ANALYZE");
    plan.DropTableIfExists("old");
}

} // namespace

TEST_CASE("The text of migration steps keeps its form", "[SqlMigration][checksum]")
{
    // Databases store checksums of this text. If this fails, every stored checksum stops matching:
    // change the code so that existing steps are written as before, not the expectation.
    CHECK(TextOf(DeclareShop)
          == "create-table{schema=4:shop;table=6:orders;"
             "column{name=2:id;type{bigint{}}primary-key=14:auto-increment;required=4:true;unique=4:true;index=4:true;}"
             "column{name=5:title;type{nvarchar{size=2:40;}}required=4:true;unique=4:true;index=4:true;}"
             "column{name=8:customer;type{bigint{}}references{table=9:customers;column=2:id;}}}"
             "alter-table{schema=4:shop;table=6:orders;"
             "add-column{column=5:total;type{decimal{precision=2:10;scale=1:2;}}}drop-column{column=5:title;}}"
             "create-index{name=12:orders_total;schema=4:shop;table=6:orders;columns{name=5:total;}}"
             "insert{schema=4:shop;table=6:orders;values{column=2:id;integer=1:1;column=5:total;null=0:;}"
             "if-not-exists{name=2:id;}}"
             "update{schema=4:shop;table=6:orders;set{column=5:total;real=3:2.5;}"
             "where{column=2:id;operator=1:=;integer=1:1;}}"
             "delete{schema=4:shop;table=6:orders;where{column=2:id;operator=1:>;integer=1:9;}}"
             "raw-sql{sql=7:ANALYZE;}"
             "drop-table{schema=4:shop;table=3:old;if-exists=4:true;}");
}

TEST_CASE("The text of migration steps does not depend on the database", "[SqlMigration][checksum]")
{
    auto const text = TextOf(DeclareShop, SqlQueryFormatter::Sqlite());
    CHECK(TextOf(DeclareShop, SqlQueryFormatter::SqlServer()) == text);
    CHECK(TextOf(DeclareShop, SqlQueryFormatter::PostgrSQL()) == text);
}

TEST_CASE("The text of migration steps tells every column type apart", "[SqlMigration][checksum]")
{
    auto texts = std::vector<std::string> {};
    for (auto const& type: std::vector<SqlColumnTypeDefinition> {
             Bigint {},
             Binary { 8 },
             Binary { 9 },
             Bool {},
             Char { 8 },
             Date {},
             DateTime {},
             Decimal { .precision = 8, .scale = 2 },
             Decimal { .precision = 8, .scale = 3 },
             Guid {},
             Integer {},
             NChar { 8 },
             NVarchar { .size = 8 },
             NVarchar { .size = 8, .legacyLob = true },
             Real { 24 },
             Real { 53 },
             Tinyint {},
             Smallint {},
             Text { 8 },
             Time {},
             Timestamp {},
             Timestamp { .fractionDigits = 0 },
             Timestamp { .fractionDigits = 3 },
             Timestamp { .fractionDigits = 3, .withTimeZone = true },
             VarBinary { .size = 8 },
             VarBinary { .size = 8, .legacyLob = true },
             VarBinary { .size = 8, .rowVersion = true },
             Varchar { .size = 8 },
             Varchar { .size = 8, .legacyLob = true },
         })
        texts.push_back(TextOfColumn({ .name = "c", .type = type }));
    CheckAllDiffer(texts);
}

TEST_CASE("The text of migration steps covers every property of a column", "[SqlMigration][checksum]")
{
    using enum SqlForeignKeyAction;
    auto const referring = [](SqlForeignKeyReferenceDefinition reference) {
        return SqlColumnDeclaration { .name = "c", .type = Integer {}, .foreignKey = std::move(reference) };
    };
    auto texts = std::vector<std::string> {};
    for (auto const& column: std::vector<SqlColumnDeclaration> {
             { .name = "c", .type = Integer {} },
             { .name = "d", .type = Integer {} },
             { .name = "c", .type = Integer {}, .primaryKey = SqlPrimaryKeyType::MANUAL },
             { .name = "c", .type = Integer {}, .primaryKey = SqlPrimaryKeyType::AUTO_INCREMENT },
             { .name = "c", .type = Integer {}, .primaryKey = SqlPrimaryKeyType::GUID },
             { .name = "c", .type = Integer {}, .primaryKey = SqlPrimaryKeyType::MANUAL, .primaryKeyIndex = 1 },
             { .name = "c", .type = Integer {}, .required = true },
             { .name = "c", .type = Integer {}, .unique = true },
             { .name = "c", .type = Integer {}, .index = true },
             { .name = "c", .type = Integer {}, .defaultValue = "1" },
             { .name = "c", .type = Integer {}, .identity = SqlIdentityDefinition {} },
             { .name = "c", .type = Integer {}, .identity = SqlIdentityDefinition { .start = 5 } },
             { .name = "c", .type = Integer {}, .identity = SqlIdentityDefinition { .increment = 5 } },
             { .name = "c", .type = Integer {}, .identity = SqlIdentityDefinition { .generatedAlways = true } },
             { .name = "c", .type = Integer {}, .collation = "Latin1_General_BIN" },
             referring({ .tableName = "p", .columnName = "id" }),
             referring({ .tableName = "p", .columnName = "id", .schemaName = "s" }),
             referring({ .tableName = "p", .columnName = "id", .onDelete = Restrict }),
             referring({ .tableName = "p", .columnName = "id", .onDelete = Cascade }),
             referring({ .tableName = "p", .columnName = "id", .onDelete = SetNull }),
             referring({ .tableName = "p", .columnName = "id", .onDelete = SetDefault }),
             referring({ .tableName = "p", .columnName = "id", .onUpdate = Cascade }),
         })
        texts.push_back(TextOfColumn(column));
    CheckAllDiffer(texts);
}

TEST_CASE("The text of migration steps tells every ALTER TABLE command apart", "[SqlMigration][checksum]")
{
    using namespace SqlAlterTableCommands;
    auto const parent = SqlForeignKeyReferenceDefinition { .tableName = "p", .columnName = "id" };
    auto texts = std::vector<std::string> {};
    for (auto const& command: std::vector<SqlAlterTableCommand> {
             RenameTable { .newTableName = "c" },
             AddColumn { .columnName = "c", .columnType = Integer {} },
             AddColumn { .columnName = "c", .columnType = Integer {}, .nullable = SqlNullable::NotNull },
             AddColumnIfNotExists { .columnName = "c", .columnType = Integer {} },
             AlterColumn { .columnName = "c", .columnType = Integer {} },
             AddIndex { .columnName = "c" },
             AddIndex { .columnName = "c", .unique = true },
             RenameColumn { .oldColumnName = "c", .newColumnName = "d" },
             RenameColumn { .oldColumnName = "d", .newColumnName = "c" },
             DropColumn { .columnName = "c" },
             DropColumnIfExists { .columnName = "c" },
             DropIndex { .columnName = "c" },
             DropIndex { .columnName = "c", .indexName = "i" },
             DropIndexIfExists { .columnName = "c" },
             AddForeignKey { .columnName = "c", .referencedColumn = parent },
             AddForeignKey { .columnName = "c", .referencedColumn = parent, .constraintName = "k" },
             AddCompositeForeignKey {
                 .columns = { "a", "b" }, .referencedTableName = "p", .referencedColumns = { "x", "y" } },
             AddCompositeForeignKey {
                 .columns = { "a", "b" }, .referencedTableName = "p", .referencedColumns = { "y", "x" } },
             DropForeignKey { .columnName = "c" },
             DropForeignKey { .columnName = "c", .constraintName = "k" },
         })
        texts.push_back(TextOfCommand(command));
    CheckAllDiffer(texts);
}

TEST_CASE("The text of migration steps tells values apart, whatever type holds them", "[SqlMigration][checksum]")
{
    using namespace std::chrono_literals;
    auto const day = SqlDate { 2026y, std::chrono::December, 26d };
    CheckAllDiffer({
        TextOfValue(SqlNullValue),
        TextOfValue(true),
        TextOfValue(false),
        TextOfValue(1),
        TextOfValue(-1),
        TextOfValue(1.5),
        TextOfValue("1"s),
        TextOfValue(""s),
        TextOfValue("NULL"s),
        TextOfValue(SqlBinary { 0x31 }),
        TextOfValue(SqlBinary { 0x00, 0xFF }),
        TextOfValue(SqlDynamicNumeric { .unscaledValue = 15, .precision = 5, .scale = 1 }),
        TextOfValue(SqlGuid::UnsafeParse("1E772AED-3E73-4C72-8684-5DFFAA17330E")),
        TextOfValue(day),
        TextOfValue(SqlTime { 12h, 30min, 15s }),
        TextOfValue(SqlDateTime { 2026y, std::chrono::December, 26d, 12h, 30min, 15s }),
    });

    CHECK(TextOfValue(int8_t { 7 }) == TextOfValue(7ULL));
    CHECK(TextOfValue(short { 7 }) == TextOfValue(7U));
    CHECK(TextOfValue(1.5F) == TextOfValue(1.5));
    CHECK(TextOfValue("Gr\u00FC\u00DFe"s) == TextOfValue(u"Gr\u00FC\u00DFe"s));
    CHECK(TextOfValue("abc"sv) == TextOfValue(u"abc"sv));
    CHECK(TextOfValue("abc"sv) == TextOfValue(SqlText { "abc" }));
}

TEST_CASE("The text of migration steps covers every property of the other steps", "[SqlMigration][checksum]")
{
    CheckAllDiffer({
        TextOf([](auto& plan) { plan.DropTable("t"); }),
        TextOf([](auto& plan) { plan.DropTableIfExists("t"); }),
        TextOf([](auto& plan) { plan.DropTableCascade("t"); }),
        TextOf([](auto& plan) { (void) plan.CreateTable("t"); }),
        TextOf([](auto& plan) { (void) plan.CreateTableIfNotExists("t"); }),
        TextOf([](auto& plan) { plan.CreateTable("t").ForeignKey({ "a", "b" }, "p", { "x", "y" }); }),
        TextOf([](auto& plan) { plan.CreateIndex("i", "t", { "a", "b" }); }),
        TextOf([](auto& plan) { plan.CreateIndex("i", "t", { "b", "a" }); }),
        TextOf([](auto& plan) { plan.CreateUniqueIndex("i", "t", { "a", "b" }); }),
        TextOfStep(SqlCreateIndexPlan {
            .schemaName = {}, .indexName = "i", .tableName = "t", .columns = { "a", "b" }, .whereExpression = "a > 1" }),
        TextOf([](auto& plan) { plan.Insert("t").Set("a", 1); }),
        TextOf([](auto& plan) { plan.Insert("t").Set("a", 1).IfNotExists({ "a" }); }),
        TextOf([](auto& plan) { plan.Update("t").Set("a", 1); }),
        TextOf([](auto& plan) { plan.Update("t").SetExpression("a", "1"); }),
        TextOf([](auto& plan) { plan.Update("t").Set("a", 1).Where("b", "=", 1); }),
        TextOf([](auto& plan) { plan.Update("t").Set("a", 1).Where("b", "<", 1); }),
        TextOf([](auto& plan) { plan.Update("t").Set("a", 1).WhereExpression("b = 1"); }),
        TextOf([](auto& plan) { plan.Delete("t").Where("b", "=", 1); }),
        TextOf([](auto& plan) { plan.Delete("t").WhereExpression("b = 1"); }),
        TextOf([](auto& plan) { plan.RawSql("a").RawSql("b"); }),
        TextOf([](auto& plan) { plan.RawSql("b").RawSql("a"); }),
        // A text that looks like the form itself stays one value.
        TextOf([](auto& plan) { plan.RawSql("a;}raw-sql{sql=1:b"); }),
    });
}
