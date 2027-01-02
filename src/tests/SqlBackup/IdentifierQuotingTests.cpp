// SPDX-License-Identifier: Apache-2.0

#include "../../Lightweight/SqlBackup/Common.hpp"
#include "../Utils.hpp"
#include "TestHelpers.hpp"

#include <Lightweight/SqlBackup.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlQueryFormatter.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

using namespace Lightweight;
using Lightweight::SqlBackup::Tests::LambdaProgressManager;
using Lightweight::SqlBackup::Tests::RewriteArchiveMetadata;
using Lightweight::SqlBackup::Tests::ScopedFileRemoved;

// ================================================================================================
// Column defaults: SQL text from an untrusted archive, accepted only in the forms catalogs report
// ================================================================================================

namespace
{

/// Checks that @p formatter accepts each of @p accepted and refuses each of @p refused as a column default.
void CheckColumnDefaults(SqlQueryFormatter const& formatter,
                         std::vector<std::string_view> const& accepted,
                         std::vector<std::string_view> const& refused)
{
    for (auto const expression: accepted)
    {
        INFO("accepted: " << expression);
        auto const problem = formatter.ColumnDefaultProblem(expression);
        INFO(problem.value_or(""));
        CHECK_FALSE(problem.has_value());
    }
    for (auto const expression: refused)
    {
        INFO("refused: " << expression);
        CHECK(formatter.ColumnDefaultProblem(expression).has_value());
    }
}

/// Defaults no dialect accepts: more after the value, calls of other functions, statements; and, as a
/// comment or a line break is not part of a value, either of them at any value position, inside a literal
/// too, with every other control character.
std::vector<std::string_view> const RefusedEverywhere {
    "--\n0",
    "(--\n0)",
    "--\r0",
    "( --\r\n0)",
    "/**/0",
    "(/* */ 0)",
    "0--",
    "'a'--\n",
    "-/*x*/1",
    "CAST(--\n1 AS INTEGER)",
    "CAST(1 AS --\nINTEGER)",
    "(\n0)",
    "(0\r)",
    "'a\nb'",
    "'a\rb'",
    "'a\x1B[0m'",
    "'a\x7F'",
    "'a\xC2\x85\x62'",
    "'a\xE2\x80\xA8\x62'",
    std::string_view { "'a\0'", 4 },
    "0\xC2\xA0",
    "(\xC2\xA0\x30)",
    "0 CHECK (1 = 1)",
    "0 REFERENCES t(c)",
    "0 COLLATE x",
    "0 NOT NULL",
    "0; SELECT 1",
    "0) x (",
    "0 -- rest",
    "0 /* rest */",
    "0, \"other\" INT",
    "'open",
    "(0",
    "0)",
    "$$text$$",
    "(SELECT 1)",
    "1 + 1",
    "lower('A')",
    "pg_sleep(1)",
    "set_config('a', 'b', false)",
    "[a']",
    "{fn now()}",
    "",
};

} // namespace

TEST_CASE("SqlQueryFormatter: SQLite accepts as a column default the forms its catalog reports", "[SqlBackup]")
{
    // pragma_table_info's dflt_value for DEFAULT 0, -1, 1.5, 'abc', 'it''s', NULL, CURRENT_TIMESTAMP, CURRENT_DATE,
    // CURRENT_TIME, (datetime('now')), (strftime('%Y-%m-%d','now')), (date('now')), (time('now')), X'00FF', TRUE,
    // "abc", 'C:\temp', (0), '(x', +5 and 1e3, as SQLite 3.43 reports them.
    auto refused = RefusedEverywhere;
    refused.insert(refused.end(),
                   { "E'\\'' || 1",
                     "'a'::text",
                     "getdate()",
                     "\"a\" || 'b'",
                     "datetime(--\n'now')",
                     "datetime('now', --\n'utc')",
                     "lower(hex(randomblob(16)))",
                     "X'0''1'",
                     "X'zz'",
                     "CAST(1 AS [a]]b])",
                     "CAST(1 AS INTEGER[])",
                     // A brace or a parameter marker is not part of a value outside a plain literal; the driver
                     // does not read [name] as quoted, so a bracketed name is none either.
                     "CAST(1 AS [INTEGER])",
                     "CAST(1 AS [{x])",
                     "CAST(1 AS \"{x}\")",
                     "CAST(1 AS \"a?\")",
                     "\"?\"",
                     "\"a{b}\"",
                     "{fn now()}",
                     "?" });
    CheckColumnDefaults(SqlQueryFormatter::Sqlite(),
                        { "0",
                          "-1",
                          "1.5",
                          "'abc'",
                          "'it''s'",
                          "NULL",
                          "CURRENT_TIMESTAMP",
                          "CURRENT_DATE",
                          "CURRENT_TIME",
                          "datetime('now')",
                          "strftime('%Y-%m-%d','now')",
                          "date('now')",
                          "time('now')",
                          "X'00FF'",
                          "TRUE",
                          "\"abc\"",
                          R"('C:\temp')",
                          "'(x'",
                          "+5",
                          "1e3",
                          "(0)",
                          "'a;b -- c /* d */'",
                          "CAST(1 AS INTEGER)",
                          "CAST(1 AS \"INTEGER\")",
                          "'{x}'",
                          "'a?b'",
                          "unixepoch()",
                          "julianday('now')",
                          "(\t0)",
                          "'a\tb'",
                          "- -1",
                          "'a\xC2\xA0\x62'" },
                        refused);
}

