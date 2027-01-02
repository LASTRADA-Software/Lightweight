// SPDX-License-Identifier: Apache-2.0

// Regression tests for the backup and restore findings of the second bug review (#734): what a database holds comes back
// from an archive, or the backup says what does not. The number in a test's comment is the finding's.

#include "../Utils.hpp"
#include "BackupRegressionSupport.hpp"

#include <Lightweight/SqlBackup.hpp>
#include <Lightweight/SqlBackup/ArchiveAdaption.hpp>
#include <Lightweight/SqlBackup/Common.hpp>
#include <Lightweight/SqlBackup/Restore.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlQueryFormatter.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>
#include <Lightweight/Zip/ZipArchive.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

using namespace Lightweight;
using namespace std::string_literals;
using SqlBackup::BackupValue;
using SqlBackup::Tests::BackupRegressionFixture;
using SqlBackup::Tests::MakeChunk;

namespace
{

/// Writes an archive with the one table `t`, as a backup of another database would.
/// @param archive The archive.
/// @param server The name of the database system it comes from.
/// @param columns The columns, as in metadata.json. The first one is the key.
/// @param rows The rows.
void WriteForeignArchive(std::filesystem::path const& archive,
                         std::string_view server,
                         std::vector<nlohmann::json> const& columns,
                         std::vector<std::vector<BackupValue>> const& rows)
{
    auto const metadata = nlohmann::json {
        { "format_version", "1.0" },
        { "schema_name", "" },
        { "server", { { "name", server } } },
        { "schema",
          nlohmann::json::array({ { { "name", "t" },
                                    { "rows", rows.size() },
                                    { "columns", columns },
                                    { "foreign_keys", nlohmann::json::array() },
                                    { "indexes", nlohmann::json::array() },
                                    { "primary_keys", nlohmann::json::array({ "id" }) } } }) },
    };
    auto zip = Zip::ZipArchive::CreateOrTruncate(archive);
    REQUIRE(zip.has_value());
    REQUIRE(zip->AddString("metadata.json", metadata.dump()).has_value());
    REQUIRE(zip->AddString("data/t/0001.msgpack", MakeChunk(rows)).has_value());
    REQUIRE(zip->Close().has_value());
}

/// A nullable column of metadata.json.
[[nodiscard]] nlohmann::json ArchivedColumn(std::string_view name, std::string_view type, nlohmann::json const& more = {})
{
    auto column = nlohmann::json { { "name", name },        { "type", type },       { "is_primary_key", false },
                                   { "is_nullable", true }, { "is_unique", false }, { "is_auto_increment", false } };
    if (!more.is_null())
        column.update(more);
    return column;
}

/// The key column `id` of metadata.json.
[[nodiscard]] nlohmann::json ArchivedKey(nlohmann::json const& more = {})
{
    auto key = ArchivedColumn("id", "integer", more);
    key["is_primary_key"] = true;
    key["is_nullable"] = false;
    return key;
}

} // namespace

// ------------------------------------------------------------------------------------------------ between databases

// Finding 1
TEST_CASE_METHOD(BackupRegressionFixture,
                 "A SERIAL key of PostgreSQL counts up wherever it is restored",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    WriteForeignArchive(Archive(),
                        "PostgreSQL",
                        { ArchivedKey({ { "default_value", "nextval('t_id_seq'::regclass)" } }),
                          ArchivedColumn("v", "varchar", { { "size", 20 }, { "default_value", "'x'::character varying" } }),
                          ArchivedColumn("ok", "bool", { { "default_value", "true" } }),
                          ArchivedColumn("at", "timestamp", { { "default_value", "now()" } }) },
                        { { int64_t { 1 }, "a"s, true, "2024-01-02T03:04:05.000"s },
                          { int64_t { 2 }, "b"s, false, "2024-01-02T03:04:05.000"s } });
    CHECK(Restore().empty());
    Execute({ R"(INSERT INTO "t" ("ok") VALUES ()"s + (Runs(SqlServerType::POSTGRESQL) ? "FALSE" : "0") + ")" });
    CHECK(Scalar(R"(SELECT "id" FROM "t" WHERE "v" = 'x')") == 3);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "t" WHERE "v" = 'x' AND "at" IS NOT NULL)") == 1);
}

