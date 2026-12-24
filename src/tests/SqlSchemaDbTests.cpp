// SPDX-License-Identifier: Apache-2.0

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SqlSchema.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdio>
#include <exception>
#include <format>
#include <limits>
#include <print>
#include <ranges>
#include <string>
#include <variant>
#include <vector>

using namespace Lightweight;

namespace
{

void CreateOrdersAndItemsSchema(SqlStatement& stmt)
{
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("Orders").PrimaryKeyWithAutoIncrement("OrderID").RequiredColumn(
            "Description", SqlColumnTypeDefinitions::Varchar { .size = 100 });
    });
    stmt.MigrateDirect([](auto& migration) {
        // FK column type must match the referenced PK type. PrimaryKeyWithAutoIncrement
        // defaults to BIGINT, so the FK side must be Bigint too — MSSQL rejects mismatched types.
        migration.CreateTable("OrderItems")
            .PrimaryKeyWithAutoIncrement("ItemID")
            .ForeignKey("OrderID",
                        SqlColumnTypeDefinitions::Bigint {},
                        SqlForeignKeyReferenceDefinition { .tableName = "Orders", .columnName = "OrderID" })
            .RequiredColumn("Qty", SqlColumnTypeDefinitions::Integer {});
    });
}

} // namespace

// ================================================================================================
// AllForeignKeysFrom — list FKs declared *on* the given table
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::AllForeignKeysFrom returns FKs declared on the child table", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    SqlSchema::FullyQualifiedTableName const items { .catalog = {}, .schema = {}, .table = "OrderItems" };
    auto const fks = SqlSchema::AllForeignKeysFrom(stmt, items);

    REQUIRE(fks.size() == 1);
    auto const& fk = fks.front();
    CHECK(fk.foreignKey.table.table == "OrderItems");
    REQUIRE(fk.foreignKey.columns.size() == 1);
    CHECK(fk.foreignKey.columns.front() == "OrderID");
    CHECK(fk.primaryKey.table.table == "Orders");
    REQUIRE(fk.primaryKey.columns.size() == 1);
    CHECK(fk.primaryKey.columns.front() == "OrderID");
}

// ================================================================================================
// AllForeignKeysTo — list tables that reference the given primary-key table
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::AllForeignKeysTo returns FKs targeting the primary table", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    SqlSchema::FullyQualifiedTableName const orders { .catalog = {}, .schema = {}, .table = "Orders" };
    auto const fks = SqlSchema::AllForeignKeysTo(stmt, orders);

    REQUIRE(fks.size() == 1);
    auto const& fk = fks.front();
    CHECK(fk.foreignKey.table.table == "OrderItems");
    CHECK(fk.primaryKey.table.table == "Orders");
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::AllForeignKeysTo returns empty for a leaf table", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    // OrderItems is referenced by nothing.
    SqlSchema::FullyQualifiedTableName const items { .catalog = {}, .schema = {}, .table = "OrderItems" };
    auto const fks = SqlSchema::AllForeignKeysTo(stmt, items);

    CHECK(fks.empty());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::AllForeignKeysFrom returns empty for a table with no FKs", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    SqlSchema::FullyQualifiedTableName const orders { .catalog = {}, .schema = {}, .table = "Orders" };
    auto const fks = SqlSchema::AllForeignKeysFrom(stmt, orders);

    CHECK(fks.empty());
}

// ================================================================================================
// ReadAllTables (callback overload) — exercise the progress + ready callbacks
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadAllTables invokes per-table callbacks", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    size_t progressCalls = 0;
    size_t readyCalls = 0;
    auto const tables = SqlSchema::ReadAllTables(
        stmt,
        stmt.Connection().DatabaseName(),
        /*schema=*/"",
        /*callback=*/
        [&](std::string_view /*tableName*/, size_t /*current*/, size_t /*total*/) { ++progressCalls; },
        /*tableReadyCallback=*/
        [&](SqlSchema::Table&& table) {
            (void) std::move(table);
            ++readyCalls;
        });

    CHECK(progressCalls >= 2); // at least Orders and OrderItems
    CHECK(readyCalls == tables.size());
    CHECK(tables.size() >= 2);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadTable describes a single table", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    auto const described =
        SqlSchema::ReadTable(stmt,
                             SqlSchema::FullyQualifiedTableName {
                                 .catalog = stmt.Connection().DatabaseName(), .schema = "", .table = "OrderItems" });

    CHECK(described.has_value());
    auto const table = described.value_or(SqlSchema::Table {});
    CHECK(table.name == "OrderItems");

    auto const columnNames = table.columns | std::views::transform(&SqlSchema::Column::name);
    CHECK(std::ranges::contains(columnNames, "ItemID"));
    CHECK(std::ranges::contains(columnNames, "OrderID"));

    CHECK(std::ranges::contains(table.primaryKeys, "ItemID"));
    CHECK(table.foreignKeys.size() == 1);
    CHECK(table.foreignKeys.front().foreignKey.columns == std::vector<std::string> { "OrderID" });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadTable agrees with ReadAllTables for the same table", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    auto const database = stmt.Connection().DatabaseName();
    auto const allTables = SqlSchema::ReadAllTables(stmt, database, /*schema=*/"");
    auto const fromAll = std::ranges::find(allTables, "OrderItems", &SqlSchema::Table::name);
    REQUIRE(fromAll != allTables.end());

    auto const single = SqlSchema::ReadTable(
        stmt, SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = "OrderItems" });
    CHECK(single.has_value());
    auto const described = single.value_or(SqlSchema::Table {});

    // Both paths share ReadOneTableLegacy, so the descriptions must not diverge. Comparing the
    // fields individually rather than just their sizes is deliberate: the foreign-key table-name
    // casing fixup and the reported schema are exactly the parts that can silently drift, and a
    // size-only comparison cannot see either.
    CHECK(described.name == fromAll->name);
    CHECK(described.schema == fromAll->schema);
    CHECK(described.primaryKeys == fromAll->primaryKeys);
    CHECK(described.indexes.size() == fromAll->indexes.size());

    REQUIRE(described.columns.size() == fromAll->columns.size());
    for (auto const& [lhs, rhs]: std::views::zip(described.columns, fromAll->columns))
    {
        CHECK(lhs.name == rhs.name);
        CHECK(lhs.isNullable == rhs.isNullable);
        CHECK(lhs.isPrimaryKey == rhs.isPrimaryKey);
        CHECK(lhs.isForeignKey == rhs.isForeignKey);
    }

    REQUIRE(described.foreignKeys.size() == fromAll->foreignKeys.size());
    for (auto const& [lhs, rhs]: std::views::zip(described.foreignKeys, fromAll->foreignKeys))
    {
        // The referenced table name must carry the catalog's own casing in both paths; the SQLite
        // driver reports it lower-cased, and only the fixup restores it.
        CHECK(lhs.primaryKey.table.table == rhs.primaryKey.table.table);
        CHECK(lhs.foreignKey.table.table == rhs.foreignKey.table.table);
        CHECK(lhs.foreignKey.columns == rhs.foreignKey.columns);
        CHECK(lhs.primaryKey.columns == rhs.primaryKey.columns);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadTable restores the referenced table name casing", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    auto const single =
        SqlSchema::ReadTable(stmt,
                             SqlSchema::FullyQualifiedTableName {
                                 .catalog = stmt.Connection().DatabaseName(), .schema = "", .table = "OrderItems" });
    CHECK(single.has_value());
    auto const described = single.value_or(SqlSchema::Table {});
    REQUIRE(described.foreignKeys.size() == 1);

    // "Orders", not "orders" — some drivers report the referenced name lower-cased, and a consumer
    // generating DDL from it would otherwise reference a table that does not exist.
    CHECK(described.foreignKeys.front().primaryKey.table.table == "Orders");
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadTable returns nullopt for a table that does not exist", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    auto const missing =
        SqlSchema::ReadTable(stmt,
                             SqlSchema::FullyQualifiedTableName {
                                 .catalog = stmt.Connection().DatabaseName(), .schema = "", .table = "NoSuchTable_5f3a91" });
    CHECK_FALSE(missing.has_value());
}