TEST_CASE("SqlQueryFormatter: PostgreSQL accepts as a column default the forms its catalog reports", "[SqlBackup]")
{
    // pg_get_expr as psqlODBC reports it (PostgreSQL 16) for DEFAULT 0, -1, 1.5, 'abc', 'it''s', true,
    // CURRENT_TIMESTAMP, now(), CURRENT_DATE, LOCALTIMESTAMP, gen_random_uuid(), '\x'::bytea, 'C:\temp',
    // '{}'::jsonb, '{1,2}'::integer[], ARRAY['a','b'], ARRAY[]::text[], timezone('utc', now()), an enum value,
    // nextval('zz_seq'), 'now'::timestamp, a VARCHAR 'abc', CURRENT_USER and -1.25.
    auto refused = RefusedEverywhere;
    refused.insert(refused.end(),
                   { "E'\\'' || 1",
                     "\"abc\"",
                     "getdate()",
                     "'a'::text CHECK (true)",
                     "'a'::text x",
                     "now(--\n)",
                     "timezone('utc'::text, --\nnow())",
                     "ARRAY[--\n'a']",
                     "ARRAY['a', --\n'b']",
                     "'a'::--\ntext",
                     "'a'::[b]",
                     "CAST('1' AS [integer])",
                     "extensions.uuid_generate_v4()",
                     "public.now()",
                     "CURRENT_DATE(1)",
                     "CURRENT_TIMESTAMP(x)",
                     "B'0''1'",
                     "X'0g'",
                     "U&'a'",
                     "E'a\\\n'",
                     // A brace or a parameter marker is not part of a value outside a plain literal, and no escape
                     // string literal is one.
                     R"(E'a\\b')",
                     "E'a'",
                     "e'a'",
                     "'a'::\"t?\"",
                     "'a'::\"{x}\"",
                     "nextval('s'::\"reg?class\")",
                     "now() AT TIME ZONE",
                     "now() AT TIME 'utc'",
                     "now() AT TIME ZONE lower('UTC')",
                     "now() AT --\nTIME ZONE 'utc'" });
    CheckColumnDefaults(SqlQueryFormatter::PostgrSQL(),
                        { "0",
                          "'-1'::integer",
                          "1.5",
                          "'abc'::text",
                          "'it''s'::text",
                          "true",
                          "CURRENT_TIMESTAMP",
                          "now()",
                          "CURRENT_DATE",
                          "LOCALTIMESTAMP",
                          "gen_random_uuid()",
                          R"('\x'::bytea)",
                          R"('C:\temp'::text)",
                          "'{}'::jsonb",
                          "'{1,2}'::integer[]",
                          "ARRAY['a'::text, 'b'::text]",
                          "ARRAY[]::text[]",
                          "timezone('utc'::text, now())",
                          "'active'::\"MixedCaseEnum\"",
                          "nextval('zz_seq'::regclass)",
                          "nextval('\"T_id_seq\"'::regclass)",
                          "'2026-11-24 20:31:48.288358'::timestamp without time zone",
                          "'abc'::character varying",
                          "CURRENT_USER",
                          "'-1.25'::numeric",
                          R"('a\b'::text)",
                          "'a?{b}'::text",
                          "uuid_generate_v4()",
                          "CAST('1' AS integer)",
                          "clock_timestamp()",
                          "statement_timestamp()",
                          "transaction_timestamp()",
                          "CURRENT_TIMESTAMP(0)",
                          "LOCALTIMESTAMP(3)",
                          "CURRENT_TIME(6)",
                          "LOCALTIME(2)",
                          "B'0101'",
                          "X'0aF'",
                          "(now() AT TIME ZONE 'utc'::text)",
                          "((CURRENT_TIMESTAMP AT TIME ZONE 'UTC'::text))::date",
                          "('2024-01-02 03:04:05'::timestamp without time zone AT TIME ZONE 'utc'::text)",
                          "'{1,2}'::integer[]" },
                        refused);
}

TEST_CASE("SqlQueryFormatter: only PostgreSQL accepts a time zone in a column default", "[SqlBackup]")
{
    CHECK(SqlQueryFormatter::Sqlite().ColumnDefaultProblem("CURRENT_TIMESTAMP AT TIME ZONE 'utc'").has_value());
    CHECK(SqlQueryFormatter::SqlServer().ColumnDefaultProblem("getdate() AT TIME ZONE 'UTC'").has_value());
}

