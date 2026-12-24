// SPDX-License-Identifier: Apache-2.0

// Regression tests for the ddl2cpp findings of the bug review (#732). The number in a test's comment is the finding's.

#include "UniqueTempPath.hpp"

#include <Lightweight/Lightweight.hpp>
#include <Lightweight/Tools/CxxModelPrinter.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace Lightweight::SqlColumnTypeDefinitions;
using namespace std::string_literals;
using Lightweight::SqlSchema::Column;
using Lightweight::SqlSchema::ForeignKeyConstraint;
using Lightweight::SqlSchema::Table;
using Lightweight::Tools::CxxModelPrinter;

namespace
{

[[nodiscard]] ForeignKeyConstraint Key(std::string const& child,
                                       std::string const& column,
                                       std::string const& parent,
                                       std::string const& parentColumn)
{
    return { .foreignKey = { .table = { .catalog = {}, .schema = {}, .table = child }, .columns = { column } },
             .primaryKey = { .table = { .catalog = {}, .schema = {}, .table = parent }, .columns = { parentColumn } } };
}

[[nodiscard]] Column Id(std::string name = "id")
{
    return { .name = std::move(name), .type = Integer {}, .isNullable = false, .isPrimaryKey = true };
}

[[nodiscard]] Column Reference(std::string name, ForeignKeyConstraint key)
{
    return { .name = std::move(name),
             .type = Integer {},
             .isNullable = false,
             .isForeignKey = true,
             .foreignKeyConstraint = std::move(key) };
}

/// A table `name` with the key column @p id and one reference.
[[nodiscard]] Table Child(std::string const& name, std::string const& column, ForeignKeyConstraint const& key)
{
    return { .schema = {},
             .name = name,
             .columns = { Id(), Reference(column, key) },
             .foreignKeys = { key },
             .primaryKeys = { "id" } };
}

[[nodiscard]] CxxModelPrinter Printed(std::vector<Table> const& tables, CxxModelPrinter::Config config = {})
{
    config.suppressWarnings = true;
    auto printer = CxxModelPrinter { std::move(config) };
    printer.ResolveOrderAndPrintTable(tables);
    return printer;
}

} // namespace

// Finding 26
TEST_CASE("A foreign key to a column that is no primary key is a plain field", "[CxxModelPrinter][regression]")
{
    auto parent = Table { .schema = {},
                          .name = "parent",
                          .columns = { Id(), { .name = "code", .type = Integer {}, .isNullable = false, .isUnique = true } },
                          .primaryKeys = { "id" } };
    auto printer = Printed({ parent, Child("child", "code", Key("child", "code", "parent", "code")) });
    auto const header = printer.HeaderFileForTheTable("N", "child");
    CAPTURE(header);
    CHECK_FALSE(header.contains("BelongsTo"));
    CHECK(header.contains("Field<int32_t> code;"));
}

// Finding 26
TEST_CASE("BelongsTo names the generated member of the parent", "[CxxModelPrinter][regression]")
{
    auto const parent = Table { .schema = {}, .name = "parent", .columns = { Id("default") }, .primaryKeys = { "default" } };
    auto printer = Printed({ parent, Child("child", "p", Key("child", "p", "parent", "default")) });
    auto const header = printer.HeaderFileForTheTable("N", "child");
    CAPTURE(header);
    CHECK(header.contains("parent::default_"));
}

// Finding 145
TEST_CASE("Tables that refer to each other do not include each other", "[CxxModelPrinter][regression]")
{
    auto printer = Printed(
        { Child("ca", "cb_id", Key("ca", "cb_id", "cb", "id")), Child("cb", "ca_id", Key("cb", "ca_id", "ca", "id")) });
    auto const first = printer.HeaderFileForTheTable("N", "ca");
    auto const second = printer.HeaderFileForTheTable("N", "cb");
    CAPTURE(first, second);
    CHECK(first.contains("#include \"cb.hpp\"") != second.contains("#include \"ca.hpp\""));
    CHECK(first.contains("BelongsTo") != second.contains("BelongsTo"));
}