// A table name holding both quote characters is one name to the key reads: through the SQLite ODBC driver the PRAGMA
// texts quote it as an identifier, natively the SQL catalog binds it as a parameter.
TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema: primary and outgoing foreign keys of a table whose name holds a quote",
                 "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    UNSUPPORTED_DATABASE(stmt, SqlServerType::MICROSOFT_SQL);
    UNSUPPORTED_DATABASE(stmt, SqlServerType::POSTGRESQL);
    UNSUPPORTED_DATABASE(stmt, SqlServerType::MYSQL);
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "parent" ("id" INTEGER PRIMARY KEY))");
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "p'q""r" ("a" INTEGER, "b" INTEGER, "c" INTEGER REFERENCES "parent" ("id"),)"
                              R"( PRIMARY KEY ("a", "b")))");

    auto const read = SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = R"(p'q"r)" });
    REQUIRE(read.has_value());
    auto const table = read.value_or(SqlSchema::Table {});
    CHECK(table.primaryKeys == std::vector<std::string> { "a", "b" });
    auto const keyText = [](SqlSchema::ForeignKeyConstraint const& key) {
        auto const columns = [](std::vector<std::string> const& names) {
            auto text = std::string {};
            for (auto const& name: names)
                text += std::format("{}{}", text.empty() ? "" : ", ", name);
            return text;
        };
        return std::format("{}({}) -> {}({})",
                           key.foreignKey.table.table,
                           columns(key.foreignKey.columns),
                           key.primaryKey.table.table,
                           columns(key.primaryKey.columns));
    };
    REQUIRE(table.foreignKeys.size() == 1);
    CHECK(keyText(table.foreignKeys.front()) == R"(p'q"r(c) -> parent(id))");
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadAllTables honours the table filter predicate", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    auto const filtered = SqlSchema::ReadAllTables(
        stmt,
        stmt.Connection().DatabaseName(),
        /*schema=*/"",
        /*callback=*/ {},
        /*tableReadyCallback=*/ {},
        /*tableFilter=*/
        [](std::string_view /*schema*/, std::string_view tableName) { return tableName == "Orders"; });

    auto const ordersDetailed =
        std::ranges::find_if(filtered, [](SqlSchema::Table const& t) { return t.name == "Orders" && !t.columns.empty(); });
    CHECK(ordersDetailed != filtered.end());

    auto const itemsDetailed = std::ranges::find_if(
        filtered, [](SqlSchema::Table const& t) { return t.name == "OrderItems" && !t.columns.empty(); });
    // OrderItems was filtered out — its detailed schema (columns, etc.) must not be populated.
    CHECK(itemsDetailed == filtered.end());
}

// ================================================================================================
// MakeCreateTablePlan — single-table and multi-table overloads
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::MakeCreateTablePlan produces non-empty steps for a Table", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    auto tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
    auto const ordersIt = std::ranges::find_if(tables, [](SqlSchema::Table const& t) { return t.name == "Orders"; });
    REQUIRE(ordersIt != tables.end());

    auto const plan = SqlSchema::MakeCreateTablePlan(*ordersIt);
    CHECK(plan.tableName == "Orders");
    CHECK_FALSE(plan.columns.empty());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::MakeCreateTablePlan (TableList) produces a plan per table", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    CreateOrdersAndItemsSchema(stmt);

    auto tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
    REQUIRE(tables.size() >= 2);

    auto const plans = SqlSchema::MakeCreateTablePlan(tables);
    CHECK(plans.size() == tables.size());
    for (auto const& p: plans)
        CHECK_FALSE(p.columns.empty());
}

// ================================================================================================
// Auto-increment primary keys must keep the integer width the record declared.
//
// Regression guard for issue #521: the PostgreSQL formatter used to emit a hard-coded SERIAL
// (32-bit) for every auto-increment column, so a Field<int64_t, PrimaryKey::ServerSideAutoIncrement>
// silently became an `integer` column. The SQL-generation tests could not catch that on their own
// because they asserted the generated text; this one reads the type back out of the live catalog.
// ================================================================================================

namespace
{

/// Reads the live type of a single column back from the database catalog.
SqlColumnTypeDefinition LiveColumnType(SqlStatement& stmt, std::string_view tableName, std::string_view columnName)
{
    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
    auto const table = std::ranges::find_if(tables, [&](SqlSchema::Table const& t) { return t.name == tableName; });
    REQUIRE(table != tables.end());

    auto const column =
        std::ranges::find_if(table->columns, [&](SqlSchema::Column const& c) { return c.name == columnName; });
    REQUIRE(column != table->columns.end());
    CHECK(column->isPrimaryKey);
    return column->type;
}

/// Asserts the live column type is the 64-bit integer the caller declared.
///
/// SQLite is the one exception: AUTOINCREMENT is only valid on an INTEGER PRIMARY KEY, which is a
/// 64-bit rowid alias there, so the narrower-looking type name carries no loss of range.
void CheckIsSixtyFourBitKey(SqlServerType serverType, SqlColumnTypeDefinition const& type)
{
    using namespace SqlColumnTypeDefinitions;

    if (serverType == SqlServerType::SQLITE)
        CHECK(std::holds_alternative<Integer>(type));
    else
        CHECK(std::holds_alternative<Bigint>(type));
}

} // namespace

// NB: Reflected record types must have external linkage, so this one cannot live in the anonymous
// namespace above.
struct WideKeyedRecord
{
    static constexpr std::string_view TableName = "WideKeyed";

    Field<int64_t, PrimaryKey::ServerSideAutoIncrement> id;
    Field<SqlAnsiString<32>> name;
};

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema: auto-increment primary key keeps its declared integer width",
                 "[SqlSchema][Migration]")
{
    using namespace SqlColumnTypeDefinitions;

    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("WideKeyed")
            .PrimaryKeyWithAutoIncrement("id", Bigint {})
            .RequiredColumn("name", Varchar { .size = 32 });
    });

    CheckIsSixtyFourBitKey(stmt.Connection().ServerType(), LiveColumnType(stmt, "WideKeyed", "id"));
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema: DataMapper-created auto-increment primary key keeps its declared integer width",
                 "[SqlSchema][DataMapper][Migration]")
{
    // The reproduction from issue #521: the record declares a 64-bit key, so the created column
    // must be 64-bit wide as well.
    auto dm = DataMapper {};
    dm.CreateTable<WideKeyedRecord>();

    auto stmt = SqlStatement {};
    CheckIsSixtyFourBitKey(stmt.Connection().ServerType(), LiveColumnType(stmt, "WideKeyed", "id"));
}

// ================================================================================================
// MakeColumnTypeFromMssqlSysType — pure-function mapping (no DB connection required)
//
// Verifies the batched MSSQL schema reader maps sys.types.name (+ max_length/precision/scale
// from sys.columns) to the same SqlColumnTypeDefinition variant the legacy per-table path
// produces. These tests are intentionally NOT fixture-based: they touch no database.
// ================================================================================================

namespace
{
using namespace Lightweight::SqlColumnTypeDefinitions;
using Lightweight::SqlColumnTypeDefinition;
using Lightweight::SqlSchema::detail::MakeColumnTypeFromMssqlSysType;

// Helper: map a type name with the given (max_length, precision, scale) tuple.
SqlColumnTypeDefinition Map(std::string_view name, int maxLength = 0, int precision = 0, int scale = 0)
{
    return MakeColumnTypeFromMssqlSysType(name, { .maxLength = maxLength, .precision = precision, .scale = scale });
}
} // namespace

TEST_CASE("MakeColumnTypeFromMssqlSysType maps integral and boolean types", "[schema-mapping]")
{
    CHECK(Map("int") == SqlColumnTypeDefinition { Integer {} });
    CHECK(Map("bigint") == SqlColumnTypeDefinition { Bigint {} });
    CHECK(Map("smallint") == SqlColumnTypeDefinition { Smallint {} });
    CHECK(Map("tinyint") == SqlColumnTypeDefinition { Tinyint {} });
    CHECK(Map("bit") == SqlColumnTypeDefinition { Bool {} });
}