TEST_CASE("SqlQueryFormatter: SQL Server accepts as a column default the forms its catalog reports", "[SqlBackup]")
{
    // sys.default_constraints.definition (SQL Server 2022) for DEFAULT 0, -1, 1.5, 'abc', N'C:\Temp', NULL,
    // getdate(), getutcdate(), sysdatetime(), sysutcdatetime(), newid(), newsequentialid(), CURRENT_TIMESTAMP,
    // CONVERT(bit, 0), CAST(1 AS bit), NEXT VALUE FOR dbo.zz_seq, 0x00FF, '', 1e3, 'it''s', N'ä' and
    // CONVERT(date, getdate()).
    auto refused = RefusedEverywhere;
    refused.insert(refused.end(),
                   { "\"abc\"",
                     "'a'::text",
                     "(suser_sname())",
                     "(user_name())",
                     "(host_name())",
                     "([dbo].[fn]())",
                     "(getdate(--\n))",
                     "(CONVERT([bit],--\n0))",
                     "(CONVERT(--\n[bit],0))",
                     "(CONVERT([bit],(0),--\n0))",
                     "(NEXT VALUE FOR --\n[dbo].[zz_seq])",
                     "(0x0g)",
                     "(CONVERT([bit][],0))",
                     // A brace or a parameter marker is not part of a value outside a plain literal.
                     "(CONVERT([a{b],(0)))",
                     "(CONVERT([b?],(0)))",
                     "(NEXT VALUE FOR [dbo].[s?])",
                     "(CONVERT(\"b}\",(0)))" });
    CheckColumnDefaults(SqlQueryFormatter::SqlServer(),
                        { "((0))",
                          "((-1))",
                          "((1.5))",
                          "('abc')",
                          R"((N'C:\Temp'))",
                          "(NULL)",
                          "(getdate())",
                          "(getutcdate())",
                          "(sysdatetime())",
                          "(sysutcdatetime())",
                          "(newid())",
                          "(newsequentialid())",
                          "(CONVERT([bit],(0)))",
                          "(CONVERT([bit],(1)))",
                          "(NEXT VALUE FOR [dbo].[zz_seq])",
                          "(0x00FF)",
                          "('')",
                          "((1.0000000000000000e+003))",
                          "('it''s')",
                          "(N'\xC3\xA4')",
                          "(CONVERT([date],getdate()))",
                          "(CONVERT([varchar](20),'x',(0)))",
                          "CURRENT_TIMESTAMP",
                          "(sysdatetimeoffset())",
                          "(CONVERT([a]]b],(0)))",
                          "(N'a?{b}')" },
                        refused);
}

TEST_CASE("SqlQueryFormatter: a column default goes into CREATE TABLE within parentheses", "[SqlBackup]")
{
    auto const column =
        SqlColumnDeclaration { .name = "c", .type = SqlColumnTypeDefinitions::Integer {}, .defaultValue = "0" };
    for (auto const* const formatter:
         { &SqlQueryFormatter::Sqlite(), &SqlQueryFormatter::PostgrSQL(), &SqlQueryFormatter::SqlServer() })
    {
        auto const create = formatter->CreateTable("", "t", { column }, {});
        REQUIRE_FALSE(create.empty());
        INFO(create.front());
        CHECK(create.front().contains(R"("c" INTEGER DEFAULT (0))"));
    }
    // SQLite's legacy double-quoted string default becomes a literal: within parentheses "x" names a column.
    auto legacy = column;
    legacy.defaultValue = R"("it's ""x""")";
    CHECK(SqlQueryFormatter::Sqlite().CreateTable("", "t", { legacy }, {}).front().contains(R"(DEFAULT ('it''s "x"'))"));
}

TEST_CASE("SqlBackup: archive metadata naming a control character is refused", "[SqlBackup]")
{
    for (auto const* const name: { "ix\x1B[2J", "a\nb", "del\x7F" })
    {
        auto info = SqlBackup::TableInfo {};
        info.name = "t";
        info.indexes.push_back(SqlSchema::IndexDefinition { .name = name, .columns = { "c" } });
        auto const tableMap = std::map<std::string, SqlBackup::TableInfo> { { "t", info } };
        CHECK_THROWS_AS(SqlBackup::detail::ValidateArchiveSchema(tableMap), std::invalid_argument);
    }
    auto info = SqlBackup::TableInfo {};
    info.name = "t";
    info.indexes.push_back(SqlSchema::IndexDefinition { .name = std::string("ix\0x", 4), .columns = { "c" } });
    auto const tableMap = std::map<std::string, SqlBackup::TableInfo> { { "t", info } };
    CHECK_THROWS_AS(SqlBackup::detail::ValidateArchiveSchema(tableMap), std::invalid_argument);
    CHECK_THROWS_AS(SqlBackup::detail::ValidateArchiveName("the schema name", "s\x1B"), std::invalid_argument);
    // C1 controls and the Unicode line and paragraph separators as well.
    CHECK_THROWS_AS(SqlBackup::detail::ValidateArchiveName("the schema name",
                                                           "s\xC2\x9B"
                                                           "2J"),
                    std::invalid_argument);
    CHECK_THROWS_AS(SqlBackup::detail::ValidateArchiveName("the schema name", "s\xE2\x80\xA9"), std::invalid_argument);
    CHECK_NOTHROW(SqlBackup::detail::ValidateArchiveName("the schema name", "s\xC2\xA0\xC3\x9C"));
}

TEST_CASE("SqlBackup: archive text in a message cannot drive the terminal", "[SqlBackup]")
{
    CHECK(SqlBackup::detail::QuotedName("a\x1B[2Jb") == R"("a\x1B[2Jb")");
    CHECK(SqlBackup::detail::QuotedName("a\xC2\x9B"
                                        "2J")
          == R"("a\xC2\x9B2J")");
    CHECK(SqlBackup::detail::QuotedName("a\xE2\x80\xA8") == R"("a\xE2\x80\xA8")");
    CHECK(SqlBackup::detail::QuotedName("\xC3\x9C") == "\"\xC3\x9C\"");

    // The warning for a type restore does not know names the column before the archive is validated.
    auto warnings = std::vector<std::string> {};
    auto progress = LambdaProgressManager { [&warnings](SqlBackup::Progress const& update) {
        if (update.state == SqlBackup::Progress::State::Warning)
            warnings.push_back(update.message);
    } };
    (void) SqlBackup::ParseSchema(
        R"({"schema":[{"name":"t","columns":[{"name":"c","is_primary_key":false,"is_auto_increment":false,)"
        R"("type":"x\u001B]0;y\u0007"}]}]})",
        &progress);
    REQUIRE(warnings.size() == 1);
    CHECK_FALSE(Lightweight::detail::HoldsControlCharacter(warnings.front()));
    CHECK(warnings.front().contains(R"(\x1B)"));
}

