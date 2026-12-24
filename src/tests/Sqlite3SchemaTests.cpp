// SPDX-License-Identifier: Apache-2.0
//
// SqlSchema read through the native SQLite3 driver alone: what its SQL catalog reports for a database, pinned exactly.
// Needs no ODBC, so it is built in every build with the SQLite3 driver.

#include "SchemaTestSupport.hpp"
#include "Utils.hpp"

#include <Lightweight/SqlColumnTypeDefinitions.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>
#include <Lightweight/SqlStatistics.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <vector>

using namespace Lightweight;
using namespace SchemaTestSupport;

namespace
{

/// @return The whole schema of @p database (ReadAllTables(stmt, "", "")), read through a native connection that is
///         closed after.
SqlSchema::TableList NativeSchemaOf(NativeTemporaryDatabase const& database)
{
    auto connection = database.Open();
    auto stmt = SqlStatement { connection };
    return SqlSchema::ReadAllTables(stmt, "", "");
}

/// What the native driver reports for one column of the parity schema beyond its type.
struct NativeColumnFields
{
    std::string_view table;
    std::string_view column;
    std::size_t size {};
    unsigned short decimalDigits {};
    std::string_view defaultValue;
};

/// The native size, decimal digits and default of every column of the parity schema: exact on every platform (the
/// parity case pins them only where the Windows measurements apply).
constexpr auto NativeParityColumnFields = std::array {
    NativeColumnFields { .table = "Parent", .column = "id", .size = 10, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "id", .size = 10, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_bigint", .size = 19, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_binary", .size = 0, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_bool", .size = 1, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_char", .size = 3, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_date", .size = 0, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_datetime", .size = 3, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_decimal", .size = 10, .decimalDigits = 2, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_guid", .size = 0, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_integer", .size = 10, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_nchar", .size = 4, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_nvarchar", .size = 30, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_real24", .size = 53, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_real53", .size = 53, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_smallint", .size = 5, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_text", .size = 0, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_time", .size = 0, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_timestamp", .size = 3, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_tinyint", .size = 3, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_varbinary", .size = 50, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_varchar", .size = 20, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "AllTypes", .column = "c_default", .size = 10, .decimalDigits = 0, .defaultValue = "42" },
    NativeColumnFields { .table = "AllTypes", .column = "parent_id", .size = 19, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "Composite", .column = "a", .size = 10, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "Composite", .column = "b", .size = 10, .decimalDigits = 0, .defaultValue = "" },
    NativeColumnFields { .table = "Composite", .column = "u", .size = 10, .decimalDigits = 0, .defaultValue = "" },
};

} // namespace

TEST_CASE("Native: SqlSchema reports the size, digits and default of every column type Lightweight creates",
          "[Sqlite3Driver][SqlSchema]")
{
    auto const database = NativeTemporaryDatabase {};
    {
        auto connection = database.Open();
        CreateLightweightTypesSchema(connection);
    }
    auto const native = NativeSchemaOf(database);
    auto columnCount = std::size_t {};
    for (auto const& table: native)
        columnCount += table.columns.size();
    CHECK(columnCount == NativeParityColumnFields.size()); // every column is pinned
    for (auto const& expected: NativeParityColumnFields)
    {
        INFO(std::format("{}.{}", expected.table, expected.column));
        auto const& column = ColumnNamed(native, expected.table, expected.column);
        CHECK(column.size == expected.size);
        CHECK(column.decimalDigits == expected.decimalDigits);
        CHECK(column.defaultValue == expected.defaultValue);
    }
}

