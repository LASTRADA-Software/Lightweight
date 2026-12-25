// SPDX-License-Identifier: Apache-2.0

#include <Lightweight/DataBinder/Core.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlQuery.hpp>
#include <Lightweight/SqlQueryFormatter.hpp>
#include <Lightweight/SqlServerType.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace Lightweight;

// ================================================================================================
// SqlQueryFormatter::Get — dispatch from SqlServerType to the singleton formatter
// ================================================================================================

TEST_CASE("SqlQueryFormatter::Get returns the matching formatter for each supported DBMS", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Get(SqlServerType::MICROSOFT_SQL) == &SqlQueryFormatter::SqlServer());
    CHECK(SqlQueryFormatter::Get(SqlServerType::POSTGRESQL) == &SqlQueryFormatter::PostgrSQL());
    CHECK(SqlQueryFormatter::Get(SqlServerType::SQLITE) == &SqlQueryFormatter::Sqlite());
}

TEST_CASE("SqlQueryFormatter::Get returns nullptr for the unsupported entries", "[SqlQueryFormatter]")
{
    // UNKNOWN and MYSQL have no first-class formatter — the table holds nullptr.
    CHECK(SqlQueryFormatter::Get(SqlServerType::UNKNOWN) == nullptr);
    CHECK(SqlQueryFormatter::Get(SqlServerType::MYSQL) == nullptr);
}

TEST_CASE("SqlQueryFormatter accessors return the same singleton on every call", "[SqlQueryFormatter]")
{
    CHECK(&SqlQueryFormatter::Sqlite() == &SqlQueryFormatter::Sqlite());
    CHECK(&SqlQueryFormatter::SqlServer() == &SqlQueryFormatter::SqlServer());
    CHECK(&SqlQueryFormatter::PostgrSQL() == &SqlQueryFormatter::PostgrSQL());
    // …and the three accessors return distinct singletons.
    CHECK(&SqlQueryFormatter::Sqlite() != &SqlQueryFormatter::SqlServer());
    CHECK(&SqlQueryFormatter::Sqlite() != &SqlQueryFormatter::PostgrSQL());
    CHECK(&SqlQueryFormatter::SqlServer() != &SqlQueryFormatter::PostgrSQL());
}

// ================================================================================================
// BooleanLiteral — diverges per DBMS (SQLite/PG: TRUE/FALSE keywords, SQL Server: 1/0)
// ================================================================================================

TEST_CASE("SqlQueryFormatter::BooleanLiteral differs per DBMS", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().BooleanLiteral(true) == "TRUE");
    CHECK(SqlQueryFormatter::Sqlite().BooleanLiteral(false) == "FALSE");

    // PostgreSQL inherits the SQLite BooleanLiteral override (TRUE/FALSE).
    CHECK(SqlQueryFormatter::PostgrSQL().BooleanLiteral(true) == "TRUE");
    CHECK(SqlQueryFormatter::PostgrSQL().BooleanLiteral(false) == "FALSE");

    CHECK(SqlQueryFormatter::SqlServer().BooleanLiteral(true) == "1");
    CHECK(SqlQueryFormatter::SqlServer().BooleanLiteral(false) == "0");
}

// ================================================================================================
// DateFunction — every backend has a different current-date function
// ================================================================================================

TEST_CASE("SqlQueryFormatter::DateFunction emits the per-DBMS current-date keyword", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().DateFunction() == "date()");
    CHECK(SqlQueryFormatter::PostgrSQL().DateFunction() == "CURRENT_DATE");
    CHECK(SqlQueryFormatter::SqlServer().DateFunction() == "GETDATE()");
}

// ================================================================================================
// IdentifiersAreCaseInsensitive — whether a declared name matches a live one of another case
// ================================================================================================

TEST_CASE("SqlQueryFormatter::IdentifiersAreCaseInsensitive except on PostgreSQL", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().IdentifiersAreCaseInsensitive());
    CHECK(SqlQueryFormatter::SqlServer().IdentifiersAreCaseInsensitive());
    CHECK_FALSE(SqlQueryFormatter::PostgrSQL().IdentifiersAreCaseInsensitive());
}