// Finding 1
TEST_CASE("The default of a column is written the way the target database does", "[SqlBackup][regression]")
{
    using namespace SqlColumnTypeDefinitions;
    using SqlBackup::detail::TranslateColumnDefault;
    auto const& sqlite = SqlQueryFormatter::Sqlite();
    auto const& postgres = SqlQueryFormatter::PostgrSQL();
    auto const& sqlServer = SqlQueryFormatter::SqlServer();

    CHECK(TranslateColumnDefault(sqlite, Varchar { 10 }, "'x'::character varying") == "'x'");
    CHECK(TranslateColumnDefault(sqlServer, Varchar { 10 }, "'it''s :: (x)'::character varying") == "'it''s :: (x)'");
    CHECK(TranslateColumnDefault(sqlServer, NVarchar { 10 }, "'ä'::text") == "N'ä'");
    CHECK(TranslateColumnDefault(postgres, NVarchar { 10 }, "(N'ä')") == "N'ä'"); // standard SQL, which it reads
    CHECK(TranslateColumnDefault(sqlite, NVarchar { 10 }, "(N'ä')") == "'ä'");
    CHECK(TranslateColumnDefault(postgres, Integer {}, "((5))") == "5");
    CHECK(TranslateColumnDefault(postgres, Integer {}, "(-1)") == "-1");

    CHECK(TranslateColumnDefault(sqlServer, Bool {}, "true") == sqlServer.BooleanLiteral(true));
    CHECK(TranslateColumnDefault(postgres, Bool {}, "((0))") == postgres.BooleanLiteral(false));

    CHECK(TranslateColumnDefault(sqlite, Timestamp {}, "now()") == "CURRENT_TIMESTAMP");
    CHECK(TranslateColumnDefault(sqlite, Date {}, "(getdate())") == "CURRENT_DATE");
    CHECK(TranslateColumnDefault(postgres, Guid {}, "(newid())") == postgres.CommonDefaultLiteral(CommonDefault::NewUuid));

    // Binary values, in the form every dialect reports them (finding 4 of #743).
    for (auto const* const literal: { "0x01aB", "X'01AB'", R"('\x01ab'::bytea)", R"(E'\\x01ab')" })
    {
        CAPTURE(literal);
        CHECK(TranslateColumnDefault(sqlite, VarBinary { 10 }, literal) == "X'01AB'");
        CHECK(TranslateColumnDefault(postgres, VarBinary { 10 }, literal) == R"('\x01AB')");
        CHECK(TranslateColumnDefault(sqlServer, Binary { 2 }, literal) == "0x01AB");
    }
    CHECK(TranslateColumnDefault(sqlite, VarBinary { 10 }, "(0x)") == "X''");
    CHECK(TranslateColumnDefault(sqlite, VarBinary { 10 }, "'text'") == "'text'");
    CHECK(TranslateColumnDefault(sqlite, VarBinary { 10 }, "0x0") == "0x0");
    for (auto const* const formatter: { &sqlite, &postgres, &sqlServer })
        CHECK_FALSE(formatter->ColumnDefaultProblem(TranslateColumnDefault(*formatter, VarBinary { 10 }, "0x01AB")));

    // Dates, which SQLite compares as text (finding 4 of #743).
    CHECK(TranslateColumnDefault(sqlite, Date {}, "('20240102')") == "'2024-01-02'");
    CHECK(TranslateColumnDefault(sqlite, Date {}, "'2024-01-02 00:00:00'::timestamp") == "'2024-01-02'");
    CHECK(TranslateColumnDefault(sqlite, DateTime {}, "('20240102')") == "'2024-01-02 00:00:00.000'");
    CHECK(TranslateColumnDefault(sqlite, DateTime {}, "(N'2024-01-02T03:04')") == "'2024-01-02 03:04:00.000'");
    CHECK(TranslateColumnDefault(sqlite, Timestamp {}, "'2024-01-02 03:04:05.5'") == "'2024-01-02 03:04:05.500'");
    CHECK(TranslateColumnDefault(sqlite, Timestamp {}, "'2024-01-02 03:04:05.1234560'") == "'2024-01-02 03:04:05.123456'");
    for (auto const* const literal:
         { "'infinity'", "'2024-01-02 3 pm'", "'2024-01-02 03:04:05.x'", "'2024-01-02Z'", "'2024'", "''" })
        CHECK(TranslateColumnDefault(sqlite, Timestamp {}, literal) == literal);
    auto const withZone = Timestamp { .withTimeZone = true };
    CHECK(TranslateColumnDefault(sqlite, withZone, "'2024-01-02 03:04:05'") == "'2024-01-02 03:04:05'");
    CHECK(TranslateColumnDefault(sqlServer, Date {}, "'20240102'") == "'20240102'");

    // For ColumnDefaultProblem() to judge.
    CHECK(TranslateColumnDefault(sqlite, Integer {}, "my_function(1)") == "my_function(1)");
}