// ================================================================================================
// Round trip of a database whose names hold quotes, brackets, separators and comment starts
// ================================================================================================

namespace
{

/// Names that end a naively quoted identifier or literal, or the statement around it.
struct OddNames
{
    std::string parent = "Bk\"P'];--\xC3\x9C x";
    std::string child = "Bk\"T'];--\xC3\x9C x";
    std::string id = "i\"d';--";
    std::string value = "v]al \xC3\x9C";
    std::string reference = "r\"ef;";
    std::string index = "ix\"'];--\xC3\x9C";
};

/// @return @p name quoted as an identifier.
std::string Q(std::string_view name)
{
    return SqlQueryFormatter::QuoteIdentifier(name);
}

/// Creates the parent and the child table, their foreign key and index, and their rows.
void CreateOddNamedTables(SqlStatement& stmt, OddNames const& names)
{
    (void) stmt.ExecuteDirect(std::format("CREATE TABLE {} ({} INT NOT NULL PRIMARY KEY)", Q(names.parent), Q(names.id)));
    (void) stmt.ExecuteDirect(
        std::format("CREATE TABLE {0} ({1} INT NOT NULL PRIMARY KEY, {2} VARCHAR(20) NULL, {3} INT NULL, "
                    "FOREIGN KEY ({3}) REFERENCES {4} ({1}))",
                    Q(names.child),
                    Q(names.id),
                    Q(names.value),
                    Q(names.reference),
                    Q(names.parent)));
    (void) stmt.ExecuteDirect(std::format("CREATE INDEX {} ON {} ({})", Q(names.index), Q(names.child), Q(names.value)));
    (void) stmt.ExecuteDirect(std::format("INSERT INTO {} ({}) VALUES (1), (2)", Q(names.parent), Q(names.id)));
    (void) stmt.ExecuteDirect(
        std::format("INSERT INTO {} ({}, {}, {}) VALUES (1, 'a', 1), (2, 'x'';--', 2), (3, NULL, NULL)",
                    Q(names.child),
                    Q(names.id),
                    Q(names.value),
                    Q(names.reference)));
}

/// What the round trip must keep of a table: its columns, keys and indexes (constraint names are
/// regenerated by restore, so not those).
std::string DescribeTable(SqlSchema::Table const& table)
{
    auto text = std::format("{}:", table.name);
    for (auto const& column: table.columns)
        text += std::format(" column {}", column.name);
    for (auto const& key: table.primaryKeys)
        text += std::format(" pk {}", key);
    for (auto const& foreignKey: table.foreignKeys)
        text += std::format(" fk {} -> {}.{}",
                            foreignKey.foreignKey.columns.front(),
                            foreignKey.primaryKey.table.table,
                            foreignKey.primaryKey.columns.front());
    for (auto const& index: table.indexes)
        text += std::format(" index {} on {}", index.name, index.columns.front());
    return text;
}

/// @return The descriptions of the two odd-named tables, in name order.
std::vector<std::string> DescribeOddNamedTables(SqlStatement& stmt, OddNames const& names)
{
    auto descriptions = std::vector<std::string> {};
    for (auto const& table: SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/""))
        if (table.name == names.parent || table.name == names.child)
            descriptions.push_back(DescribeTable(table));
    std::ranges::sort(descriptions);
    return descriptions;
}

/// @return The child table's rows, as text.
std::vector<std::string> ReadChildRows(SqlStatement& stmt, OddNames const& names)
{
    auto rows = std::vector<std::string> {};
    auto cursor = stmt.ExecuteDirect(std::format("SELECT {}, {}, {} FROM {} ORDER BY {}",
                                                 Q(names.id),
                                                 Q(names.value),
                                                 Q(names.reference),
                                                 Q(names.child),
                                                 Q(names.id)));
    while (cursor.FetchRow())
    {
        auto const id = cursor.GetColumn<int>(1);
        auto const value = cursor.GetNullableColumn<std::string>(2);
        auto const reference = cursor.GetNullableColumn<int>(3);
        rows.push_back(std::format("{} {} {}", id, value.value_or("NULL"), reference.value_or(0)));
    }
    return rows;
}

/// A progress manager that records every error and warning.
struct RecordingProgress
{
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
    LambdaProgressManager manager { [this](SqlBackup::Progress const& update) {
        if (update.state == SqlBackup::Progress::State::Error)
            errors.push_back(update.message);
        else if (update.state == SqlBackup::Progress::State::Warning)
            warnings.push_back(update.message);
    } };
};

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: tables and indexes whose names hold quotes and separators round-trip",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    std::filesystem::path const archive = "odd_names_backup.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const names = OddNames {};
    auto stmt = SqlStatement {};
    CreateOddNamedTables(stmt, names);

    auto const schemaBefore = DescribeOddNamedTables(stmt, names);
    auto const rowsBefore = ReadChildRows(stmt, names);
    REQUIRE(schemaBefore.size() == 2);

    auto backup = RecordingProgress {};
    SqlBackup::Backup(archive, SqlConnection::DefaultConnectionString(), 1, backup.manager);
    CHECK(backup.errors.empty());

    auto restore = RecordingProgress {};
    SqlBackup::Restore(archive, SqlConnection::DefaultConnectionString(), 1, restore.manager);
    CAPTURE(restore.errors, restore.warnings);
    CHECK(restore.errors.empty());
    CHECK(restore.warnings.empty());

    CHECK(DescribeOddNamedTables(stmt, names) == schemaBefore);
    CHECK(ReadChildRows(stmt, names) == rowsBefore);
}

