// SPDX-License-Identifier: Apache-2.0

// Regression tests for the backup and restore findings of the bug review (#732). The number in a test's comment is
// the finding's.

#include "../Utils.hpp"
#include "BackupRegressionSupport.hpp"

#include <Lightweight/SqlBackup.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

using namespace Lightweight;
using namespace std::string_literals;
using SqlBackup::Tests::BackupRegressionFixture;
using SqlBackup::Tests::ChunkNames;
using SqlBackup::Tests::MakeChunk;
using SqlBackup::Tests::RecordingProgressManager;
using SqlBackup::Tests::RewriteChunks;
using SqlBackup::Tests::ScopedFileRemoved;

// ------------------------------------------------------------------------------------------------ SQLite

// Finding 4
TEST_CASE_METHOD(BackupRegressionFixture, "SQLite INTEGER values keep their 64 bits", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute({ R"(CREATE TABLE "big" ("id" INTEGER PRIMARY KEY AUTOINCREMENT, "ms" INTEGER))",
              R"(INSERT INTO "big" VALUES (1, 1766400000000), (3000000000, 5))" });
    RoundTrip();
    CHECK(Scalar(R"(SELECT "ms" FROM "big" WHERE "id" = 1)") == 1766400000000);
    CHECK(Scalar(R"(SELECT "ms" FROM "big" WHERE "id" = 3000000000)") == 5);
}

// Finding 5
TEST_CASE_METHOD(BackupRegressionFixture, "A partial unique index makes no column unique", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    // SQL Server keeps filtered indexes only for sessions with ANSI warnings.
    Execute({ Server() == SqlServerType::MICROSOFT_SQL ? "SET ANSI_WARNINGS ON" : "SELECT 1",
              R"(CREATE TABLE "q" ("id" INTEGER PRIMARY KEY, "k" VARCHAR(20), "dead" INTEGER))",
              R"(CREATE UNIQUE INDEX "ux" ON "q" ("k") WHERE "dead" = 0)",
              R"(INSERT INTO "q" VALUES (1, 'x', 1), (2, 'x', 1), (3, 'x', 0))" });
    RoundTrip();
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "q")") == 3);
}

// Finding 29, 56
TEST_CASE_METHOD(BackupRegressionFixture,
                 "SQLite foreign keys keep their target and their actions",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute(
        { R"(CREATE TABLE "pp" ("id" INTEGER PRIMARY KEY))",
          R"(CREATE TABLE "cc" ("id" INTEGER PRIMARY KEY, "p" INTEGER REFERENCES "pp" ON DELETE CASCADE ON UPDATE SET NULL))",
          R"(INSERT INTO "pp" VALUES (1))",
          R"(INSERT INTO "cc" VALUES (1, 1))" });
    RoundTrip();
    CHECK(Scalar<std::string>(R"(SELECT "to" FROM pragma_foreign_key_list('cc'))") == "id");
    CHECK(Scalar<std::string>(R"(SELECT "on_delete" FROM pragma_foreign_key_list('cc'))") == "CASCADE");
    CHECK(Scalar<std::string>(R"(SELECT "on_update" FROM pragma_foreign_key_list('cc'))") == "SET NULL");
}

// Finding 31
TEST_CASE_METHOD(BackupRegressionFixture, "SQLite rows with a NULL key are backed up", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute({ R"(CREATE TABLE "n" ("k" BIGINT PRIMARY KEY, "v" VARCHAR(5)))",
              R"(INSERT INTO "n" VALUES (NULL, 'a'), (NULL, 'b'), (1, 'c'))" });
    CHECK(Backup().empty());
    (void) Restore();
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "n")") == 3);
}

// Finding 146
TEST_CASE_METHOD(BackupRegressionFixture, "SQLite texts longer than their column are backed up", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute({ R"(CREATE TABLE "t" ("id" INTEGER PRIMARY KEY, "a" VARCHAR(4)))",
              R"(INSERT INTO "t" VALUES (1, '12345678901234567890'), (2, 'abc'))" });
    RoundTrip();
    CHECK(Scalar<std::string>(R"(SELECT "a" FROM "t" WHERE "id" = 1)") == "12345678901234567890");
    CHECK(Scalar<std::string>(R"(SELECT "a" FROM "t" WHERE "id" = 2)") == "abc");
}