// Finding 2
TEST_CASE_METHOD(BackupRegressionFixture,
                 "Text of a UTF-8 database keeps its characters on SQL Server",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::MICROSOFT_SQL);
    WriteForeignArchive(Archive(),
                        "SQLite",
                        { ArchivedKey(), ArchivedColumn("v", "varchar", { { "size", 20 } }), ArchivedColumn("w", "text") },
                        { { int64_t { 1 }, "漢😀"s, "漢😀"s } });
    CHECK(Restore().empty());
    CHECK(Scalar("SELECT COUNT(*) FROM t WHERE v = NCHAR(28450) + NCHAR(55357) + NCHAR(56832) AND w = v") == 1);
}

// Finding 21
TEST_CASE_METHOD(BackupRegressionFixture, "SQLite says which decimals it rounds", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    auto const columns =
        std::vector { ArchivedKey(), ArchivedColumn("n", "decimal", { { "precision", 20 }, { "scale", 5 } }) };
    WriteForeignArchive(Archive(), "PostgreSQL", columns, { { int64_t { 1 }, "123456789012345.12345"s } });
    CHECK(RestoreWarnings().contains("\"n\""));
    Execute({ R"(DROP TABLE "t")" });
    WriteForeignArchive(Archive(), "PostgreSQL", columns, { { int64_t { 1 }, "12345.12345"s } });
    CHECK(RestoreWarnings().empty());
}

TEST_CASE("Decimals that a double cannot hold are told apart", "[SqlBackup][regression]")
{
    using SqlBackup::detail::SurvivesAsDouble;
    CHECK(SurvivesAsDouble("0"));
    CHECK(SurvivesAsDouble("-123456789.123456"));
    CHECK(SurvivesAsDouble("10000000000000000000")); // more than 15 digits, but a double has this number
    CHECK_FALSE(SurvivesAsDouble("123456789012345.12345"));
    CHECK_FALSE(SurvivesAsDouble("-9007199254740993"));
    CHECK(SurvivesAsDouble("NaN"));
}

// Finding 44
TEST_CASE("Tables of the PostgreSQL schema public go into dbo of SQL Server", "[SqlBackup][regression]")
{
    auto const table = [](std::string schema, std::string name) {
        auto info = SqlBackup::TableInfo {};
        info.schema = std::move(schema);
        info.name = std::move(name);
        return info;
    };
    auto progress = SqlBackup::Tests::RecordingProgressManager {};
    auto tables = std::map<std::string, SqlBackup::TableInfo> { { "public.a", table("public", "a") },
                                                                { "sales.a", table("sales", "a") } };
    tables.at("sales.a").foreignKeys.push_back(SqlSchema::ForeignKeyConstraint {
        .foreignKey = { .table = { .catalog = {}, .schema = "sales", .table = "a" }, .columns = { "x" } },
        .primaryKey = { .table = { .catalog = {}, .schema = "public", .table = "a" }, .columns = { "id" } },
        .name = "fk" });
    REQUIRE(
        SqlBackup::detail::AdaptTablesToTarget(tables, SqlServerType::POSTGRESQL, SqlQueryFormatter::SqlServer(), progress)
            .has_value());
    CHECK(tables.at("public.a").schema == "dbo");
    CHECK(tables.at("sales.a").schema == "sales");
    CHECK(tables.at("sales.a").foreignKeys.at(0).primaryKey.table.schema == "dbo");

    // Two tables cannot become one.
    auto clash =
        std::map<std::string, SqlBackup::TableInfo> { { "public.a", table("public", "a") }, { "dbo.a", table("dbo", "a") } };
    CHECK_FALSE(
        SqlBackup::detail::AdaptTablesToTarget(clash, SqlServerType::POSTGRESQL, SqlQueryFormatter::SqlServer(), progress)
            .has_value());
}

// ------------------------------------------------------------------------------------------------ SQLite