// ================================================================================================
// StringLiteral (string_view) — quote single quotes by doubling them
// ================================================================================================

// SQLite and PostgreSQL emit plain `'…'` literals. SQL Server emits the Unicode-safe `N'…'`
// form so non-ASCII codepoints round-trip into NVARCHAR columns without collation surprises;
// the N-prefix is harmless for ASCII payloads but required for anything outside CP1252.
TEST_CASE("SqlQueryFormatter::StringLiteral wraps in single quotes", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().StringLiteral(std::string_view { "hello" }) == "'hello'");
    CHECK(SqlQueryFormatter::PostgrSQL().StringLiteral(std::string_view { "hello" }) == "'hello'");
    CHECK(SqlQueryFormatter::SqlServer().StringLiteral(std::string_view { "hello" }) == "N'hello'");
}

TEST_CASE("SqlQueryFormatter::StringLiteral collapses to two single quotes for empty input", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().StringLiteral(std::string_view {}) == "''");
    CHECK(SqlQueryFormatter::PostgrSQL().StringLiteral(std::string_view {}) == "''");
    CHECK(SqlQueryFormatter::SqlServer().StringLiteral(std::string_view {}) == "N''");
}

TEST_CASE("SqlQueryFormatter::StringLiteral escapes embedded single quotes by doubling", "[SqlQueryFormatter]")
{
    // ODBC SQL escapes ' as '' inside a quoted literal; the SQL Server N-prefix sits
    // outside the quote run, so escaping rules inside the quotes are identical.
    CHECK(SqlQueryFormatter::Sqlite().StringLiteral(std::string_view { "O'Brien" }) == "'O''Brien'");
    CHECK(SqlQueryFormatter::PostgrSQL().StringLiteral(std::string_view { "O'Brien" }) == "'O''Brien'");
    CHECK(SqlQueryFormatter::SqlServer().StringLiteral(std::string_view { "O'Brien" }) == "N'O''Brien'");

    // Run of quotes at boundary positions.
    CHECK(SqlQueryFormatter::Sqlite().StringLiteral(std::string_view { "''" }) == "''''''");
}

TEST_CASE("SqlQueryFormatter::StringLiteral(char) handles the single-quote special case", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().StringLiteral('a') == "'a'");
    CHECK(SqlQueryFormatter::Sqlite().StringLiteral('\'') == "''''");
    CHECK(SqlQueryFormatter::PostgrSQL().StringLiteral('\'') == "''''");
    CHECK(SqlQueryFormatter::SqlServer().StringLiteral('\'') == "N''''");
}

// ================================================================================================
// BinaryLiteral — encodes a byte payload using each DBMS's native hex literal syntax
// ================================================================================================

TEST_CASE("SqlQueryFormatter::BinaryLiteral renders the per-DBMS hex literal", "[SqlQueryFormatter]")
{
    std::array<uint8_t, 4> const bytes { 0xDE, 0xAD, 0xBE, 0xEF };
    std::span<uint8_t const> const data { bytes };

    CHECK(SqlQueryFormatter::Sqlite().BinaryLiteral(data) == "X'DEADBEEF'");
    CHECK(SqlQueryFormatter::PostgrSQL().BinaryLiteral(data) == R"(E'\\xDEADBEEF')");
    CHECK(SqlQueryFormatter::SqlServer().BinaryLiteral(data) == "0xDEADBEEF");
}

TEST_CASE("SqlQueryFormatter::BinaryLiteral handles the empty payload", "[SqlQueryFormatter]")
{
    std::span<uint8_t const> const empty;
    CHECK(SqlQueryFormatter::Sqlite().BinaryLiteral(empty) == "X''");
    CHECK(SqlQueryFormatter::PostgrSQL().BinaryLiteral(empty) == R"(E'\\x')");
    CHECK(SqlQueryFormatter::SqlServer().BinaryLiteral(empty) == "0x");
}