// ================================================================================================
// Restore from an archive whose metadata was crafted to end the statement it is spliced into
// ================================================================================================

namespace
{

/// Backs up "BkMeta" (with an index "BkMetaIdx"), creates the canary table "BkCanary", which the
/// archive does not hold, and restores the archive after @p rewrite changed its metadata.
/// @return The restore's errors.
/// The errors and warnings a restore reported.
struct RestoreMessages
{
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
};

/// Backs up "BkMeta" (with an index "BkMetaIdx") and "BkOther", creates the canary table "BkCanary", which
/// the archive does not hold, and restores the archive with @p settings after @p rewrite changed the
/// metadata of "BkMeta".
/// @return The restore's errors and warnings.
RestoreMessages RestoreRewrittenArchiveWith(std::function<void(nlohmann::json& table)> const& rewrite,
                                            SqlBackup::RestoreSettings const& settings)
{
    std::filesystem::path const archive = "crafted_metadata_backup.zip";
    std::filesystem::path const rewritten = "crafted_metadata_rewritten.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const rewrittenCleaner = ScopedFileRemoved { rewritten };

    auto stmt = SqlStatement {};
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkMeta" ("id" INT NOT NULL PRIMARY KEY, "val" VARCHAR(20) NULL))");
    (void) stmt.ExecuteDirect(R"(CREATE INDEX "BkMetaIdx" ON "BkMeta" ("val"))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "BkMeta" ("id", "val") VALUES (1, 'a'))");
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkOther" ("id" INT NOT NULL PRIMARY KEY))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "BkOther" ("id") VALUES (1), (2))");

    auto backup = RecordingProgress {};
    SqlBackup::Backup(archive, SqlConnection::DefaultConnectionString(), 1, backup.manager);
    REQUIRE(backup.errors.empty());

    RewriteArchiveMetadata(archive, rewritten, [&](std::string const& text) {
        auto metadata = nlohmann::json::parse(text);
        for (auto& table: metadata["schema"])
            if (table["name"].get<std::string>() == "BkMeta")
                rewrite(table);
        return metadata.dump();
    });

    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkCanary" ("id" INT NOT NULL PRIMARY KEY))");
    auto restore = RecordingProgress {};
    SqlBackup::Restore(rewritten,
                       SqlConnection::DefaultConnectionString(),
                       1,
                       restore.manager,
                       {},
                       "*",
                       SqlBackup::RetrySettings {},
                       settings);
    return RestoreMessages { .errors = restore.errors, .warnings = restore.warnings };
}

/// RestoreRewrittenArchiveWith() with the default restore settings.
/// @return The restore's errors.
std::vector<std::string> RestoreRewrittenArchive(std::function<void(nlohmann::json& table)> const& rewrite)
{
    return RestoreRewrittenArchiveWith(rewrite, SqlBackup::RestoreSettings {}).errors;
}

/// @return The rows of @p table, or -1 when it cannot be read.
int RowsOf(std::string_view table)
{
    try
    {
        return SqlStatement {}
            .ExecuteDirectScalar<int>(std::format("SELECT COUNT(*) FROM {}", SqlQueryFormatter::QuoteIdentifier(table)))
            .value_or(-1);
    }
    catch (SqlException const&)
    {
        return -1;
    }
}

