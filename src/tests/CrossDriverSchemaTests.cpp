// SPDX-License-Identifier: Apache-2.0
//
// SqlSchema read through both drivers: what the native driver's SQL catalog reports for a database must be what the
// ODBC catalog functions report for it, apart from the justified differences. Built only when both the ODBC and the
// SQLite3 driver are enabled.

#include "CrossDriverSupport.hpp"

#include <Lightweight/SqlColumnTypeDefinitions.hpp>
#include <Lightweight/SqlQuery/Migrate.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>
#include <Lightweight/SqlStatistics.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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

/// @return Whether @p tables has a table named @p table.
bool HasTable(SqlSchema::TableList const& tables, std::string_view table)
{
    return std::ranges::contains(tables, table, &SqlSchema::Table::name);
}

/// @return Whether @p tables has a table named @p table with a column named @p column.
bool HasColumn(SqlSchema::TableList const& tables, std::string_view table, std::string_view column)
{
    auto const found = std::ranges::find(tables, table, &SqlSchema::Table::name);
    return found != tables.end() && std::ranges::contains(found->columns, column, &SqlSchema::Column::name);
}

/// The differences between the two readings of the parity schema that are ODBC driver artefacts or documented native
/// rules, never a native defect. Measured with the Windows build of the SQLite ODBC driver.
inline constexpr auto JustifiedTypeDifferences = std::array<std::string_view, 34> {
    // The SQLite ODBC driver reports its NUM_PREC_RADIX (10) as DECIMAL_DIGITS of every column; natively the digits are
    // those the declaration states (DECIMAL(10, 2): 2), else 0.
    "Parent.id.decimalDigits: odbc 10, native 0",
    "AllTypes.id.decimalDigits: odbc 10, native 0",
    "AllTypes.c_bigint.decimalDigits: odbc 10, native 0",
    "AllTypes.c_binary.decimalDigits: odbc 10, native 0",
    "AllTypes.c_bool.decimalDigits: odbc 10, native 0",
    "AllTypes.c_char.decimalDigits: odbc 10, native 0",
    "AllTypes.c_date.decimalDigits: odbc 10, native 0",
    "AllTypes.c_datetime.decimalDigits: odbc 10, native 0",
    "AllTypes.c_decimal.decimalDigits: odbc 10, native 2",
    "AllTypes.c_guid.decimalDigits: odbc 10, native 0",
    "AllTypes.c_integer.decimalDigits: odbc 10, native 0",
    "AllTypes.c_nchar.decimalDigits: odbc 10, native 0",
    "AllTypes.c_nvarchar.decimalDigits: odbc 10, native 0",
    "AllTypes.c_real24.decimalDigits: odbc 10, native 0",
    "AllTypes.c_real53.decimalDigits: odbc 10, native 0",
    "AllTypes.c_smallint.decimalDigits: odbc 10, native 0",
    "AllTypes.c_text.decimalDigits: odbc 10, native 0",
    "AllTypes.c_time.decimalDigits: odbc 10, native 0",
    "AllTypes.c_timestamp.decimalDigits: odbc 10, native 0",
    "AllTypes.c_tinyint.decimalDigits: odbc 10, native 0",
    "AllTypes.c_varbinary.decimalDigits: odbc 10, native 0",
    "AllTypes.c_varchar.decimalDigits: odbc 10, native 0",
    "AllTypes.c_default.decimalDigits: odbc 10, native 0",
    "AllTypes.parent_id.decimalDigits: odbc 10, native 0",
    "Composite.a.decimalDigits: odbc 10, native 0",
    "Composite.b.decimalDigits: odbc 10, native 0",
    "Composite.u.decimalDigits: odbc 10, native 0",
    // The SQLite ODBC driver reports COLUMN_SIZE 9 for INTEGER; natively INTEGER has the 10 digits of a 32-bit integer.
    "Parent.id.size: odbc 9, native 10",
    "AllTypes.id.size: odbc 9, native 10",
    "AllTypes.c_integer.size: odbc 9, native 10",
    "AllTypes.c_default.size: odbc 9, native 10",
    "Composite.a.size: odbc 9, native 10",
    "Composite.u.size: odbc 9, native 10",
    // The SQLite ODBC driver reports the scale of DECIMAL(p, s) as COLUMN_SIZE; natively the size is the precision p.
    "AllTypes.c_decimal.size: odbc 2, native 10",
};

} // namespace