// ------------------------------------------------------------------------------------------------ every database

// Finding 18
TEST_CASE_METHOD(BackupRegressionFixture, "Timestamps keep the digits the database holds", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    if (Runs(SqlServerType::SQLITE))
        Execute({ R"(CREATE TABLE "ts" ("id" INTEGER PRIMARY KEY, "at" DATETIME))" });
    else if (Runs(SqlServerType::POSTGRESQL))
        Execute({ R"(CREATE TABLE "ts" ("id" INTEGER PRIMARY KEY, "at" TIMESTAMP))" });
    else
        Execute({ R"(CREATE TABLE "ts" ("id" INTEGER PRIMARY KEY, "at" DATETIME2(6)))" });
    Execute({ R"(INSERT INTO "ts" VALUES (1, '2024-01-02 03:04:05.123456'))" });
    if (Server() != SqlServerType::SQLITE)
        Execute({ R"(INSERT INTO "ts" VALUES (2, '0987-01-02 03:04:05.000001'))" });
    auto const before = Scalar<std::string>(R"(SELECT CAST("at" AS VARCHAR(40)) FROM "ts" WHERE "id" = 1)");
    RoundTrip();
    CHECK(Scalar<std::string>(R"(SELECT CAST("at" AS VARCHAR(40)) FROM "ts" WHERE "id" = 1)") == before);
    if (Server() != SqlServerType::SQLITE)
        CHECK(Scalar<std::string>(R"(SELECT CAST("at" AS VARCHAR(40)) FROM "ts" WHERE "id" = 2)").contains("05.000001"));
}

// Finding 57
TEST_CASE_METHOD(BackupRegressionFixture, "A damaged metadata.json is noticed", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    Execute({ R"(CREATE TABLE "m" ("id" INTEGER PRIMARY KEY, "marker_column" VARCHAR(20)))",
              R"(INSERT INTO "m" VALUES (1, 'x'))" });
    CHECK(Backup().empty());

    // Store metadata.json without compression, so that a letter of it can be changed in the file.
    auto const stored = ScopedFileRemoved { UniqueTempPath("backup-regression-stored", ".zip") };
    {
        auto error = 0;
        auto* const source = zip_open(Archive().string().c_str(), ZIP_RDONLY, &error);
        REQUIRE(source != nullptr);
        zip_close(source);
        std::filesystem::copy_file(Archive(), stored.path);
        auto* const target = zip_open(stored.path.string().c_str(), 0, &error);
        REQUIRE(target != nullptr);
        auto const count = static_cast<zip_uint64_t>(zip_get_num_entries(target, 0));
        for (auto const index: std::views::iota(zip_uint64_t { 0 }, count))
            REQUIRE(zip_set_file_compression(target, index, ZIP_CM_STORE, 0) == 0);
        REQUIRE(zip_close(target) == 0);
    }
    auto bytes = std::string {};
    {
        auto file = std::ifstream { stored.path, std::ios::binary };
        bytes.assign(std::istreambuf_iterator<char> { file }, {});
    }
    auto const position = bytes.find("marker_column");
    REQUIRE(position != std::string::npos);
    bytes[position] = 'X';
    std::ofstream { stored.path, std::ios::binary }.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));

    auto progress = RecordingProgressManager {};
    auto refused = false;
    try
    {
        (void) SqlBackup::Restore(stored.path, SqlConnection::DefaultConnectionString(), 1, progress);
        refused = progress.ErrorCount() > 0;
    }
    catch (std::exception const&)
    {
        refused = true;
    }
    CHECK(refused);
    CHECK(Scalar(R"(SELECT COUNT("marker_column") FROM "m")") == 1);
}

// Finding 143
TEST_CASE_METHOD(BackupRegressionFixture, "Two foreign keys on one column are both restored", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    Execute({ R"(CREATE TABLE "A" ("id" INTEGER PRIMARY KEY))",
              R"(CREATE TABLE "B" ("id" INTEGER PRIMARY KEY))",
              R"(CREATE TABLE "Two" ("id" INTEGER PRIMARY KEY, "r" INTEGER, FOREIGN KEY ("r") REFERENCES "A"("id"),)"
              R"( FOREIGN KEY ("r") REFERENCES "B"("id")))" });
    RoundTrip();
    CHECK(Read("Two").foreignKeys.size() == 2);
}