// Finding 3
TEST_CASE_METHOD(BackupRegressionFixture, "SQLite values of another type than declared survive", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute({ R"(CREATE TABLE "odd" ("id" INTEGER PRIMARY KEY, "i" INTEGER, "r" REAL, "d" DATE, "ts" TIMESTAMP))",
              R"(INSERT INTO "odd" VALUES (1, 5.5, 'text', 1704067200, '2024-01-01 00:00:00'))",
              R"(INSERT INTO "odd" VALUES (2, 'five', 0.1, 'someday', 1704067200))",
              R"(INSERT INTO "odd" VALUES (3, 7, 2.5, '2024-01-01', '2024-01-01T10:11'))",
              R"(INSERT INTO "odd" VALUES (4, NULL, NULL, NULL, NULL))",
              R"(CREATE TABLE "before" AS SELECT * FROM "odd")" });
    CHECK(Backup("odd").empty());
    CHECK(Restore().empty());
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "odd")") == 4);
    for (auto const* const column: { "i", "r", "d", "ts" })
    {
        CAPTURE(column);
        CHECK(Scalar(std::format(R"(SELECT COUNT(*) FROM "odd" a JOIN "before" b ON a."id" = b."id"
                                    WHERE a."{0}" IS b."{0}" AND typeof(a."{0}") = typeof(b."{0}"))",
                                 column))
              == 4);
    }
}

// Finding 3
TEST_CASE_METHOD(BackupRegressionFixture, "A binary value in a SQLite text column is reported", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute(
        { R"(CREATE TABLE "bin" ("id" INTEGER PRIMARY KEY, "v" VARCHAR(20)))", R"(INSERT INTO "bin" VALUES (1, X'4142'))" });
    CHECK(BackupWarnings().contains("\"v\" holds binary values"));
}

// Finding 4
TEST_CASE_METHOD(BackupRegressionFixture, "A SQLite table with a NUMERIC column is backed up", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute({ R"(CREATE TABLE "num" ("id" INTEGER PRIMARY KEY, "a" NUMERIC(12,2)))",
              R"(INSERT INTO "num" VALUES (1, 1.25), (2, 3))" });
    RoundTrip();
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "num" WHERE ("id" = 1 AND "a" = 1.25) OR ("id" = 2 AND "a" = 3))") == 2);
}

// Finding 5
TEST_CASE_METHOD(BackupRegressionFixture, "SQLite REAL values keep every digit", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute({ R"(CREATE TABLE "pi" ("id" INTEGER PRIMARY KEY, "x" REAL))",
              R"(INSERT INTO "pi" VALUES (1, 3.141592653589793), (2, 1.7976931348623157e308), (3, 5e-324), (4, 0.1))" });
    RoundTrip();
#if defined(_WIN32)
    // The SQLite inside the Windows build of the driver renders the largest values imprecisely.
    constexpr auto const* Largest = R"("id" = 2 AND ABS("x" / 1.7976931348623157e308 - 1) < 1e-14)";
#else
    constexpr auto const* Largest = R"("id" = 2 AND "x" = 1.7976931348623157e308)";
#endif
    for (auto const* const condition:
         { R"("id" = 1 AND "x" = 3.141592653589793)", Largest, R"("id" = 3 AND "x" = 5e-324)", R"("id" = 4 AND "x" = 0.1)" })
    {
        CAPTURE(condition);
        CHECK(Scalar(std::format(R"(SELECT COUNT(*) FROM "pi" WHERE typeof("x") = 'real' AND {})", condition)) == 1);
    }
}

// ------------------------------------------------------------------------------------------------ PostgreSQL

// Findings 6, 7, 43
TEST_CASE_METHOD(BackupRegressionFixture, "PostgreSQL money, bit strings and oids survive", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute({ "CREATE TABLE m (id INTEGER PRIMARY KEY, price MONEY, vb BIT VARYING(9), vn BIT VARYING, b BIT(3), o OID)",
              "INSERT INTO m VALUES (1, 123456789.12, B'101010101', B'1100110011001100', B'101', 4294967295)",
              "INSERT INTO m VALUES (2, -0.05, B'', NULL, B'000', 1)" });
    RoundTrip();
    CHECK(Scalar("SELECT COUNT(*) FROM m") == 2);
    CHECK(Scalar("SELECT COUNT(*) FROM m WHERE id = 1 AND price::numeric = 123456789.12 AND vb::text = '101010101' "
                 "AND vn::text = '1100110011001100' AND b::text = '101' AND o::text = '4294967295'")
          == 1);
    CHECK(Scalar("SELECT COUNT(*) FROM m WHERE id = 2 AND price::numeric = -0.05 AND vb::text = '' AND vn IS NULL") == 1);
}