TEST_CASE("CrossDriver: SqlSchema reads every column type Lightweight creates the same through both drivers",
          "[CrossDriver][SqlSchema]")
{
    auto const database = TemporaryDatabase {};
    {
        auto connection = database.Open(SqlDriverId::Sqlite3);
        CreateLightweightTypesSchema(connection);
    }
    auto const odbc = SchemaThrough(database, SqlDriverId::Odbc);
    auto const native = SchemaThrough(database, SqlDriverId::Sqlite3);
    REQUIRE(odbc.size() == 3); // Parent, AllTypes, Composite (sqlite_sequence is skipped)
    REQUIRE(native.size() == 3);
    CheckSchemaParity(SchemaDifferences(odbc, native), JustifiedTypeDifferences);
}

namespace
{

/// Reads the whole schema through @p driver on a connection that has created a temporary table shadowing the main
/// table "t" (and one more temporary table), so the reading sees both schemas.
/// @return The schema summarized by SchemaSummary.
std::string SchemaSummaryWithShadowingTempTable(TemporaryDatabase const& database, SqlDriverId driver)
{
    auto connection = database.Open(driver);
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(R"(CREATE TEMP TABLE "t" ("x" TEXT, "y" INT UNIQUE))");
    (void) stmt.ExecuteDirect(R"(CREATE TEMP TABLE "only_temp" ("z" INT))");
    return SchemaSummary(SqlSchema::ReadAllTables(stmt, "", ""));
}

} // namespace

// A temporary table shadows the main table of its name for unqualified names: the catalog reads main, the schema the
// table list comes from, for every part of the table.
TEST_CASE("CrossDriver: SqlSchema reads the main table that a temporary table shadows", "[CrossDriver][SqlSchema]")
{
    auto const database =
        TemporaryDatabase { R"(CREATE TABLE "p" ("id" INTEGER PRIMARY KEY);)"
                            R"(CREATE TABLE "t" ("a" INTEGER PRIMARY KEY, "b" TEXT UNIQUE, "c" INT REFERENCES "p" ("id"));)"
                            R"(CREATE INDEX "t_c" ON "t" ("c"))" };
    CHECK(SchemaSummaryWithShadowingTempTable(database, SqlDriverId::Sqlite3)
          == "p: columns ['id'], primary keys ['id'], unique ['id'], indexes [], foreign keys [],"
             " external [..t(c) -> ..p(id)];"
             " t: columns ['a', 'b', 'c'], primary keys ['a'], unique ['a', 'b'],"
             " indexes [sqlite_autoindex_t_1(b) unique, t_c(c)], foreign keys [..t(c) -> ..p(id)], external []");
    // The SQLite ODBC driver lists the tables of main only, but reads every other part of a table by its unqualified
    // name, which the temporary table shadows: the columns, keys and indexes of temp.t under the name of main.t.
    CheckWindowsMeasuredOdbcOutcome(
        "the schema with a shadowing temporary table",
        SchemaSummaryWithShadowingTempTable(database, SqlDriverId::Odbc),
        "p: columns ['id'], primary keys ['id'], unique ['id'], indexes [], foreign keys [], external [];"
        " t: columns ['x', 'y'], primary keys [], unique ['y'], indexes [sqlite_autoindex_t_1(y) unique],"
        " foreign keys [], external []");
}