TEST_CASE("MakeColumnTypeFromMssqlSysType maps numeric types", "[schema-mapping]")
{
    CHECK(Map("decimal", /*maxLength=*/9, /*precision=*/18, /*scale=*/4)
          == SqlColumnTypeDefinition { Decimal { .precision = 18, .scale = 4 } });
    CHECK(Map("numeric", 5, 10, 2) == SqlColumnTypeDefinition { Decimal { .precision = 10, .scale = 2 } });
    // money: sys.columns reports precision 19, scale 4.
    CHECK(Map("money", 8, 19, 4) == SqlColumnTypeDefinition { Decimal { .precision = 19, .scale = 4 } });
    // smallmoney: precision 10, scale 4.
    CHECK(Map("smallmoney", 4, 10, 4) == SqlColumnTypeDefinition { Decimal { .precision = 10, .scale = 4 } });
    // float/real report their true sys.columns width.
    CHECK(Map("float", 8, 53, 0) == SqlColumnTypeDefinition { Real { .precision = 53 } });
    CHECK(Map("real", 4, 24, 0) == SqlColumnTypeDefinition { Real { .precision = 24 } });
    CHECK(Map("float", 4, 24, 0) == SqlColumnTypeDefinition { Real { .precision = 24 } });
    // An unknown precision must never narrow the column.
    CHECK(Map("float", 8, 0, 0) == SqlColumnTypeDefinition { Real { .precision = 53 } });
}

TEST_CASE("MakeColumnTypeFromMssqlSysType maps non-Unicode character types", "[schema-mapping]")
{
    CHECK(Map("char", /*maxLength=*/10) == SqlColumnTypeDefinition { Char { .size = 10 } });
    CHECK(Map("varchar", 255) == SqlColumnTypeDefinition { Varchar { .size = 255 } });
    // varchar(max) — max_length == -1 -> LOB sentinel (matches the legacy SQLColumns COLUMN_SIZE).
    CHECK(Map("varchar", -1) == SqlColumnTypeDefinition { Varchar { .size = 2147483647 } });
    // text (LOB) -> Varchar with the same non-Unicode LOB sentinel, flagged as legacy.
    CHECK(Map("text", 16) == SqlColumnTypeDefinition { Varchar { .size = 2147483647, .legacyLob = true } });
}

TEST_CASE("MakeColumnTypeFromMssqlSysType maps Unicode character types (size = bytes/2)", "[schema-mapping]")
{
    // nchar(10): max_length = 20 bytes -> size 10 characters.
    CHECK(Map("nchar", /*maxLength=*/20) == SqlColumnTypeDefinition { NChar { .size = 10 } });
    // nvarchar(255): max_length = 510 bytes -> size 255.
    CHECK(Map("nvarchar", 510) == SqlColumnTypeDefinition { NVarchar { .size = 255 } });
    // nvarchar(max) -> Unicode LOB sentinel (matches the legacy SQLColumns COLUMN_SIZE).
    CHECK(Map("nvarchar", -1) == SqlColumnTypeDefinition { NVarchar { .size = 1073741823 } });
    // ntext (LOB) -> NVarchar with the same Unicode LOB sentinel, flagged as legacy.
    CHECK(Map("ntext", 16) == SqlColumnTypeDefinition { NVarchar { .size = 1073741823, .legacyLob = true } });
}

TEST_CASE("MakeColumnTypeFromMssqlSysType maps binary types", "[schema-mapping]")
{
    CHECK(Map("binary", /*maxLength=*/16) == SqlColumnTypeDefinition { Binary { .size = 16 } });
    CHECK(Map("varbinary", 255) == SqlColumnTypeDefinition { VarBinary { .size = 255 } });
    // varbinary(max) -> LOB sentinel (matches the legacy SQLColumns COLUMN_SIZE).
    CHECK(Map("varbinary", -1) == SqlColumnTypeDefinition { VarBinary { .size = 2147483647 } });
    // image (LOB) -> VarBinary with the same non-Unicode LOB sentinel, flagged as legacy.
    CHECK(Map("image", 16) == SqlColumnTypeDefinition { VarBinary { .size = 2147483647, .legacyLob = true } });
}

TEST_CASE("CatalogColumnSize reads every driver spelling of an unknown size as 0", "[schema-mapping]")
{
    using Lightweight::SqlSchema::detail::CatalogColumnSize;
    using std::numeric_limits;

    // PostgreSQL bytea has no declared length: psqlodbc 18.0.6 reports -4, 18.0.8 reports 2147483647.
    CHECK(CatalogColumnSize(-4, "bytea") == 0);
    CHECK(CatalogColumnSize(numeric_limits<int>::max(), "bytea") == 0);
    CHECK(CatalogColumnSize(0, "bytea") == 0);
    // A negative size reads as unknown for every type.
    CHECK(CatalogColumnSize(-4, "varchar") == 0);
    CHECK(CatalogColumnSize(numeric_limits<int>::min(), "varbinary") == 0);
    // A declared length is kept, and so is MS SQL Server's varbinary(max) / varchar(max) size, which the
    // batched reader reproduces (see "MakeColumnTypeFromMssqlSysType maps binary types").
    CHECK(CatalogColumnSize(255, "varchar") == 255);
    CHECK(CatalogColumnSize(numeric_limits<int>::max(), "varbinary") == 2147483647);
    CHECK(CatalogColumnSize(numeric_limits<int>::max(), "text") == 2147483647);
}

TEST_CASE("MakeColumnTypeFromMssqlSysType maps identifier and temporal types", "[schema-mapping]")
{
    CHECK(Map("uniqueidentifier", 16) == SqlColumnTypeDefinition { Guid {} });
    CHECK(Map("date", 3) == SqlColumnTypeDefinition { Date {} });
    CHECK(Map("time", 5) == SqlColumnTypeDefinition { Time {} });
    CHECK(Map("datetime", 8) == SqlColumnTypeDefinition { DateTime {} });
    CHECK(std::holds_alternative<Timestamp>(Map("datetime2", 8)));
    CHECK(Map("smalldatetime", 4) == SqlColumnTypeDefinition { DateTime {} });
    CHECK(std::get<Timestamp>(Map("datetimeoffset", 10)).withTimeZone);
    // timestamp/rowversion are 8-byte binary stamps, which the server writes itself.
    auto rowVersion = VarBinary { .size = 8 };
    rowVersion.rowVersion = true;
    CHECK(Map("timestamp", 8) == SqlColumnTypeDefinition { rowVersion });
    CHECK(Map("rowversion", 8) == SqlColumnTypeDefinition { rowVersion });
}

// ================================================================================================
// ReadAllTables — composite primary keys and multi-column (unique) indexes
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadAllTables reports composite keys and multi-column indexes", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("SchemaProbe")
            .PrimaryKey("pk_b", SqlColumnTypeDefinitions::Integer {})
            .PrimaryKey("pk_a", SqlColumnTypeDefinitions::Integer {})
            .RequiredColumn("val_one", SqlColumnTypeDefinitions::Integer {})
            .RequiredColumn("val_two", SqlColumnTypeDefinitions::Integer {});
    });
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateUniqueIndex("SchemaProbe_multi_index", "SchemaProbe", { "val_one", "val_two" });
    });

    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
    auto const probe = std::ranges::find_if(tables, [](SqlSchema::Table const& t) { return t.name == "SchemaProbe"; });
    REQUIRE(probe != tables.end());

    // Composite primary key columns come back in declaration (key-sequence) order.
    REQUIRE(probe->primaryKeys.size() == 2);
    CHECK(probe->primaryKeys[0] == "pk_b");
    CHECK(probe->primaryKeys[1] == "pk_a");

    // The multi-column unique index is reported with both columns in order and
    // is not confused with the implicit primary-key index.
    auto const index = std::ranges::find_if(probe->indexes, [](auto const& idx) { return idx.columns.size() == 2; });
    REQUIRE(index != probe->indexes.end());
    CHECK(index->columns[0] == "val_one");
    CHECK(index->columns[1] == "val_two");
    CHECK(index->isUnique);
}

// ================================================================================================
// SqlTestFixture::DropTableRecursively — foreign-key graphs that are not trees
// ================================================================================================