TEST_CASE("SqlQueryFormatter::BinaryLiteral uses upper-case hex digits", "[SqlQueryFormatter]")
{
    std::array<uint8_t, 1> const bytes { 0xAB };
    auto const sqlite = SqlQueryFormatter::Sqlite().BinaryLiteral(std::span<uint8_t const> { bytes });
    CHECK(sqlite.contains("AB"));
    CHECK_FALSE(sqlite.contains("ab"));
}

// ================================================================================================
// QualifiedTableName — quoting convention diverges between SQL Server (brackets) and the rest
// ================================================================================================

TEST_CASE("SqlQueryFormatter::QualifiedTableName quotes per-DBMS", "[SqlQueryFormatter]")
{
    // SQLite/PG: double-quoted identifiers.
    CHECK(SqlQueryFormatter::Sqlite().QualifiedTableName({}, "Users") == R"("Users")");
    CHECK(SqlQueryFormatter::Sqlite().QualifiedTableName("dbo", "Users") == R"("dbo"."Users")");
    CHECK(SqlQueryFormatter::PostgrSQL().QualifiedTableName("public", "Users") == R"("public"."Users")");

    // SQL Server: bracket identifiers.
    CHECK(SqlQueryFormatter::SqlServer().QualifiedTableName({}, "Users") == "[Users]");
    CHECK(SqlQueryFormatter::SqlServer().QualifiedTableName("dbo", "Users") == "[dbo].[Users]");
}

TEST_CASE("SqlQueryFormatter::AppendQuotedIdentifier appends what QuoteIdentifier returns", "[SqlQueryFormatter]")
{
    auto const append = [](std::string out, std::string_view name) {
        SqlQueryFormatter::AppendQuotedIdentifier(out, name);
        return out;
    };

    CHECK(append({}, "Users") == R"("Users")");
    CHECK(append({}, R"(a"b)") == R"("a""b")");
    CHECK(append({}, R"("a""b"")") == R"("""a""""b""""")");
    CHECK(append({}, "") == R"("")");
    CHECK(append("SELECT ", "id") == R"(SELECT "id")");

    // The value-returning form produces the same text.
    CHECK(SqlQueryFormatter::QuoteIdentifier("Users") == R"("Users")");
    CHECK(SqlQueryFormatter::QuoteIdentifier(R"(a"b"c")") == R"("a""b""c""")");
    CHECK(SqlQueryFormatter::QuoteIdentifier("a]b") == R"("a]b")");
    CHECK(SqlQueryFormatter::QuoteIdentifier("") == R"("")");
}

TEST_CASE("SqlQueryFormatter::QualifiedTableName doubles a closing bracket on SQL Server", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::SqlServer().QualifiedTableName("d]o", "a]b]]c") == "[d]]o].[a]]b]]]]c]");
    CHECK(SqlQueryFormatter::SqlServer().QualifiedTableName({}, "") == "[]");
}

// ================================================================================================
// QueryLastInsertId — also fundamentally per-DBMS
// ================================================================================================

TEST_CASE("SqlQueryFormatter::QueryLastInsertId emits the per-DBMS form", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().QueryLastInsertId("Users") == "SELECT LAST_INSERT_ROWID()");
    // The sequence of the table, since lastval() is any sequence's, such as one a trigger used; lastval() as a fallback.
    auto const postgres = SqlQueryFormatter::PostgrSQL().QueryLastInsertId("Users");
    CHECK(postgres.contains(R"(currval(pg_get_serial_sequence('"Users"')"));
    CHECK(postgres.contains("lastval()"));
    CHECK(SqlQueryFormatter::SqlServer().QueryLastInsertId("Users") == "SELECT @@IDENTITY");
}

// ================================================================================================
// QueryServerVersion
// ================================================================================================

TEST_CASE("SqlQueryFormatter::QueryServerVersion emits the per-DBMS version query", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().QueryServerVersion() == "SELECT sqlite_version()");
    CHECK(SqlQueryFormatter::PostgrSQL().QueryServerVersion() == "SELECT version()");
    CHECK(SqlQueryFormatter::SqlServer().QueryServerVersion() == "SELECT @@VERSION");
}