namespace
{

/// A schema beyond what Lightweight creates: declared types outside the declared-type table, a column without one, a
/// generated column, defaults, a WITHOUT ROWID table, a composite foreign key, a REFERENCES clause spelling its table
/// in another case, a view and SQLite's own statistics table.
constexpr auto ForeignSchemaSql = std::string_view {
    R"(CREATE TABLE "Mixed" ("Id" INTEGER PRIMARY KEY, "Name" VARCHAR(20));)"
    R"(CREATE TABLE "Pair" ("x" INT, "y" INT, PRIMARY KEY ("x", "y")) WITHOUT ROWID;)"
    R"(CREATE TABLE "child" ("id" INT PRIMARY KEY, "mixed_id" INTEGER REFERENCES mixed("id"), "a" INT, "b" INT,)"
    R"( FOREIGN KEY ("a", "b") REFERENCES "Pair" ("x", "y"));)"
    R"(CREATE TABLE "untyped" ("p", "q" UNSIGNED BIG INT, "r" VARCHAR2(7), "s" CLOB, "t" blobby, "u" FLOAT8, "v" STRING,)"
    R"( "w" MONEY(19, 4), "x" NUMERIC, "z" INT DEFAULT (1 + 2), "g" INT GENERATED ALWAYS AS (z * 2),)"
    R"( "h" TEXT DEFAULT 'it''s', "k" BOOLEAN NOT NULL DEFAULT 0);)"
    R"(CREATE VIEW "v_mixed" AS SELECT * FROM "Mixed";)"
    R"(INSERT INTO "Mixed" ("Name") VALUES ('a');)"
    R"(ANALYZE)"
};

} // namespace

// The native reading of a schema Lightweight did not create, pinned exactly: the SQL catalog's table list, the fallback
// of declared types outside the table, defaults as their SQL text, keys and foreign keys in both directions.
TEST_CASE("Native: SqlSchema reads a foreign schema through the SQL catalog", "[Sqlite3Driver][SqlSchema]")
{
    using namespace SqlColumnTypeDefinitions;
    auto const database = NativeTemporaryDatabase { ForeignSchemaSql };
    auto connection = database.Open();
    auto stmt = SqlStatement { connection };
    auto const tables = SqlSchema::ReadAllTables(stmt, "", "");

    // ANALYZE creates sqlite_stat1 always, and sqlite_stat4 too where SQLite is built with SQLITE_ENABLE_STAT4 (the
    // older sqlite_stat2 and sqlite_stat3 are kept if present): only sqlite_stat1 does not depend on the build.
    auto const statTableOfTheBuild = [](std::string_view name) {
        return name == "sqlite_stat2" || name == "sqlite_stat3" || name == "sqlite_stat4";
    };
    auto names = std::vector<std::string> {};
    for (auto const& table: tables)
        if (!statTableOfTheBuild(table.name))
            names.push_back(table.name);
    CHECK(names == std::vector<std::string> { "Mixed", "Pair", "child", "untyped", "sqlite_stat1" }); // no view

    auto const& untyped = TableNamed(tables, "untyped");
    auto const typeOf = [&](std::string_view name) {
        return ColumnNamed(untyped, name).type;
    };
    CHECK(untyped.columns.size() == 12); // "g" is generated
    CHECK(typeOf("p") == SqlColumnTypeDefinition { NVarchar { .size = 0 } });
    CHECK(typeOf("q") == SqlColumnTypeDefinition { Bigint {} });
    CHECK(typeOf("r") == SqlColumnTypeDefinition { NVarchar { .size = 7 } });
    CHECK(typeOf("s") == SqlColumnTypeDefinition { NVarchar { .size = 0 } });
    CHECK(typeOf("t") == SqlColumnTypeDefinition { VarBinary { .size = 0 } });
    CHECK(typeOf("u") == SqlColumnTypeDefinition { Real { .precision = 53 } });
    CHECK(typeOf("v") == SqlColumnTypeDefinition { Real { .precision = 53 } });
    CHECK(typeOf("w") == SqlColumnTypeDefinition { Decimal { .precision = 19, .scale = 4 } });
    CHECK(typeOf("x") == SqlColumnTypeDefinition { Real { .precision = 53 } });
    CHECK(ColumnNamed(untyped, "r").dialectDependantTypeString == "VARCHAR2(7)");
    CHECK(ColumnNamed(untyped, "w").size == 19);
    CHECK(ColumnNamed(untyped, "w").decimalDigits == 4);
    CHECK(ColumnNamed(untyped, "z").defaultValue == "1 + 2");
    CHECK(ColumnNamed(untyped, "h").defaultValue == "'it''s'");
    CHECK(ColumnNamed(untyped, "k").defaultValue == "0");
    CHECK_FALSE(ColumnNamed(untyped, "k").isNullable);
    CHECK(ColumnNamed(untyped, "p").defaultValue.empty());

    auto const& mixed = TableNamed(tables, "Mixed");
    CHECK(mixed.primaryKeys == std::vector<std::string> { "Id" });
    CHECK(ColumnNamed(mixed, "Id").isUnique); // the rowid key, which has no index of its own
    CHECK(ColumnNamed(mixed, "Id").size == 10);
    REQUIRE(mixed.externalForeignKeys.size() == 1);
    CHECK(mixed.externalForeignKeys[0].foreignKey.table.table == "child");
    CHECK(mixed.externalForeignKeys[0].primaryKey.table.table == "Mixed"); // as the catalog spells it

    auto const& pair = TableNamed(tables, "Pair");
    CHECK(pair.primaryKeys == std::vector<std::string> { "x", "y" });
    CHECK_FALSE(ColumnNamed(pair, "x").isUnique); // only unique together
    REQUIRE(pair.externalForeignKeys.size() == 1);
    CHECK(pair.externalForeignKeys[0].foreignKey.columns == std::vector<std::string> { "a", "b" });
    CHECK(pair.externalForeignKeys[0].primaryKey.columns == std::vector<std::string> { "x", "y" });

    auto const& child = TableNamed(tables, "child");
    CHECK(ColumnNamed(child, "id").isUnique);
    CHECK(ColumnNamed(child, "mixed_id").isForeignKey);
    CHECK(child.foreignKeys.size() == 2);
}

