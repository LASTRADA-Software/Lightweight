// SPDX-License-Identifier: Apache-2.0
//
// Tests for the source code `dbtool generate` writes.

#include "../../tools/dbtool/MigrationSource.hpp"

#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SqlMigration.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Lightweight;
using namespace Lightweight::SqlColumnTypeDefinitions;
using Lightweight::Tools::EscapeForStringLiteral;
using Lightweight::Tools::RenderMigrationBody;
using DatabaseChanges = SqlMigration::MigrationManager::DatabaseChanges;

// The code expected for ExpectedCodeSteps(), both compiled and compared as text.
// clang-format off
#define EXPECTED_CODE                                                                                                    \
    plan.AlterTable("users").DropForeignKey("old_group");                                                                \
    plan.AlterTable("users").DropIndex("email");                                                                         \
    plan.DropTable("gone");                                                                                              \
    plan.DropIndex("by_name_and_note", "users");                                                                         \
    plan.AlterTable("users").DropColumn("nick");                                                                         \
    plan.CreateTable("orders")                                                                                           \
        .PrimaryKeyWithAutoIncrement("id", Bigint {})                                                                    \
        .RequiredColumn("code", Varchar { .size = 10 }).Unique()                                                         \
        .Column("city", NVarchar { .size = 50 }).Index()                                                                 \
        .Column("tag", Char { 3 }).UniqueIndex()                                                                         \
        .Column(Lightweight::SqlColumnDeclaration { .name = "state", .type = Varchar { .size = 10 },                     \
                                                    .required = true, .defaultValue = "'a \"b\" \\ c'" })                \
        .ForeignKey("user_id", Integer {}, { .tableName = "users", .columnName = "id" })                                 \
        .RequiredForeignKey("item_id", Integer {}, { .tableName = "items", .columnName = "id",                           \
                                                     .onDelete = Lightweight::SqlForeignKeyAction::Cascade,              \
                                                     .onUpdate = Lightweight::SqlForeignKeyAction::SetNull,              \
                                                     .schemaName = "stock" }).Index();                                   \
    plan.WithSchema("stock");                                                                                            \
    plan.CreateTable("lines")                                                                                            \
        .Column(Lightweight::SqlColumnDeclaration { .name = "order_id", .type = Bigint {},                               \
                                                    .primaryKey = Lightweight::SqlPrimaryKeyType::MANUAL,                \
                                                    .foreignKey = Lightweight::SqlForeignKeyReferenceDefinition {        \
                                                        .tableName = "orders", .columnName = "id" },                     \
                                                    .required = true, .primaryKeyIndex = 1 })                            \
        .Column(Lightweight::SqlColumnDeclaration { .name = "line", .type = Integer {},                                  \
                                                    .primaryKey = Lightweight::SqlPrimaryKeyType::MANUAL,                \
                                                    .required = true, .primaryKeyIndex = 2 })                            \
        .Column(Lightweight::SqlColumnDeclaration { .name = "counter", .type = Integer {},                               \
                                                    .identity = Lightweight::SqlIdentityDefinition {                     \
                                                        .start = 5, .increment = 2, .generatedAlways = true },           \
                                                    .collation = "Latin1_General_BIN" });                                \
    plan.WithSchema("");                                                                                                 \
    plan.AlterTable("users")                                                                                             \
        .AddNotRequiredColumn("note", Text {})                                                                           \
        .AddColumn("price", Decimal { .precision = 10, .scale = 2 });                                                    \
    plan.AlterTable("users")                                                                                             \
        .AlterColumn("name", Varchar { .size = 80 }, Lightweight::SqlNullable::NotNull)                                  \
        .AlterColumn("text", NVarchar { .size = 0, .legacyLob = true }, Lightweight::SqlNullable::Null);                 \
    plan.CreateIndex("idx_a", "users", { "name", "note" });                                                              \
    plan.CreateUniqueIndex("idx_b", "users", { "name" });                                                                \
    plan.AlterTable("users")                                                                                             \
        .AddForeignKey("group_id", { .tableName = "groups", .columnName = "id" })                                        \
        .AddCompositeForeignKey({ "a", "b" }, "pairs", { "x", "y" });
// clang-format on

#define STRINGIZED_TEXT(...) #__VA_ARGS__
#define STRINGIZED(...)      STRINGIZED_TEXT(__VA_ARGS__)