namespace
{

SqlSchema::FullyQualifiedTableName TableNamed(std::string name)
{
    return SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = {}, .table = std::move(name) };
}

/// Builds `CREATE TABLE "<table>" ("id" INT NOT NULL PRIMARY KEY, "ref_<t>" INT REFERENCES "<t>"("id"), ...)`.
/// Plain ANSI DDL, accepted verbatim by SQLite, SQL Server and PostgreSQL alike.
///
/// @param table            Name of the table to create.
/// @param referencedTables Tables to declare an inline foreign key against, one column each.
/// @return The CREATE TABLE statement.
std::string CreateTableReferencingSql(std::string_view table, std::vector<std::string_view> const& referencedTables)
{
    auto sql = std::format(R"(CREATE TABLE "{}" ("id" INT NOT NULL PRIMARY KEY)", table);
    for (auto const& referenced: referencedTables)
        sql += std::format(R"(, "ref_{0}" INT REFERENCES "{0}"("id"))", referenced);
    sql += ')';
    return sql;
}

/// @return Whether @p table is currently present in the connection's default schema.
bool TableExists(SqlStatement& stmt, std::string_view table)
{
    auto const tableNames = SqlTestFixture::GetAllTableNames(stmt);
    return std::ranges::find(tableNames, table) != tableNames.end();
}

/// @return How often @p table appears in @p dropped.
size_t CountDropped(std::vector<SqlSchema::FullyQualifiedTableName> const& dropped, std::string_view table)
{
    return static_cast<size_t>(std::ranges::count_if(dropped, [&](auto const& name) { return name.table == table; }));
}