// Finding 12
TEST_CASE_METHOD(BackupRegressionFixture, "PostgreSQL dates beyond those of C++ survive", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute({ "CREATE TABLE far (id INTEGER PRIMARY KEY, d DATE, t TIMESTAMP)",
              "INSERT INTO far VALUES (1, 'infinity', '-infinity'), (2, '0044-03-15 BC', '0044-03-15 12:30:00.5 BC'), "
              "(3, '12024-01-01', '2024-01-02 03:04:05.123456')" });
    RoundTrip();
    CHECK(Scalar("SELECT COUNT(*) FROM far WHERE (id = 1 AND d = 'infinity' AND t = '-infinity') "
                 "OR (id = 2 AND d = '0044-03-15 BC' AND t = '0044-03-15 12:30:00.5 BC') "
                 "OR (id = 3 AND d = '12024-01-01' AND t = '2024-01-02 03:04:05.123456')")
          == 3);
}

// Finding 13
TEST_CASE_METHOD(BackupRegressionFixture,
                 "A sequence that PostgreSQL tables share is not replaced by one each",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute({ "DROP SEQUENCE IF EXISTS shared_seq CASCADE",
              "CREATE SEQUENCE shared_seq",
              "CREATE TABLE one (id INTEGER PRIMARY KEY DEFAULT nextval('shared_seq'), v TEXT)",
              "INSERT INTO one (v) VALUES ('a')" });
    auto const warnings = BackupWarnings();
    CAPTURE(warnings);
    CHECK(warnings.contains("shared_seq"));
    CHECK(Restore().empty());
    CHECK(Scalar<std::string>("SELECT COALESCE(column_default, 'none') FROM information_schema.columns "
                              "WHERE table_name = 'one' AND column_name = 'id'")
          == "none");
    Execute({ "DROP SEQUENCE shared_seq" });
}

// Finding 14
TEST_CASE_METHOD(BackupRegressionFixture,
                 "Rows of PostgreSQL partitions and inheriting tables are archived once",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute({ "CREATE TABLE log (id INTEGER NOT NULL, v TEXT) PARTITION BY RANGE (id)",
              "CREATE TABLE log_1 PARTITION OF log FOR VALUES FROM (0) TO (10)",
              "CREATE TABLE log_2 PARTITION OF log FOR VALUES FROM (10) TO (20)",
              "INSERT INTO log VALUES (1, 'a'), (11, 'b')",
              "CREATE TABLE base (id INTEGER PRIMARY KEY)",
              "CREATE TABLE derived (w TEXT) INHERITS (base)",
              "INSERT INTO base VALUES (1)",
              "INSERT INTO derived VALUES (2, 'x')" });
    auto const warnings = BackupWarnings();
    CAPTURE(warnings);
    CHECK(warnings.contains("log_1"));
    Execute({ "DROP TABLE log", "DROP TABLE derived", "DROP TABLE base" });
    CHECK(Restore().empty());
    CHECK(Scalar("SELECT COUNT(*) FROM log") == 2);
    CHECK(Scalar("SELECT COUNT(*) FROM information_schema.tables WHERE table_name = 'log_1'") == 0);
    CHECK(Scalar("SELECT COUNT(*) FROM base") == 1);
    CHECK(Scalar("SELECT COUNT(*) FROM derived") == 1);
}

// ------------------------------------------------------------------------------------------------ what is not archived

// Finding 15
TEST_CASE_METHOD(BackupRegressionFixture, "A backup names what it leaves out", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    Execute({ R"(CREATE TABLE "c" ("id" INTEGER PRIMARY KEY, "n" INTEGER CHECK ("n" > 0), "s" VARCHAR(20)))" });
    if (Runs(SqlServerType::POSTGRESQL))
        Execute({ "CREATE INDEX c_covering ON c (n) INCLUDE (s)",
                  "CREATE INDEX c_hash ON c USING hash (s)",
                  "CREATE TABLE f (id INTEGER PRIMARY KEY, c INTEGER REFERENCES c (id) DEFERRABLE, at TIME(2))" });
    if (Runs(SqlServerType::MICROSOFT_SQL))
        Execute({ "CREATE INDEX c_covering ON c (n) INCLUDE (s)" });
    auto const warnings = BackupWarnings();
    CAPTURE(warnings);
    CHECK((warnings.contains("CHECK") || warnings.contains("constraint")));
    if (Runs(SqlServerType::SQLITE))
        return;
    CHECK(warnings.contains("c_covering"));
    if (!Runs(SqlServerType::POSTGRESQL))
        return;
    CHECK(warnings.contains("c_hash"));
    CHECK(warnings.contains("DEFERRABLE"));
    CHECK(warnings.contains("time(2)"));
}

// ------------------------------------------------------------------------------------------------ SQL Server