/// @return Whether the canary table still exists.
bool CanaryExists()
{
    auto stmt = SqlStatement {};
    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
    return std::ranges::contains(tables, "BkCanary", &SqlSchema::Table::name);
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "SqlBackup: restore quotes an index name from the archive as one name", "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    // An index name that closes its quote and appends a statement.
    auto const craftedName = std::string { R"(BkMetaIdx" ON "BkMeta" ("val"); DROP TABLE "BkCanary"; --)" };
    auto const errors = RestoreRewrittenArchive([&](nlohmann::json& table) {
        for (auto& index: table["indexes"])
            index["name"] = craftedName;
    });

    CHECK(errors.empty());
    CHECK(CanaryExists());

    // The index exists under exactly that name.
    auto stmt = SqlStatement {};
    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
    auto const table = std::ranges::find(tables, "BkMeta", &SqlSchema::Table::name);
    REQUIRE(table != tables.end());
    CHECK(std::ranges::contains(table->indexes, craftedName, &SqlSchema::IndexDefinition::name));
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: restore quotes the table and column and foreign-key names of the archive as one name each",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    // Names that close their quote and append a statement, given in the archive rather than by a catalog.
    auto const crafted = [](std::string_view name) {
        return std::format(R"({}"; DROP TABLE "BkCanary"; --)", name);
    };
    auto const tableName = crafted("BkMetaT");
    auto const columnName = crafted("val");
    auto const errors = RestoreRewrittenArchive([&](nlohmann::json& table) {
        table["name"] = tableName;
        for (auto& column: table["columns"])
            if (column["name"].get<std::string>() == "val")
                column["name"] = columnName;
        table["indexes"] = nlohmann::json::array();
        table["foreign_keys"] = nlohmann::json::array({ nlohmann::json {
            { "name", "" },
            { "columns", nlohmann::json::array({ "id" }) },
            { "referenced_table", tableName },
            { "referenced_columns", nlohmann::json::array({ "id" }) },
        } });
    });
    CAPTURE(errors);

    CHECK(CanaryExists());

    // The table exists under exactly that name, with the column of exactly that name.
    auto stmt = SqlStatement {};
    auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/"");
    auto const table = std::ranges::find(tables, tableName, &SqlSchema::Table::name);
    REQUIRE(table != tables.end());
    CHECK(std::ranges::contains(table->columns, columnName, &SqlSchema::Column::name));
    (void) stmt.ExecuteDirect(std::format("DROP TABLE {}", SqlQueryFormatter::QuoteIdentifier(tableName)));
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: restore refuses a column default from the archive that is more than a value",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    // A value followed by a column constraint of its own, which would run for every row restored.
    auto const rewrite = [](nlohmann::json& table) {
        for (auto& column: table["columns"])
            if (column["name"].get<std::string>() == "val")
                column["default_value"] = "'a' CHECK (\"val\" IS NOT NULL)";
    };
    auto const messages = RestoreRewrittenArchiveWith(rewrite, SqlBackup::RestoreSettings {});
    CAPTURE(messages.errors, messages.warnings);

    // That table alone is not restored: the error names it and the column; the others restore.
    REQUIRE_FALSE(messages.errors.empty());
    CHECK(messages.errors.front().contains("The default of column 'val' is refused"));
    CHECK(std::ranges::count_if(messages.errors, [](std::string const& error) { return error.contains("default"); }) == 1);
    CHECK(RowsOf("BkOther") == 2);
    CHECK(CanaryExists());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: restore refuses a column default because a comment or a line break is not part of a value",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    auto const rewrite = [](nlohmann::json& table) {
        for (auto& column: table["columns"])
            if (column["name"].get<std::string>() == "val")
                column["default_value"] = "--\n'a'";
    };
    auto const messages = RestoreRewrittenArchiveWith(rewrite, SqlBackup::RestoreSettings {});
    CAPTURE(messages.errors, messages.warnings);

    REQUIRE_FALSE(messages.errors.empty());
    CHECK(messages.errors.front().contains("The default of column 'val' is refused"));
    CHECK(std::ranges::count_if(messages.errors, [](std::string const& error) { return error.contains("default"); }) == 1);
    CHECK(RowsOf("BkOther") == 2);
    CHECK(CanaryExists());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: restore refuses a column default because a brace or a parameter marker is not part of a value",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    auto const rewrite = [](nlohmann::json& table) {
        for (auto& column: table["columns"])
            if (column["name"].get<std::string>() == "val")
                column["default_value"] = "CAST('a' AS \"{t}\")";
    };
    auto const messages = RestoreRewrittenArchiveWith(rewrite, SqlBackup::RestoreSettings {});
    CAPTURE(messages.errors, messages.warnings);

    REQUIRE_FALSE(messages.errors.empty());
    CHECK(messages.errors.front().contains("The default of column 'val' is refused"));
    CHECK(std::ranges::count_if(messages.errors, [](std::string const& error) { return error.contains("default"); }) == 1);
    CHECK(RowsOf("BkOther") == 2);
    CHECK(CanaryExists());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: restore can drop a refused column default and restore the table without it",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    auto const rewrite = [](nlohmann::json& table) {
        for (auto& column: table["columns"])
            if (column["name"].get<std::string>() == "val")
                column["default_value"] = "lower('A')";
    };
    auto settings = SqlBackup::RestoreSettings {};
    settings.refusedColumnDefault = SqlBackup::RefusedColumnDefault::DropDefault;
    auto const messages = RestoreRewrittenArchiveWith(rewrite, settings);
    CAPTURE(messages.errors, messages.warnings);

    CHECK(messages.errors.empty());
    REQUIRE(messages.warnings.size() == 1);
    CHECK(messages.warnings.front().contains("The default of column 'val' is dropped"));
    CHECK(RowsOf("BkMeta") == 1);
    CHECK(RowsOf("BkOther") == 2);

    auto stmt = SqlStatement {};
    auto const table =
        SqlSchema::ReadTable(stmt, SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = {}, .table = "BkMeta" });
    REQUIRE(table.has_value());
    auto const columns = table.value_or(SqlSchema::Table {}).columns;
    auto const column = std::ranges::find(columns, "val", &SqlSchema::Column::name);
    REQUIRE(column != columns.end());
    CHECK(column->defaultValue.empty());
}

// ================================================================================================
// Column defaults the catalogs report survive backup and restore unchanged
// ================================================================================================