/// @return The position of @p table within @p dropped; fails the test when it is absent.
size_t DropIndexOf(std::vector<SqlSchema::FullyQualifiedTableName> const& dropped, std::string_view table)
{
    auto const it = std::ranges::find_if(dropped, [&](auto const& name) { return name.table == table; });
    REQUIRE(it != dropped.end());
    return static_cast<size_t>(std::ranges::distance(dropped.begin(), it));
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "SqlTestFixture::DropTableRecursively: self-referencing foreign key", "[SqlSchema]")
{
    auto stmt = SqlStatement {};

    // Chinook's Employee.ReportsTo in miniature: the table is its own dependant. Following that
    // edge blindly recurses until the stack is exhausted.
    (void) stmt.ExecuteDirect(CreateTableReferencingSql("SelfRef", { "SelfRef" }));

    auto const dropped = SqlTestFixture::DropTableRecursively(stmt, TableNamed("SelfRef"));

    CHECK(dropped.size() == 1);
    CHECK(CountDropped(dropped, "SelfRef") == 1);
    CHECK_FALSE(TableExists(stmt, "SelfRef"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlTestFixture::DropTableRecursively: two-table foreign-key cycle", "[SqlSchema]")
{
    auto stmt = SqlStatement {};

    if (stmt.Connection().ServerType() == SqlServerType::SQLITE)
    {
        // SQLite resolves foreign-key targets lazily, so a forward reference is legal here — and
        // it has to be, because SQLite has no ALTER TABLE ... ADD CONSTRAINT to fall back on.
        (void) stmt.ExecuteDirect(CreateTableReferencingSql("CycleA", { "CycleB" }));
        (void) stmt.ExecuteDirect(CreateTableReferencingSql("CycleB", { "CycleA" }));
    }
    else
    {
        (void) stmt.ExecuteDirect(R"(CREATE TABLE "CycleA" ("id" INT NOT NULL PRIMARY KEY, "ref_CycleB" INT))");
        (void) stmt.ExecuteDirect(CreateTableReferencingSql("CycleB", { "CycleA" }));
        (void) stmt.ExecuteDirect(R"(ALTER TABLE "CycleA" ADD CONSTRAINT "FK_CycleA_CycleB" )"
                                  R"(FOREIGN KEY ("ref_CycleB") REFERENCES "CycleB"("id"))");
    }

    auto const dropped = SqlTestFixture::DropTableRecursively(stmt, TableNamed("CycleA"));

    CHECK(dropped.size() == 2);
    CHECK(CountDropped(dropped, "CycleA") == 1);
    CHECK(CountDropped(dropped, "CycleB") == 1);
    CHECK_FALSE(TableExists(stmt, "CycleA"));
    CHECK_FALSE(TableExists(stmt, "CycleB"));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlTestFixture::DropTableRecursively: diamond drops each table once", "[SqlSchema]")
{
    auto stmt = SqlStatement {};

    // DiaRoot <- DiaLeft, DiaRight <- DiaLeaf: two independent paths reach DiaLeaf. On top of
    // that DiaLeft references DiaRoot through *two* separate constraints, so DiaRoot's dependant
    // list names DiaLeft twice — the shape that makes the redundant descent observable.
    (void) stmt.ExecuteDirect(CreateTableReferencingSql("DiaRoot", {}));
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "DiaLeft" ("id" INT NOT NULL PRIMARY KEY, )"
                              R"("ref_a" INT REFERENCES "DiaRoot"("id"), )"
                              R"("ref_b" INT REFERENCES "DiaRoot"("id")))");
    (void) stmt.ExecuteDirect(CreateTableReferencingSql("DiaRight", { "DiaRoot" }));
    (void) stmt.ExecuteDirect(CreateTableReferencingSql("DiaLeaf", { "DiaLeft", "DiaRight" }));

    auto const dropped = SqlTestFixture::DropTableRecursively(stmt, TableNamed("DiaRoot"));

    // Four tables, four drops — DiaLeft and DiaLeaf are reached twice each but must be
    // dropped only once.
    CHECK(dropped.size() == 4);
    CHECK(CountDropped(dropped, "DiaLeft") == 1);
    CHECK(CountDropped(dropped, "DiaLeaf") == 1);

    // Dependants are still dropped before what they depend on.
    CHECK(DropIndexOf(dropped, "DiaLeaf") < DropIndexOf(dropped, "DiaLeft"));
    CHECK(DropIndexOf(dropped, "DiaLeaf") < DropIndexOf(dropped, "DiaRight"));
    CHECK(DropIndexOf(dropped, "DiaLeft") < DropIndexOf(dropped, "DiaRoot"));
    CHECK(DropIndexOf(dropped, "DiaRight") < DropIndexOf(dropped, "DiaRoot"));

    CHECK_FALSE(TableExists(stmt, "DiaRoot"));
    CHECK_FALSE(TableExists(stmt, "DiaLeft"));
    CHECK_FALSE(TableExists(stmt, "DiaRight"));
    CHECK_FALSE(TableExists(stmt, "DiaLeaf"));
}

// ================================================================================================
// MS SQL Server type reporting (regression coverage for issue #519)
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadAllTables reports money as DECIMAL(19, 4)", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    UNSUPPORTED_DATABASE(stmt, SqlServerType::SQLITE);
    UNSUPPORTED_DATABASE(stmt, SqlServerType::POSTGRESQL);

    (void) stmt.ExecuteDirect(R"(CREATE TABLE "MoneyProbe" ("price" money NOT NULL, "small" smallmoney NULL))");

    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
    auto const probe = std::ranges::find_if(tables, [](SqlSchema::Table const& t) { return t.name == "MoneyProbe"; });
    REQUIRE(probe != tables.end());
    REQUIRE(probe->columns.size() == 2);

    // `money` is DECIMAL(19, 4) and `smallmoney` is DECIMAL(10, 4). Both must be reported with
    // their true precision — the emitted SqlNumeric<19, 4> has to be a legal instantiation.
    using Lightweight::SqlColumnTypeDefinitions::Decimal;
    REQUIRE(std::holds_alternative<Decimal>(probe->columns[0].type));
    CHECK(std::get<Decimal>(probe->columns[0].type).precision == 19);
    CHECK(std::get<Decimal>(probe->columns[0].type).scale == 4);
    REQUIRE(std::holds_alternative<Decimal>(probe->columns[1].type));
    CHECK(std::get<Decimal>(probe->columns[1].type).precision == 10);
    CHECK(std::get<Decimal>(probe->columns[1].type).scale == 4);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadAllTables resolves MS SQL Server alias types", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    UNSUPPORTED_DATABASE(stmt, SqlServerType::SQLITE);
    UNSUPPORTED_DATABASE(stmt, SqlServerType::POSTGRESQL);

    // A column declared with an alias type (or with the built-in `sysname` alias) must be
    // reported as its base type. Reporting the alias name would drop the column into the
    // unmapped-type fallback, which mistakes an nvarchar(N) for a non-Unicode string of
    // 2*N bytes.
    (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "AliasProbe")"); // may survive a failed run
    (void) stmt.ExecuteDirect(R"(DROP TYPE IF EXISTS "LightweightAliasNVarchar")");
    (void) stmt.ExecuteDirect(R"(DROP TYPE IF EXISTS "LightweightAliasVarchar")");
    (void) stmt.ExecuteDirect(R"(CREATE TYPE "LightweightAliasNVarchar" FROM nvarchar(50) NULL)");
    (void) stmt.ExecuteDirect(R"(CREATE TYPE "LightweightAliasVarchar" FROM varchar(100) NULL)");
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "AliasProbe" ("wide" "LightweightAliasNVarchar" NULL,
                                                            "ansi" "LightweightAliasVarchar" NULL,
                                                            "name" sysname NULL))");

    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
    auto const probe = std::ranges::find_if(tables, [](SqlSchema::Table const& t) { return t.name == "AliasProbe"; });
    REQUIRE(probe != tables.end());
    REQUIRE(probe->columns.size() == 3);

    using namespace Lightweight::SqlColumnTypeDefinitions;
    REQUIRE(std::holds_alternative<NVarchar>(probe->columns[0].type));
    CHECK(std::get<NVarchar>(probe->columns[0].type).size == 50); // characters, not bytes
    REQUIRE(std::holds_alternative<Varchar>(probe->columns[1].type));
    CHECK(std::get<Varchar>(probe->columns[1].type).size == 100);
    REQUIRE(std::holds_alternative<NVarchar>(probe->columns[2].type)); // sysname == nvarchar(128)
    CHECK(std::get<NVarchar>(probe->columns[2].type).size == 128);

    (void) stmt.ExecuteDirect(R"(DROP TABLE "AliasProbe")");
    (void) stmt.ExecuteDirect(R"(DROP TYPE IF EXISTS "LightweightAliasNVarchar")");
    (void) stmt.ExecuteDirect(R"(DROP TYPE IF EXISTS "LightweightAliasVarchar")");
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema reports the true width of MS SQL Server float columns", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    UNSUPPORTED_DATABASE(stmt, SqlServerType::SQLITE);
    UNSUPPORTED_DATABASE(stmt, SqlServerType::POSTGRESQL);

    // float(1..24) is stored as the 4-byte real, float(25..53) as the 8-byte float.
    (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "FloatWidthProbe")"); // may survive a failed run
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "FloatWidthProbe" ("realColumn" real NULL,
                                                                 "float10Column" float(10) NULL,
                                                                 "float24Column" float(24) NULL,
                                                                 "float25Column" float(25) NULL,
                                                                 "floatColumn" float NULL))");

    using Lightweight::SqlColumnTypeDefinitions::Real;
    auto const expectedTypes = std::vector<SqlColumnTypeDefinition> {
        Real { .precision = 24 }, Real { .precision = 24 }, Real { .precision = 24 },
        Real { .precision = 53 }, Real { .precision = 53 },
    };
    auto const columnTypes = [](SqlSchema::Table const& table) {
        auto types = std::vector<SqlColumnTypeDefinition> {};
        for (auto const& column: table.columns)
            types.push_back(column.type);
        return types;
    };

    // ReadAllTables takes the batched sys.columns path, ReadTable the per-table SQLColumns path.
    auto const database = stmt.Connection().DatabaseName();
    auto const tables = SqlSchema::ReadAllTables(stmt, database, /*schema=*/"");
    auto const fromAll = std::ranges::find(tables, "FloatWidthProbe", &SqlSchema::Table::name);
    REQUIRE(fromAll != tables.end());
    CHECK(columnTypes(*fromAll) == expectedTypes);

    auto const single = SqlSchema::ReadTable(
        stmt, SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = "FloatWidthProbe" });
    REQUIRE(single.has_value());
    CHECK(columnTypes(single.value_or(SqlSchema::Table {})) == expectedTypes);

    (void) stmt.ExecuteDirect(R"(DROP TABLE "FloatWidthProbe")");
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema does not carry a foreign key onto the columns that follow it", "[SqlSchema]")
{
    auto stmt = SqlStatement {};

    // The legacy reader used to build one Column and reuse it for every row. foreignKeyConstraint is
    // the only field written conditionally, so once a foreign-key column had set it, every later
    // column of the same table reported isForeignKey == false while still naming that constraint.
    // "note" comes after "customer_id" precisely to catch that.
    (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "FkOrder")");
    (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "FkCustomer")");
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("FkCustomer").PrimaryKeyWithAutoIncrement("id", SqlColumnTypeDefinitions::Integer {});
    });
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("FkOrder")
            .PrimaryKeyWithAutoIncrement("id", SqlColumnTypeDefinitions::Integer {})
            .ForeignKey("customer_id",
                        SqlColumnTypeDefinitions::Integer {},
                        SqlForeignKeyReferenceDefinition { .tableName = "FkCustomer", .columnName = "id" })
            .Column("note", SqlColumnTypeDefinitions::Varchar { .size = 50 });
    });

    auto const assertNoPhantomForeignKey = [](SqlSchema::Table const& table) {
        auto const note = std::ranges::find_if(table.columns, [](SqlSchema::Column const& c) { return c.name == "note"; });
        REQUIRE(note != table.columns.end());
        CHECK_FALSE(note->isForeignKey);
        CHECK_FALSE(note->foreignKeyConstraint.has_value());

        auto const fk =
            std::ranges::find_if(table.columns, [](SqlSchema::Column const& c) { return c.name == "customer_id"; });
        REQUIRE(fk != table.columns.end());
        CHECK(fk->isForeignKey);
    };

    SECTION("through ReadTable")
    {
        auto const described = SqlSchema::ReadTable(
            stmt, SqlSchema::FullyQualifiedTableName { .catalog = "", .schema = "", .table = "FkOrder" });
        CHECK(described.has_value());
        assertNoPhantomForeignKey(described.value_or(SqlSchema::Table {}));
    }

    SECTION("and identically through ReadAllTables")
    {
        auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
        auto const table = std::ranges::find_if(tables, [](SqlSchema::Table const& t) { return t.name == "FkOrder"; });
        REQUIRE(table != tables.end());
        assertNoPhantomForeignKey(*table);
    }

    (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "FkOrder")");
    (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "FkCustomer")");
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadTable describes a table with non-ASCII names", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("Café")
            .PrimaryKey("Crème", SqlColumnTypeDefinitions::Integer {})
            .RequiredColumn("Naïve", SqlColumnTypeDefinitions::Integer {});
    });
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("Ångström")
            .PrimaryKey("Id", SqlColumnTypeDefinitions::Integer {})
            .ForeignKey("Crème",
                        SqlColumnTypeDefinitions::Integer {},
                        SqlForeignKeyReferenceDefinition { .tableName = "Café", .columnName = "Crème" });
    });

    auto const database = stmt.Connection().DatabaseName();
    auto const allTables = SqlSchema::ReadAllTables(stmt, database, /*schema=*/"");
    CHECK(std::ranges::contains(allTables, "Café", &SqlSchema::Table::name));

    auto const described = SqlSchema::ReadTable(
        stmt, SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = "Café" });
    REQUIRE(described.has_value());
    auto const table = described.value_or(SqlSchema::Table {});
    CHECK(table.name == "Café");
    auto const columnNames = table.columns | std::views::transform(&SqlSchema::Column::name);
    CHECK(std::ranges::contains(columnNames, "Crème"));
    CHECK(std::ranges::contains(columnNames, "Naïve"));
    CHECK(table.primaryKeys == std::vector<std::string> { "Crème" });

    auto const referencing = SqlSchema::AllForeignKeysTo(
        stmt, SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = {}, .table = "Café" });
    REQUIRE(referencing.size() == 1);
    CHECK(referencing.front().foreignKey.table.table == "Ångström");
    CHECK(referencing.front().foreignKey.columns == std::vector<std::string> { "Crème" });
}