// ReadTable and AllForeignKeysTo resolve a name in another case through the SQL catalog's LIKE lookup.
TEST_CASE("Native: SqlSchema::ReadTable and AllForeignKeysTo through the SQL catalog", "[Sqlite3Driver][SqlSchema]")
{
    auto const database = NativeTemporaryDatabase { ForeignSchemaSql };
    auto connection = database.Open();
    auto stmt = SqlStatement { connection };

    auto const mixed = SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "mixed" });
    REQUIRE(mixed.has_value());
    CHECK(mixed.value_or(SqlSchema::Table {}).name == "Mixed");
    CHECK_FALSE(SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "M%" }).has_value());
    CHECK_FALSE(SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "v_mixed" }).has_value());

    auto const columnsOnly = SqlSchema::ReadTable(
        stmt, { .catalog = {}, .schema = {}, .table = "child" }, SqlSchema::TableReadScope::ColumnsAndPrimaryKey);
    REQUIRE(columnsOnly.has_value());
    CHECK(columnsOnly.value_or(SqlSchema::Table {}).columns.size() == 4);
    CHECK(columnsOnly.value_or(SqlSchema::Table {}).foreignKeys.empty());

    auto const incoming = SqlSchema::AllForeignKeysTo(stmt, { .catalog = {}, .schema = {}, .table = "PAIR" });
    REQUIRE(incoming.size() == 1);
    CHECK(incoming[0].foreignKey.table.table == "child");
    CHECK(incoming[0].primaryKey.columns == std::vector<std::string> { "x", "y" });
}