namespace
{

/// A column of the defaults table: its type and default as the table is created with them, natively.
struct NativeDefault
{
    std::string_view type;
    std::string_view expression;
};

/// @return Defaults of each kind the catalog of @p server reports, as its own DDL writes them.
std::vector<NativeDefault> NativeDefaultsOf(SqlServerType server)
{
    switch (server)
    {
        case SqlServerType::SQLITE:
            return { { .type = "INTEGER", .expression = "0" },
                     { .type = "INTEGER", .expression = "-1" },
                     { .type = "REAL", .expression = "1.5" },
                     { .type = "TEXT", .expression = "'it''s'" },
                     { .type = "TEXT", .expression = R"('C:\temp')" },
                     { .type = "TEXT", .expression = "NULL" },
                     { .type = "TEXT", .expression = "CURRENT_TIMESTAMP" },
                     { .type = "TEXT", .expression = "(datetime('now'))" },
                     { .type = "TEXT", .expression = "(strftime('%Y-%m-%d','now'))" },
                     { .type = "BLOB", .expression = "X'00FF'" } };
        case SqlServerType::POSTGRESQL:
            return { { .type = "INTEGER", .expression = "0" },
                     { .type = "INTEGER", .expression = "-1" },
                     { .type = "NUMERIC(5,2)", .expression = "1.5" },
                     { .type = "TEXT", .expression = "'it''s'" },
                     { .type = "TEXT", .expression = R"('C:\temp')" },
                     { .type = "BOOLEAN", .expression = "true" },
                     { .type = "TIMESTAMP", .expression = "CURRENT_TIMESTAMP" },
                     { .type = "TIMESTAMPTZ", .expression = "now()" },
                     { .type = "UUID", .expression = "gen_random_uuid()" },
                     { .type = "BYTEA", .expression = R"('\x'::bytea)" },
                     { .type = "TIMESTAMP", .expression = "timezone('utc', now())" },
                     { .type = "VARCHAR(20)", .expression = "'abc'" } };
        default:
            return { { .type = "INT", .expression = "0" },
                     { .type = "INT", .expression = "-1" },
                     { .type = "DECIMAL(5,2)", .expression = "1.5" },
                     { .type = "VARCHAR(20)", .expression = "'it''s'" },
                     { .type = "NVARCHAR(20)", .expression = R"(N'C:\Temp')" },
                     { .type = "DATETIME", .expression = "getdate()" },
                     { .type = "DATETIME2", .expression = "sysutcdatetime()" },
                     { .type = "UNIQUEIDENTIFIER", .expression = "newid()" },
                     { .type = "BIT", .expression = "CONVERT(bit, 0)" },
                     { .type = "VARBINARY(10)", .expression = "0x00FF" } };
    }
}

/// @return The default of each column of "BkDefaults", in column order, as the catalog reports it.
std::vector<std::string> DefaultsOfDefaultsTable(SqlStatement& stmt)
{
    auto const table = SqlSchema::ReadTable(
        stmt, SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = {}, .table = "BkDefaults" });
    auto defaults = std::vector<std::string> {};
    if (table)
        for (auto const& column: table->columns)
            defaults.push_back(column.defaultValue);
    return defaults;
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "SqlBackup: column defaults the catalog reports survive backup and restore", "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    std::filesystem::path const archive = "native_defaults_backup.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto stmt = SqlStatement {};

    auto columns = std::string { R"("id" INT NOT NULL PRIMARY KEY)" };
    auto const natives = NativeDefaultsOf(stmt.Connection().ServerType());
    for (auto const index: std::views::iota(std::size_t { 0 }, natives.size()))
        columns += std::format(R"(, "c{}" {} DEFAULT {})", index, natives[index].type, natives[index].expression);
    (void) stmt.ExecuteDirect(std::format(R"(CREATE TABLE "BkDefaults" ({}))", columns));
    (void) stmt.ExecuteDirect(R"(INSERT INTO "BkDefaults" ("id") VALUES (1))");
    auto const before = DefaultsOfDefaultsTable(stmt);
    REQUIRE(before.size() == natives.size() + 1);

    auto backup = RecordingProgress {};
    SqlBackup::Backup(archive, SqlConnection::DefaultConnectionString(), 1, backup.manager);
    REQUIRE(backup.errors.empty());
    auto restore = RecordingProgress {};
    SqlBackup::Restore(archive, SqlConnection::DefaultConnectionString(), 1, restore.manager);
    CAPTURE(restore.errors, restore.warnings);
    CHECK(restore.errors.empty());
    CHECK(restore.warnings.empty());

    // The catalog reports each default as before, so a backup taken now records the same text.
    CHECK(DefaultsOfDefaultsTable(stmt) == before);
    CHECK(RowsOf("BkDefaults") == 1);
}