// ================================================================================================
// ReadTable — resolving the requested table through a filtered catalog lookup
// ================================================================================================

TEST_CASE("SqlSchema::detail::EscapeSearchPattern escapes wildcards", "[SqlSchema]")
{
    using SqlSchema::detail::EscapeSearchPattern;
    CHECK(EscapeSearchPattern("A_B", "\\") == "A\\_B");
    CHECK(EscapeSearchPattern("50%", "\\") == "50\\%");
    // The escape itself becomes a one-character wildcard: psqlODBC does not match an escaped escape.
    CHECK(EscapeSearchPattern("a\\b", "\\") == "a_b");
    CHECK(EscapeSearchPattern("Plain", "\\") == "Plain");
    CHECK(EscapeSearchPattern("A_B", "") == std::nullopt);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadTable resolves a differently cased name", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("ReadTableCase").PrimaryKey("Id", SqlColumnTypeDefinitions::Integer {});
    });

    auto const database = stmt.Connection().DatabaseName();
    for (auto const* requested: { "ReadTableCase", "readtablecase", "READTABLECASE" })
    {
        INFO("requested: " << requested);
        auto const described = SqlSchema::ReadTable(
            stmt, SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = requested });
        REQUIRE(described.has_value());
        CHECK(UnwrapOptional(described).name == "ReadTableCase");
    }

    // A request in the catalog's own spelling is found by the first, exact lookup on every DBMS.
    auto const resolved = SqlSchema::detail::ResolveTable(
        stmt, SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = "ReadTableCase" });
    REQUIRE(resolved.has_value());
    CHECK(UnwrapOptional(resolved).table.name == "ReadTableCase");
    CHECK(UnwrapOptional(resolved).step == SqlSchema::detail::TableResolutionStep::Exact);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::detail::FindTablesNamed treats _ literally", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect(
        [](auto& migration) { migration.CreateTable("RT_X").PrimaryKey("Id", SqlColumnTypeDefinitions::Integer {}); });
    stmt.MigrateDirect(
        [](auto& migration) { migration.CreateTable("RTaX").PrimaryKey("Id", SqlColumnTypeDefinitions::Integer {}); });

    // Asserted on the catalog call itself: ReadTable compares the names again afterwards, so it
    // would hide a lookup that let `_` match any character.
    auto const found = SqlSchema::detail::FindTablesNamed(stmt, stmt.Connection().DatabaseName(), "", "RT_X");
    REQUIRE(found.has_value());
    REQUIRE(UnwrapOptional(found).size() == 1);
    CHECK(UnwrapOptional(found).front().name == "RT_X");
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadTable keeps FK target casing", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect(
        [](auto& migration) { migration.CreateTable("RtParent").PrimaryKey("Id", SqlColumnTypeDefinitions::Integer {}); });
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("RtChild")
            .PrimaryKey("Id", SqlColumnTypeDefinitions::Integer {})
            .ForeignKey("ParentId",
                        SqlColumnTypeDefinitions::Integer {},
                        SqlForeignKeyReferenceDefinition { .tableName = "RtParent", .columnName = "Id" });
    });

    auto const database = stmt.Connection().DatabaseName();
    auto const child = SqlSchema::ReadTable(
        stmt, SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = "RtChild" });
    REQUIRE(child.has_value());
    REQUIRE(UnwrapOptional(child).foreignKeys.size() == 1);
    CHECK(UnwrapOptional(child).foreignKeys[0].primaryKey.table.table == "RtParent");
    CHECK(UnwrapOptional(child).foreignKeys[0].foreignKey.table.table == "RtChild");

    auto const parent = SqlSchema::ReadTable(
        stmt, SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = "RtParent" });
    REQUIRE(parent.has_value());
    REQUIRE(UnwrapOptional(parent).externalForeignKeys.size() == 1);
    CHECK(UnwrapOptional(parent).externalForeignKeys[0].primaryKey.table.table == "RtParent");
    CHECK(UnwrapOptional(parent).externalForeignKeys[0].foreignKey.table.table == "RtChild");
}