namespace
{

std::vector<SqlMigrationPlanElement> ExpectedCodeSteps()
{
    auto builder = SqlMigrationQueryBuilder { SqlQueryFormatter::PostgrSQL() };
    [](SqlMigrationQueryBuilder& plan) {
        EXPECTED_CODE
    }(builder);
    return std::move(builder).GetPlan().steps;
}

/// The code without its comments, and without any space, which formatting changes.
std::string Compact(std::string const& code)
{
    auto text = std::string {};
    auto lines = std::istringstream { code };
    for (auto line = std::string {}; std::getline(lines, line);)
        if (!line.starts_with("    //"))
            text += line;
    std::erase(text, ' ');
    return text;
}

/// The body for steps and notes.
std::string Body(std::vector<SqlMigrationPlanElement> steps, std::vector<std::string> byHand = {})
{
    auto changes = DatabaseChanges {};
    changes.steps = std::move(steps);
    changes.byHand = std::move(byHand);
    return RenderMigrationBody(changes);
}

/// The body for one new table with one column.
std::string ColumnBody(SqlColumnDeclaration column)
{
    return Body(
        { SqlCreateTablePlan { .schemaName = {}, .tableName = "t", .columns = { std::move(column) }, .foreignKeys = {} } });
}

} // namespace

TEST_CASE("generate: the code declares the steps it is written from", "[dbtool][generate]")
{
    // The expected code made these steps, so equal text means that the written code makes them too.
    auto const body = Body(ExpectedCodeSteps());
    CHECK(Compact(body) == Compact(STRINGIZED(EXPECTED_CODE)));
}

TEST_CASE("generate: every column type is written with its members", "[dbtool][generate]")
{
    struct TypeCase
    {
        SqlColumnTypeDefinition type;
        std::string_view code;
    };
    auto const types = std::array {
        TypeCase { .type = Binary { 20 }, .code = "Binary { 20 }" },
        TypeCase { .type = Bool {}, .code = "Bool {}" },
        TypeCase { .type = Date {}, .code = "Date {}" },
        TypeCase { .type = DateTime {}, .code = "DateTime {}" },
        TypeCase { .type = Guid {}, .code = "Guid {}" },
        TypeCase { .type = NChar { 6 }, .code = "NChar { 6 }" },
        TypeCase { .type = Real { .precision = 24 }, .code = "Real { .precision = 24 }" },
        TypeCase { .type = Smallint {}, .code = "Smallint {}" },
        TypeCase { .type = Text { 7 }, .code = "Text { 7 }" },
        TypeCase { .type = Time {}, .code = "Time {}" },
        TypeCase { .type = Timestamp {}, .code = "Timestamp {}" },
        TypeCase { .type = Timestamp { .fractionDigits = 3, .withTimeZone = true },
                   .code = "Timestamp { .fractionDigits = 3, .withTimeZone = true }" },
        TypeCase { .type = Tinyint {}, .code = "Tinyint {}" },
        TypeCase { .type = VarBinary { .size = 8, .rowVersion = true },
                   .code = "VarBinary { .size = 8, .rowVersion = true }" },
    };
    for (auto const& [type, code]: types)
        CHECK_THAT(ColumnBody({ .name = "c", .type = type }),
                   Catch::Matchers::ContainsSubstring(std::format(".Column(\"c\", {})", code)));
}

TEST_CASE("generate: names and defaults are escaped", "[dbtool][generate]")
{
    CHECK(EscapeForStringLiteral("say \"hi\" to C:\\temp") == R"(say \"hi\" to C:\\temp)");
    CHECK(EscapeForStringLiteral("a\nb\x7F") == R"(a\012b\177)");
    CHECK(EscapeForStringLiteral("Größe") == "Größe");
}

TEST_CASE("generate: notes are comments that cannot end early or swallow a step", "[dbtool][generate]")
{
    auto const sentence = "line one\nplan.DropTable(\"x\"); " + std::string(200, 'y') + " and a path C:\\";
    auto const body = Body({ SqlDropTablePlan { .schemaName = {}, .tableName = "t" } }, { sentence });
    auto lines = std::istringstream { body };
    auto code = std::string {};
    for (auto line = std::string {}; std::getline(lines, line);)
    {
        CHECK(!line.ends_with('\\'));
        if (!line.starts_with("    //"))
            code += line;
    }
    CHECK(code == "    plan.DropTable(\"t\");");
}

TEST_CASE("generate: without steps the parameter is still used", "[dbtool][generate]")
{
    CHECK_THAT(Body({}, { "t: the primary key is gone" }),
               Catch::Matchers::EndsWith("    // - t: the primary key is gone.\n    static_cast<void>(plan);\n"));
}

TEST_CASE("generate: a step that is never planned is refused", "[dbtool][generate]")
{
    auto const rename = SqlAlterTablePlan { .schemaName = {},
                                            .tableName = "t",
                                            .commands = { SqlAlterTableCommands::RenameTable { .newTableName = "u" } } };
    CHECK_THROWS_AS(Body({ SqlRawSqlPlan { .sql = "SELECT 1" } }), std::invalid_argument);
    CHECK_THROWS_AS(Body({ rename }), std::invalid_argument);
}
