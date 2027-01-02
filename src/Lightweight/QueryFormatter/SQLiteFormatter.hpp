// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../AsciiCase.hpp"
#include "../SqlAdvisoryLock.hpp"
#include "../SqlQueryFormatter.hpp"
#include "../SqlRetryClassifier.hpp"
#include "../SqliteDeclaredTypes.hpp"

#include <reflection-cpp/reflection.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace Lightweight
{

/// The SQL catalog of SQLite (@ref SqlCatalogQueries), over @c sqlite_schema and the table-valued pragmas.
namespace SqliteCatalog
{

    /// The schema read when none is named: @c main, so that a temporary table shadows no table of it.
    inline constexpr auto DefaultSchema = std::string_view { "main" };

    /// The tables of the schema's @c sqlite_schema (its own internal tables included, as the SQLite ODBC driver lists
    /// them; views not), in the order they were created.
    inline constexpr auto Tables = std::string_view {
        R"(SELECT NULL, NULL, "name", 'TABLE', NULL FROM {0}."sqlite_schema" WHERE "type" = 'table' ORDER BY "rowid")"
    };

    /// As @ref Tables, narrowed to the names matching a LIKE pattern (case-insensitive, as SQLite's LIKE is).
    inline constexpr auto TablesLike =
        std::string_view { R"(SELECT NULL, NULL, "name", 'TABLE', NULL FROM {0}."sqlite_schema" WHERE "type" = 'table')"
                           R"( AND "name" LIKE ? ESCAPE '\' ORDER BY "rowid")" };

    /// The schema of a name (case-insensitively) when the connection has one: @c main, @c temp or an attached
    /// database's.
    inline constexpr auto SchemaNamed =
        std::string_view { R"(SELECT "name" FROM pragma_database_list WHERE "name" = ?1 COLLATE NOCASE)"
                           R"( UNION ALL SELECT 'temp' WHERE ?1 = 'temp' COLLATE NOCASE)"
                           R"( AND NOT EXISTS (SELECT 1 FROM pragma_database_list WHERE "name" = 'temp'))" };

    /// The escape character of @ref TablesLike's pattern.
    inline constexpr auto SearchPatternEscape = std::string_view { "\\" };

    /// The columns of a table, without generated columns (hidden <> 0).
    inline constexpr auto Columns = std::string_view {
        R"(SELECT "name", "type", "notnull", "dflt_value", "pk" FROM pragma_table_xinfo(?1, ?2) WHERE "hidden" = 0)"
        R"( ORDER BY "cid")"
    };

    /// The foreign keys of every table that reference one table, in SQLForeignKeys' layout. A constraint without a
    /// column list references the primary key of its table; its UPDATE_RULE and DELETE_RULE are ODBC's codes of the
    /// actions (CASCADE 0, RESTRICT 1, SET NULL 2, NO ACTION 3, SET DEFAULT 4), DEFERRABILITY "not deferrable" (7).
    inline constexpr auto ForeignKeysTo = std::string_view {
        R"(SELECT NULL, NULL, "fk"."table",)"
        R"( COALESCE("fk"."to", (SELECT "name" FROM pragma_table_info("fk"."table", ?2) WHERE "pk" = "fk"."seq" + 1)),)"
        R"( NULL, NULL, "m"."name", "fk"."from", "fk"."seq" + 1,)"
        R"( CASE "fk"."on_update" WHEN 'CASCADE' THEN 0 WHEN 'RESTRICT' THEN 1 WHEN 'SET NULL' THEN 2)"
        R"( WHEN 'SET DEFAULT' THEN 4 ELSE 3 END,)"
        R"( CASE "fk"."on_delete" WHEN 'CASCADE' THEN 0 WHEN 'RESTRICT' THEN 1 WHEN 'SET NULL' THEN 2)"
        R"( WHEN 'SET DEFAULT' THEN 4 ELSE 3 END,)"
        R"( "fk"."id", NULL, 7)"
        R"( FROM {0}."sqlite_schema" AS "m", pragma_foreign_key_list("m"."name", ?2) AS "fk")"
        R"( WHERE "m"."type" = 'table' AND "fk"."table" = ?1 COLLATE NOCASE)"
        R"( ORDER BY "m"."rowid", "fk"."id", "fk"."seq")"
    };

    /// The columns of a table with their position in its primary key, as @c PRAGMA table_info lists them.
    inline constexpr auto PrimaryKeyColumns =
        std::string_view { R"(SELECT "cid", "name", "type", "notnull", "dflt_value", "pk" FROM pragma_table_info(?1, ?2))" };

    /// The foreign keys of a table, as @c PRAGMA foreign_key_list lists them.
    inline constexpr auto OutgoingForeignKeys =
        std::string_view { R"(SELECT "id", "seq", "table", "from", "to", "on_update", "on_delete", "match")"
                           R"( FROM pragma_foreign_key_list(?1, ?2))" };

    /// The whole SQL catalog.
    inline constexpr auto Queries = SqlCatalogQueries {
        .defaultSchema = DefaultSchema,
        .schemaNamed = SchemaNamed,
        .tables = Tables,
        .tablesLike = TablesLike,
        .searchPatternEscape = SearchPatternEscape,
        .columns = Columns,
        .foreignKeysTo = ForeignKeysTo,
        .primaryKeyColumns = PrimaryKeyColumns,
        .outgoingForeignKeys = OutgoingForeignKeys,
    };

} // namespace SqliteCatalog

class SQLiteQueryFormatter: public SqlQueryFormatter
{
  protected:
    /// SQLite has no types for dates and times.
    [[nodiscard]] bool StoresTemporalValuesAsText() const noexcept override
    {
        return true;
    }

    /// Formats a table name for use in a FROM clause (see FormatTableReference()).
    /// @param table The table name, plain or already quoted.
    /// @return The table name as it goes into the statement.
    [[nodiscard]] std::string FormatFromTable(std::string_view table) const
    {
        return FormatTableReference(table, BracketIdentifierQuoting());
    }

    /// The arguments of a table-valued pragma function on a table.
    /// @param schema The schema (@c main or an attached database); empty for every one.
    /// @param table The table.
    /// @return The arguments, as string literals.
    [[nodiscard]] std::string PragmaArguments(std::string_view schema, std::string_view table) const
    {
        return schema.empty() ? StringLiteral(table) : std::format("{}, {}", StringLiteral(table), StringLiteral(schema));
    }

  public:
    /// SQLite has no native `ALTER TABLE … ADD/DROP CONSTRAINT` and no `… ALTER COLUMN`, so foreign-key
    /// changes and column type/nullability changes route through the migration executor's table-rebuild
    /// path. The formatter signals that intent by emitting `-- LIGHTWEIGHT_SQLITE_GUARD:` sentinels and
    /// overriding this hook so the executor takes the rebuild branch instead of executing the
    /// (commented-out) sentinel script directly.
    [[nodiscard]] bool RequiresTableRebuildForSchemaChange() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool IdentifiersAreCaseInsensitive() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool ComparesFixedCharWithPadSemantics() const noexcept override
    {
        return false;
    }

    [[nodiscard]] bool ReportsUnconvertibleCellsAsNull() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool ConvertsNarrowIntegerCTypes() const noexcept override
    {
        return false;
    }

    [[nodiscard]] bool BoundsBulkLoadTransactionSize() const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool SupportsSchemas() const noexcept override
    {
        return false;
    }

    [[nodiscard]] bool DropTableKeepsReferences() const noexcept override
    {
        return true;
    }

    [[nodiscard]] std::string VirtualTablesQuery(std::string_view schema) const override
    {
        return std::format("SELECT name, CASE type WHEN 'virtual' THEN 1 ELSE 0 END FROM pragma_table_list "
                           "WHERE type IN ('virtual', 'shadow') AND schema = {}",
                           StringLiteral(schema.empty() ? std::string_view { "main" } : schema));
    }

    [[nodiscard]] bool KeepsNotANumber() const noexcept override
    {
        return false;
    }

    /// SQLite reads `[name]` up to the first `]`: doubling does not escape one.
    [[nodiscard]] BracketIdentifiers BracketIdentifierQuoting() const noexcept override
    {
        return BracketIdentifiers::UpToFirstClosingBracket;
    }

    /// SQLite counts its integer primary key only.
    [[nodiscard]] bool SupportsIdentityColumns() const noexcept override
    {
        return false;
    }

    /// SQLite keeps the last value of an `AUTOINCREMENT` column in a table of its own, which the first such column makes.
    [[nodiscard]] std::string LastIdentityValueQuery(std::string_view /*schema*/,
                                                     std::string_view table,
                                                     std::string_view /*column*/) const override
    {
        return std::format(R"(SELECT "seq" FROM "sqlite_sequence" WHERE "name" = {} COLLATE NOCASE)", StringLiteral(table));
    }

    /// Lets an `AUTOINCREMENT` column count on from the last value it had given, if the loaded rows end before it.
    [[nodiscard]] StringList FinishLoadingIdentityColumn(std::string_view /*schema*/,
                                                         std::string_view table,
                                                         SqlColumnDeclaration const& column,
                                                         std::optional<std::int64_t> lastValue) const override
    {
        auto const last = lastValue.value_or(0);
        if (column.primaryKey != SqlPrimaryKeyType::AUTO_INCREMENT || last <= 0)
            return {};
        auto const name = StringLiteral(table);
        return {
            std::format(R"(UPDATE "sqlite_sequence" SET "seq" = {0} WHERE "name" = {1} AND "seq" < {0})", last, name),
            std::format(R"(INSERT INTO "sqlite_sequence" ("name", "seq") SELECT {1}, {0} )"
                        R"(WHERE NOT EXISTS (SELECT 1 FROM "sqlite_sequence" WHERE "name" = {1}))",
                        last,
                        name),
        };
    }

    [[nodiscard]] bool IntegerPrimaryKeyCountsUp() const noexcept override
    {
        return true;
    }

    /// The indexes of a table and of its rowid: an INTEGER PRIMARY KEY has no index of its own and is listed as the
    /// unique index @c sqlite_autoindex_0, the name the SQLite ODBC driver gives it (no user index can have it).
    [[nodiscard]] std::string IndexDefinitionsQuery(std::string_view schema, std::string_view table) const override
    {
        auto const arguments = PragmaArguments(schema, table);
        auto const schemaArgument = schema.empty() ? std::string {} : std::format(", {}", StringLiteral(schema));
        return std::format(
            R"(SELECT "il"."name" AS "index_name", "il"."unique", "ix"."name", "ix"."desc", "il"."partial", NULL, "ix"."seqno")"
            R"( FROM pragma_index_list({0}) AS "il", pragma_index_xinfo("il"."name"{1}) AS "ix" WHERE "ix"."key" = 1)"
            R"( UNION ALL SELECT 'sqlite_autoindex_0', 1, "ti"."name", 0, 0, NULL, 0 FROM pragma_table_info({0}) AS "ti")"
            R"( WHERE "ti"."pk" = 1 AND (SELECT count(*) FROM pragma_table_info({0}) WHERE "pk" > 0) = 1)"
            R"( AND NOT EXISTS (SELECT 1 FROM pragma_index_list({0}) WHERE "origin" = 'pk') ORDER BY 1, 7)",
            arguments,
            schemaArgument);
    }

    [[nodiscard]] std::string ColumnDetailsQuery(std::string_view schema, std::string_view table) const override
    {
        // The last column is the declaration of a table whose only key column may count itself up.
        return std::format(R"(SELECT "name", "hidden" IN (2, 3), 0, NULL, NULL, 0, NULL, NULL, 0,)"
                           R"( CASE WHEN "pk" = 1 AND upper("type") = 'INTEGER' THEN (SELECT "sql" FROM {}"sqlite_master")"
                           R"( WHERE "type" = 'table' AND "name" = {} COLLATE NOCASE AND "sql" LIKE '%AUTOINCREMENT%') END)"
                           R"( FROM pragma_table_xinfo({}))",
                           schema.empty() ? std::string {} : QuoteIdentifier(schema) + ".",
                           StringLiteral(table),
                           PragmaArguments(schema, table));
    }

    /// The driver hands out a REAL with 15 digits, and a date that is none it can read as NULL.
    [[nodiscard]] std::string LosslessColumnExpression(SqlColumnTypeDefinition const& type,
                                                       std::string_view quotedColumn) const override
    {
        using namespace SqlColumnTypeDefinitions;
        auto const isRewritten = std::holds_alternative<Real>(type) || std::holds_alternative<Decimal>(type)
                                 || std::holds_alternative<Date>(type) || std::holds_alternative<Time>(type)
                                 || std::holds_alternative<DateTime>(type) || std::holds_alternative<Timestamp>(type);
        return isRewritten ? SQLiteQueryFormatter::VerbatimColumnExpression(quotedColumn) : std::string {};
    }

    /// 15 digits identify most REAL values, 17 every one; everything else is cast without a loss.
    [[nodiscard]] std::string VerbatimColumnExpression(std::string_view quotedColumn) const override
    {
        return std::format("CASE WHEN typeof({0}) <> 'real' THEN CAST({0} AS TEXT) "
                           "WHEN CAST(printf('%.15g', {0}) AS REAL) = {0} THEN printf('%.15g', {0}) "
                           "ELSE printf('%!.17g', {0}) END",
                           quotedColumn);
    }

    /// Any column holds any value.
    [[nodiscard]] bool AcceptsForeignValues(SqlColumnTypeDefinition const& /*type*/) const noexcept override
    {
        return true;
    }

    [[nodiscard]] bool StoresExactDecimals() const noexcept override
    {
        return false;
    }

    /// Any column holds any value; the declared type is a recommendation.
    [[nodiscard]] std::string ForeignValuesCondition(SqlColumnTypeDefinition const& type,
                                                     std::string_view quotedColumn) const override
    {
        using namespace SqlColumnTypeDefinitions;
        if (std::holds_alternative<Integer>(type) || std::holds_alternative<Bigint>(type)
            || std::holds_alternative<Smallint>(type) || std::holds_alternative<Tinyint>(type))
            return std::format("typeof({}) NOT IN ('integer', 'null')", quotedColumn);
        if (std::holds_alternative<Bool>(type))
            return std::format("typeof({0}) NOT IN ('integer', 'null') OR {0} NOT IN (0, 1)", quotedColumn);
        if (std::holds_alternative<Real>(type))
            return std::format("typeof({}) NOT IN ('real', 'integer', 'null')", quotedColumn);
        if (IsCharacterType(type))
            return std::format("typeof({}) NOT IN ('text', 'null')", quotedColumn);
        return {};
    }

    [[nodiscard]] std::string UndescribedPropertiesQuery() const override
    {
        return "SELECT '', name, 'a CHECK constraint is not archived' FROM sqlite_master WHERE type = 'table' "
               "AND (sql LIKE '%CHECK(%' OR sql LIKE '%CHECK (%')";
    }

    [[nodiscard]] std::string_view CommonDefaultLiteral(CommonDefault value) const noexcept override
    {
        switch (value)
        {
            case CommonDefault::CurrentTimestamp:
            case CommonDefault::CurrentZonedTimestamp:
            case CommonDefault::CurrentUtcTimestamp:
                return "CURRENT_TIMESTAMP";
            case CommonDefault::CurrentDate:
                return "CURRENT_DATE";
            case CommonDefault::CurrentTime:
                return "CURRENT_TIME";
            case CommonDefault::NewUuid:
                break;
        }
        return {};
    }

    /// Builds the SQL query used to check whether a column exists on a SQLite table.
    ///
    /// The migration executor uses this to resolve the `-- LIGHTWEIGHT_SQLITE_GUARD:`
    /// sentinels emitted by @ref AlterTable for `AddColumnIfNotExists` / `DropColumnIfExists`.
    /// Keeping the pragma SQL here ensures the sentinel-emitting side and the
    /// runtime-presence-check side share a single source of truth.
    ///
    /// @param tableName Name of the table to inspect.
    /// @param columnName Name of the column whose existence to check.
    /// @return SQL string returning a single integer column: non-zero iff the column exists.
    [[nodiscard]] static std::string BuildColumnExistsQuery(std::string_view tableName, std::string_view columnName)
    {
        // table_xinfo lists generated columns too; SQLite compares column names without regard to case.
        return std::format("SELECT COUNT(*) FROM pragma_table_xinfo('{}') WHERE name = '{}' COLLATE NOCASE;",
                           DoubleQuoteCharacter(tableName, '\''),
                           DoubleQuoteCharacter(columnName, '\''));
    }

    [[nodiscard]] std::string IndexColumnsQuery(std::string_view /*schema*/, std::string_view table) const override
    {
        return std::format("SELECT il.name, ii.name FROM pragma_index_list('{}') AS il, pragma_index_info(il.name) AS ii "
                           "WHERE il.origin = 'c' ORDER BY il.name, ii.seqno",
                           DoubleQuoteCharacter(table, '\''));
    }

    [[nodiscard]] std::string ForeignKeyColumnsQuery(std::string_view /*schema*/, std::string_view table) const override
    {
        return std::format(R"(SELECT id, "from", "table", "to", 1 FROM pragma_foreign_key_list('{}') ORDER BY id, seq)",
                           DoubleQuoteCharacter(table, '\''));
    }

    [[nodiscard]] std::string ConstraintNameUseQuery(std::string_view /*schema*/,
                                                     std::string_view /*table*/,
                                                     std::string_view /*name*/) const override
    {
        return {}; // Constraint names need not be unique.
    }

    [[nodiscard]] std::string Insert(std::string_view intoTable,
                                     std::string_view fields,
                                     std::string_view values) const override
    {
        return std::format("INSERT INTO {} ({}) VALUES ({})", FormatFromTable(intoTable), fields, values);
    }

    [[nodiscard]] std::string Insert(std::string_view schema,
                                     std::string_view intoTable,
                                     std::string_view fields,
                                     std::string_view values) const override
    {
        // SQLite has no schemas and ignores it; a dialect that inherits this method names it.
        return std::format("INSERT INTO {} ({}) VALUES ({})",
                           FormatTableName(SupportsSchemas() ? schema : std::string_view {}, intoTable),
                           fields,
                           values);
    }

    [[nodiscard]] std::string QueryLastInsertId(std::string_view /*tableName*/) const override
    {
        // This is SQLite syntax. We might want to provide aspecialized SQLite class instead.
        return "SELECT LAST_INSERT_ROWID()";
    }

    [[nodiscard]] std::string_view BooleanLiteral(bool literalValue) const noexcept override
    {
        return literalValue ? "TRUE" : "FALSE";
    }

    [[nodiscard]] std::string_view DateFunction() const noexcept override
    {
        return "date()";
    }

    [[nodiscard]] std::string StringLiteral(std::string_view value) const noexcept override
    {
        if (value.empty())
            return "''";

        std::string escaped;
        escaped.reserve(value.size() + 2);
        escaped += '\'';
        for (char const c: value)
        {
            if (c == '\'')
                escaped += "''";
            else
                escaped += c;
        }
        escaped += '\'';
        return escaped;
    }

    [[nodiscard]] std::string StringLiteral(char value) const noexcept override
    {
        if (value == '\'')
            return "''''";
        return std::format("'{}'", value);
    }

    /// SQLite stores a bound time as the text `HH:MM:SS` and compares it as text, so the literal is that text; a
    /// dialect with a type for times keeps the fraction.
    [[nodiscard]] std::string TemporalLiteral(SqlTime const& value) const override
    {
        if (!StoresTemporalValuesAsText())
            return SqlQueryFormatter::TemporalLiteral(value);
        return std::format("'{:02}:{:02}:{:02}'", value.sqlValue.hour, value.sqlValue.minute, value.sqlValue.second);
    }

    using SqlQueryFormatter::TemporalLiteral;

    /// SQLite stores a bound timestamp as the text `YYYY-MM-DD HH:MM:SS.fff`, with a space where ISO 8601 has a `T`.
    [[nodiscard]] std::string TemporalLiteral(SqlDateTime const& value) const override
    {
        auto literal = SqlQueryFormatter::TemporalLiteral(value);
        if (StoresTemporalValuesAsText())
            std::ranges::replace(literal, 'T', ' ');
        return literal;
    }

    [[nodiscard]] std::string BinaryLiteral(std::span<uint8_t const> data) const override
    {
        std::string result;
        result.reserve((data.size() * 2) + 3);
        result += "X'";
        for (uint8_t byte: data)
            result += std::format("{:02X}", byte);
        result += "'";
        return result;
    }

    [[nodiscard]] std::string QualifiedTableName(std::string_view schema, std::string_view table) const override
    {
        // SQLite doesn't use schemas in the same way - just the quoted table name; for SQLite
        // attached databases, the database.table syntax.
        return FormatTableName(schema, table);
    }

    [[nodiscard]] std::string SelectCount(bool distinct,
                                          std::string_view fromTable,
                                          std::string_view fromTableAlias,
                                          std::string_view tableJoins,
                                          std::string_view whereCondition,
                                          std::string_view groupBy) const override
    {
        auto const formattedTable = FormatFromTable(fromTable);
        if (fromTableAlias.empty())
            return std::format("SELECT{} COUNT(*) FROM {}{}{}{}",
                               distinct ? " DISTINCT" : "",
                               formattedTable,
                               tableJoins,
                               whereCondition,
                               groupBy);
        else
            return std::format("SELECT{} COUNT(*) FROM {} AS {}{}{}{}",
                               distinct ? " DISTINCT" : "",
                               formattedTable,
                               QuoteIdentifier(fromTableAlias),
                               tableJoins,
                               whereCondition,
                               groupBy);
    }

    [[nodiscard]] std::string SelectAll(bool distinct,
                                        // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                                        std::string_view fields,
                                        std::string_view fromTable,
                                        std::string_view fromTableAlias,
                                        std::string_view tableJoins,
                                        std::string_view whereCondition,
                                        std::string_view orderBy,
                                        std::string_view groupBy) const override
    {
        std::stringstream sqlQueryString;
        sqlQueryString << "SELECT ";
        if (distinct)
            sqlQueryString << "DISTINCT ";
        sqlQueryString << fields;
        sqlQueryString << " FROM " << FormatFromTable(fromTable);
        if (!fromTableAlias.empty())
            sqlQueryString << " AS " << QuoteIdentifier(fromTableAlias);
        sqlQueryString << tableJoins;
        sqlQueryString << whereCondition;
        sqlQueryString << groupBy;
        sqlQueryString << orderBy;

        return sqlQueryString.str();
    }

    [[nodiscard]] std::string SelectFirst(bool distinct,
                                          // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                                          std::string_view fields,
                                          std::string_view fromTable,
                                          std::string_view fromTableAlias,
                                          std::string_view tableJoins,
                                          std::string_view whereCondition,
                                          std::string_view orderBy,
                                          std::string_view groupBy,
                                          size_t count) const override
    {
        std::stringstream sqlQueryString;
        sqlQueryString << "SELECT ";
        if (distinct)
            sqlQueryString << "DISTINCT ";
        sqlQueryString << fields;
        sqlQueryString << " FROM " << FormatFromTable(fromTable);
        if (!fromTableAlias.empty())
            sqlQueryString << " AS " << QuoteIdentifier(fromTableAlias);
        sqlQueryString << tableJoins;
        sqlQueryString << whereCondition;
        sqlQueryString << groupBy;
        sqlQueryString << orderBy;
        // Formatted, as a number written to a stream follows the global C++ locale (1000 becomes "1,000").
        sqlQueryString << std::format(" LIMIT {}", ClampRowCount(count));
        return sqlQueryString.str();
    }

    [[nodiscard]] std::string SelectRange(bool distinct,
                                          // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                                          std::string_view fields,
                                          std::string_view fromTable,
                                          std::string_view fromTableAlias,
                                          std::string_view tableJoins,
                                          std::string_view whereCondition,
                                          std::string_view orderBy,
                                          std::string_view groupBy,
                                          std::size_t offset,
                                          std::size_t limit) const override
    {
        std::stringstream sqlQueryString;
        sqlQueryString << "SELECT ";
        if (distinct)
            sqlQueryString << "DISTINCT ";
        sqlQueryString << fields;
        sqlQueryString << " FROM " << FormatFromTable(fromTable);
        if (!fromTableAlias.empty())
            sqlQueryString << " AS " << QuoteIdentifier(fromTableAlias);
        sqlQueryString << tableJoins;
        sqlQueryString << whereCondition;
        sqlQueryString << groupBy;
        sqlQueryString << orderBy;
        // Limit and offset together stay within the greatest row count as well.
        auto const skipped = ClampRowCount(offset);
        auto const rowCount = (std::min) (limit, MaxRowCount - skipped);
        sqlQueryString << std::format(" LIMIT {} OFFSET {}", rowCount, skipped);
        return sqlQueryString.str();
    }

    [[nodiscard]] std::string Update(std::string_view table,
                                     std::string_view tableAlias,
                                     std::string_view setFields,
                                     std::string_view whereCondition) const override
    {
        auto const formattedTable = FormatFromTable(table);
        if (tableAlias.empty())
            return std::format("UPDATE {} SET {}{}", formattedTable, setFields, whereCondition);
        else
            return std::format(
                "UPDATE {} AS {} SET {}{}", formattedTable, QuoteIdentifier(tableAlias), setFields, whereCondition);
    }

    [[nodiscard]] std::string Delete(std::string_view fromTable,
                                     std::string_view fromTableAlias,
                                     std::string_view tableJoins,
                                     std::string_view whereCondition) const override
    {
        // Neither SQLite nor PostgreSQL joins here; without the join the statement would delete rows it was to leave alone.
        if (!tableJoins.empty())
            throw std::logic_error {
                "This database has no DELETE with a join. Restrict it with a sub-select in WhereIn() instead."
            };
        auto const formattedTable = FormatFromTable(fromTable);
        if (fromTableAlias.empty())
            return std::format("DELETE FROM {}{}", formattedTable, whereCondition);
        return std::format("DELETE FROM {} AS {}{}", formattedTable, QuoteIdentifier(fromTableAlias), whereCondition);
    }

    [[nodiscard]] virtual std::string BuildColumnDefinition(SqlColumnDeclaration const& column) const
    {
        std::stringstream sqlQueryString;

        sqlQueryString << QuoteIdentifier(column.name) << ' ';

        if (column.primaryKey != SqlPrimaryKeyType::AUTO_INCREMENT)
            sqlQueryString << ColumnType(column.type);
        else
            sqlQueryString << ColumnType(SqlColumnTypeDefinitions::Integer {});

        if (column.required)
            sqlQueryString << " NOT NULL";

        if (column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT)
            sqlQueryString << " PRIMARY KEY AUTOINCREMENT";
        else if (column.primaryKey == SqlPrimaryKeyType::NONE && !column.index && column.unique)
            sqlQueryString << " UNIQUE";

        if (!column.defaultValue.empty())
            sqlQueryString << " DEFAULT " << ParenthesizedDefault(SingleQuotedIfDoubleQuoted(column.defaultValue));

        return sqlQueryString.str();
    }

    /// Wraps a column default in parentheses, so that nothing it holds can continue the column definition
    /// after the value. All three databases accept a parenthesised default, and report it back without the
    /// added parentheses, so a backup taken after a restore records the same default.
    /// @param expression The default as SQL text.
    /// @return `(expression)`.
    [[nodiscard]] static std::string ParenthesizedDefault(std::string_view expression)
    {
        return std::format("({})", expression);
    }

    /// Turns SQLite's legacy double-quoted string default, which its catalog reports as written, into a
    /// single-quoted literal: within parentheses SQLite reads `"abc"` as a column name.
    /// @param expression The default as SQL text.
    /// @return The single-quoted literal when @p expression is one double-quoted string, else @p expression.
    [[nodiscard]] static std::string SingleQuotedIfDoubleQuoted(std::string_view expression)
    {
        if (expression.size() < 2 || expression.front() != '"' || expression.back() != '"')
            return std::string { expression };
        auto text = std::string {};
        auto inner = expression.substr(1, expression.size() - 2);
        while (!inner.empty())
        {
            if (inner.front() == '"')
            {
                // Inside, a quote comes doubled; a single one would end the string early.
                if (inner.size() < 2 || inner[1] != '"')
                    return std::string { expression };
                inner.remove_prefix(1);
            }
            text += inner.front();
            inner.remove_prefix(1);
        }
        return std::format("'{}'", DoubleQuoteCharacter(text, '\''));
    }

    /// @brief The name of the foreign key of one column: @p constraintName when given, else the canonical one.
    /// @param constraintName The name, or empty.
    /// @param tableName The table that has the key.
    /// @param columnName The column of the key.
    /// @return The name.
    [[nodiscard]] static std::string ForeignKeyNameOr(std::string_view constraintName,
                                                      std::string_view tableName,
                                                      std::string_view columnName)
    {
        return ForeignKeyNameOr(constraintName, tableName, std::span { &columnName, 1 });
    }

    /// @brief The name of a foreign key: @p constraintName when given, else the canonical one.
    /// @param constraintName The name, or empty.
    /// @param tableName The table that has the key.
    /// @param columns The columns of the key.
    /// @return The name.
    template <typename T, std::size_t Extent>
    [[nodiscard]] static std::string ForeignKeyNameOr(std::string_view constraintName,
                                                      std::string_view tableName,
                                                      std::span<T, Extent> columns)
    {
        if (!constraintName.empty())
            return std::string { constraintName };
        return BuildForeignKeyConstraintName(tableName, columns);
    }

    /// @brief The name of the index of one column: @p indexName when given, else the one AddIndex gives it.
    /// @param indexName The name, or empty.
    /// @param schemaName The schema of the table; empty for the default one.
    /// @param tableName The table.
    /// @param columnName The column.
    /// @return The name.
    [[nodiscard]] static std::string IndexNameOr(std::string_view indexName,
                                                 std::string_view schemaName,
                                                 std::string_view tableName,
                                                 std::string_view columnName)
    {
        return indexName.empty() ? IndexName(schemaName, tableName, columnName) : std::string { indexName };
    }

    /// @brief Builds the clause of a foreign key of one column.
    /// @param schemaName The schema of the table; empty for the default one. The referenced table is in it as well
    ///                   unless @p referencedColumn names another.
    /// @param tableName The table that has the key.
    /// @param columnName The column of the key.
    /// @param referencedColumn The table and column it refers to.
    /// @param constraintName The name of the constraint; empty for the canonical one.
    /// @param supportsRestrict See ForeignKeyActionClauses().
    /// @return The clause, `CONSTRAINT ... FOREIGN KEY ... REFERENCES ...`.
    [[nodiscard]] static std::string BuildForeignKeyConstraint(std::string_view schemaName,
                                                               std::string_view tableName,
                                                               std::string_view columnName,
                                                               SqlForeignKeyReferenceDefinition const& referencedColumn,
                                                               std::string_view constraintName = {},
                                                               bool supportsRestrict = true)
    {
        // Double-quote the constraint name so PostgreSQL preserves its case (otherwise
        // PG would fold to lowercase, breaking the matching `DROP CONSTRAINT "FK_<…>"`
        // emitted by `DropForeignKey`). The name is shared with the runtime rebuild
        // path (`SqliteRebuildAddForeignKey`) via `BuildForeignKeyConstraintName` so
        // CREATE-table and ALTER-table produce identical constraint names.
        return std::format("CONSTRAINT {} FOREIGN KEY ({}) REFERENCES {}({}){}",
                           QuoteIdentifier(ForeignKeyNameOr(constraintName, tableName, columnName)),
                           QuoteIdentifier(columnName),
                           FormatTableName(referencedColumn.schemaName.empty() ? schemaName : referencedColumn.schemaName,
                                           referencedColumn.tableName),
                           QuoteIdentifier(referencedColumn.columnName),
                           ForeignKeyActionClauses(referencedColumn.onDelete, referencedColumn.onUpdate, supportsRestrict));
    }

    /// @brief The columns as their definitions are written.
    ///
    /// A column that counts itself up carries the primary key of the table in its own definition. When the key has
    /// further columns, it is a clause of its own, and the column only counts.
    /// @param columns The columns of the table.
    /// @return The columns, with every key column of a key over several columns declared as a plain part of it.
    [[nodiscard]] static std::vector<SqlColumnDeclaration> WithKeyClause(std::vector<SqlColumnDeclaration> columns)
    {
        auto const isKeyColumn = [](SqlColumnDeclaration const& column) {
            return column.primaryKey != SqlPrimaryKeyType::NONE;
        };
        if (std::ranges::count_if(columns, isKeyColumn) < 2)
            return columns;
        for (auto& column: columns)
        {
            if (column.primaryKey != SqlPrimaryKeyType::AUTO_INCREMENT)
                continue;
            column.primaryKey = SqlPrimaryKeyType::MANUAL;
            column.identity = column.identity.value_or(SqlIdentityDefinition {});
        }
        return columns;
    }

    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    [[nodiscard]] StringList CreateTable(std::string_view schema,
                                         std::string_view tableName,
                                         std::vector<SqlColumnDeclaration> const& declaredColumns,
                                         std::vector<SqlCompositeForeignKeyConstraint> const& foreignKeys,
                                         bool ifNotExists = false) const override
    {
        auto const columns = WithKeyClause(declaredColumns);
        auto sqlQueries = StringList {};
        // SQLite has no schemas and ignores it; a dialect that inherits this method (PostgreSQL) names it.
        auto const usedSchema = SupportsSchemas() ? schema : std::string_view {};
        auto const qualifiedTableName = FormatTableName(usedSchema, tableName);

        // NOLINTNEXTLINE(readability-function-cognitive-complexity)
        sqlQueries.emplace_back([&]() {
            std::stringstream sqlQueryString;
            sqlQueryString << "CREATE TABLE ";
            if (ifNotExists)
                sqlQueryString << "IF NOT EXISTS ";
            sqlQueryString << qualifiedTableName << " (";
            std::vector<SqlColumnDeclaration const*> pks;
            size_t currentColumn = 0;
            std::string foreignKeyConstraints;
            for (SqlColumnDeclaration const& column: columns)
            {
                if (currentColumn > 0)
                    sqlQueryString << ",";
                ++currentColumn;
                sqlQueryString << "\n    ";
                sqlQueryString << BuildColumnDefinition(column);

                if (column.primaryKey != SqlPrimaryKeyType::NONE)
                    pks.push_back(&column);

                if (column.foreignKey)
                {
                    foreignKeyConstraints += ",\n    ";
                    auto reference = *column.foreignKey;
                    if (!SupportsSchemas())
                        reference.schemaName.clear();
                    foreignKeyConstraints += BuildForeignKeyConstraint(usedSchema, tableName, column.name, reference);
                }
            }

            for (SqlCompositeForeignKeyConstraint const& fk: foreignKeys)
            {
                // Emit a deterministic CONSTRAINT name (`FK_<table>_<col1>_<col2>...`) so that
                // a later `DropForeignKey` / SQLite-rebuild can locate the constraint by name
                // instead of relying on the backend's auto-generated identifier (PostgreSQL
                // would otherwise pick `<table>_<col>_fkey`).
                foreignKeyConstraints += ",\n    CONSTRAINT ";
                foreignKeyConstraints +=
                    QuoteIdentifier(ForeignKeyNameOr(fk.constraintName, tableName, std::span { fk.columns }));
                foreignKeyConstraints += " FOREIGN KEY (";
                for (size_t i = 0; i < fk.columns.size(); ++i)
                {
                    if (i > 0)
                        foreignKeyConstraints += ", ";
                    foreignKeyConstraints += QuoteIdentifier(fk.columns[i]);
                }
                foreignKeyConstraints += ") REFERENCES ";
                foreignKeyConstraints += FormatTableName(
                    SupportsSchemas() && !fk.referencedSchemaName.empty() ? fk.referencedSchemaName : usedSchema,
                    fk.referencedTableName);
                foreignKeyConstraints += " (";
                for (size_t i = 0; i < fk.referencedColumns.size(); ++i)
                {
                    if (i > 0)
                        foreignKeyConstraints += ", ";
                    foreignKeyConstraints += QuoteIdentifier(fk.referencedColumns[i]);
                }
                foreignKeyConstraints += ")";
                foreignKeyConstraints += ForeignKeyActionClauses(fk.onDelete, fk.onUpdate);
            }

            // A column that counts itself up and is the whole key has it in its definition (BuildColumnDefinition).
            std::erase_if(
                pks, [](SqlColumnDeclaration const* col) { return col->primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT; });

            if (!pks.empty())
            {
                std::ranges::sort(pks, [](SqlColumnDeclaration const* a, SqlColumnDeclaration const* b) {
                    // If both have index, use it. If one has 0 (no index), treat it as "after" indexed ones?
                    // Or just rely on stable sort?
                    // Let's assume indices are properly set for composite keys.
                    // 1-based index vs 0. 0 means "unordered".
                    if (a->primaryKeyIndex != 0 && b->primaryKeyIndex != 0)
                        return a->primaryKeyIndex < b->primaryKeyIndex;
                    if (a->primaryKeyIndex != 0)
                        return true; // a comes first
                    if (b->primaryKeyIndex != 0)
                        return false; // b comes first
                    return false;     // keep original order
                });

                sqlQueryString << ",\n    PRIMARY KEY (";
                for (size_t i = 0; i < pks.size(); ++i)
                {
                    if (i > 0)
                        sqlQueryString << ", ";
                    sqlQueryString << QuoteIdentifier(pks[i]->name);
                }
                sqlQueryString << ")";
            }

            sqlQueryString << foreignKeyConstraints;

            sqlQueryString << "\n);";
            return sqlQueryString.str();
        }());

        for (SqlColumnDeclaration const& column: columns)
        {
            if (column.index && column.primaryKey == SqlPrimaryKeyType::NONE)
            {
                // primary keys are always indexed
                sqlQueries.emplace_back(std::format("CREATE {}INDEX {}{} ON {} ({});",
                                                    column.unique ? "UNIQUE " : "",
                                                    ifNotExists ? "IF NOT EXISTS " : "",
                                                    QuoteIdentifier(IndexName(usedSchema, tableName, column.name)),
                                                    qualifiedTableName,
                                                    QuoteIdentifier(column.name)));
            }
        }

        return sqlQueries;
    }

  private:
    /// @brief Escape an identifier for embedding inside a `"..."` field of a `LIGHTWEIGHT_SQLITE_GUARD`
    /// sentinel by doubling embedded double-quotes, so a name containing `"` cannot desync the field
    /// parsing on the executor side (which decodes `""` back to `"`).
    /// @param identifier The raw identifier (table or column name).
    /// @return The escaped text to place between the surrounding sentinel quotes.
    [[nodiscard]] static std::string EscapeSentinelField(std::string_view identifier)
    {
        std::string out;
        out.reserve(identifier.size());
        for (auto const ch: identifier)
        {
            out += ch;
            if (ch == '"')
                out += '"';
        }
        return out;
    }

    /// @brief The fields that a foreign-key sentinel has only for a key that is not the default one.
    /// @param constraintName The name of the constraint; empty for the canonical one.
    /// @param actions The clauses of ForeignKeyActionClauses().
    /// @return Two more fields, or nothing when both are empty, so that the SQL of a plain key stays the same.
    [[nodiscard]] static std::string SentinelForeignKeyOptions(std::string_view constraintName, std::string_view actions)
    {
        if (constraintName.empty() && actions.empty())
            return {};
        return std::format(R"( "{}" "{}")", EscapeSentinelField(constraintName), EscapeSentinelField(actions));
    }

    [[nodiscard]] std::string FormatAlterTableCommand(std::string_view tableName, SqlAlterTableCommand const& command) const
    {
        auto const formatTable = [tableName]() {
            return QuoteIdentifier(tableName);
        };

        using namespace SqlAlterTableCommands;
        return std::visit(
            detail::overloaded {
                [&formatTable](RenameTable const& actualCommand) -> std::string {
                    return std::format(
                        "ALTER TABLE {} RENAME TO {};", formatTable(), QuoteIdentifier(actualCommand.newTableName));
                },
                [&formatTable, this](AddColumn const& actualCommand) -> std::string {
                    return std::format("ALTER TABLE {} ADD COLUMN {} {} {};",
                                       formatTable(),
                                       QuoteIdentifier(actualCommand.columnName),
                                       ColumnType(actualCommand.columnType),
                                       actualCommand.nullable == SqlNullable::NotNull ? "NOT NULL" : "NULL");
                },
                [&formatTable, tableName, this](AlterColumn const& actualCommand) -> std::string {
                    // SQLite has no `ALTER TABLE … ALTER COLUMN`. Route through the migration
                    // executor's table-rebuild path: emit a sentinel carrying the new column
                    // definition (type + nullability) that the executor recognises and applies by
                    // recreating the table with the modified column. The commented-out MSSQL-style
                    // ALTER below keeps dry-run output readable. Identifier fields are `""`-escaped so a
                    // name containing a double-quote cannot desync the sentinel's field parsing.
                    return std::format(
                        R"(-- LIGHTWEIGHT_SQLITE_GUARD: ALTER_COLUMN "{0}" "{1}" "{2}" "{3}"
-- ALTER TABLE {4} ALTER COLUMN {5} {2} {3};)",
                        EscapeSentinelField(tableName),
                        EscapeSentinelField(actualCommand.columnName),
                        ColumnType(actualCommand.columnType),
                        actualCommand.nullable == SqlNullable::NotNull ? "NOT NULL" : "NULL",
                        formatTable(),
                        QuoteIdentifier(actualCommand.columnName));
                },
                [&formatTable](RenameColumn const& actualCommand) -> std::string {
                    return std::format("ALTER TABLE {} RENAME COLUMN {} TO {};",
                                       formatTable(),
                                       QuoteIdentifier(actualCommand.oldColumnName),
                                       QuoteIdentifier(actualCommand.newColumnName));
                },
                [&formatTable, tableName](DropColumn const& actualCommand) -> std::string {
                    // SQLite refuses to drop a column that an index uses; the migration executor drops the indexes first.
                    return std::format(
                        R"(-- LIGHTWEIGHT_SQLITE_GUARD: DROP_COLUMN "{0}" "{1}"
ALTER TABLE {2} DROP COLUMN {3};)",
                        EscapeSentinelField(tableName),
                        EscapeSentinelField(actualCommand.columnName),
                        formatTable(),
                        QuoteIdentifier(actualCommand.columnName));
                },
                [tableName](AddIndex const& actualCommand) -> std::string {
                    using namespace std::string_view_literals;
                    auto const uniqueStr = actualCommand.unique ? "UNIQUE "sv : ""sv;
                    return std::format("CREATE {}INDEX {} ON {} ({});",
                                       uniqueStr,
                                       QuoteIdentifier(IndexName({}, tableName, actualCommand.columnName)),
                                       QuoteIdentifier(tableName),
                                       QuoteIdentifier(actualCommand.columnName));
                },
                [tableName](DropIndex const& actualCommand) -> std::string {
                    return std::format(
                        "DROP INDEX {};",
                        QuoteIdentifier(IndexNameOr(actualCommand.indexName, {}, tableName, actualCommand.columnName)));
                },
                [tableName](AddForeignKey const& actualCommand) -> std::string {
                    // SQLite cannot `ALTER TABLE … ADD CONSTRAINT`. The runtime executor
                    // recognizes this sentinel and rebuilds the table from sqlite_schema.
                    // All metadata the executor needs fits in the sentinel itself. We keep
                    // a commented-out equivalent MSSQL-style ALTER below so dry-run output
                    // stays readable.
                    return std::format(
                        R"(-- LIGHTWEIGHT_SQLITE_GUARD: ADD_FOREIGN_KEY "{0}" "{1}" "{2}" "{3}"{6}
-- ALTER TABLE {4} ADD {5};)",
                        EscapeSentinelField(tableName),
                        EscapeSentinelField(actualCommand.columnName),
                        EscapeSentinelField(actualCommand.referencedColumn.tableName),
                        EscapeSentinelField(actualCommand.referencedColumn.columnName),
                        QuoteIdentifier(tableName),
                        BuildForeignKeyConstraint({},
                                                  tableName,
                                                  actualCommand.columnName,
                                                  actualCommand.referencedColumn,
                                                  actualCommand.constraintName),
                        SentinelForeignKeyOptions(actualCommand.constraintName,
                                                  ForeignKeyActionClauses(actualCommand.referencedColumn.onDelete,
                                                                          actualCommand.referencedColumn.onUpdate)));
                },
                [tableName](DropForeignKey const& actualCommand) -> std::string {
                    // SQLite has no `DROP CONSTRAINT`. Executor rebuilds the table without
                    // the matching `CONSTRAINT FK_<tbl>_<col>` clause.
                    return std::format(
                        R"(-- LIGHTWEIGHT_SQLITE_GUARD: DROP_FOREIGN_KEY "{0}" "{1}"
-- ALTER TABLE {2} DROP CONSTRAINT {3};)",
                        EscapeSentinelField(tableName),
                        EscapeSentinelField(actualCommand.columnName),
                        QuoteIdentifier(tableName),
                        QuoteIdentifier(BuildForeignKeyConstraintName(
                            tableName, std::array { std::string_view { actualCommand.columnName } })));
                },
                [tableName](AddCompositeForeignKey const& actualCommand) -> std::string {
                    // SQLite cannot `ALTER TABLE … ADD CONSTRAINT`. Mirror the single-column
                    // AddForeignKey path: emit a sentinel the runtime executor recognises and
                    // translates into a table rebuild with the composite FK clause appended.
                    // Column tuples are encoded as comma-joined lists inside the sentinel's
                    // quoted fields; SQL identifiers in the target corpora do not contain
                    // commas so the split-on-',' parse on the runtime side is unambiguous.
                    auto const joinComma = [](std::vector<std::string> const& v) {
                        std::string out;
                        for (size_t i = 0; i < v.size(); ++i)
                        {
                            if (i != 0)
                                out += ',';
                            out += v[i];
                        }
                        return out;
                    };
                    auto const joinQuoted = [](std::vector<std::string> const& v) {
                        std::string out;
                        for (size_t i = 0; i < v.size(); ++i)
                        {
                            if (i != 0)
                                out += ", ";
                            out += QuoteIdentifier(v[i]);
                        }
                        return out;
                    };
                    auto const fkName =
                        ForeignKeyNameOr(actualCommand.constraintName, tableName, std::span { actualCommand.columns });
                    auto const actions = ForeignKeyActionClauses(actualCommand.onDelete, actualCommand.onUpdate);
                    return std::format(
                        R"(-- LIGHTWEIGHT_SQLITE_GUARD: ADD_COMPOSITE_FOREIGN_KEY "{0}" "{1}" "{2}" "{3}"{9}
-- ALTER TABLE {4} ADD CONSTRAINT {5} FOREIGN KEY ({6}) REFERENCES {7}({8}){10};)",
                        EscapeSentinelField(tableName),
                        EscapeSentinelField(joinComma(actualCommand.columns)),
                        EscapeSentinelField(actualCommand.referencedTableName),
                        EscapeSentinelField(joinComma(actualCommand.referencedColumns)),
                        QuoteIdentifier(tableName),
                        QuoteIdentifier(fkName),
                        joinQuoted(actualCommand.columns),
                        QuoteIdentifier(actualCommand.referencedTableName),
                        joinQuoted(actualCommand.referencedColumns),
                        SentinelForeignKeyOptions(actualCommand.constraintName, actions),
                        actions);
                },
                [&formatTable, tableName, this](AddColumnIfNotExists const& actualCommand) -> std::string {
                    // SQLite doesn't support IF NOT EXISTS for ADD COLUMN.
                    // Emit a sentinel comment so the migration executor can presence-check
                    // via pragma_table_info() before running the ALTER TABLE.
                    return std::format(
                        R"(-- LIGHTWEIGHT_SQLITE_GUARD: ADD_COLUMN_IF_NOT_EXISTS "{0}" "{1}"
ALTER TABLE {2} ADD COLUMN {5} {3} {4};)",
                        EscapeSentinelField(tableName),
                        EscapeSentinelField(actualCommand.columnName),
                        formatTable(),
                        ColumnType(actualCommand.columnType),
                        actualCommand.nullable == SqlNullable::NotNull ? "NOT NULL" : "NULL",
                        QuoteIdentifier(actualCommand.columnName));
                },
                [&formatTable, tableName](DropColumnIfExists const& actualCommand) -> std::string {
                    // SQLite doesn't support IF EXISTS for DROP COLUMN; guarded like above.
                    return std::format(
                        R"(-- LIGHTWEIGHT_SQLITE_GUARD: DROP_COLUMN_IF_EXISTS "{0}" "{1}"
ALTER TABLE {2} DROP COLUMN {3};)",
                        EscapeSentinelField(tableName),
                        EscapeSentinelField(actualCommand.columnName),
                        formatTable(),
                        QuoteIdentifier(actualCommand.columnName));
                },
                [tableName](DropIndexIfExists const& actualCommand) -> std::string {
                    return std::format(
                        "DROP INDEX IF EXISTS {};",
                        QuoteIdentifier(IndexNameOr(actualCommand.indexName, {}, tableName, actualCommand.columnName)));
                },
            },
            command);
    }

  public:
    [[nodiscard]] StringList AlterTable(std::string_view /*schemaName*/,
                                        std::string_view tableName,
                                        std::vector<SqlAlterTableCommand> const& commands) const override
    {
        // SQLite has no native IF NOT EXISTS / IF EXISTS for columns. We emit each command
        // as its own result entry; guarded commands are prefixed with a sentinel comment
        // that the migration executor recognizes and uses to perform a pragma_table_info
        // presence check at runtime.
        StringList result;
        for (SqlAlterTableCommand const& command: commands)
        {
            auto sql = FormatAlterTableCommand(tableName, command);
            if (!sql.empty())
                result.push_back(std::move(sql));
        }
        return result;
    }

    [[nodiscard]] std::string ColumnType(SqlColumnTypeDefinition const& type) const override
    {
        using namespace SqlColumnTypeDefinitions;
        return std::visit(detail::overloaded {
                              [](Bigint const&) -> std::string { return "BIGINT"; },
                              [](Binary const&) -> std::string { return "BLOB"; },
                              [](Bool const&) -> std::string { return "BOOLEAN"; },
                              [](Char const& type) -> std::string { return std::format("CHAR({})", type.size); },
                              [](Date const&) -> std::string { return "DATE"; },
                              [](DateTime const&) -> std::string { return "DATETIME"; },
                              [](Decimal const& type) -> std::string {
                                  if (type.precision == 0)
                                      return "DECIMAL";
                                  return std::format("DECIMAL({}, {})", type.precision, type.scale);
                              },
                              [](Guid const&) -> std::string { return "GUID"; },
                              [](Integer const&) -> std::string { return "INTEGER"; },
                              [](NChar const& type) -> std::string { return std::format("NCHAR({})", type.size); },
                              [](NVarchar const& type) -> std::string { return std::format("NVARCHAR({})", type.size); },
                              [](Real const&) -> std::string { return "REAL"; },
                              [](Smallint const&) -> std::string { return "SMALLINT"; },
                              [](Text const&) -> std::string { return "TEXT"; },
                              [](Time const&) -> std::string { return "TIME"; },
                              // Text, as the driver reads a column declared as a time without its offset.
                              [](Timestamp const& type) -> std::string { return type.withTimeZone ? "TEXT" : "TIMESTAMP"; },
                              [](Tinyint const&) -> std::string { return "TINYINT"; },
                              [](VarBinary const& type) -> std::string { return std::format("VARBINARY({})", type.size); },
                              [](Varchar const& type) -> std::string { return std::format("VARCHAR({})", type.size); },
                          },
                          type);
    }

    /// SQLite counts only a column whose type is exactly `INTEGER`.
    [[nodiscard]] std::string CreatedColumnType(SqlColumnDeclaration const& column) const override
    {
        if (column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT)
            return ColumnType(SqlColumnTypeDefinitions::Integer {});
        return ColumnType(column.type);
    }

    /// The text the column was declared with.
    [[nodiscard]] std::string ExistingColumnType(SqlColumnTypeDefinition const& /*type*/,
                                                 std::string_view dialectTypeName) const override
    {
        return detail::ToAsciiUpper(dialectTypeName);
    }

    /// A declared type is a name only: one of the same meaning, or with other spaces, is the same.
    [[nodiscard]] bool IsSameColumnType(std::string_view created,
                                        SqlColumnTypeDefinition const& existing,
                                        std::string_view dialectTypeName) const override
    {
        return IsSpelledLike(created, existing, dialectTypeName)
               || created == ColumnType(ExistingColumnDefinition(existing, dialectTypeName));
    }

    /// The type that is spelled like the text the column was declared with, else @p type.
    [[nodiscard]] SqlColumnTypeDefinition ExistingColumnDefinition(SqlColumnTypeDefinition const& type,
                                                                   std::string_view dialectTypeName) const override
    {
        using namespace SqlColumnTypeDefinitions;
        auto const size = detail::SqliteSizeOf(dialectTypeName).size.value_or(0);
        auto const candidates = std::array<SqlColumnTypeDefinition, 7> {
            type, Char { size }, NChar { size }, Varchar { .size = size }, NVarchar { .size = size }, Text {}, Timestamp {},
        };
        auto const declared = ExistingColumnType(type, dialectTypeName);
        for (auto const& candidate: candidates)
            if (ColumnType(candidate) == declared)
                return candidate;
        // Without a precision, it has no type of its own in the catalogs.
        if (declared == "DECIMAL" || declared == "NUMERIC")
            return Decimal { .precision = 0, .scale = 0 };
        return type;
    }

    [[nodiscard]] StringList DropTable(std::string_view /*schemaName*/,
                                       std::string_view const& tableName,
                                       bool ifExists = false,
                                       bool cascade = false) const override
    {
        // SQLite doesn't support CASCADE syntax, but if FK constraints are disabled
        // (PRAGMA foreign_keys = OFF), dropping works. The cascade flag is ignored.
        // SQLite doesn't support schemas - ignore schemaName parameter
        (void) cascade;
        if (ifExists)
            return { std::format("DROP TABLE IF EXISTS {};", FormatTableName({}, tableName)) };
        else
            return { std::format("DROP TABLE {};", FormatTableName({}, tableName)) };
    }

    [[nodiscard]] std::string QueryServerVersion() const override
    {
        return "SELECT sqlite_version()";
    }

    /// A reader keeps every other connection from writing to the file.
    [[nodiscard]] bool OpenCursorsBlockWriters() const noexcept override
    {
        return StoresTemporalValuesAsText(); // i.e. as the SQLite formatter, not as the base of another dialect
    }

    /// A plain @c BEGIN, which the SQLite ODBC driver does not see as one (see the base) - but only as the
    /// SQLite formatter itself: a dialect derived from this class answers none unless it overrides.
    [[nodiscard]] std::string_view ResyncEndedTransactionStatement() const noexcept override
    {
        if (this != Get(SqlServerType::SQLITE))
            return {};
        return "BEGIN";
    }

    /// The value keywords a SQLite catalog reports for a default.
    static constexpr auto DefaultKeywords = std::array<std::string_view, 6> {
        "NULL", "TRUE", "FALSE", "CURRENT_TIMESTAMP", "CURRENT_DATE", "CURRENT_TIME",
    };
    /// The functions a SQLite default may call.
    static constexpr auto DefaultFunctions =
        std::array<std::string_view, 6> { "datetime", "date", "time", "strftime", "julianday", "unixepoch" };
    /// The words a SQLite type name may continue with.
    static constexpr auto DefaultTypeNameWords = std::array<std::string_view, 2> { "varying", "precision" };

    /// Literals (with `X'..'` blobs and the legacy `"text"`), signed numbers, value keywords, calls of the
    /// date and time functions, and CAST.
    [[nodiscard]] std::optional<std::string> ColumnDefaultProblem(std::string_view expression) const override
    {
        return ColumnDefaultProblemIn(expression,
                                      ColumnDefaultGrammar { .functions = DefaultFunctions,
                                                             .keywords = DefaultKeywords,
                                                             .precisionKeywords = {},
                                                             .stringPrefixes = "X",
                                                             .digitStringPrefixes = "X",
                                                             .typeNameWords = DefaultTypeNameWords,
                                                             .castFunction = true,
                                                             .doubleQuotedStrings = true,
                                                             // The SQLite driver's own scan of a statement does
                                                             // not read [name] as quoted.
                                                             .bracketNames = BracketIdentifiers::None });
    }

    /// For the sessions that create the schema and load the data, the settings that speed up the bulk load
    /// (no fsync per commit, write-ahead log, the page cache), and foreign keys off while tables are created
    /// out of their dependency order. The sessions that create indexes and foreign keys keep the database's
    /// settings, and so sync their commits.
    [[nodiscard]] StringList RestoreSessionStatements(RestoreSession session, std::size_t cacheSizeKB) const override
    {
        if (session != RestoreSession::CreateSchema && session != RestoreSession::LoadData)
            return {};
        auto statements =
            StringList { "PRAGMA synchronous = OFF", "PRAGMA journal_mode = WAL", "PRAGMA foreign_keys = OFF" };
        if (cacheSizeKB > 0)
            statements.emplace_back(std::format("PRAGMA cache_size = -{}", cacheSizeKB));
        return statements;
    }

    /// @c pragma_table_info, whose @c dflt_value is the default as the table declares it (the driver's
    /// @c COLUMN_DEF drops the quotes of a string).
    [[nodiscard]] std::string DeclaredColumnDefaultsQuery(std::string_view schema, std::string_view table) const override
    {
        if (schema.empty())
            return std::format("SELECT name, dflt_value FROM pragma_table_info({})", StringLiteral(table));
        return std::format(
            "SELECT name, dflt_value FROM pragma_table_info({}, {})", StringLiteral(table), StringLiteral(schema));
    }

    /// Emits @c PRAGMA @c busy_timeout, followed by @c PRAGMA @c journal_mode unless the journal mode
    /// is to stay unchanged. The busy timeout goes first so that the journal-mode switch, which needs an
    /// exclusive lock on the database file, already waits on a contended file instead of failing.
    [[nodiscard]] StringList SqliteSettingsStatements(SqliteConnectionSettings const& settings) const override
    {
        // PRAGMA busy_timeout takes a C int; clamp so an out-of-range duration cannot wrap around.
        auto const busyTimeoutMs =
            std::clamp<std::chrono::milliseconds::rep>(settings.busyTimeout.count(), 0, std::numeric_limits<int>::max());

        auto statements = StringList { std::format("PRAGMA busy_timeout = {}", busyTimeoutMs) };
        if (auto const mode = JournalModeKeyword(settings.journalMode); !mode.empty())
            statements.emplace_back(std::format("PRAGMA journal_mode = {}", mode));
        return statements;
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// The SQLite ODBC driver's @c Timeout: the busy timeout in milliseconds, at least 1 (see the base).
    [[nodiscard]] SqlConnectionStringMap DriverConnectionAttributes(SqliteConnectionSettings const& settings) const override
    {
        auto const busyTimeoutMs =
            std::clamp<std::chrono::milliseconds::rep>(settings.busyTimeout.count(), 1, std::numeric_limits<int>::max());
        return { { "TIMEOUT", std::to_string(busyTimeoutMs) } };
    }
#endif

    /// Maps a journal mode onto its @c PRAGMA @c journal_mode keyword.
    /// @param mode The journal mode.
    /// @return The keyword, or an empty view for @c SqliteJournalMode::Unchanged.
    [[nodiscard]] static constexpr std::string_view JournalModeKeyword(SqliteJournalMode mode) noexcept
    {
        // Indexed by the enumerator value, in declaration order.
        constexpr auto keywords = std::array<std::string_view, 7> {
            "", "DELETE", "TRUNCATE", "PERSIST", "MEMORY", "WAL", "OFF",
        };
        auto const index = static_cast<std::size_t>(mode);
        return index < keywords.size() ? keywords[index] : std::string_view {};
    }

    /// SQLite has no native advisory-lock primitive, so the handler maintains
    /// a `_lightweight_locks` table guarded by a unique constraint. The
    /// override is intentionally inline-delegating: putting the body in
    /// `SqlQueryFormatter.cpp` would have made it the class's *key function*
    /// and forced the vtable into a single TU — fine on Windows, but on
    /// Linux with `CXX_VISIBILITY_PRESET=hidden` + `LIGHTWEIGHT_BUILD_SHARED=ON`
    /// the hidden vtable would fail to link from consumers of `Lightweight`.
    /// Inline + free-function delegation keeps the vtable weak.
    [[nodiscard]] SqlAdvisoryLockHandler const& AdvisoryLockOps() const override
    {
        return SqliteAdvisoryLockOps();
    }

    /// SQLite reports contention through the driver's message text rather than a SQLSTATE.
    /// Delegates to the free function for the same reason `AdvisoryLockOps()` does.
    [[nodiscard]] SqlRetryClassifier const& RetryOps() const noexcept override
    {
        return SqliteRetryOps();
    }

    /// SQLite has no catalog functions of its own: the catalog is read with the SQL of @ref SqliteCatalog::Queries.
    /// Inline for the same reason `AdvisoryLockOps()` is.
    [[nodiscard]] SqlCatalogQueries const* CatalogQueries() const noexcept override
    {
        return &SqliteCatalog::Queries;
    }

    /// The catalog column type of a SQLite declared type: @c SqliteCatalogDeclaredType mapped by
    /// @c ColumnTypeDefinitionOf, the declared type as written for its name. Inline for the same reason
    /// `AdvisoryLockOps()` is.
    [[nodiscard]] std::optional<SqlCatalogColumnType> CatalogColumnType(std::string_view declaredType) const override
    {
        auto const declared = SqliteCatalogDeclaredType(declaredType);
        // SqliteCatalogDeclaredType never answers Unknown, so the definition is always there.
        return ColumnTypeDefinitionOf(declared.type, declared.size, declared.decimalDigits)
            .transform([&](SqlColumnTypeDefinition const& type) {
                return SqlCatalogColumnType {
                    .type = type,
                    .size = declared.size,
                    .decimalDigits = declared.decimalDigits,
                    .typeName = std::string { declaredType },
                };
            });
    }
};

} // namespace Lightweight