TEST_CASE_METHOD(SqlTestFixture, "ReadTable ColumnsAndPrimaryKey skips FKs and indexes", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("RtLightParent").PrimaryKey("Id", SqlColumnTypeDefinitions::Integer {});
    });
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("RtLightChild")
            .PrimaryKeyWithAutoIncrement("Id", SqlColumnTypeDefinitions::Integer {})
            .RequiredColumn("Code", SqlColumnTypeDefinitions::Varchar { .size = 32 })
            .Unique()
            .Column("Tag", SqlColumnTypeDefinitions::Integer {})
            .Index()
            .ForeignKey("ParentId",
                        SqlColumnTypeDefinitions::Integer {},
                        SqlForeignKeyReferenceDefinition { .tableName = "RtLightParent", .columnName = "Id" });
    });

    auto const database = stmt.Connection().DatabaseName();
    auto const name = SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = "RtLightChild" };
    auto const full = SqlSchema::ReadTable(stmt, name);
    auto const light = SqlSchema::ReadTable(stmt, name, SqlSchema::TableReadScope::ColumnsAndPrimaryKey);
    REQUIRE(full.has_value());
    REQUIRE(light.has_value());

    CHECK(UnwrapOptional(light).name == UnwrapOptional(full).name);
    CHECK(UnwrapOptional(light).primaryKeys == UnwrapOptional(full).primaryKeys);
    REQUIRE(UnwrapOptional(light).columns.size() == UnwrapOptional(full).columns.size());
    for (auto const index: std::views::iota(size_t { 0 }, UnwrapOptional(full).columns.size()))
    {
        auto const& a = UnwrapOptional(light).columns[index];
        auto const& b = UnwrapOptional(full).columns[index];
        INFO("column " << b.name);
        CHECK(a.name == b.name);
        CHECK(a.type == b.type);
        CHECK(a.isUnique == b.isUnique);
        CHECK(a.isAutoIncrement == b.isAutoIncrement);
        CHECK(a.isPrimaryKey == b.isPrimaryKey);
    }

    auto const isParentIdFk = [](SqlSchema::Table const& t) {
        auto const it = std::ranges::find_if(t.columns, [](auto const& c) { return c.name == "ParentId"; });
        REQUIRE(it != t.columns.end());
        return it->isForeignKey;
    };
    CHECK(isParentIdFk(UnwrapOptional(full)));
    CHECK(!isParentIdFk(UnwrapOptional(light)));

    CHECK(!UnwrapOptional(full).foreignKeys.empty());
    CHECK(!UnwrapOptional(full).indexes.empty());
    CHECK(UnwrapOptional(light).foreignKeys.empty());
    CHECK(UnwrapOptional(light).externalForeignKeys.empty());
    CHECK(UnwrapOptional(light).indexes.empty());

    auto const parentLight = SqlSchema::ReadTable(
        stmt,
        SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = "RtLightParent" },
        SqlSchema::TableReadScope::ColumnsAndPrimaryKey);
    REQUIRE(parentLight.has_value());
    CHECK(UnwrapOptional(parentLight).externalForeignKeys.empty());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadTable fixes cross-schema FK target casing", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    if (!stmt.Connection().QueryFormatter().SupportsSchemas())
        SKIP("the DBMS has no schemas");

    auto const dropFixture = [&] {
        (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "rt_s1"."RtXChild")");
        (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "rt_s2"."RtXParent")");
        (void) stmt.ExecuteDirect(R"(DROP SCHEMA IF EXISTS "rt_s1")");
        (void) stmt.ExecuteDirect(R"(DROP SCHEMA IF EXISTS "rt_s2")");
    };
    dropFixture();
    auto const cleanup = detail::Finally(dropFixture);
    (void) stmt.ExecuteDirect(R"(CREATE SCHEMA "rt_s1")");
    (void) stmt.ExecuteDirect(R"(CREATE SCHEMA "rt_s2")");
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "rt_s2"."RtXParent" ("Id" INT NOT NULL PRIMARY KEY))");
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "rt_s1"."RtXChild" ("Id" INT NOT NULL PRIMARY KEY, )"
                              R"("ParentId" INT REFERENCES "rt_s2"."RtXParent" ("Id")))");

    auto const child =
        SqlSchema::ReadTable(stmt,
                             SqlSchema::FullyQualifiedTableName {
                                 .catalog = stmt.Connection().DatabaseName(), .schema = "rt_s1", .table = "RtXChild" });
    REQUIRE(child.has_value());
    REQUIRE(UnwrapOptional(child).foreignKeys.size() == 1);
    CHECK(UnwrapOptional(child).foreignKeys[0].primaryKey.table.schema == "rt_s2");
    CHECK(UnwrapOptional(child).foreignKeys[0].primaryKey.table.table == "RtXParent");
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema::ReadTable on PostgreSQL resolves a mixed-case request without a full listing",
                 "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::POSTGRESQL)
        SKIP("only PostgreSQL folds unquoted identifiers to lower case");

    (void) stmt.ExecuteDirect("CREATE TABLE rt_orders (id INT NOT NULL PRIMARY KEY)");

    auto const resolved = SqlSchema::detail::ResolveTable(
        stmt,
        SqlSchema::FullyQualifiedTableName {
            .catalog = stmt.Connection().DatabaseName(), .schema = "", .table = "RT_Orders" });
    REQUIRE(resolved.has_value());
    CHECK(UnwrapOptional(resolved).table.name == "rt_orders");
    CHECK(UnwrapOptional(resolved).step == SqlSchema::detail::TableResolutionStep::Folded);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema::ReadTable names a foreign-key target as the catalog spells it, not as REFERENCES wrote it",
                 "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() == SqlServerType::POSTGRESQL)
        SKIP("PostgreSQL folds the unquoted REFERENCES name to a table that does not exist");

    (void) stmt.ExecuteDirect(R"(CREATE TABLE "RtSpelledParent" ("Id" INT NOT NULL PRIMARY KEY))");
    (void) stmt.ExecuteDirect(
        R"(CREATE TABLE "RtSpelledChild" ("Id" INT NOT NULL PRIMARY KEY, "ParentId" INT REFERENCES rtspelledparent ("Id")))");

    auto const child =
        SqlSchema::ReadTable(stmt,
                             SqlSchema::FullyQualifiedTableName {
                                 .catalog = stmt.Connection().DatabaseName(), .schema = "", .table = "RtSpelledChild" });
    REQUIRE(child.has_value());
    REQUIRE(UnwrapOptional(child).foreignKeys.size() == 1);
    CHECK(UnwrapOptional(child).foreignKeys[0].primaryKey.table.table == "RtSpelledParent");
    CHECK(UnwrapOptional(child).foreignKeys[0].foreignKey.table.table == "RtSpelledChild");
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema::ReadTable on SQL Server reads the identity and indexes of a name with a quote",
                 "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::MICROSOFT_SQL)
        SKIP("the identity and index catalog queries are specific to SQL Server");

    (void) stmt.ExecuteDirect(
        R"(CREATE TABLE "Rt'Quoted" ("Id" INT IDENTITY(1, 1) NOT NULL PRIMARY KEY, "Code" INT NOT NULL))");
    (void) stmt.ExecuteDirect(R"(CREATE INDEX "IX_RtQuoted_Code" ON "Rt'Quoted" ("Code"))");

    auto const table =
        SqlSchema::ReadTable(stmt,
                             SqlSchema::FullyQualifiedTableName {
                                 .catalog = stmt.Connection().DatabaseName(), .schema = "", .table = "Rt'Quoted" });
    REQUIRE(table.has_value());
    auto const& columns = UnwrapOptional(table).columns;
    auto const identity = std::ranges::find(columns, std::string("Id"), &SqlSchema::Column::name);
    REQUIRE(identity != columns.end());
    CHECK(identity->isAutoIncrement);
    REQUIRE(UnwrapOptional(table).indexes.size() == 1);
    CHECK(UnwrapOptional(table).indexes[0].name == "IX_RtQuoted_Code");
    CHECK(UnwrapOptional(table).indexes[0].columns == std::vector<std::string> { "Code" });
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema::ReadTable keeps the identity column when one statement reads two tables in light scope",
                 "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::MICROSOFT_SQL)
        SKIP("ReadTable reports identity columns on SQL Server only");

    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("RtFirstIdentity").PrimaryKeyWithAutoIncrement("Id", SqlColumnTypeDefinitions::Integer {});
    });
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("RtSecondIdentity").PrimaryKeyWithAutoIncrement("Id", SqlColumnTypeDefinitions::Integer {});
    });

    auto const database = stmt.Connection().DatabaseName();
    for (auto const* const tableName: { "RtFirstIdentity", "RtSecondIdentity" })
    {
        INFO("table " << tableName);
        auto const table = SqlSchema::ReadTable(
            stmt,
            SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = tableName },
            SqlSchema::TableReadScope::ColumnsAndPrimaryKey);
        REQUIRE(table.has_value());
        REQUIRE(UnwrapOptional(table).columns.size() == 1);
        CHECK(UnwrapOptional(table).columns[0].isAutoIncrement);
    }
}

namespace
{

/// Table names that are legal on every DBMS once quoted, but carry a character the schema reader
/// must not interpret: a double quote, a single quote, a space and a non-ASCII letter. The first two
/// close the quote of a naively spliced statement: one continues it with a second statement, the
/// other turns it into a read of another table.
std::vector<std::string> const QuotingTableNames {
    R"(Sn"); DROP TABLE "SnVictim"; --)", R"(SnParent") --)", R"(Sn"Quote)", "Sn'Apostrophe", "Sn Space", "Sn\xC3\x9Cmlaut",
};

/// Table names holding the two LIKE wildcards of a catalog search pattern, and its escape character.
std::vector<std::string> const WildcardTableNames { "SnPct%x", "SnUnder_x", R"(SnSlash\x)" };

/// Tables that the wildcard names, read as search patterns, would also match: the escape character
/// is matched by a one-character wildcard, which also matches "SnSlashYx".
std::vector<std::string> const DecoyTableNames { "SnPctDecoyx", "SnUnderYx", "SnSlashYx" };

/// Drops every table the unusual-name tests create, children before the parent; the fixture's own
/// sweep cannot drop a table whose name holds a double quote.
void DropUnusualNameTables(SqlStatement& stmt)
{
    auto names = QuotingTableNames;
    names.insert(names.end(), WildcardTableNames.begin(), WildcardTableNames.end());
    names.insert(names.end(), DecoyTableNames.begin(), DecoyTableNames.end());
    names.emplace_back("SnVictim");
    names.emplace_back("SnParent");
    for (auto const& name: names)
        (void) stmt.ExecuteDirect(std::format("DROP TABLE IF EXISTS {}", SqlQueryFormatter::QuoteIdentifier(name)));
}

/// Drops the unusual-name tables before a test and again when it ends, whichever way it ends.
class UnusualNameTables
{
  public:
    /// Creates the parent, the victim and the decoy tables, and one child table per name in @p names.
    /// @param stmt The statement to create and later drop the tables with.
    /// @param names The child tables: each has the columns "own_pk" (its primary key) and "parent_ref"
    ///              (a foreign key to "SnParent").
    UnusualNameTables(SqlStatement& stmt, std::vector<std::string> const& names):
        _stmt { stmt }
    {
        DropUnusualNameTables(stmt);
        (void) stmt.ExecuteDirect(R"(CREATE TABLE "SnParent" ("pk" INT NOT NULL PRIMARY KEY))");
        (void) stmt.ExecuteDirect(R"(CREATE TABLE "SnVictim" ("pk" INT NOT NULL PRIMARY KEY))");
        for (auto const& decoy: DecoyTableNames)
            (void) stmt.ExecuteDirect(
                std::format(R"(CREATE TABLE {} ("decoy_pk" INT NOT NULL PRIMARY KEY, "decoy_col" INT NULL))",
                            SqlQueryFormatter::QuoteIdentifier(decoy)));
        for (auto const& name: names)
            (void) stmt.ExecuteDirect(std::format(R"(CREATE TABLE {} ("own_pk" INT NOT NULL PRIMARY KEY,
                                                                      "parent_ref" INT NOT NULL,
                                                                      FOREIGN KEY ("parent_ref") REFERENCES "SnParent" ("pk")))",
                                                  SqlQueryFormatter::QuoteIdentifier(name)));
    }

    UnusualNameTables(UnusualNameTables const&) = delete;
    UnusualNameTables(UnusualNameTables&&) = delete;
    UnusualNameTables& operator=(UnusualNameTables const&) = delete;
    UnusualNameTables& operator=(UnusualNameTables&&) = delete;

    ~UnusualNameTables()
    {
        try
        {
            DropUnusualNameTables(_stmt);
        }
        catch (std::exception const& error)
        {
            std::println(stderr, "Dropping the unusual-name tables failed: {}", error.what());
        }
    }

  private:
    SqlStatement& _stmt;
};