// Finding 145
TEST_CASE("Column names that are no identifiers get a member name of their own", "[CxxModelPrinter][regression]")
{
    auto printer = Printed({ Table { .schema = {},
                                     .name = "odd",
                                     .columns = { Id(),
                                                  { .name = "first name", .type = Integer {}, .isNullable = false },
                                                  { .name = "1st", .type = Integer {}, .isNullable = false } },
                                     .primaryKeys = { "id" } } });
    auto const header = printer.HeaderFileForTheTable("N", "odd");
    CAPTURE(header);
    CHECK(header.contains(R"(SqlRealName { "first name" })"));
    CHECK(header.contains(R"(SqlRealName { "1st" })"));
    CHECK_FALSE(header.contains("> first name"));
    CHECK_FALSE(header.contains("> 1st"));
}

// Finding 167
TEST_CASE("A primary key is no optional member", "[CxxModelPrinter][regression]")
{
    auto key = Id();
    key.isNullable = true;
    CHECK(CxxModelPrinter::MakeType(key, "t", false, {}, 100) == "int32_t");
}

// Finding 163
TEST_CASE("Files that cannot be written are an error", "[CxxModelPrinter][regression]")
{
    auto printer = Printed({ Table { .schema = {}, .name = "t", .columns = { Id() }, .primaryKeys = { "id" } } });
    auto const blocked = UniqueTempPath("ddl2cpp-blocked");
    std::ofstream { blocked } << "a file where a directory should be";
    CHECK_FALSE(printer.PrintToFiles("N", (blocked / "out").string()).has_value());
    std::filesystem::remove(blocked);
}

// Finding 167
TEST_CASE("The example includes the generated files and escapes its strings", "[CxxModelPrinter][regression]")
{
    auto config = CxxModelPrinter::Config {};
    config.makeAliases = true;
    auto printer =
        Printed({ Table { .schema = {}, .name = "order_line", .columns = { Id() }, .primaryKeys = { "id" } } }, config);
    CHECK(printer.TableIncludes().contains("#include \"OrderLine.hpp\""));
    CHECK(CxxModelPrinter::StringLiteral(R"(Server=.\SQL;Pwd="x")") == R"("Server=.\\SQL;Pwd=\"x\"")");
}

// The findings of the second bug review (#734) start here.

// Finding 11 of #734
TEST_CASE("A member named like the record it refers to names that record from the global namespace on",
          "[CxxModelPrinter][regression]")
{
    auto const customer = Table { .schema = {}, .name = "customer", .columns = { Id() }, .primaryKeys = { "id" } };
    auto const tables =
        std::vector { customer, Child("orders", "customer_id", Key("orders", "customer_id", "customer", "id")) };
    auto printer = Printed(tables);

    auto const inNamespace = printer.HeaderFileForTheTable("Shop", "orders");
    CAPTURE(inNamespace);
    CHECK(inNamespace.contains("Light::BelongsTo<&::Shop::customer::id"));
    CHECK(printer.HeaderFileForTheTable("", "orders").contains("Light::BelongsTo<&::customer::id"));
    // The member of the parent has another name than the record of the child.
    CHECK(printer.HeaderFileForTheTable("Shop", "customer").find('\x01') == std::string::npos);

    // A member with a name of its own leaves the name of the record as it was.
    auto other = Printed({ customer, Child("orders", "buyer", Key("orders", "buyer", "customer", "id")) });
    CHECK(other.HeaderFileForTheTable("Shop", "orders").contains("Light::BelongsTo<&customer::id"));
}