// Finding 16
TEST_CASE_METHOD(BackupRegressionFixture,
                 "A SQL Server default that draws from a sequence stops no restore",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::MICROSOFT_SQL);
    Execute({ "DROP SEQUENCE IF EXISTS lw_seq",
              "CREATE SEQUENCE lw_seq AS INT START WITH 1",
              "CREATE TABLE d (id INT NOT NULL PRIMARY KEY, n INT DEFAULT NEXT VALUE FOR lw_seq)",
              "INSERT INTO d (id) VALUES (1)" });
    auto const warnings = BackupWarnings();
    CAPTURE(warnings);
    CHECK(warnings.contains("lw_seq"));
    Execute({ "DROP TABLE d", "DROP SEQUENCE lw_seq" });
    CHECK(Restore().empty());
    CHECK(Scalar("SELECT n FROM d") == 1);
}

// Finding 17
TEST_CASE_METHOD(BackupRegressionFixture,
                 "SQL Server fills rowversion and period columns after a restore",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::MICROSOFT_SQL);
    Execute({ "CREATE TABLE rv (id INT NOT NULL PRIMARY KEY, v INT, ver ROWVERSION)",
              "INSERT INTO rv (id, v) VALUES (1, 10), (2, 20)",
              "CREATE TABLE vt (id INT NOT NULL PRIMARY KEY, v INT, "
              "f DATETIME2 GENERATED ALWAYS AS ROW START NOT NULL, u DATETIME2 GENERATED ALWAYS AS ROW END NOT NULL, "
              "PERIOD FOR SYSTEM_TIME (f, u)) WITH (SYSTEM_VERSIONING = ON (HISTORY_TABLE = dbo.vt_history))",
              "INSERT INTO vt (id, v) VALUES (1, 1)" });
    auto const warnings = BackupWarnings();
    CAPTURE(warnings);
    CHECK(warnings.contains("system versioning"));
    // The versioned table is still there, and is replaced.
    CHECK(Restore().empty());
    Execute({ "INSERT INTO rv (id, v) VALUES (3, 30)", "INSERT INTO vt (id, v) VALUES (2, 2)" });
    CHECK(Scalar("SELECT COUNT(DISTINCT ver) FROM rv") == 3);
    CHECK(Scalar<std::string>("SELECT TYPE_NAME(system_type_id) FROM sys.columns "
                              "WHERE object_id = OBJECT_ID('rv') AND name = 'ver'")
          == "timestamp");
    CHECK(Scalar("SELECT COUNT(*) FROM vt WHERE u > '9999-01-01'") == 2);
}

// Finding 18
TEST_CASE_METHOD(BackupRegressionFixture, "SQL Server columns keep their collation", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::MICROSOFT_SQL);
    Execute({ "CREATE TABLE co (k VARCHAR(10) COLLATE Latin1_General_BIN2 NOT NULL PRIMARY KEY, v VARCHAR(10))",
              "INSERT INTO co VALUES ('a', 'x'), ('A', 'y')" });
    RoundTrip();
    CHECK(Scalar("SELECT COUNT(*) FROM co") == 2);
    CHECK(Scalar<std::string>("SELECT collation_name FROM sys.columns WHERE object_id = OBJECT_ID('co') AND name = 'k'")
          == "Latin1_General_BIN2");
}

// Finding 20
TEST_CASE_METHOD(BackupRegressionFixture, "SQL Server varchar(8000) keeps its size", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::MICROSOFT_SQL);
    Execute({ "CREATE TABLE wide (id INT PRIMARY KEY, v VARCHAR(8000), w VARCHAR(4001))",
              "INSERT INTO wide VALUES (1, REPLICATE('x', 8000), 'y')" });
    RoundTrip();
    CHECK(Scalar("SELECT max_length FROM sys.columns WHERE object_id = OBJECT_ID('wide') AND name = 'v'") == 8000);
    CHECK(Scalar("SELECT max_length FROM sys.columns WHERE object_id = OBJECT_ID('wide') AND name = 'w'") == 4001);
    CHECK(Scalar("SELECT LEN(v) FROM wide") == 8000);
}

// ------------------------------------------------------------------------------------------------ schemas