// ================================================================================================
// RequiresTableRebuildForSchemaChange — SQLite needs a full table rebuild, others don't
// ================================================================================================

TEST_CASE("SqlQueryFormatter::RequiresTableRebuildForSchemaChange flag matches the dialect", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().RequiresTableRebuildForSchemaChange());
    CHECK_FALSE(SqlQueryFormatter::PostgrSQL().RequiresTableRebuildForSchemaChange());
    CHECK_FALSE(SqlQueryFormatter::SqlServer().RequiresTableRebuildForSchemaChange());
}

// ================================================================================================
// BuildForeignKeyConstraintName — static helper, not per-DBMS, but format-load-bearing
// ================================================================================================

TEST_CASE("BuildForeignKeyConstraintName for a single-column FK produces FK_<table>_<col>", "[SqlQueryFormatter]")
{
    std::array<std::string_view, 1> const cols { "user_id" };
    CHECK(SqlQueryFormatter::BuildForeignKeyConstraintName("Posts", cols) == "FK_Posts_user_id");
}

TEST_CASE("BuildForeignKeyConstraintName for a composite FK joins every column with underscores", "[SqlQueryFormatter]")
{
    std::vector<std::string_view> const cols { "tenant_id", "user_id" };
    CHECK(SqlQueryFormatter::BuildForeignKeyConstraintName("Posts", cols) == "FK_Posts_tenant_id_user_id");
}

TEST_CASE("BuildForeignKeyConstraintName with no columns degenerates to FK_<table>", "[SqlQueryFormatter]")
{
    std::vector<std::string_view> const cols {};
    CHECK(SqlQueryFormatter::BuildForeignKeyConstraintName("Posts", cols) == "FK_Posts");
}

TEST_CASE("BuildForeignKeyConstraintName composes distinct names for prefix-colliding FKs", "[SqlQueryFormatter]")
{
    // Anti-collision rationale spelled out in the SqlQueryFormatter doc-comment:
    // a single-column FK on `user_id` and a composite FK starting with `user_id`
    // must produce different constraint names so MSSQL's per-DB uniqueness holds.
    std::array<std::string_view, 1> const single { "user_id" };
    std::array<std::string_view, 2> const composite { "user_id", "tenant_id" };
    CHECK(SqlQueryFormatter::BuildForeignKeyConstraintName("Posts", single)
          != SqlQueryFormatter::BuildForeignKeyConstraintName("Posts", composite));
}

// ================================================================================================
// DropTable — verify the dialect-specific SQL the formatter emits without a database
// ================================================================================================

TEST_CASE("SqlQueryFormatter::DropTable on SQLite emits a single statement and ignores schema/cascade",
          "[SqlQueryFormatter]")
{
    auto const sqls = SqlQueryFormatter::Sqlite().DropTable("ignoredSchema", "Posts", /*ifExists=*/false, /*cascade=*/true);
    REQUIRE(sqls.size() == 1);
    // SQLite has no schema concept here — the schema argument is silently dropped, and the
    // emitted statement uses just the bare quoted table name.
    CHECK(sqls.front() == R"(DROP TABLE "Posts";)");
}

TEST_CASE("SqlQueryFormatter::DropTable on SQLite honours ifExists", "[SqlQueryFormatter]")
{
    auto const sqls = SqlQueryFormatter::Sqlite().DropTable({}, "Posts", /*ifExists=*/true, /*cascade=*/false);
    REQUIRE(sqls.size() == 1);
    CHECK(sqls.front() == R"(DROP TABLE IF EXISTS "Posts";)");
}