// An attached database is a schema of its own: with its name, every part of a table is read from it (the table list,
// columns, keys, indexes and foreign keys), and without a name every part from main, though both hold a table "t".
TEST_CASE("Native: SqlSchema reads the schema it is given, an attached database's included", "[Sqlite3Driver][SqlSchema]")
{
    auto const attached = NativeTemporaryDatabase {
        R"(CREATE TABLE "q" ("id" INTEGER PRIMARY KEY);)"
        R"(CREATE TABLE "t" ("x" TEXT PRIMARY KEY, "y" INT UNIQUE, "z" INT REFERENCES "q" ("id"));)"
        R"(CREATE INDEX "t_z" ON "t" ("z"))"
    };
    auto const database = NativeTemporaryDatabase {
        R"(CREATE TABLE "p" ("id" INTEGER PRIMARY KEY);)"
        R"(CREATE TABLE "t" ("a" INTEGER PRIMARY KEY, "b" TEXT UNIQUE, "c" INT REFERENCES "p" ("id"));)"
        R"(CREATE INDEX "t_c" ON "t" ("c"))"
    };
    auto connection = database.Open();
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(std::format(R"(ATTACH DATABASE '{}' AS "aux")", EscapedForLiteral(Utf8Path(attached.Path()))));

    auto const mainSummary = std::string {
        "p: columns ['id'], primary keys ['id'], unique ['id'], indexes [], foreign keys [], external [..t(c) -> ..p(id)];"
        " t: columns ['a', 'b', 'c'], primary keys ['a'], unique ['a', 'b'],"
        " indexes [sqlite_autoindex_t_1(b) unique, t_c(c)], foreign keys [..t(c) -> ..p(id)], external []"
    };
    CHECK(SchemaSummary(SqlSchema::ReadAllTables(stmt, "", "")) == mainSummary);
    // A foreign key names its own table in the schema read, as on the ODBC path, and natively its referenced table too,
    // as do the incoming foreign keys: SQLite foreign keys never cross databases (Decision 13).
    CHECK(SchemaSummary(SqlSchema::ReadAllTables(stmt, "", "main"))
          == "p: columns ['id'], primary keys ['id'], unique ['id'], indexes [], foreign keys [],"
             " external [.main.t(c) -> .main.p(id)];"
             " t: columns ['a', 'b', 'c'], primary keys ['a'], unique ['a', 'b'],"
             " indexes [sqlite_autoindex_t_1(b) unique, t_c(c)], foreign keys [.main.t(c) -> .main.p(id)], external []");
    CHECK(SchemaSummary(SqlSchema::ReadAllTables(stmt, "", "aux"))
          == "q: columns ['id'], primary keys ['id'], unique ['id'], indexes [], foreign keys [],"
             " external [.aux.t(z) -> .aux.q(id)];"
             " t: columns ['x', 'y', 'z'], primary keys ['x'], unique ['x', 'y'],"
             " indexes [sqlite_autoindex_t_2(y) unique, t_z(z)], foreign keys [.aux.t(z) -> .aux.q(id)], external []");

    auto const attachedTable = SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = "aux", .table = "t" });
    REQUIRE(attachedTable.has_value());
    CHECK(attachedTable.value_or(SqlSchema::Table {}).schema == "aux");
    CHECK(SchemaTestSupport::NamesOf(attachedTable.value_or(SqlSchema::Table {}).columns)
          == std::vector<std::string> { "x", "y", "z" });
    auto const mainTable = SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "t" });
    REQUIRE(mainTable.has_value());
    CHECK(SchemaTestSupport::NamesOf(mainTable.value_or(SqlSchema::Table {}).columns)
          == std::vector<std::string> { "a", "b", "c" });
    CHECK_FALSE(SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = "aux", .table = "p" }).has_value());
}