// Finding 19
TEST_CASE_METHOD(BackupRegressionFixture,
                 "A key into another schema stays with it when one schema is backed up",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    if (Runs(SqlServerType::SQLITE))
        SKIP("SQLite has no schemas");
    auto const dropAll = std::vector { R"(DROP TABLE IF EXISTS "lw_sales"."invoice")"s,
                                       R"(DROP TABLE IF EXISTS "lw_sales"."customer")"s,
                                       R"(DROP TABLE IF EXISTS "lw_core"."customer")"s,
                                       R"(DROP SCHEMA IF EXISTS "lw_sales")"s,
                                       R"(DROP SCHEMA IF EXISTS "lw_core")"s };
    Execute(dropAll);
    Execute({ R"(CREATE SCHEMA "lw_core")",
              R"(CREATE SCHEMA "lw_sales")",
              R"(CREATE TABLE "lw_core"."customer" ("id" INTEGER PRIMARY KEY))",
              R"(CREATE TABLE "lw_sales"."customer" ("id" INTEGER PRIMARY KEY))",
              R"(CREATE TABLE "lw_sales"."invoice" ("id" INTEGER PRIMARY KEY, "c" INTEGER,
                 CONSTRAINT "lw_fk" FOREIGN KEY ("c") REFERENCES "lw_core"."customer" ("id")))",
              R"(INSERT INTO "lw_core"."customer" VALUES (7))",
              R"(INSERT INTO "lw_sales"."invoice" VALUES (1, 7))" });

    auto progress = SqlBackup::Tests::RecordingProgressManager {};
    SqlBackup::Backup(Archive(), SqlConnection::DefaultConnectionString(), 1, progress, "lw_sales");
    (void) SqlBackup::Restore(Archive(), SqlConnection::DefaultConnectionString(), 1, progress);
    CHECK(progress.ErrorCount() == 0);

    CHECK_NOTHROW(Execute({ R"(INSERT INTO "lw_sales"."invoice" VALUES (2, 7))" }));
    CHECK_THROWS(Execute({ R"(INSERT INTO "lw_sales"."invoice" VALUES (3, 8))" }));
    Execute(dropAll);
}

// Finding 45
TEST_CASE_METHOD(BackupRegressionFixture, "A schema with a non-ASCII name is backed up", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    if (Runs(SqlServerType::SQLITE))
        SKIP("SQLite has no schemas");
    auto const schema = "Схема"s;
    auto const* const n = Runs(SqlServerType::MICROSOFT_SQL) ? "N" : "";
    // The text is sent as UTF-16 by the statement's own conversion.
    auto const execute = [](std::string const& sql) {
        (void) SqlStatement {}.ExecuteDirect(sql);
    };
    execute(std::format(R"(DROP TABLE IF EXISTS "{}"."t")", schema));
    execute(std::format(R"(DROP SCHEMA IF EXISTS "{}")", schema));
    execute(std::format(R"(CREATE SCHEMA "{}")", schema));
    execute(std::format(R"(CREATE TABLE "{}"."t" ("id" INTEGER PRIMARY KEY, "v" VARCHAR(5)))", schema));
    execute(std::format(R"(INSERT INTO "{}"."t" VALUES (1, {}'a'))", schema, n));

    auto progress = SqlBackup::Tests::RecordingProgressManager {};
    SqlBackup::Backup(Archive(), SqlConnection::DefaultConnectionString(), 1, progress, schema);
    CHECK(progress.ErrorCount() == 0);
    execute(std::format(R"(DELETE FROM "{}"."t")", schema));
    (void) SqlBackup::Restore(Archive(), SqlConnection::DefaultConnectionString(), 1, progress);
    CHECK(progress.ErrorCount() == 0);
    CHECK(Scalar(std::format(R"(SELECT COUNT(*) FROM "{}"."t")", schema)) == 1);

    execute(std::format(R"(DROP TABLE "{}"."t")", schema));
    execute(std::format(R"(DROP SCHEMA "{}")", schema));
}

// Finding 3 of #743
TEST_CASE_METHOD(BackupRegressionFixture, "A PostgreSQL default in a time zone is restored", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute({ R"(CREATE TABLE "t" ("id" INTEGER PRIMARY KEY, "at" TIMESTAMP DEFAULT (now() AT TIME ZONE 'utc')))",
              R"(INSERT INTO "t" VALUES (1))" });
    auto const declared = Read("t").columns.back().defaultValue;
    CAPTURE(declared);
    RoundTrip();
    CHECK(Read("t").columns.back().defaultValue == declared);
    Execute({ R"(INSERT INTO "t" VALUES (2))" });
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "t" WHERE "at" IS NOT NULL)") == 2);
}