// Finding 144
TEST_CASE_METHOD(BackupRegressionFixture, "A descending index column stays descending", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    Execute(
        { R"(CREATE TABLE "D" ("id" INTEGER PRIMARY KEY, "a" INTEGER))", R"(CREATE INDEX "di" ON "D" ("a" DESC, "id"))" });
    RoundTrip();
    auto const indexes = Read("D").indexes;
    auto const found = std::ranges::find(indexes, "di"s, &SqlSchema::IndexDefinition::name);
    REQUIRE(found != indexes.end());
    CHECK(found->columns == std::vector { "a"s, "id"s });
    CHECK(found->descendingColumns == std::vector { "a"s });
}

// Finding 161
TEST_CASE_METHOD(BackupRegressionFixture, "A failed backup leaves the archive before it", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    std::ofstream { Archive(), std::ios::binary } << "the good archive of yesterday";
    auto progress = RecordingProgressManager {};
    try
    {
        SqlBackup::Backup(Archive(), SqlConnectionString { "DRIVER=NoSuchDriver;Database=x" }, 1, progress);
    }
    catch (std::exception const&)
    {
        CHECK(true);
    }
    auto file = std::ifstream { Archive(), std::ios::binary };
    CHECK(std::string { std::istreambuf_iterator<char> { file }, {} } == "the good archive of yesterday");
}

// Finding 41
TEST_CASE_METHOD(BackupRegressionFixture, "A table filter with a schema finds the table", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    if (!Runs(SqlServerType::POSTGRESQL) && !Runs(SqlServerType::MICROSOFT_SQL))
        SKIP("this database has no schemas");
    Execute({ R"(CREATE TABLE "Users" ("id" INTEGER PRIMARY KEY))", R"(INSERT INTO "Users" VALUES (1))" });
    CHECK(Backup(Server() == SqlServerType::POSTGRESQL ? "public.Users" : "dbo.Users").empty());
    CHECK(SqlBackup::Tests::ChunkNames(Archive(), "Users").size() == 1);
}

// Finding 138
TEST_CASE_METHOD(BackupRegressionFixture, "Restoring one table keeps the keys of the others", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    if (!Runs(SqlServerType::POSTGRESQL) && !Runs(SqlServerType::MICROSOFT_SQL))
        SKIP("SQLite does not drop the keys of other tables");
    Execute({ R"(CREATE TABLE "Customer" ("id" INTEGER PRIMARY KEY))",
              R"(CREATE TABLE "Orders" ("id" INTEGER PRIMARY KEY, "c" INTEGER REFERENCES "Customer"("id")))",
              R"(INSERT INTO "Customer" VALUES (1))",
              R"(INSERT INTO "Orders" VALUES (1, 1))" });
    CHECK(Backup("Customer").empty());
    CHECK(Restore("Customer").empty());
    CHECK(Read("Orders").foreignKeys.size() == 1);
}

// ------------------------------------------------------------------------------------------------ PostgreSQL

// Findings 6, 134
TEST_CASE_METHOD(BackupRegressionFixture, "PostgreSQL keys that count up go on after a restore", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute({ "CREATE TABLE s (id SERIAL PRIMARY KEY, v TEXT)",
              "CREATE TABLE i (id INT GENERATED ALWAYS AS IDENTITY PRIMARY KEY, v TEXT)",
              "INSERT INTO s (v) VALUES ('a'), ('b')",
              "INSERT INTO i (v) VALUES ('a'), ('b')" });
    RoundTrip();
    Execute({ "INSERT INTO s (v) VALUES ('c')", "INSERT INTO i (v) VALUES ('c')" });
    CHECK(Scalar("SELECT id FROM s WHERE v = 'c'") == 3);
    CHECK(Scalar("SELECT id FROM i WHERE v = 'c'") == 3);
}