// The schema an attached database is read under is a name like any other: one holding a double quote is read as itself.
TEST_CASE("Native: SqlSchema reads an attached database whose name holds a double quote", "[Sqlite3Driver][SqlSchema]")
{
    auto const attached = NativeTemporaryDatabase {
        R"(CREATE TABLE "q" ("id" INTEGER PRIMARY KEY);)"
        R"(CREATE TABLE "t" ("x" TEXT PRIMARY KEY, "y" INT UNIQUE, "z" INT REFERENCES "q" ("id"));)"
        R"(CREATE INDEX "t_z" ON "t" ("z"))"
    };
    auto const database = NativeTemporaryDatabase { R"(CREATE TABLE "t" ("a" INTEGER PRIMARY KEY))" };
    auto connection = database.Open();
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(
        std::format(R"(ATTACH DATABASE '{}' AS "a""b")", EscapedForLiteral(Utf8Path(attached.Path()))));

    auto const schema = std::string { R"(a"b)" };
    CHECK(SchemaSummary(SqlSchema::ReadAllTables(stmt, "", schema))
          == "q: columns ['id'], primary keys ['id'], unique ['id'], indexes [], foreign keys [],"
             " external [.a\"b.t(z) -> .a\"b.q(id)];"
             " t: columns ['x', 'y', 'z'], primary keys ['x'], unique ['x', 'y'],"
             " indexes [sqlite_autoindex_t_2(y) unique, t_z(z)], foreign keys [.a\"b.t(z) -> .a\"b.q(id)], external []");
    auto const table = SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = schema, .table = "t" });
    REQUIRE(table.has_value());
    CHECK(SchemaTestSupport::NamesOf(table.value_or(SqlSchema::Table {}).columns)
          == std::vector<std::string> { "x", "y", "z" });
    CHECK(SqlSchema::AllForeignKeysTo(stmt, { .catalog = {}, .schema = schema, .table = "q" }).size() == 1);
}

// ReadTable asks whether a named schema exists once, not once more for every catalog read of the table and of the tables
// its foreign keys name: the statements one ReadTable runs are counted, for a table with foreign keys to three tables.
TEST_CASE("Native: ReadTable checks that its schema exists once", "[Sqlite3Driver][SqlSchema]")
{
    auto const database =
        NativeTemporaryDatabase { R"(CREATE TABLE "p1" ("id" INTEGER PRIMARY KEY);)"
                                  R"(CREATE TABLE "p2" ("id" INTEGER PRIMARY KEY);)"
                                  R"(CREATE TABLE "p3" ("id" INTEGER PRIMARY KEY);)"
                                  R"(CREATE TABLE "t" ("a" INTEGER PRIMARY KEY, "x" INT REFERENCES "p1" ("id"),)"
                                  R"( "y" INT REFERENCES "p2" ("id"), "z" INT REFERENCES "p3" ("id")))" };
    auto connection = database.Open();
    auto stmt = SqlStatement { connection };

    auto const statisticsEnabled = ScopedSqlStatisticsEnabled {};
    auto const before = SqlStatistics::Instance().Snapshot();
    auto const table = SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = "main", .table = "t" });
    auto const after = SqlStatistics::Instance().Snapshot();

    REQUIRE(table.has_value());
    CHECK(table.value_or(SqlSchema::Table {}).foreignKeys.size() == 3);
    auto const delta = [&](SqlStatisticsOperation operation) {
        return after[operation].Total() - before[operation].Total();
    };
    INFO(std::format("prepared {}, executed {}, executed directly {}",
                     delta(SqlStatisticsOperation::Prepare),
                     delta(SqlStatisticsOperation::Execute),
                     delta(SqlStatisticsOperation::ExecuteDirect)));
    // 9 catalog reads, each prepared with its names bound (more when the schema was asked for again by both foreign-key
    // reads and for each referenced table), and the formatter's two queries for the indexes and the column details. Natively
    // the primary-key and outgoing foreign-key reads are bound catalog texts too (Decision 15): with the PRAGMA texts they
    // ran as two direct executions instead.
    CHECK(delta(SqlStatisticsOperation::Prepare) == 9);
    CHECK(delta(SqlStatisticsOperation::ExecuteDirect) == 2);
    CHECK(delta(SqlStatisticsOperation::Execute) == 0);
}