namespace
{

/// The awkward schema of Review Focus 2, one statement per element, written through ODBC by the test.
inline constexpr auto AwkwardSchemaStatements = std::array<std::string_view, 8> {
    R"(CREATE TABLE "parent"("id" INTEGER PRIMARY KEY, "code" varchar UNIQUE, "n" INT NOT NULL DEFAULT 0, "s" STRING))",
    R"(CREATE TABLE "child"("id" integer primary key, "p1" INT REFERENCES "parent"("id"),
                            "p2" INT REFERENCES "parent"("id"), "total" REAL GENERATED ALWAYS AS ("p1" + "p2")))",
    R"(CREATE TABLE "kv"("k" TEXT PRIMARY KEY, "v" BLOB) WITHOUT ROWID)",
    R"(CREATE TABLE "untyped"("a", "b"))",
    R"(CREATE TABLE "Ünïcode"("x" decimal(5,1)))",
    R"(CREATE INDEX "child_expr" ON "child"(lower("id")))",
    R"(CREATE INDEX "child_partial" ON "child"("p1") WHERE "p1" IS NOT NULL)",
    R"(CREATE VIEW "parent_view" AS SELECT "id" FROM "parent")",
};

/// The differences between the two readings of the awkward schema that are ODBC driver artefacts or documented native
/// rules for declarations Lightweight does not generate, never a native defect. Measured with the Windows build of the
/// SQLite ODBC driver.
inline constexpr auto JustifiedSchemaDifferences = std::array<std::string_view, 24> {
    // The SQLite ODBC driver reports no FK_NAME, so SqlSchema merges the two constraints child(p1) and child(p2) that
    // reference parent into one; natively FK_NAME is the constraint id, so the two stay two.
    "parent.externalForeignKeys: odbc [..child(p1) -> ..parent(id)],"
    " native [..child(p1) -> ..parent(id), ..child(p2) -> ..parent(id)]",
    // The SQLite ODBC driver reports COLUMN_SIZE 9 for INTEGER; natively INTEGER has the 10 digits of a 32-bit integer.
    "parent.id.size: odbc 9, native 10",
    "child.id.size: odbc 9, native 10",
    // INT is not a name Lightweight declares: the SQLite ODBC driver guesses SQL_INTEGER (COLUMN_SIZE 9); natively it
    // follows SQLite's affinity rule (a name containing INT has INTEGER affinity, 64-bit): BIGINT's type and size.
    "parent.n.type: odbc Integer, native Bigint",
    "parent.n.size: odbc 9, native 19",
    "child.p1.type: odbc Integer, native Bigint",
    "child.p1.size: odbc 9, native 19",
    "child.p2.type: odbc Integer, native Bigint",
    "child.p2.size: odbc 9, native 19",
    // STRING is not a name Lightweight declares: the SQLite ODBC driver guesses unsized text; natively it follows
    // SQLite's affinity rule (no INT, CHAR, CLOB, TEXT, BLOB, REAL, FLOA or DOUB: NUMERIC affinity, without "(p, s)"
    // a double): REAL's type and size.
    "parent.s.type: odbc NVarchar size=0 legacyLob=false, native Real precision=53",
    "parent.s.size: odbc 0, native 53",
    // The SQLite ODBC driver reports the scale of decimal(p, s) as COLUMN_SIZE; natively the size is the precision p.
    "Ünïcode.x.size: odbc 1, native 5",
    // The SQLite ODBC driver reports its NUM_PREC_RADIX (10) as DECIMAL_DIGITS of every column; natively the digits are
    // those the declaration states (decimal(5,1): 1), else 0.
    "parent.id.decimalDigits: odbc 10, native 0",
    "parent.code.decimalDigits: odbc 10, native 0",
    "parent.n.decimalDigits: odbc 10, native 0",
    "parent.s.decimalDigits: odbc 10, native 0",
    "child.id.decimalDigits: odbc 10, native 0",
    "child.p1.decimalDigits: odbc 10, native 0",
    "child.p2.decimalDigits: odbc 10, native 0",
    "kv.k.decimalDigits: odbc 10, native 0",
    "kv.v.decimalDigits: odbc 10, native 0",
    "untyped.a.decimalDigits: odbc 10, native 0",
    "untyped.b.decimalDigits: odbc 10, native 0",
    "Ünïcode.x.decimalDigits: odbc 10, native 1",
};