// Findings 135, 136, 147
TEST_CASE_METHOD(BackupRegressionFixture,
                 "PostgreSQL types without a size or with a zone survive",
                 "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute({ "CREATE TABLE p (id INTEGER PRIMARY KEY, z TIMESTAMPTZ, n NUMERIC, v VARCHAR)",
              "INSERT INTO p VALUES (1, '2024-10-27 00:30+00', 0.12345678, repeat('x', 1000))",
              "INSERT INTO p VALUES (2, '2024-10-27 01:30+00', 12345678901234567890, 'y')" });
    RoundTrip();
    CHECK(Scalar("SELECT COUNT(*) FROM p WHERE (id = 1 AND z = '2024-10-27 00:30+00') OR (id = 2 AND z = '2024-10-27 "
                 "01:30+00')")
          == 2);
    CHECK(Scalar<std::string>("SELECT n::text FROM p WHERE id = 1") == "0.12345678");
    CHECK(Scalar<std::string>("SELECT n::text FROM p WHERE id = 2") == "12345678901234567890");
    CHECK(Scalar("SELECT length(v) FROM p WHERE id = 1") == 1000);
    CHECK(
        Scalar<std::string>("SELECT data_type FROM information_schema.columns WHERE table_name = 'p' AND column_name = 'z'")
        == "timestamp with time zone");
}

// Finding 146
TEST_CASE_METHOD(BackupRegressionFixture, "PostgreSQL characters of two units fit their column", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute(
        { "CREATE TABLE e (id INTEGER PRIMARY KEY, a VARCHAR(10))", "INSERT INTO e VALUES (1, repeat(U&'\\+01F600', 10))" });
    RoundTrip();
    CHECK(Scalar("SELECT COUNT(*) FROM e WHERE a = repeat(U&'\\+01F600', 10)") == 1);
}

// Finding 142
TEST_CASE_METHOD(BackupRegressionFixture, "Foreign keys tell tables apart by case", "[SqlBackup][SqlSchema][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute({ R"(CREATE TABLE "Users" (id INTEGER PRIMARY KEY))",
              R"(CREATE TABLE "users" (id INTEGER PRIMARY KEY))",
              R"(CREATE TABLE "one" (id INTEGER PRIMARY KEY, u INTEGER REFERENCES "Users"(id)))",
              R"(CREATE TABLE "two" (id INTEGER PRIMARY KEY, u INTEGER REFERENCES "users"(id)))" });
    REQUIRE(Read("one").foreignKeys.size() == 1);
    REQUIRE(Read("two").foreignKeys.size() == 1);
    CHECK(Read("one").foreignKeys.front().primaryKey.table.table == "Users");
    CHECK(Read("two").foreignKeys.front().primaryKey.table.table == "users");
}

// ------------------------------------------------------------------------------------------------ SQL Server

// Findings 84, 140
TEST_CASE_METHOD(BackupRegressionFixture, "SQL Server identity columns keep key, start and step", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::MICROSOFT_SQL);
    Execute({ "CREATE TABLE Tenant (TenantId INT NOT NULL, Id INT IDENTITY(1,1) NOT NULL, PRIMARY KEY (TenantId, Id))",
              "CREATE TABLE Counter (Code INT NOT NULL PRIMARY KEY, Number INT IDENTITY(1000000,10) NOT NULL)",
              "INSERT INTO Tenant (TenantId) VALUES (1), (2)" });
    RoundTrip();
    CHECK(Read("Tenant").primaryKeys == std::vector { "TenantId"s, "Id"s });
    Execute({ "INSERT INTO Counter (Code) VALUES (1)", "INSERT INTO Counter (Code) VALUES (2)" });
    CHECK(Scalar("SELECT Number FROM Counter WHERE Code = 1") == 1000000);
    CHECK(Scalar("SELECT Number FROM Counter WHERE Code = 2") == 1000010);
    Execute({ "INSERT INTO Tenant (TenantId) VALUES (3)" });
    CHECK(Scalar("SELECT Id FROM Tenant WHERE TenantId = 3") == 3);
}

// Finding 99
TEST_CASE_METHOD(BackupRegressionFixture, "SQL Server datetimeoffset keeps its offset", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::MICROSOFT_SQL);
    Execute({ "CREATE TABLE o (id INT PRIMARY KEY, a DATETIMEOFFSET(7), b DATETIME2(7))",
              "INSERT INTO o VALUES (1, '2024-01-02 03:04:05.1234567 +05:30', '0001-02-03 04:05:06.7654321')" });
    RoundTrip();
    CHECK(Scalar<std::string>("SELECT CONVERT(VARCHAR(27), b, 121) FROM o") == "0001-02-03 04:05:06.7654321");
    CHECK(Scalar("SELECT COUNT(*) FROM o WHERE a = '2024-01-02 03:04:05.1234567 +05:30'") == 1);
}