// Finding 37 of #734
TEST_CASE("A decimal of any precision is a type that compiles", "[CxxModelPrinter][regression]")
{
    auto const typeOf = [](Decimal const& type) {
        return CxxModelPrinter::MakeType({ .name = "x", .type = type, .isNullable = false }, "t", false, {}, 100);
    };
    CHECK(typeOf({ .precision = 19, .scale = 4 }) == "Light::SqlNumeric<19, 4>");
    CHECK(typeOf({ .precision = 20, .scale = 4 }) == "Light::SqlDynamicNumeric");
    CHECK(typeOf({ .precision = 0, .scale = 0 }) == "Light::SqlDynamicNumeric");
    STATIC_CHECK(Lightweight::detail::FieldElementType<Lightweight::SqlDynamicNumeric>);
    STATIC_CHECK(Lightweight::detail::FieldElementType<Lightweight::SqlTrimmedWideFixedString<1>>); // finding 36
    CHECK(CxxModelPrinter::MakeDecimalPrecisionNote({ .name = "x", .type = Decimal {}, .isNullable = false })
              .contains("DECIMAL without a precision"));
}

// Finding 38 of #734
TEST_CASE("Tables of the same name in two schemas each get a record", "[CxxModelPrinter][regression]")
{
    auto const inSchema = [](std::string schema, std::string name) {
        return Table { .schema = std::move(schema), .name = std::move(name), .columns = { Id() }, .primaryKeys = { "id" } };
    };
    auto key = Key("invoice", "buyer", "customer", "id");
    key.foreignKey.table.schema = "sales";
    key.primaryKey.table.schema = "sales";
    auto invoice = Child("invoice", "buyer", key);
    invoice.schema = "sales";

    auto config = CxxModelPrinter::Config {};
    config.defaultSchema = "public";
    auto printer = Printed({ inSchema("sales", "customer"), inSchema("public", "customer"), invoice }, config);

    auto const ofPublic = printer.HeaderFileForTheTable("N", "customer");
    CAPTURE(ofPublic);
    CHECK(ofPublic.contains("struct customer final"));
    CHECK_FALSE(ofPublic.contains("TableName"));

    auto const ofSales = printer.HeaderFileForTheTable("N", "sales_customer");
    CAPTURE(ofSales);
    CHECK(ofSales.contains("struct sales_customer final"));
    CHECK(ofSales.contains(R"(TableName = "\"sales\".\"customer\"";)"));

    // The key refers to the record of the table in its schema, and a table of its own name has the schema, too.
    auto const ofInvoice = printer.HeaderFileForTheTable("N", "invoice");
    CAPTURE(ofInvoice);
    CHECK(ofInvoice.contains("Light::BelongsTo<&sales_customer::id"));
    CHECK(ofInvoice.contains(R"(TableName = "\"sales\".\"invoice\"";)"));
}

// Finding 39 of #734
TEST_CASE("Only a key that the database counts up is declared so", "[CxxModelPrinter][regression]")
{
    auto const memberOf = [](Column key, bool integerPrimaryKeyCountsUp = false) {
        auto config = CxxModelPrinter::Config {};
        config.integerPrimaryKeyCountsUp = integerPrimaryKeyCountsUp;
        return Printed({ Table { .schema = {}, .name = "t", .columns = { std::move(key) }, .primaryKeys = { "id" } } },
                       config)
            .HeaderFileForTheTable("N", "t");
    };
    auto counted = Id();
    counted.isAutoIncrement = true;
    CHECK(memberOf(counted).contains("PrimaryKey::ServerSideAutoIncrement> id"));
    CHECK(memberOf(Id()).contains("PrimaryKey::AutoAssign> id"));
    CHECK(memberOf(Id(), true).contains("PrimaryKey::ServerSideAutoIncrement> id"));

    auto uuid = Id();
    uuid.type = Guid {};
    CHECK(memberOf(uuid, true).contains("PrimaryKey::AutoAssign> id"));
    auto text = Id();
    text.type = Varchar { 10 };
    CHECK(memberOf(text).contains("PrimaryKey::Manual> id"));
}
