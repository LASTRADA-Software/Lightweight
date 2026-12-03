// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../SqlAdvisoryLock.hpp"
#include "../SqlQueryFormatter.hpp"
#include "../SqlRetryClassifier.hpp"

#include <reflection-cpp/reflection.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <string_view>

namespace Lightweight
{

class SQLiteQueryFormatter: public SqlQueryFormatter
{
  protected:
    /// Formats a table name for use in a FROM clause (see FormatTableReference()).
    /// @param table The table name, plain or already quoted.
    /// @return The table name as it goes into the statement.
    [[nodiscard]] std::string FormatFromTable(std::string_view table) const
    {
        return FormatTableReference(table, BracketIdentifierQuoting());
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

    /// SQLite reads `[name]` up to the first `]`: doubling does not escape one.
    [[nodiscard]] BracketIdentifiers BracketIdentifierQuoting() const noexcept override
    {
        return BracketIdentifiers::UpToFirstClosingBracket;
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
        return std::format("SELECT COUNT(*) FROM pragma_table_info('{}') WHERE name = '{}';",
                           DoubleQuoteCharacter(tableName, '\''),
                           DoubleQuoteCharacter(columnName, '\''));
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
        sqlQueryString << " LIMIT " << count;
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
        sqlQueryString << " LIMIT " << limit << " OFFSET " << offset;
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
        auto const formattedTable = FormatFromTable(fromTable);
        if (fromTableAlias.empty())
            return std::format("DELETE FROM {}{}{}", formattedTable, tableJoins, whereCondition);
        else
            return std::format(
                "DELETE FROM {} AS {}{}{}", formattedTable, QuoteIdentifier(fromTableAlias), tableJoins, whereCondition);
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

    [[nodiscard]] static std::string BuildForeignKeyConstraint(std::string_view tableName,
                                                               std::string_view columnName,
                                                               SqlForeignKeyReferenceDefinition const& referencedColumn)
    {
        // Double-quote the constraint name so PostgreSQL preserves its case (otherwise
        // PG would fold to lowercase, breaking the matching `DROP CONSTRAINT "FK_<…>"`
        // emitted by `DropForeignKey`). The name is shared with the runtime rebuild
        // path (`SqliteRebuildAddForeignKey`) via `BuildForeignKeyConstraintName` so
        // CREATE-table and ALTER-table produce identical constraint names.
        return std::format("CONSTRAINT {} FOREIGN KEY ({}) REFERENCES {}({})",
                           QuoteIdentifier(BuildForeignKeyConstraintName(tableName, std::array { columnName })),
                           QuoteIdentifier(columnName),
                           QuoteIdentifier(referencedColumn.tableName),
                           QuoteIdentifier(referencedColumn.columnName));
    }

    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    [[nodiscard]] StringList CreateTable(std::string_view schema,
                                         std::string_view tableName,
                                         std::vector<SqlColumnDeclaration> const& columns,
                                         std::vector<SqlCompositeForeignKeyConstraint> const& foreignKeys,
                                         bool ifNotExists = false) const override
    {
        auto sqlQueries = StringList {};
        // SQLite has no schemas and ignores it; a dialect that inherits this method (PostgreSQL) names it.
        auto const qualifiedTableName = FormatTableName(SupportsSchemas() ? schema : std::string_view {}, tableName);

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
                    foreignKeyConstraints += BuildForeignKeyConstraint(tableName, column.name, *column.foreignKey);
                }
            }

            for (SqlCompositeForeignKeyConstraint const& fk: foreignKeys)
            {
                // Emit a deterministic CONSTRAINT name (`FK_<table>_<col1>_<col2>...`) so that
                // a later `DropForeignKey` / SQLite-rebuild can locate the constraint by name
                // instead of relying on the backend's auto-generated identifier (PostgreSQL
                // would otherwise pick `<table>_<col>_fkey`).
                foreignKeyConstraints += ",\n    CONSTRAINT ";
                foreignKeyConstraints += QuoteIdentifier(BuildForeignKeyConstraintName(tableName, fk.columns));
                foreignKeyConstraints += " FOREIGN KEY (";
                for (size_t i = 0; i < fk.columns.size(); ++i)
                {
                    if (i > 0)
                        foreignKeyConstraints += ", ";
                    foreignKeyConstraints += QuoteIdentifier(fk.columns[i]);
                }
                foreignKeyConstraints += ") REFERENCES ";
                foreignKeyConstraints += QuoteIdentifier(fk.referencedTableName);
                foreignKeyConstraints += " (";
                for (size_t i = 0; i < fk.referencedColumns.size(); ++i)
                {
                    if (i > 0)
                        foreignKeyConstraints += ", ";
                    foreignKeyConstraints += QuoteIdentifier(fk.referencedColumns[i]);
                }
                foreignKeyConstraints += ")";
            }

            // Filter out AUTO_INCREMENT from table-level PK constraint if it's the ONLY PK,
            // because SQLite handles it inline. But for composite keys involving auto-inc (if that's even valid/used),
            // or if we just want to be explicit.
            // SQLite restriction: "INTEGER PRIMARY KEY" must be on the column definition for auto-increment.
            // If we have AUTO_INCREMENT, it's already in BuildColumnDefinition.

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
                if (column.unique)
                    sqlQueries.emplace_back(std::format("CREATE UNIQUE INDEX {} ON {} ({});",
                                                        QuoteIdentifier(std::format("{}_{}_index", tableName, column.name)),
                                                        qualifiedTableName,
                                                        QuoteIdentifier(column.name)));
                else
                    sqlQueries.emplace_back(std::format("CREATE INDEX {} ON {} ({});",
                                                        QuoteIdentifier(std::format("{}_{}_index", tableName, column.name)),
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
                [&formatTable](DropColumn const& actualCommand) -> std::string {
                    return std::format(
                        "ALTER TABLE {} DROP COLUMN {};", formatTable(), QuoteIdentifier(actualCommand.columnName));
                },
                [tableName](AddIndex const& actualCommand) -> std::string {
                    using namespace std::string_view_literals;
                    auto const uniqueStr = actualCommand.unique ? "UNIQUE "sv : ""sv;
                    return std::format("CREATE {}INDEX {} ON {} ({});",
                                       uniqueStr,
                                       QuoteIdentifier(std::format("{}_{}_index", tableName, actualCommand.columnName)),
                                       QuoteIdentifier(tableName),
                                       QuoteIdentifier(actualCommand.columnName));
                },
                [tableName](DropIndex const& actualCommand) -> std::string {
                    return std::format("DROP INDEX {};",
                                       QuoteIdentifier(std::format("{}_{}_index", tableName, actualCommand.columnName)));
                },
                [tableName](AddForeignKey const& actualCommand) -> std::string {
                    // SQLite cannot `ALTER TABLE … ADD CONSTRAINT`. The runtime executor
                    // recognizes this sentinel and rebuilds the table from sqlite_schema.
                    // All metadata the executor needs fits in the sentinel itself. We keep
                    // a commented-out equivalent MSSQL-style ALTER below so dry-run output
                    // stays readable.
                    return std::format(
                        R"(-- LIGHTWEIGHT_SQLITE_GUARD: ADD_FOREIGN_KEY "{0}" "{1}" "{2}" "{3}"
-- ALTER TABLE {4} ADD {5};)",
                        EscapeSentinelField(tableName),
                        EscapeSentinelField(actualCommand.columnName),
                        EscapeSentinelField(actualCommand.referencedColumn.tableName),
                        EscapeSentinelField(actualCommand.referencedColumn.columnName),
                        QuoteIdentifier(tableName),
                        BuildForeignKeyConstraint(tableName, actualCommand.columnName, actualCommand.referencedColumn));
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
                    auto const fkName = BuildForeignKeyConstraintName(tableName, actualCommand.columns);
                    return std::format(
                        R"(-- LIGHTWEIGHT_SQLITE_GUARD: ADD_COMPOSITE_FOREIGN_KEY "{0}" "{1}" "{2}" "{3}"
-- ALTER TABLE {4} ADD CONSTRAINT {5} FOREIGN KEY ({6}) REFERENCES {7}({8});)",
                        EscapeSentinelField(tableName),
                        EscapeSentinelField(joinComma(actualCommand.columns)),
                        EscapeSentinelField(actualCommand.referencedTableName),
                        EscapeSentinelField(joinComma(actualCommand.referencedColumns)),
                        QuoteIdentifier(tableName),
                        QuoteIdentifier(fkName),
                        joinQuoted(actualCommand.columns),
                        QuoteIdentifier(actualCommand.referencedTableName),
                        joinQuoted(actualCommand.referencedColumns));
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
                    return std::format("DROP INDEX IF EXISTS {};",
                                       QuoteIdentifier(std::format("{}_{}_index", tableName, actualCommand.columnName)));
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
                              [](Timestamp const&) -> std::string { return "TIMESTAMP"; },
                              [](Tinyint const&) -> std::string { return "TINYINT"; },
                              [](VarBinary const& type) -> std::string { return std::format("VARBINARY({})", type.size); },
                              [](Varchar const& type) -> std::string { return std::format("VARCHAR({})", type.size); },
                          },
                          type);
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

    /// The SQLite ODBC driver's @c Timeout: the busy timeout in milliseconds, at least 1 (see the base).
    [[nodiscard]] SqlConnectionStringMap DriverConnectionAttributes(SqliteConnectionSettings const& settings) const override
    {
        auto const busyTimeoutMs =
            std::clamp<std::chrono::milliseconds::rep>(settings.busyTimeout.count(), 1, std::numeric_limits<int>::max());
        return { { "TIMEOUT", std::to_string(busyTimeoutMs) } };
    }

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
};

} // namespace Lightweight