// Findings 137, 139
TEST_CASE_METHOD(BackupRegressionFixture, "SQL Server keys and indexes are read as declared", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::MICROSOFT_SQL);
    Execute({ "CREATE TABLE u (id INT PRIMARY KEY, tenant INT, code INT, UNIQUE (tenant, code))",
              "INSERT INTO u VALUES (1, 1, 1)" });
    RoundTrip();
    CHECK_THROWS(Execute({ "INSERT INTO u VALUES (2, 1, 1)" }));

    Execute({ "IF EXISTS (SELECT 1 FROM sys.partition_schemes WHERE name = 'lw_ps') DROP PARTITION SCHEME lw_ps",
              "IF EXISTS (SELECT 1 FROM sys.partition_functions WHERE name = 'lw_pf') DROP PARTITION FUNCTION lw_pf",
              "CREATE PARTITION FUNCTION lw_pf (INT) AS RANGE LEFT FOR VALUES (1, 100)",
              "CREATE PARTITION SCHEME lw_ps AS PARTITION lw_pf ALL TO ([PRIMARY])",
              "CREATE TABLE parts (dt INT NOT NULL, name VARCHAR(20)) ON lw_ps(dt)",
              "CREATE INDEX by_name ON parts (name)" });
    auto const indexes = Read("parts").indexes;
    Execute({ "DROP TABLE parts", "DROP PARTITION SCHEME lw_ps", "DROP PARTITION FUNCTION lw_pf" });
    REQUIRE(indexes.size() == 1);
    CHECK(indexes.front().columns == std::vector { "name"s });
}

// Finding 141
TEST_CASE_METHOD(BackupRegressionFixture, "SQL Server xml keeps every character", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::MICROSOFT_SQL);
    Execute({ "CREATE TABLE x (id INT PRIMARY KEY, d XML)", "INSERT INTO x VALUES (1, N'<a>' + NCHAR(1078) + N'</a>')" });
    RoundTrip();
    CHECK(Scalar("SELECT COUNT(*) FROM x WHERE CAST(d AS NVARCHAR(MAX)) = N'<a>' + NCHAR(1078) + N'</a>'") == 1);
}

// ------------------------------------------------------------------------------------------------ issue #741

// Finding 19 of #741
TEST_CASE_METHOD(BackupRegressionFixture, "A backup of SQLite keeps AUTOINCREMENT", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute({ R"(CREATE TABLE "counted" ("id" INTEGER PRIMARY KEY AUTOINCREMENT, "v" INTEGER))",
              R"(CREATE TABLE "plain" ("id" INTEGER PRIMARY KEY, "v" INTEGER DEFAULT 1 /* no AUTOINCREMENT */))",
              R"(INSERT INTO "counted" ("v") VALUES (1))" });
    CHECK(Read("counted").columns.at(0).isAutoIncrement);
    CHECK_FALSE(Read("plain").columns.at(0).isAutoIncrement);
    RoundTrip();
    CHECK(Scalar<std::string>(R"(SELECT "sql" FROM "sqlite_master" WHERE "name" = 'counted')").contains("AUTOINCREMENT"));
    CHECK_FALSE(
        Scalar<std::string>(R"(SELECT "sql" FROM "sqlite_master" WHERE "name" = 'plain')").contains("AUTOINCREMENT"));
}

// Finding 24 of #741
TEST_CASE_METHOD(BackupRegressionFixture, "A backup leaves virtual tables out and says so", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    if (Scalar("SELECT sqlite_compileoption_used('ENABLE_FTS5')") == 0)
        SKIP("This SQLite has no FTS5");
    Execute({ R"(CREATE VIRTUAL TABLE "ft" USING fts5(body))",
              R"(INSERT INTO "ft" VALUES ('words'))",
              R"(CREATE TABLE "ft_plain" ("id" INTEGER PRIMARY KEY))" });
    CHECK(Read("ft").isVirtual);
    auto stmt = SqlStatement {};
    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), "");
    auto const named = [&](std::string_view name) {
        return std::ranges::contains(tables, name, &SqlSchema::Table::name);
    };
    CHECK_FALSE(named("ft_data"));
    CHECK(named("ft_plain"));

    CHECK(BackupWarnings().contains("a virtual table"));
    (void) Restore();
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "ft" WHERE "ft" MATCH 'words')") == 1);
    Execute({ R"(DROP TABLE "ft")" });
}