/// Writes the awkward schema into @p database through an ODBC connection, closed on return: each statement with its
/// own ExecuteDirect (multi-statement execution through the SQLite ODBC driver is not relied on).
void WriteAwkwardSchemaThroughOdbc(TemporaryDatabase const& database)
{
    auto connection = database.Open(SqlDriverId::Odbc);
    auto stmt = SqlStatement { connection };
    for (auto const statement: AwkwardSchemaStatements)
        (void) stmt.ExecuteDirect(statement);
}

} // namespace

// Review Focus 2
TEST_CASE("CrossDriver: SqlSchema of a database ODBC wrote, with declarations Lightweight does not create",
          "[CrossDriver][SqlSchema]")
{
    auto const database = TemporaryDatabase {};
    WriteAwkwardSchemaThroughOdbc(database); // closed before reading
    auto const odbc = SchemaThrough(database, SqlDriverId::Odbc);
    auto const native = SchemaThrough(database, SqlDriverId::Sqlite3);
    CheckSchemaParity(SchemaDifferences(odbc, native), JustifiedSchemaDifferences);
    // Native rules hold on every platform, whatever ODBC says:
    CHECK(ColumnNamed(native, "untyped", "a").type
          == SqlColumnTypeDefinition { SqlColumnTypeDefinitions::NVarchar { .size = 0 } });
    CHECK(ColumnNamed(native, "parent", "n").type == SqlColumnTypeDefinition { SqlColumnTypeDefinitions::Bigint {} });
    CHECK(TableNamed(native, "parent").externalForeignKeys.size() == 2); // two constraints stay two (FK_NAME = id)
    CHECK_FALSE(HasColumn(native, "child", "total"));                    // generated: omitted (Decision 10)
    CHECK_FALSE(HasTable(native, "parent_view"));
}

TEST_CASE("CrossDriver: SqlSchema::ReadTable and FindTablesNamed agree through both drivers", "[CrossDriver][SqlSchema]")
{
    auto const database = TemporaryDatabase {};
    WriteAwkwardSchemaThroughOdbc(database);
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("driver {}", Driver::NameOf(driver)));
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };
        auto const child = SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "CHILD" });
        REQUIRE(child.has_value());
        CHECK(child.value_or(SqlSchema::Table {}).name == "child"); // the catalog's spelling
        CHECK_FALSE(SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "no_such" }).has_value());
        CHECK(SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "Ünïcode" }).has_value());
        // "_" matches only itself: "c_ild" finds no table, while "child" (the positive control) finds it.
        auto const tablesNamed = [&stmt](std::string_view name) {
            auto const found = SqlSchema::detail::FindTablesNamed(stmt, "", "", name);
            REQUIRE(found.has_value()); // the driver can match a name literally
            auto names = std::vector<std::string> {};
            for (auto const& table: found.value_or(std::vector<SqlSchema::detail::TableWithSchema> {}))
                names.push_back(table.name);
            return names;
        };
        CHECK(tablesNamed("c_ild").empty());
        CHECK(tablesNamed("child") == std::vector<std::string> { "child" });
        auto const parent = SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = "parent" });
        REQUIRE(parent.has_value());
        auto const externalForeignKeys = parent.value_or(SqlSchema::Table {}).externalForeignKeys.size();
        if (driver == SqlDriverId::Sqlite3)
            CHECK(externalForeignKeys == 2);
        else // merged: the ODBC driver reports no FK_NAME
            CheckWindowsMeasuredOdbcOutcome("external foreign keys of parent", std::to_string(externalForeignKeys), "1");
    }
}