TEST_CASE("SqlBackup: a deeply nested server name reads as no known database", "[SqlBackup]")
{
    constexpr auto Depth = std::size_t { 200'000 };
    auto const nested = std::string(Depth, '[') + std::string(Depth, ']');
    CHECK(SqlBackup::ArchiveSourceServerType(R"({"server":{"name":)" + nested + "}}") == SqlServerType::UNKNOWN);
    CHECK(SqlBackup::ArchiveSourceServerType(R"({"server":)" + nested + "}") == SqlServerType::UNKNOWN);
    CHECK(SqlBackup::ArchiveSourceServerType(nested) == SqlServerType::UNKNOWN);
}

TEST_CASE("SqlBackup: only the data chunk names backup writes are chunks", "[SqlBackup]")
{
    CHECK(SqlBackup::detail::IsChunkFileName("data/t/0001.msgpack"));
    CHECK(SqlBackup::detail::IsChunkFileName("data/s/t/0012_03.msgpack"));
    CHECK_FALSE(SqlBackup::detail::IsChunkFileName("data/t/chunk.msgpack"));
    CHECK_FALSE(SqlBackup::detail::IsChunkFileName("data/t/0001_.msgpack"));
    CHECK_FALSE(SqlBackup::detail::IsChunkFileName("data/t/_01.msgpack"));
    CHECK_FALSE(SqlBackup::detail::IsChunkFileName("data/t/0001_01_02.msgpack"));
    CHECK_FALSE(SqlBackup::detail::IsChunkFileName("data/t/\x1B[2J.msgpack"));
    CHECK_FALSE(SqlBackup::detail::IsChunkFileName("data/t/0001.msgpack.zip"));
    CHECK(SqlBackup::detail::EscapedName("a\x1B[2J") == R"(a\x1B[2J)");
}

// ================================================================================================
// UNIQUE constraints, whose indexes the database names and creates with the table
// ================================================================================================

namespace
{

/// Backs up the database and restores the archive into it.
/// @return The restore's errors and warnings, in that order.
std::vector<std::string> BackupAndRestore(std::filesystem::path const& archive)
{
    auto backup = RecordingProgress {};
    SqlBackup::Backup(archive, SqlConnection::DefaultConnectionString(), 1, backup.manager);
    auto messages = std::move(backup.errors);

    auto restore = RecordingProgress {};
    SqlBackup::Restore(archive, SqlConnection::DefaultConnectionString(), 1, restore.manager);
    std::ranges::move(restore.errors, std::back_inserter(messages));
    std::ranges::move(restore.warnings, std::back_inserter(messages));
    return messages;
}

/// @return The names of the indexes the schema reader reports for @p tableName.
std::vector<std::string> IndexNamesOf(SqlStatement& stmt, std::string_view tableName)
{
    auto names = std::vector<std::string> {};
    for (auto const& table: SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/""))
        if (table.name == tableName)
            for (auto const& index: table.indexes)
                names.push_back(index.name);
    return names;
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "SqlBackup: a UNIQUE column constraint survives backup and restore", "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    std::filesystem::path const archive = "unique_constraint_backup.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto stmt = SqlStatement {};
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkUnique" ("id" INTEGER NOT NULL PRIMARY KEY, "code" VARCHAR(20) UNIQUE))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "BkUnique" ("id", "code") VALUES (1, 'a'))");

    // Restored without an error or warning: the index that backs the constraint is not created twice.
    auto const messages = BackupAndRestore(archive);
    CAPTURE(messages);
    CHECK(messages.empty());

    // The restored table still refuses a second row with the same code.
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "BkUnique")").value_or(0) == 1);
    CHECK_THROWS_AS((void) stmt.ExecuteDirect(R"(INSERT INTO "BkUnique" ("id", "code") VALUES (2, 'a'))"), SqlException);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: a multi-column UNIQUE constraint of a SQLite table survives backup and restore",
                 "[SqlBackup][SQLite]")
{
    REQUIRES_ODBC_DRIVER();
    auto stmt = SqlStatement {};
    if (stmt.Connection().ServerType() != SqlServerType::SQLITE)
        SKIP("SQLite-only: it names the index of a UNIQUE constraint sqlite_autoindex_*, which no statement may create");

    std::filesystem::path const archive = "unique_pair_backup.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkPair" ("id" INTEGER PRIMARY KEY, "a" INT, "b" INT, UNIQUE ("a", "b")))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "BkPair" ("id", "a", "b") VALUES (1, 1, 1))");
    REQUIRE(IndexNamesOf(stmt, "BkPair") == std::vector<std::string> { "sqlite_autoindex_BkPair_1" });

    auto const messages = BackupAndRestore(archive);
    CAPTURE(messages);
    CHECK(messages.empty());

    // The pair is unique again, through an index of a name of its own.
    CHECK_THROWS_AS((void) stmt.ExecuteDirect(R"(INSERT INTO "BkPair" ("id", "a", "b") VALUES (2, 1, 1))"), SqlException);
    auto const names = IndexNamesOf(stmt, "BkPair");
    REQUIRE(names.size() == 1);
    CHECK_FALSE(names.front().starts_with("sqlite_"));
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: the index of a UNIQUE column named as another database names it is not created twice",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    std::filesystem::path const archive = "unique_foreign_name.zip";
    std::filesystem::path const rewritten = "unique_foreign_name_rewritten.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const rewrittenCleaner = ScopedFileRemoved { rewritten };
    auto stmt = SqlStatement {};
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkUniqueX" ("id" INTEGER NOT NULL PRIMARY KEY, "code" VARCHAR(20) UNIQUE))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "BkUniqueX" ("id", "code") VALUES (1, 'a'))");
    auto backup = RecordingProgress {};
    SqlBackup::Backup(archive, SqlConnection::DefaultConnectionString(), 1, backup.manager);
    REQUIRE(backup.errors.empty());

    // The archive names the constraint's index as SQLite, PostgreSQL or SQL Server would.
    auto const foreignName =
        GENERATE(as<std::string> {}, "sqlite_autoindex_BkUniqueX_1", "BkUniqueX_code_key", "UQ__BkUniqueX__1");
    CAPTURE(foreignName);
    RewriteArchiveMetadata(archive, rewritten, [&foreignName](std::string const& text) {
        auto metadata = nlohmann::json::parse(text);
        for (auto& table: metadata["schema"])
            if (table["name"].get<std::string>() == "BkUniqueX")
                table["indexes"] =
                    nlohmann::json::array({ { { "name", foreignName }, { "columns", { "code" } }, { "is_unique", true } } });
        return metadata.dump();
    });

    auto restore = RecordingProgress {};
    SqlBackup::Restore(rewritten, SqlConnection::DefaultConnectionString(), 1, restore.manager);
    CAPTURE(restore.errors, restore.warnings);
    CHECK(restore.errors.empty());
    CHECK(restore.warnings.empty());

    // One index on the column, which still refuses a second row with the same code.
    auto indexesOnCode = 0;
    for (auto const& table: SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), /*schema=*/""))
        if (table.name == "BkUniqueX")
            indexesOnCode += static_cast<int>(std::ranges::count(
                table.indexes, std::vector<std::string> { "code" }, &SqlSchema::IndexDefinition::columns));
    CHECK(indexesOnCode == 1);
    CHECK_THROWS_AS((void) stmt.ExecuteDirect(R"(INSERT INTO "BkUniqueX" ("id", "code") VALUES (2, 'a'))"), SqlException);
}