/// Checks that @p table describes a child table that UnusualNameTables created, and nothing else.
void CheckDescribesOwnTable(SqlSchema::Table const& table)
{
    auto columnNames = std::vector<std::string> {};
    for (auto const& column: table.columns)
        columnNames.emplace_back(column.name);
    CHECK(columnNames == std::vector<std::string> { "own_pk", "parent_ref" });
    CHECK(table.primaryKeys == std::vector<std::string> { "own_pk" });
    REQUIRE(table.foreignKeys.size() == 1);
    CHECK(table.foreignKeys.front().foreignKey.columns == std::vector<std::string> { "parent_ref" });
    CHECK(table.foreignKeys.front().primaryKey.table.table == "SnParent");
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema::ReadAllTables reads a table whose name holds a quote", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    auto const created = UnusualNameTables { stmt, QuotingTableNames };

    auto const schema = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");

    // A name that closes the quote must not have run the statement it continues with.
    CHECK(std::ranges::contains(schema, "SnVictim", &SqlSchema::Table::name));

    for (auto const& name: QuotingTableNames)
    {
        INFO("table " << name);
        auto const table = std::ranges::find(schema, name, &SqlSchema::Table::name);
        REQUIRE(table != schema.end());
        CheckDescribesOwnTable(*table);
    }
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema reads a table whose name holds a search-pattern wildcard as that table alone",
                 "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    auto const created = UnusualNameTables { stmt, WildcardTableNames };
    auto const database = stmt.Connection().DatabaseName();

    auto const schema = SqlSchema::ReadAllTables(stmt, database, /*schema=*/"");
    for (auto const& name: WildcardTableNames)
    {
        INFO("ReadAllTables, table " << name);
        auto const table = std::ranges::find(schema, name, &SqlSchema::Table::name);
        REQUIRE(table != schema.end());
        CheckDescribesOwnTable(*table);
    }

    for (auto const& name: WildcardTableNames)
    {
        INFO("ReadTable, table " << name);
        auto const table = SqlSchema::ReadTable(
            stmt, SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = name });
        REQUIRE(table.has_value());
        CheckDescribesOwnTable(table.value_or(SqlSchema::Table {}));
    }
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema::ReadAllTables of a schema whose name holds _ lists that schema alone",
                 "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() == SqlServerType::SQLITE)
        SKIP("SQLite has no schemas to create");

    // "sn_a" read as a search pattern also matches "snXa".
    auto const dropAll = [&] {
        for (auto const* const schema: { "sn_a", "snXa" })
        {
            auto const quoted = SqlQueryFormatter::QuoteIdentifier(schema);
            (void) stmt.ExecuteDirect(
                std::format("DROP TABLE IF EXISTS {}.{}", quoted, SqlQueryFormatter::QuoteIdentifier("t")));
            (void) stmt.ExecuteDirect(std::format("DROP SCHEMA IF EXISTS {}", quoted));
        }
    };
    dropAll();
    for (auto const* const schema: { "sn_a", "snXa" })
    {
        auto const quoted = SqlQueryFormatter::QuoteIdentifier(schema);
        (void) stmt.ExecuteDirect(std::format("CREATE SCHEMA {}", quoted));
        (void) stmt.ExecuteDirect(std::format(R"(CREATE TABLE {}."t" ("id" INT NOT NULL PRIMARY KEY))", quoted));
    }

    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), "sn_a");
    auto schemas = std::vector<std::string> {};
    for (auto const& table: tables)
        schemas.emplace_back(table.schema);
    dropAll();
    CHECK(schemas == std::vector<std::string> { "sn_a" });
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema reads a SQLite column default as the table declares it", "[SqlSchema][SQLite]")
{
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::SQLITE)
        SKIP("SQLite-only: its driver reports a string default without its quotes");

    (void) stmt.ExecuteDirect(R"(CREATE TABLE "SnDefaults" ("id" INTEGER PRIMARY KEY, "word" TEXT DEFAULT 'it''s',)"
                              R"( "number" INTEGER DEFAULT -1, "stamp" TEXT DEFAULT (datetime('now')), "none" TEXT))");
    auto const table = SqlSchema::ReadTable(
        stmt, SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = {}, .table = "SnDefaults" });
    REQUIRE(table.has_value());
    auto const defaultOf = [&](std::string_view name) {
        auto const column = std::ranges::find(table->columns, name, &SqlSchema::Column::name);
        return column == table->columns.end() ? std::string { "<missing>" } : column->defaultValue;
    };
    CHECK(defaultOf("word") == "'it''s'");
    CHECK(defaultOf("number") == "-1");
    CHECK(defaultOf("stamp") == "datetime('now')");
    CHECK(defaultOf("none").empty());
    (void) stmt.ExecuteDirect(R"(DROP TABLE "SnDefaults")");
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlSchema: ReadAllTables and ReadTable describe the size of a column alike (#734.46)",
                 "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("SizedColumns")
            .PrimaryKey("id", SqlColumnTypeDefinitions::Integer {})
            .RequiredColumn("name", SqlColumnTypeDefinitions::Varchar { .size = 37 })
            .RequiredColumn("price", SqlColumnTypeDefinitions::Decimal { .precision = 12, .scale = 3 });
    });

    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), "");
    auto const batched = std::ranges::find(tables, std::string { "SizedColumns" }, &SqlSchema::Table::name);
    REQUIRE(batched != tables.end());
    REQUIRE(batched->columns.size() == 3);
    CHECK(batched->columns[1].size == 37);
    // The SQLite ODBC driver tells the two numbers in the other order.
    if (stmt.Connection().ServerType() != SqlServerType::SQLITE)
    {
        CHECK(batched->columns[2].size == 12);
        CHECK(batched->columns[2].decimalDigits == 3);
    }

    auto const single =
        SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "SizedColumns" }).value_or(SqlSchema::Table {});
    REQUIRE(single.columns.size() == 3);
    for (auto const& [one, other]: std::views::zip(single.columns, batched->columns))
    {
        CAPTURE(one.name);
        CHECK(one.size == other.size);
        CHECK(one.decimalDigits == other.decimalDigits);
    }
}

TEST_CASE_METHOD(SqlTestFixture, "SqlSchema: money keeps its decimals", "[SqlSchema]")
{
    auto stmt = SqlStatement {};
    auto const serverType = stmt.Connection().ServerType();
    if (serverType == SqlServerType::SQLITE)
        SKIP("SQLite has no type money");
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "Prices" ("id" INTEGER NOT NULL PRIMARY KEY, "price" MONEY))");

    auto const expected = SqlColumnTypeDefinitions::Decimal {
        .precision = 19,
        .scale = std::size_t { serverType == SqlServerType::MICROSOFT_SQL ? 4U : 2U },
    };
    auto const single =
        SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "Prices" }).value_or(SqlSchema::Table {});
    REQUIRE(single.columns.size() == 2);
    CHECK(single.columns.at(1).type == SqlColumnTypeDefinition { expected });
    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), "");
    auto const batched = std::ranges::find(tables, std::string { "Prices" }, &SqlSchema::Table::name);
    REQUIRE(batched != tables.end());
    CHECK(batched->columns.at(1).type == SqlColumnTypeDefinition { expected });
}