namespace
{

/// A table name holding a double quote, a parenthesis and a semicolon followed by further text: one name, read as data.
constexpr auto StatementLikeTableName = std::string_view { R"(t"); DROP TABLE "other"; --)" };

/// A table name holding a double quote.
constexpr auto QuotedTableName = std::string_view { R"(a"b)" };

/// @return The SQL that creates the two unusual tables (a primary key and a unique column each) and a table "other"
///         with two rows.
std::string UnusualNameSchemaSql()
{
    auto sql = std::string { R"(CREATE TABLE "other" ("id" INTEGER PRIMARY KEY); INSERT INTO "other" VALUES (1), (2);)" };
    for (auto const name: { StatementLikeTableName, QuotedTableName })
        sql += std::format(R"(CREATE TABLE {} ("k" TEXT PRIMARY KEY, "u" INT UNIQUE);)",
                           SqlQueryFormatter::QuoteIdentifier(name));
    return sql;
}

/// Checks that @p table is one of the unusual tables named @p name, described as itself.
void CheckUnusualTable(SqlSchema::Table const& table, std::string_view name)
{
    CHECK(table.name == name);
    CHECK(NamesOf(table.columns) == std::vector<std::string> { "k", "u" });
    CHECK(table.primaryKeys == std::vector<std::string> { "k" });
}

} // namespace

// A table name is data, not SQL: every catalog read takes it as one name, and the database is unchanged afterwards.
TEST_CASE("CrossDriver: SqlSchema reads a table whose name holds a quote, a parenthesis and a semicolon",
          "[CrossDriver][SqlSchema]")
{
    auto const database = TemporaryDatabase { UnusualNameSchemaSql() };
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("driver {}", Driver::NameOf(driver)));
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };

        auto const tables = SqlSchema::ReadAllTables(stmt, "", "");
        for (auto const name: { StatementLikeTableName, QuotedTableName })
        {
            INFO(std::format("table {}", name));
            REQUIRE(HasTable(tables, name));
            CheckUnusualTable(TableNamed(tables, name), name);
            auto const table = SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = {}, .table = std::string { name } });
            REQUIRE(table.has_value());
            CheckUnusualTable(table.value_or(SqlSchema::Table {}), name);
            CHECK(
                SqlSchema::AllForeignKeysFrom(stmt, { .catalog = {}, .schema = {}, .table = std::string { name } }).empty());
        }

        auto const rows = stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "other")");
        REQUIRE(rows.has_value());
        CHECK(rows.value_or(0) == 2);
    }
}