// Finding 4 of #743
TEST_CASE_METHOD(BackupRegressionFixture,
                 "Binary and date defaults keep their values on another database",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    auto const isSqlServer = Runs(SqlServerType::MICROSOFT_SQL);
    WriteForeignArchive(
        Archive(),
        isSqlServer ? "PostgreSQL" : "Microsoft SQL Server",
        { ArchivedKey(),
          ArchivedColumn(
              "b", "varbinary", { { "size", 10 }, { "default_value", isSqlServer ? R"('\x01ab'::bytea)" : "(0x01AB)" } }),
          ArchivedColumn("d", "date", { { "default_value", "('20240102')" } }),
          ArchivedColumn("at", "datetime", { { "default_value", "('20240102')" } }) },
        { { int64_t { 1 }, std::monostate {}, std::monostate {}, std::monostate {} } });
    CHECK(Restore().empty());
    Execute({ R"(INSERT INTO "t" ("id") VALUES (2))" });
    auto stmt = SqlStatement {};
    auto cursor = stmt.ExecuteDirect(R"(SELECT "b", "d", "at" FROM "t" WHERE "id" = 2)");
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<SqlDynamicBinary<10>>(1) == SqlDynamicBinary<10> { 0x01, 0xAB });
    CHECK(cursor.GetColumn<SqlDate>(2)
          == SqlDate { std::chrono::year { 2024 }, std::chrono::month { 1 }, std::chrono::day { 2 } });
    CHECK(cursor.GetColumn<SqlDateTime>(3).value()
          == std::chrono::sys_days { std::chrono::year { 2024 } / std::chrono::month { 1 } / std::chrono::day { 2 } });
}

// Finding 9 of #743
TEST_CASE_METHOD(BackupRegressionFixture,
                 "A restored column counts on from the last value it had given",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    auto const insert = [](std::string_view table) {
        Execute({ std::format(R"(INSERT INTO "{}" ("v") VALUES (1))", table) });
    };
    {
        auto stmt = SqlStatement {};
        stmt.MigrateDirect([](SqlMigrationQueryBuilder& plan) {
            for (auto const* const table: { "emptied", "shortened", "unused", "o'dd" })
                plan.CreateTable(table)
                    .PrimaryKeyWithAutoIncrement("id", SqlColumnTypeDefinitions::Bigint {})
                    .Column("v", SqlColumnTypeDefinitions::Integer {});
        });
    }
    for ([[maybe_unused]] auto const row: { 1, 2, 3 })
        for (auto const* const table: { "emptied", "shortened", "o'dd" })
            insert(table);
    Execute(
        { R"(DELETE FROM "emptied")", R"(DELETE FROM "shortened" WHERE "id" > 1)", R"(DELETE FROM "o'dd" WHERE "id" = 1)" });
    auto const next = [&](std::string_view table) {
        insert(table);
        return Scalar(std::format(R"(SELECT MAX("id") FROM "{}")", table));
    };

    SECTION("with the rows")
    {
        RoundTrip();
        CHECK(next("emptied") == 4);
        CHECK(next("shortened") == 4);
        CHECK(next("unused") == 1);
        CHECK(next("o'dd") == 4);
    }
    SECTION("without the rows")
    {
        CHECK(Backup().empty());
        auto progress = SqlBackup::Tests::RecordingProgressManager {};
        auto settings = SqlBackup::RestoreSettings {};
        settings.schemaOnly = true;
        (void) SqlBackup::Restore(Archive(), SqlConnection::DefaultConnectionString(), 1, progress, {}, "*", {}, settings);
        CHECK(progress.ErrorCount() == 0);
        CHECK(next("emptied") == 1);
    }
}

TEST_CASE_METHOD(BackupRegressionFixture, "An identity column that counts down counts on", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    if (Runs(SqlServerType::SQLITE))
        SKIP("SQLite counts its integer primary key only");
    auto const* const identity = Runs(SqlServerType::MICROSOFT_SQL)
                                     ? "IDENTITY(-10, -2)"
                                     : "GENERATED ALWAYS AS IDENTITY (START WITH -10 INCREMENT BY -2)";
    for (auto const* const table: { "down", "gone" })
        Execute({ std::format(R"(CREATE TABLE "{}" ("id" INTEGER PRIMARY KEY, "n" INTEGER {}))", table, identity),
                  std::format(R"(INSERT INTO "{}" ("id") VALUES (1), (2), (3))", table) });
    Execute({ R"(DELETE FROM "down" WHERE "id" = 3)", R"(DELETE FROM "gone")" });
    RoundTrip();
    Execute({ R"(INSERT INTO "down" ("id") VALUES (4))", R"(INSERT INTO "gone" ("id") VALUES (4))" });
    CHECK(Scalar(R"(SELECT "n" FROM "down" WHERE "id" = 4)") == -16);
    CHECK(Scalar(R"(SELECT "n" FROM "gone" WHERE "id" = 4)") == -16);
}