TEST_CASE("SqlQueryFormatter::DropTable on SQLite quotes a name holding a double quote", "[SqlQueryFormatter]")
{
    // A '"' inside the name is doubled, as FormatTableName does for every other dialect.
    auto const sqls = SqlQueryFormatter::Sqlite().DropTable({}, R"(with "quote")", /*ifExists=*/true, /*cascade=*/false);
    REQUIRE(sqls.size() == 1);
    CHECK(sqls.front() == R"(DROP TABLE IF EXISTS "with ""quote""";)");
}

TEST_CASE("SqlQueryFormatter::DropTable on PostgreSQL appends CASCADE only when requested", "[SqlQueryFormatter]")
{
    auto const plain = SqlQueryFormatter::PostgrSQL().DropTable({}, "Posts", /*ifExists=*/false, /*cascade=*/false);
    REQUIRE(plain.size() == 1);
    CHECK_FALSE(plain.front().contains("CASCADE"));

    auto const cascaded = SqlQueryFormatter::PostgrSQL().DropTable({}, "Posts", /*ifExists=*/false, /*cascade=*/true);
    REQUIRE(cascaded.size() == 1);
    CHECK(cascaded.front().contains("CASCADE"));
}

TEST_CASE("SqlQueryFormatter::DropTable on SQL Server with cascade drops what holds the table first", "[SqlQueryFormatter]")
{
    // SQL Server can't express FK cascade inline — the formatter emits a separate
    // dynamic SQL statement that drops referencing FKs before the table itself, and one that
    // parts a system-versioned table from its history.
    auto const sqls = SqlQueryFormatter::SqlServer().DropTable({}, "Posts", /*ifExists=*/true, /*cascade=*/true);
    REQUIRE(sqls.size() == 3);
    CHECK(sqls[0].contains("sys.foreign_keys"));
    CHECK(sqls[1].contains("SYSTEM_VERSIONING = OFF"));
    CHECK(sqls[2].starts_with("DROP TABLE IF EXISTS"));
}

TEST_CASE("TableRowCountEstimateQuery reads the catalog on SQL Server and PostgreSQL only", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::SqlServer().TableRowCountEstimateQuery().contains("sys.partitions"));
    CHECK(SqlQueryFormatter::PostgrSQL().TableRowCountEstimateQuery().contains("reltuples"));
    CHECK(SqlQueryFormatter::Sqlite().TableRowCountEstimateQuery().empty());
}

TEST_CASE("SqlQueryFormatter knobs: native GUID type", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::SqlServer().HasNativeGuidType());
    CHECK(SqlQueryFormatter::PostgrSQL().HasNativeGuidType());
    CHECK_FALSE(SqlQueryFormatter::Sqlite().HasNativeGuidType());
}

TEST_CASE("SqlQueryFormatter knobs: CHAR pad semantics", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::SqlServer().ComparesFixedCharWithPadSemantics());
    CHECK(SqlQueryFormatter::PostgrSQL().ComparesFixedCharWithPadSemantics());
    CHECK_FALSE(SqlQueryFormatter::Sqlite().ComparesFixedCharWithPadSemantics());
}

TEST_CASE("SqlQueryFormatter knobs: bounded bulk-load transactions", "[SqlQueryFormatter]")
{
    CHECK_FALSE(SqlQueryFormatter::SqlServer().BoundsBulkLoadTransactionSize());
    CHECK_FALSE(SqlQueryFormatter::PostgrSQL().BoundsBulkLoadTransactionSize());
    CHECK(SqlQueryFormatter::Sqlite().BoundsBulkLoadTransactionSize());
}

TEST_CASE("SqlQueryFormatter knobs: unquoted identifier folding", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::PostgrSQL().FoldUnquotedIdentifier("Orders") == "orders");
    CHECK(SqlQueryFormatter::SqlServer().FoldUnquotedIdentifier("Orders") == "Orders");
    CHECK(SqlQueryFormatter::Sqlite().FoldUnquotedIdentifier("Orders") == "Orders");
}

TEST_CASE("ServerTypeFromServerName maps known names", "[SqlQueryFormatter]")
{
    CHECK(ServerTypeFromServerName("Microsoft SQL Server") == SqlServerType::MICROSOFT_SQL);
    CHECK(ServerTypeFromServerName("PostgreSQL") == SqlServerType::POSTGRESQL);
    CHECK(ServerTypeFromServerName("SQLite") == SqlServerType::SQLITE);
    CHECK(ServerTypeFromServerName("MySQL") == SqlServerType::MYSQL);
    CHECK(ServerTypeFromServerName("Oracle") == SqlServerType::UNKNOWN);
    CHECK(ServerTypeFromServerName("") == SqlServerType::UNKNOWN);
}

TEST_CASE("Formatter capabilities a connection caches answer for a backend without a formatter", "[SqlQueryFormatter]")
{
    // MySQL and an unrecognized server have no formatter; their connections must not call through one.
    for (auto const serverType: { SqlServerType::UNKNOWN, SqlServerType::MYSQL })
    {
        CHECK(SqlQueryFormatter::Get(serverType) == nullptr);
        CHECK_FALSE(detail::ReportsUnconvertibleCellsAsNull(serverType));
        CHECK(detail::ConvertsNarrowIntegerCTypes(serverType));
    }
    CHECK(detail::ReportsUnconvertibleCellsAsNull(SqlServerType::SQLITE));
    CHECK_FALSE(detail::ReportsUnconvertibleCellsAsNull(SqlServerType::POSTGRESQL));
    CHECK_FALSE(detail::ReportsUnconvertibleCellsAsNull(SqlServerType::MICROSOFT_SQL));
    CHECK_FALSE(detail::ConvertsNarrowIntegerCTypes(SqlServerType::SQLITE));

    // A connection that never connected has no formatter either, and answers the defaults.
    auto const unconnected = SqlConnection { std::nullopt };
    CHECK_FALSE(unconnected.ReportsUnconvertibleCellsAsNull());
    CHECK(unconnected.ConvertsNarrowIntegerCTypes());
}

TEST_CASE("SqlQueryFormatter: only the SQLite formatter resynchronises an ended transaction", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::Sqlite().ResyncEndedTransactionStatement() == "BEGIN");
    // PostgreSQL and SQL Server derive from the SQLite formatter and do not inherit its answer.
    CHECK(SqlQueryFormatter::PostgrSQL().ResyncEndedTransactionStatement().empty());
    CHECK(SqlQueryFormatter::SqlServer().ResyncEndedTransactionStatement().empty());

    CHECK(SqlQueryFormatter::ResyncEndedTransactionStatementFor(SqlServerType::SQLITE) == "BEGIN");
    // A server type without a formatter answers none, rather than dereferencing a missing formatter.
    CHECK(SqlQueryFormatter::ResyncEndedTransactionStatementFor(SqlServerType::MYSQL).empty());
    CHECK(SqlQueryFormatter::ResyncEndedTransactionStatementFor(SqlServerType::UNKNOWN).empty());
}

// ================================================================================================
// Identifiers from a catalog or an archive are quoted with their own quote characters doubled
// ================================================================================================

TEST_CASE("SqlQueryFormatter quotes a name that holds its own quote character", "[SqlQueryFormatter]")
{
    CHECK(SqlQueryFormatter::QuoteIdentifier(R"(a"b)") == R"("a""b")");
    CHECK(SqlQueryFormatter::Sqlite().QualifiedTableName("", R"(a"b)") == R"("a""b")");
    CHECK(SqlQueryFormatter::SqlServer().QualifiedTableName("s]x", "a]b") == "[s]]x].[a]]b]");

    auto const column = SqlColumnDeclaration { .name = R"(c"1)",
                                               .type = SqlColumnTypeDefinitions::Integer {},
                                               .primaryKey = SqlPrimaryKeyType::MANUAL,
                                               .required = true };
    for (auto const* const formatter:
         { &SqlQueryFormatter::Sqlite(), &SqlQueryFormatter::PostgrSQL(), &SqlQueryFormatter::SqlServer() })
    {
        auto const create = formatter->CreateTable("", R"(t"1)", { column }, {});
        REQUIRE_FALSE(create.empty());
        INFO(create.front());
        CHECK(create.front().contains(R"("c""1")"));
        CHECK_FALSE(create.front().contains(R"("c"1")"));

        for (auto const& drop: formatter->DropTable("", R"(t'1)", /*ifExists=*/true, /*cascade=*/true))
        {
            INFO(drop);
            // A quote inside a literal is doubled; nowhere does the name end a literal early.
            CHECK_FALSE(drop.contains(R"('t'1')"));
        }
    }
}

TEST_CASE("SqlQueryBuilder takes a table name as already quoted only when it is a complete quoted identifier",
          "[SqlQueryFormatter]")
{
    auto const fromClause = [](std::string_view table) {
        auto const sql = SqlQueryBuilder(SqlQueryFormatter::Sqlite()).FromTable(table).Select().Field("id").All().ToSql();
        auto const from = sql.find(" FROM ");
        return from == std::string::npos ? sql : sql.substr(from + 6);
    };

    // What FromSchemaTable() produces, and other complete quoted identifiers, are used as written.
    CHECK(fromClause(R"("s"."t")") == R"("s"."t")");
    // On SQLite a bracketed part goes in as the same name in double quotes (see the next test case).
    CHECK(fromClause("[s].[t]") == R"("s"."t")");
    CHECK(fromClause(R"("a""b")") == R"("a""b")");
    // A name that merely starts with a quote character is quoted as one name.
    CHECK(fromClause(R"("t" x)") == R"("""t"" x")");
    CHECK(fromClause(R"("t)") == R"("""t")");
    CHECK(fromClause("[t]x") == R"("[t]x")");
    CHECK(fromClause(R"("s".)") == R"("""s"".")");
    CHECK(fromClause("plain") == R"("plain")");
}

TEST_CASE("SqlQueryBuilder takes a bracketed table name as quoted only where the dialect reads it so", "[SqlQueryFormatter]")
{
    auto const fromClause = [](SqlQueryFormatter const& formatter, std::string_view table) {
        auto const sql = SqlQueryBuilder(formatter).FromTable(table).Select().Field("id").All().ToSql();
        auto const from = sql.find(" FROM ");
        return from == std::string::npos ? sql : sql.substr(from + 6);
    };

    // PostgreSQL has no bracket quoting: the brackets are part of the one name.
    CHECK(fromClause(SqlQueryFormatter::PostgrSQL(), "[a]") == R"("[a]")");
    CHECK(fromClause(SqlQueryFormatter::PostgrSQL(), R"("s".[t])") == R"("""s"".[t]")");
    CHECK(fromClause(SqlQueryFormatter::PostgrSQL(), R"("s"."t")") == R"("s"."t")");
    // SQL Server reads ]] as a bracket inside the name.
    CHECK(fromClause(SqlQueryFormatter::SqlServer(), "[a]]b]") == "[a]]b]");
    CHECK(fromClause(SqlQueryFormatter::SqlServer(), "[s].[t]") == "[s].[t]");
    // SQLite ends a bracketed name at the first ], so [a]]b] is no single quoted name there.
    CHECK(fromClause(SqlQueryFormatter::Sqlite(), "[a]]b]") == R"("[a]]b]")");
    // SQLite reads [x] and "x" as the same name, but its ODBC driver does not read brackets as quotes: each
    // bracketed part of a chain goes in double-quoted.
    CHECK(fromClause(SqlQueryFormatter::Sqlite(), "[a]") == R"("a")");
    CHECK(fromClause(SqlQueryFormatter::Sqlite(), "[a b]") == R"("a b")");
    CHECK(fromClause(SqlQueryFormatter::Sqlite(), R"([a"b])") == R"("a""b")");
    CHECK(fromClause(SqlQueryFormatter::Sqlite(), R"([s]."t")") == R"("s"."t")");
    CHECK(fromClause(SqlQueryFormatter::Sqlite(), R"("s".[{t])") == R"("s"."{t")");
    CHECK(fromClause(SqlQueryFormatter::Sqlite(), "[]") == R"("")");
}