// SQLite foreign keys never cross databases (Decision 13): read in a named schema, an attached database's included, a
// foreign key names that schema for its referenced table as for its own, in both directions. The SQLite ODBC driver has
// no schemas: through it a foreign key names a referenced table without one, and SQLForeignKeys ignores the schema
// asked for - the justified ODBC difference, pinned for main, the one schema both paths can read.
TEST_CASE("Native: a foreign key of an attached schema names that schema", "[Sqlite3Driver][SqlSchema]")
{
    auto const attached = TemporaryDatabase { R"(CREATE TABLE "q" ("id" INTEGER PRIMARY KEY);)"
                                              R"(CREATE TABLE "t" ("x" TEXT PRIMARY KEY, "z" INT REFERENCES "q" ("id")))" };
    auto const database =
        TemporaryDatabase { R"(CREATE TABLE "p" ("id" INTEGER PRIMARY KEY);)"
                            R"(CREATE TABLE "t" ("a" INTEGER PRIMARY KEY, "c" INT REFERENCES "p" ("id")))" };
    auto connection = database.Open(SqlDriverId::Sqlite3);
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect(std::format(R"(ATTACH DATABASE '{}' AS "aux")", EscapedForLiteral(Utf8Path(attached.Path()))));

    auto const keysOf = [&](SqlStatement& reader, std::string_view schema) {
        auto const table = SqlSchema::ReadTable(reader, { .catalog = {}, .schema = std::string { schema }, .table = "t" });
        auto const target = std::string { schema == "aux" ? "q" : "p" };
        return std::format("read {}, from {}, to {}",
                           SchemaText(table.value_or(SqlSchema::Table {}).foreignKeys),
                           SchemaText(SqlSchema::AllForeignKeysFrom(
                               reader, { .catalog = {}, .schema = std::string { schema }, .table = "t" })),
                           SchemaText(SqlSchema::AllForeignKeysTo(
                               reader, { .catalog = {}, .schema = std::string { schema }, .table = target })));
    };
    CHECK(keysOf(stmt, "aux")
          == "read [.aux.t(z) -> .aux.q(id)], from [.aux.t(z) -> .aux.q(id)], to [.aux.t(z) -> .aux.q(id)]");
    CHECK(keysOf(stmt, "main")
          == "read [.main.t(c) -> .main.p(id)], from [.main.t(c) -> .main.p(id)], to [.main.t(c) -> .main.p(id)]");
    CHECK(keysOf(stmt, "") == "read [..t(c) -> ..p(id)], from [..t(c) -> ..p(id)], to [..t(c) -> ..p(id)]");

    auto odbcConnection = database.Open(SqlDriverId::Odbc);
    auto odbcStmt = SqlStatement { odbcConnection };
    CheckWindowsMeasuredOdbcOutcome("the foreign keys of main.t through ODBC",
                                    keysOf(odbcStmt, "main"),
                                    "read [], from [.main.t(c) -> ..p(id)], to [..t(c) -> ..p(id)]");
}

namespace
{

/// What reading the schema "nosuch", which does not exist, gives through @p stmt: the table list, table "t", the
/// foreign keys to "p" and the foreign keys from "t".
std::string ReadOfMissingSchema(SqlStatement& stmt)
{
    auto const tables = OutcomeOf([&] { return std::to_string(SqlSchema::ReadAllTables(stmt, "", "nosuch").size()); });
    auto const table = OutcomeOf([&] {
        return std::format("{}",
                           SqlSchema::ReadTable(stmt, { .catalog = {}, .schema = "nosuch", .table = "t" }).has_value());
    });
    auto const incoming = OutcomeOf([&] {
        return std::to_string(SqlSchema::AllForeignKeysTo(stmt, { .catalog = {}, .schema = "nosuch", .table = "p" }).size());
    });
    auto const outgoing = OutcomeOf([&] {
        return std::to_string(
            SqlSchema::AllForeignKeysFrom(stmt, { .catalog = {}, .schema = "nosuch", .table = "t" }).size());
    });
    return std::format("tables {}, table t {}, incoming {}, outgoing {}", tables, table, incoming, outgoing);
}

} // namespace

// A schema that does not exist holds no table: natively, reading it gives an empty list and no table, as for an absent
// table. The SQLite ODBC driver lists main's tables whatever the schema, and SqlSchema keeps only the rows of the schema
// asked for, so none is read either; the PRAGMA read of the foreign keys from "t" fails on the schema, and
// SQLForeignKeys ignores the schema (measured on Windows).
TEST_CASE("CrossDriver: SqlSchema reads no table of a schema that does not exist", "[CrossDriver][SqlSchema]")
{
    auto const database =
        TemporaryDatabase { R"(CREATE TABLE "p" ("id" INTEGER PRIMARY KEY);)"
                            R"(CREATE TABLE "t" ("a" INTEGER PRIMARY KEY, "c" INT REFERENCES "p" ("id"));)" };
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("driver {}", Driver::NameOf(driver)));
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };
        auto const outcome = ReadOfMissingSchema(stmt);
        if (driver == SqlDriverId::Sqlite3)
            CHECK(outcome == "tables 0, table t false, incoming 0, outgoing 0");
        else
            CheckWindowsMeasuredOdbcOutcome(
                "reading the schema nosuch", outcome, "tables 0, table t false, incoming 1, outgoing throws HY000");
    }
}