// Finding 37 of #741
TEST_CASE_METHOD(BackupRegressionFixture,
                 "SQLite: a foreign key without a column names the key of its table from both sides",
                 "[SqlSchema][regression]")
{
    ONLY_ON(SqlServerType::SQLITE);
    Execute({ R"(CREATE TABLE "target" ("key" INTEGER PRIMARY KEY))",
              R"(CREATE TABLE "source" ("id" INTEGER PRIMARY KEY, "t" INTEGER REFERENCES "target"))" });
    auto const target = Read("target");
    REQUIRE(target.externalForeignKeys.size() == 1);
    CHECK(target.externalForeignKeys.front().primaryKey.columns == std::vector { "key"s });
    auto const source = Read("source");
    REQUIRE(source.foreignKeys.size() == 1);
    CHECK(source.foreignKeys.front().primaryKey.columns == std::vector { "key"s });
}

// Finding 41 of #741
TEST_CASE_METHOD(BackupRegressionFixture, "A backup warns about what a restore will refuse", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    Execute({ R"(CREATE TABLE "fine" ("id" INTEGER PRIMARY KEY, "v" INTEGER DEFAULT 1))" });
    CHECK_FALSE(BackupWarnings().contains("refuse"));
    Execute({ std::format(R"(CREATE TABLE "odd" ("id" INTEGER PRIMARY KEY, "a{}b" INTEGER, "v" INTEGER DEFAULT (1 + 2)))",
                          '\t') });
    auto const warnings = BackupWarnings();
    CAPTURE(warnings);
    CHECK(warnings.contains("A restore will refuse the whole archive, because the column name"));
    CHECK(warnings.contains("A restore will refuse the default of the column"));
}

// Finding 46 of #741
TEST_CASE_METHOD(BackupRegressionFixture, "PostgreSQL keeps NaN without a warning", "[SqlBackup][regression]")
{
    ONLY_ON(SqlServerType::POSTGRESQL);
    Execute({ R"(CREATE TABLE "n" ("id" INTEGER PRIMARY KEY, "x" DOUBLE PRECISION))",
              R"(INSERT INTO "n" VALUES (1, 'NaN'), (2, 1.5))" });
    CHECK(BackupWarnings().empty());
    CHECK_FALSE(RestoreWarnings().contains("NaN"));
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "n" WHERE "x" = 'NaN')") == 1);
}

// Finding 46 of #741
TEST_CASE_METHOD(BackupRegressionFixture, "A restore warns about NaN that SQLite stores as NULL", "[SqlBackup][regression]")
{
    REQUIRES_ODBC_DRIVER();
    ONLY_ON(SqlServerType::SQLITE);
    Execute({ R"(CREATE TABLE "n" ("id" INTEGER PRIMARY KEY, "x" DOUBLE PRECISION))",
              R"(INSERT INTO "n" VALUES (1, 0.5), (2, 1.5))" });
    CHECK(BackupWarnings().empty());

    // The archive as a database that has NaN writes it.
    auto const chunks = ChunkNames(Archive(), "n");
    REQUIRE(chunks.size() == 1);
    auto const withNaN = ScopedFileRemoved { UniqueTempPath("nan", ".zip") };
    RewriteChunks(
        Archive(),
        withNaN.path,
        { { chunks.front(),
            MakeChunk({ { int64_t { 1 }, std::numeric_limits<double>::quiet_NaN() }, { int64_t { 2 }, 1.5 } }) } });

    auto progress = RecordingProgressManager {};
    (void) SqlBackup::Restore(withNaN.path, SqlConnection::DefaultConnectionString(), 1, progress);
    CAPTURE(progress.messages);
    CHECK(std::ranges::count_if(progress.messages, [](auto const& message) { return message.contains("are NaN"); }) == 1);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "n" WHERE "x" IS NULL)") == 1);
    CHECK(Scalar(R"(SELECT COUNT(*) FROM "n" WHERE "x" = 1.5)") == 1);
}
