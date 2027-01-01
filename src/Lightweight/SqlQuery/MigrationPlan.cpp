// SPDX-License-Identifier: Apache-2.0

#include "../DataBinder/UnicodeConverter.hpp"
#include "../SqlLogger.hpp"
#include "../SqlQueryFormatter.hpp"
#include "MigrationPlan.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace Lightweight
{

namespace
{

    /// @brief Formats a SqlVariant value as a SQL literal string.
    std::string FormatSqlLiteral(SqlQueryFormatter const& formatter, SqlVariant const& value)
    {
        using namespace std::string_literals;

        // clang-format off
        return std::visit(detail::overloaded {
            [&](SqlNullType) { return "NULL"s; },
            [&](SqlGuid const& v) { return formatter.StringLiteral(std::format("{}", v)); },
            [&](bool v) { return std::string(formatter.BooleanLiteral(v)); },
            [&]<std::integral T>(T v) { return std::to_string(v); },
            [&](float v) { return std::format("{}", v); },
            [&](double v) { return std::format("{}", v); },
            [&](std::string_view v) { return formatter.StringLiteral(v); },
            [&](std::u16string_view v) {
                auto u8String = ToUtf8(v);
                return formatter.StringLiteral(std::string_view(reinterpret_cast<char const*>(u8String.data()), u8String.size()));
            },
            [&](std::u16string const& v) {
                auto u8String = ToUtf8(std::u16string_view(v));
                return formatter.StringLiteral(std::string_view(reinterpret_cast<char const*>(u8String.data()), u8String.size()));
            },
            [&](std::string const& v) { return formatter.StringLiteral(v); },
            [&](SqlText const& v) { return formatter.StringLiteral(v.value); },
            // An exact decimal is emitted unquoted: quoting it would make the backend parse a string
            // back into a number, reintroducing the rounding this type exists to avoid.
            [&](SqlDynamicNumeric const& v) { return v.ToString(); },
            [&](SqlBinary const& v) { return formatter.BinaryLiteral(v); },
            [&](SqlDate const& v) { return formatter.TemporalLiteral(v); },
            [&](SqlTime const& v) { return formatter.TemporalLiteral(v); },
            [&](SqlDateTime const& v) { return formatter.TemporalLiteral(v); }
        }, value.value);
        // clang-format on
    }

    /// @brief Formats the table name with optional schema prefix.
    std::string FormatTableName(std::string_view schemaName, std::string_view tableName)
    {
        if (schemaName.empty())
            return SqlQueryFormatter::QuoteIdentifier(tableName);
        return std::format(
            "{}.{}", SqlQueryFormatter::QuoteIdentifier(schemaName), SqlQueryFormatter::QuoteIdentifier(tableName));
    }

    /// @brief Renders the trailing ` WHERE …` for an UPDATE/DELETE plan, or empty
    /// when no condition has been supplied. A row must meet every condition.
    template <typename Plan>
    std::string FormatWhereClause(SqlQueryFormatter const& formatter, Plan const& step)
    {
        auto conditions = std::vector<std::string> {};
        auto const add = [&](std::string_view column, std::string_view op, SqlVariant const& value) {
            // A comparison with NULL is never true.
            auto const isEqual = op == "=";
            auto const quoted = SqlQueryFormatter::QuoteIdentifier(column);
            if (value.IsNull() && (isEqual || op == "<>" || op == "!="))
                conditions.push_back(std::format("{} {}", quoted, isEqual ? "IS NULL" : "IS NOT NULL"));
            else
                conditions.push_back(std::format("{} {} {}", quoted, op, FormatSqlLiteral(formatter, value)));
        };
        if (!step.whereColumn.empty())
            add(step.whereColumn, step.whereOp, step.whereValue);
        for (auto const& [column, op, value]: step.furtherConditions)
            add(column, op, value);
        if (!step.whereExpression.empty())
            conditions.push_back(conditions.empty() ? step.whereExpression : std::format("({})", step.whereExpression));

        auto clause = std::string {};
        for (auto const& condition: conditions)
            clause += std::format("{}{}", clause.empty() ? " WHERE " : " AND ", condition);
        return clause;
    }

    /// @brief Returns the value of each key column of an `IfNotExists` insert, in key order.
    /// @throws std::invalid_argument A key column is not one of the insert's columns or holds NULL.
    std::vector<std::pair<std::string_view, SqlVariant const*>> KeyValues(SqlInsertDataPlan const& step)
    {
        auto result = std::vector<std::pair<std::string_view, SqlVariant const*>> {};
        for (auto const& keyColumn: step.keyColumns)
        {
            auto const column = std::ranges::find(step.columns, keyColumn, &std::pair<std::string, SqlVariant>::first);
            if (column == step.columns.end())
                throw std::invalid_argument(
                    std::format(R"(IfNotExists key column "{}" of INSERT INTO {} is not one of its Set columns)",
                                keyColumn,
                                FormatTableName(step.schemaName, step.tableName)));
            // `=` never matches NULL, so a NULL key would insert a duplicate on every run.
            if (column->second.IsNull())
                throw std::invalid_argument(std::format(R"(IfNotExists key column "{}" of INSERT INTO {} has a NULL value)",
                                                        keyColumn,
                                                        FormatTableName(step.schemaName, step.tableName)));
            result.emplace_back(keyColumn, &column->second);
        }
        return result;
    }

    /// @brief Renders an INSERT, given how each value is rendered: `VALUES (...)` for a plain
    /// insert, `SELECT ... WHERE NOT EXISTS (...)` for an `IfNotExists` insert.
    std::string FormatInsert(SqlInsertDataPlan const& step, std::function<std::string(SqlVariant const&)> const& formatValue)
    {
        auto columns = std::string {};
        auto values = std::string {};
        for (auto const& [columnName, columnValue]: step.columns)
        {
            if (!columns.empty())
            {
                columns += ", ";
                values += ", ";
            }
            SqlQueryFormatter::AppendQuotedIdentifier(columns, columnName);
            values += formatValue(columnValue);
        }

        auto const tableName = FormatTableName(step.schemaName, step.tableName);
        if (step.keyColumns.empty())
            return std::format("INSERT INTO {} ({}) VALUES ({})", tableName, columns, values);

        auto keyCondition = std::string {};
        for (auto const& [keyColumn, keyValue]: KeyValues(step))
        {
            if (!keyCondition.empty())
                keyCondition += " AND ";
            keyCondition += std::format("{} = {}", SqlQueryFormatter::QuoteIdentifier(keyColumn), formatValue(*keyValue));
        }
        return std::format("INSERT INTO {} ({}) SELECT {} WHERE NOT EXISTS (SELECT 1 FROM {} WHERE {})",
                           tableName,
                           columns,
                           values,
                           tableName,
                           keyCondition);
    }

    std::vector<std::string> ToSqlInsert(SqlQueryFormatter const& formatter, SqlInsertDataPlan const& step)
    {
        return { FormatInsert(step, [&](SqlVariant const& value) { return FormatSqlLiteral(formatter, value); }) };
    }

    /// @brief Returns @p value as it is bound: UTF-8 text as UTF-16, so the driver converts it to the
    /// column's encoding exactly as the server converts the literal `ToSqlInsert` renders. A GUID,
    /// date, time or timestamp is bound as the text its literal quotes, so the server parses the
    /// same text either way (a native time or timestamp would carry fractions the literal drops,
    /// and SQLite would store it in another text form).
    ///
    /// @param formatter The formatter whose literals the values are to equal.
    /// @param value The value to bind.
    /// @return The value as it is bound.
    SqlVariant BoundValue(SqlQueryFormatter const& formatter, SqlVariant const& value)
    {
        auto const asUtf16 = [](std::string_view text) {
            return SqlVariant { ToUtf16(std::u8string_view { reinterpret_cast<char8_t const*>(text.data()), text.size() }) };
        };
        auto const asLiteralText = [&](auto const& v) {
            auto const literal = formatter.TemporalLiteral(v);
            return asUtf16(std::string_view { literal }.substr(1, literal.size() - 2)); // without the quotes
        };
        // clang-format off
        return std::visit(detail::overloaded {
            [&](std::string_view v) { return asUtf16(v); },
            [&](std::string const& v) { return asUtf16(v); },
            [&](SqlText const& v) { return asUtf16(v.value); },
            [&](SqlGuid const& v) { return asUtf16(std::format("{}", v)); },
            [&](SqlDate const& v) { return asLiteralText(v); },
            [&](SqlTime const& v) { return asLiteralText(v); },
            [&](SqlDateTime const& v) { return asLiteralText(v); },
            [&](auto const&) { return value; },
        }, value.value);
        // clang-format on
    }

    SqlBoundStatement ToBoundSqlInsert(SqlQueryFormatter const& formatter, SqlInsertDataPlan const& step)
    {
        auto statement = SqlBoundStatement {};
        statement.sql = FormatInsert(step, [&](SqlVariant const& value) {
            statement.parameters.push_back(BoundValue(formatter, value));
            return std::string { "?" };
        });
        return statement;
    }

    std::vector<std::string> ToSqlUpdate(SqlQueryFormatter const& formatter, SqlUpdateDataPlan const& step)
    {
        auto const setClause = [&] {
            std::string result;
            for (auto const& [columnName, columnValue]: step.setColumns)
            {
                if (!result.empty())
                    result += ", ";
                result += std::format(
                    "{} = {}", SqlQueryFormatter::QuoteIdentifier(columnName), FormatSqlLiteral(formatter, columnValue));
            }
            for (auto const& [columnName, expression]: step.setExpressions)
            {
                if (!result.empty())
                    result += ", ";
                result += std::format("{} = {}", SqlQueryFormatter::QuoteIdentifier(columnName), expression);
            }
            return result;
        }();

        auto tableName = FormatTableName(step.schemaName, step.tableName);
        std::string sql = std::format("UPDATE {} SET {}", tableName, setClause);
        sql += FormatWhereClause(formatter, step);
        return { std::move(sql) };
    }

    std::vector<std::string> ToSqlDelete(SqlQueryFormatter const& formatter, SqlDeleteDataPlan const& step)
    {
        auto tableName = FormatTableName(step.schemaName, step.tableName);
        std::string sql = std::format("DELETE FROM {}", tableName);
        sql += FormatWhereClause(formatter, step);
        return { std::move(sql) };
    }

    std::vector<std::string> ToSqlCreateIndex(SqlCreateIndexPlan const& step)
    {
        auto const columns = [&] {
            std::string result;
            for (auto const& col: step.columns)
            {
                if (!result.empty())
                    result += ", ";
                SqlQueryFormatter::AppendQuotedIdentifier(result, col);
            }
            return result;
        }();

        auto tableName = FormatTableName(step.schemaName, step.tableName);
        std::string_view const uniqueStr = step.unique ? "UNIQUE " : "";
        std::string_view const ifNotExistsStr = step.ifNotExists ? "IF NOT EXISTS " : "";
        // An index is created in the schema of its table: no dialect takes a schema in front of the index name here.
        std::string const indexName = SqlQueryFormatter::QuoteIdentifier(step.indexName);

        auto const whereClause =
            step.whereExpression.empty() ? std::string {} : std::format(" WHERE {}", step.whereExpression);

        return { std::format(
            "CREATE {}INDEX {}{} ON {} ({}){}", uniqueStr, ifNotExistsStr, indexName, tableName, columns, whereClause) };
    }

    /// @brief Extracts the declared character width from a char/varchar-family type
    /// definition, or zero for non-character types (where truncation doesn't apply).
    /// `Char`/`Varchar` are treated as byte-counted (matches MSSQL `varchar` semantics),
    /// while `NChar`/`NVarchar` are character-counted. PostgreSQL/SQLite both ignore the
    /// distinction at runtime, so the conservative byte interpretation is harmless there.
    MigrationRenderContext::ColumnWidth DeclaredCharWidth(SqlColumnTypeDefinition const& type)
    {
        using Unit = MigrationRenderContext::WidthUnit;
        using W = MigrationRenderContext::ColumnWidth;
        return std::visit(
            detail::overloaded {
                [](SqlColumnTypeDefinitions::Char const& t) -> W { return { .value = t.size, .unit = Unit::Bytes }; },
                [](SqlColumnTypeDefinitions::Varchar const& t) -> W { return { .value = t.size, .unit = Unit::Bytes }; },
                [](SqlColumnTypeDefinitions::NChar const& t) -> W { return { .value = t.size, .unit = Unit::Characters }; },
                [](SqlColumnTypeDefinitions::NVarchar const& t) -> W {
                    return { .value = t.size, .unit = Unit::Characters };
                },
                [](auto const&) -> W { return { .value = 0, .unit = Unit::Characters }; },
            },
            type);
    }

    /// @brief Builds a `ColumnKey` from its parts; accepts `string_view` column names so
    /// callers can pass a view without an extra copy at the call site.
    MigrationRenderContext::ColumnKey MakeColumnKey(std::string_view schema, std::string_view table, std::string_view column)
    {
        return MigrationRenderContext::ColumnKey { .schema = std::string(schema),
                                                   .table = std::string(table),
                                                   .column = std::string(column) };
    }

    /// @brief True for the text types whose narrow/wide kind `fkMatchReferencedText` tracks.
    bool IsTrackedTextType(SqlColumnTypeDefinition const& type) noexcept
    {
        return std::holds_alternative<SqlColumnTypeDefinitions::Char>(type)
               || std::holds_alternative<SqlColumnTypeDefinitions::NChar>(type)
               || std::holds_alternative<SqlColumnTypeDefinitions::Varchar>(type)
               || std::holds_alternative<SqlColumnTypeDefinitions::NVarchar>(type);
    }

    /// @brief Records what the render context needs to know about one declared column:
    /// its character width (for `lup-truncate`) and its text type (for `fkMatchReferencedText`).
    void RememberColumn(MigrationRenderContext& context,
                        MigrationRenderContext::ColumnKey const& key,
                        SqlColumnTypeDefinition const& type,
                        SqlNullable nullable)
    {
        // A width of zero is remembered as well: the column is known to have no limit, whatever was declared
        // before and whatever the database still says.
        context.columnWidths[key] = DeclaredCharWidth(type);
        if (IsTrackedTextType(type))
        {
            context.textColumnTypes[key] = type;
            context.columnNullability[key] = nullable;
        }
        else
        {
            context.textColumnTypes.erase(key);
            context.columnNullability.erase(key);
        }
    }

    /// @brief Reads the columns of a live table into the caches, once per table, when a compat flag needs them.
    void LookUpTableOnce(MigrationRenderContext& context, std::string_view schemaName, std::string_view tableName)
    {
        if (!context.widthLookup || (!context.lupTruncate && !context.fkMatchReferencedText))
            return;
        auto const [_, added] = context.lookupAttempted.insert(
            MigrationRenderContext::TableKey { .schema = std::string(schemaName), .table = std::string(tableName) });
        if (added)
            context.widthLookup(context, schemaName, tableName);
    }

    /// @brief Whether the caches know a column of @p tableName.
    bool KnowsTable(MigrationRenderContext const& context, std::string_view schemaName, std::string_view tableName)
    {
        auto const it = context.columnWidths.lower_bound(MakeColumnKey(schemaName, tableName, {}));
        return it != context.columnWidths.end() && it->first.schema == schemaName && it->first.table == tableName;
    }

    /// @brief Moves the entry of one column of a `ColumnKey`-ordered cache to a new key, if there is one.
    template <typename Map>
    void MoveColumn(Map& cache, MigrationRenderContext::ColumnKey const& from, MigrationRenderContext::ColumnKey const& to)
    {
        auto node = cache.extract(from);
        cache.erase(to);
        if (node.empty())
            return;
        node.key() = to;
        cache.insert(std::move(node));
    }

    /// @brief Moves every entry of a table of a `ColumnKey`-ordered cache to the new table name.
    template <typename Map>
    void MoveTableColumns(Map& cache, std::string_view schemaName, std::string_view from, std::string_view to)
    {
        auto moved = std::vector<std::pair<std::string, typename Map::mapped_type>> {};
        auto it = cache.lower_bound(MakeColumnKey(schemaName, from, {}));
        while (it != cache.end() && it->first.schema == schemaName && it->first.table == from)
        {
            moved.emplace_back(it->first.column, std::move(it->second));
            it = cache.erase(it);
        }
        for (auto& [column, value]: moved)
            cache.insert_or_assign(MakeColumnKey(schemaName, to, column), std::move(value));
    }

    /// @brief Populates the render context's column caches from a `CreateTable` step.
    void RememberColumnWidths(MigrationRenderContext& context, SqlCreateTablePlan const& step)
    {
        if (step.ifNotExists)
        {
            // The statement changes nothing when the table is there, so its columns are the ones that count.
            LookUpTableOnce(context, step.schemaName, step.tableName);
            if (KnowsTable(context, step.schemaName, step.tableName))
                return;
        }
        // What this declares is all there is to know about the table: do not ask the database for it.
        context.lookupAttempted.insert(
            MigrationRenderContext::TableKey { .schema = step.schemaName, .table = step.tableName });
        for (auto const& col: step.columns)
            RememberColumn(context,
                           MakeColumnKey(step.schemaName, step.tableName, col.name),
                           col.type,
                           col.required ? SqlNullable::NotNull : SqlNullable::Null);
    }

    /// @brief Reacts to an `ALTER TABLE` step by updating the column caches for the columns
    /// it touches. Only add-column and alter-column commands carry a type definition.
    void RememberColumnWidths(MigrationRenderContext& context, SqlAlterTablePlan const& step)
    {
        auto const forgetColumn = [&](std::string_view columnName) {
            auto const key = MakeColumnKey(step.schemaName, step.tableName, columnName);
            context.columnWidths.erase(key);
            context.textColumnTypes.erase(key);
            context.columnNullability.erase(key);
        };
        for (auto const& cmd: step.commands)
        {
            std::visit(
                detail::overloaded {
                    [&](SqlAlterTableCommands::AddColumn const& c) {
                        RememberColumn(
                            context, MakeColumnKey(step.schemaName, step.tableName, c.columnName), c.columnType, c.nullable);
                    },
                    [&](SqlAlterTableCommands::AlterColumn const& c) {
                        RememberColumn(
                            context, MakeColumnKey(step.schemaName, step.tableName, c.columnName), c.columnType, c.nullable);
                    },
                    [&](SqlAlterTableCommands::AddColumnIfNotExists const& c) {
                        LookUpTableOnce(context, step.schemaName, step.tableName);
                        auto const key = MakeColumnKey(step.schemaName, step.tableName, c.columnName);
                        if (!context.columnWidths.contains(key))
                            RememberColumn(context, key, c.columnType, c.nullable);
                    },
                    [&](SqlAlterTableCommands::DropColumn const& c) { forgetColumn(c.columnName); },
                    [&](SqlAlterTableCommands::DropColumnIfExists const& c) { forgetColumn(c.columnName); },
                    [&](SqlAlterTableCommands::RenameColumn const& c) {
                        // Look first: afterwards the database may know the column by either name.
                        LookUpTableOnce(context, step.schemaName, step.tableName);
                        auto const from = MakeColumnKey(step.schemaName, step.tableName, c.oldColumnName);
                        auto const to = MakeColumnKey(step.schemaName, step.tableName, c.newColumnName);
                        MoveColumn(context.columnWidths, from, to);
                        MoveColumn(context.textColumnTypes, from, to);
                        MoveColumn(context.columnNullability, from, to);
                    },
                    [&](SqlAlterTableCommands::RenameTable const& c) {
                        LookUpTableOnce(context, step.schemaName, step.tableName);
                        MoveTableColumns(context.columnWidths, step.schemaName, step.tableName, c.newTableName);
                        MoveTableColumns(context.textColumnTypes, step.schemaName, step.tableName, c.newTableName);
                        MoveTableColumns(context.columnNullability, step.schemaName, step.tableName, c.newTableName);
                        if (context.lookupAttempted.contains(
                                MigrationRenderContext::TableKey { .schema = step.schemaName, .table = step.tableName }))
                            context.lookupAttempted.insert(
                                MigrationRenderContext::TableKey { .schema = step.schemaName, .table = c.newTableName });
                    },
                    [](auto const&) {}, // other commands don't change the column types we track
                },
                cmd);
        }
    }

    /// @brief Erases every entry of `table` from a `ColumnKey`-ordered cache.
    template <typename Map>
    void ForgetTableColumns(Map& cache, std::string_view schemaName, std::string_view tableName)
    {
        auto it = cache.lower_bound(MakeColumnKey(schemaName, tableName, {}));
        while (it != cache.end() && it->first.schema == schemaName && it->first.table == tableName)
            it = cache.erase(it);
    }

    /// @brief Forgets every cached column of `table` — used on `DROP TABLE`.
    void ForgetTableWidths(MigrationRenderContext& context, std::string_view schemaName, std::string_view tableName)
    {
        ForgetTableColumns(context.columnWidths, schemaName, tableName);
        ForgetTableColumns(context.textColumnTypes, schemaName, tableName);
        ForgetTableColumns(context.columnNullability, schemaName, tableName);
    }

    /// @brief The narrow/wide counterpart of `declared` that `referenced` requires, if the
    /// two differ only in that respect: `CHAR(n)`<->`NCHAR(n)` or `VARCHAR(n)`<->`NVARCHAR(n)`.
    /// Anything else — other types, different lengths, already matching — yields nullopt,
    /// so a genuine mismatch still reaches the server and fails loudly.
    std::optional<SqlColumnTypeDefinition> NarrowWideCounterpart(SqlColumnTypeDefinition const& declared,
                                                                 SqlColumnTypeDefinition const& referenced)
    {
        using namespace SqlColumnTypeDefinitions;
        auto const sameSize = [](auto const& a, auto const& b) {
            return a.size == b.size;
        };
        if (auto const* d = std::get_if<NChar>(&declared); d)
            if (auto const* r = std::get_if<Char>(&referenced); r && sameSize(*d, *r))
                return referenced;
        if (auto const* d = std::get_if<Char>(&declared); d)
            if (auto const* r = std::get_if<NChar>(&referenced); r && sameSize(*d, *r))
                return referenced;
        if (auto const* d = std::get_if<NVarchar>(&declared); d)
            if (auto const* r = std::get_if<Varchar>(&referenced); r && sameSize(*d, *r))
                return referenced;
        if (auto const* d = std::get_if<Varchar>(&declared); d)
            if (auto const* r = std::get_if<NVarchar>(&referenced); r && sameSize(*d, *r))
                return referenced;
        return std::nullopt;
    }

    /// @brief Looks up the referenced column's text type: from columns rendered earlier in
    /// this run, else via the live-schema `widthLookup` (queried once per table).
    std::optional<SqlColumnTypeDefinition> ReferencedTextType(MigrationRenderContext& context,
                                                              std::string_view schemaName,
                                                              std::string_view tableName,
                                                              std::string_view columnName)
    {
        auto const key = MakeColumnKey(schemaName, tableName, columnName);
        auto const tableKey =
            MigrationRenderContext::TableKey { .schema = std::string(schemaName), .table = std::string(tableName) };
        if (!context.textColumnTypes.contains(key) && context.widthLookup && !context.lookupAttempted.contains(tableKey))
        {
            context.lookupAttempted.insert(tableKey);
            context.widthLookup(context, schemaName, tableName);
        }
        if (auto const it = context.textColumnTypes.find(key); it != context.textColumnTypes.end())
            return it->second;
        return std::nullopt;
    }

    /// @brief One foreign-key column to reconcile with the column it references.
    struct ForeignKeyColumnRef
    {
        std::string_view schemaName;       ///< Schema of the referencing (and referenced) table.
        std::string_view tableName;        ///< Referencing table.
        std::string_view columnName;       ///< Referencing column.
        std::string_view referencedTable;  ///< Referenced table.
        std::string_view referencedColumn; ///< Referenced column.
    };

    /// @brief Gives `type` (declared for `ref.columnName`) the referenced column's text kind
    /// when they differ only in narrow vs. wide, logging the change.
    void MatchReferencedText(SqlQueryFormatter const& formatter,
                             MigrationRenderContext& context,
                             ForeignKeyColumnRef const& ref,
                             SqlColumnTypeDefinition& type)
    {
        auto const referencedType = ReferencedTextType(context, ref.schemaName, ref.referencedTable, ref.referencedColumn);
        if (!referencedType)
            return;
        auto const counterpart = NarrowWideCounterpart(type, *referencedType);
        if (!counterpart)
            return;

        SqlLogger::GetLogger().OnWarning(
            std::format("{}: migration {} ({}): {}.{} is declared {} but references {}.{} of type {}; creating it as {}",
                        CompatFlagFkMatchReferencedTextName,
                        context.activeMigrationTimestamp,
                        context.activeMigrationTitle,
                        ref.tableName,
                        ref.columnName,
                        formatter.ColumnType(type),
                        ref.referencedTable,
                        ref.referencedColumn,
                        formatter.ColumnType(*referencedType),
                        formatter.ColumnType(*counterpart)));
        type = *counterpart;
    }

    /// @brief `CreateTable`: adapts FK columns declared with an inline reference or in a
    /// composite `ForeignKey({...}, table, {...})` constraint.
    void MatchReferencedText(SqlQueryFormatter const& formatter, MigrationRenderContext& context, SqlCreateTablePlan& step)
    {
        for (auto& column: step.columns)
            if (column.foreignKey)
                MatchReferencedText(formatter,
                                    context,
                                    { .schemaName = step.schemaName,
                                      .tableName = step.tableName,
                                      .columnName = column.name,
                                      .referencedTable = column.foreignKey->tableName,
                                      .referencedColumn = column.foreignKey->columnName },
                                    column.type);

        for (auto const& fk: step.foreignKeys)
            for (auto const& [columnName, referencedColumn]: std::views::zip(fk.columns, fk.referencedColumns))
                if (auto const it = std::ranges::find(step.columns, columnName, &SqlColumnDeclaration::name);
                    it != step.columns.end())
                    MatchReferencedText(formatter,
                                        context,
                                        { .schemaName = step.schemaName,
                                          .tableName = step.tableName,
                                          .columnName = it->name,
                                          .referencedTable = fk.referencedTableName,
                                          .referencedColumn = referencedColumn },
                                        it->type);
    }

    /// @brief Computes the `ALTER COLUMN` that gives the existing column @p columnName of
    /// @p step the referenced column's narrow/wide text kind, or nullopt when nothing applies.
    /// Logs the change when one is produced.
    /// @param formatter The formatter used to render type names in the log message.
    /// @param context The render context providing referenced types and nullability.
    /// @param step The alter-table step owning the column.
    /// @param columnName The existing foreign-key column.
    /// @param referencedTable The table the foreign key references.
    /// @param referencedColumn The column the foreign key references.
    /// @return The `AlterColumn` command to insert ahead of the foreign-key command, if any.
    std::optional<SqlAlterTableCommands::AlterColumn> RetypeExistingColumn(SqlQueryFormatter const& formatter,
                                                                           MigrationRenderContext& context,
                                                                           SqlAlterTablePlan const& step,
                                                                           std::string_view columnName,
                                                                           std::string_view referencedTable,
                                                                           std::string_view referencedColumn)
    {
        auto const referencedType = ReferencedTextType(context, step.schemaName, referencedTable, referencedColumn);
        auto const existingType = ReferencedTextType(context, step.schemaName, step.tableName, columnName);
        if (!referencedType || !existingType)
            return std::nullopt;
        auto const counterpart = NarrowWideCounterpart(*existingType, *referencedType);
        if (!counterpart)
            return std::nullopt;

        auto nullable = SqlNullable::Null;
        if (auto const it = context.columnNullability.find(MakeColumnKey(step.schemaName, step.tableName, columnName));
            it != context.columnNullability.end())
            nullable = it->second;

        SqlLogger::GetLogger().OnWarning(std::format(
            "{}: migration {} ({}): existing column {}.{} is {} but references {}.{} of type {}; altering it to {}",
            CompatFlagFkMatchReferencedTextName,
            context.activeMigrationTimestamp,
            context.activeMigrationTitle,
            step.tableName,
            columnName,
            formatter.ColumnType(*existingType),
            referencedTable,
            referencedColumn,
            formatter.ColumnType(*referencedType),
            formatter.ColumnType(*counterpart)));
        return SqlAlterTableCommands::AlterColumn { .columnName = std::string(columnName),
                                                    .columnType = *counterpart,
                                                    .nullable = nullable };
    }

    /// @brief `AlterTable`: adapts foreign-key columns to the referenced column's narrow/wide
    /// text kind. A column added by this same step is retyped in place; a column that already
    /// exists in the database gets an `ALTER COLUMN` (keeping its nullability) inserted ahead
    /// of the foreign-key command.
    void MatchReferencedText(SqlQueryFormatter const& formatter, MigrationRenderContext& context, SqlAlterTablePlan& step)
    {
        auto const declaredInStep = [&](std::string_view columnName) {
            return std::ranges::any_of(step.commands, [&](auto const& command) {
                if (auto const* add = std::get_if<SqlAlterTableCommands::AddColumn>(&command))
                    return add->columnName == columnName;
                if (auto const* alter = std::get_if<SqlAlterTableCommands::AlterColumn>(&command))
                    return alter->columnName == columnName;
                return false;
            });
        };

        auto retypedExisting = std::set<std::string> {};
        auto retypes = std::vector<std::pair<std::size_t, SqlAlterTableCommands::AlterColumn>> {};

        auto const adapt = [&](std::size_t commandIndex,
                               std::string_view columnName,
                               std::string_view referencedTable,
                               std::string_view referencedColumn) {
            if (declaredInStep(columnName))
            {
                for (auto& command: step.commands)
                    if (auto* add = std::get_if<SqlAlterTableCommands::AddColumn>(&command);
                        add && add->columnName == columnName)
                        MatchReferencedText(formatter,
                                            context,
                                            { .schemaName = step.schemaName,
                                              .tableName = step.tableName,
                                              .columnName = add->columnName,
                                              .referencedTable = referencedTable,
                                              .referencedColumn = referencedColumn },
                                            add->columnType);
                return;
            }

            if (retypedExisting.contains(std::string(columnName)))
                return;
            auto retype = RetypeExistingColumn(formatter, context, step, columnName, referencedTable, referencedColumn);
            if (!retype)
                return;
            retypedExisting.insert(std::string(columnName));
            retypes.emplace_back(commandIndex, std::move(*retype));
        };

        for (auto const index: std::views::iota(std::size_t { 0 }, step.commands.size()))
        {
            auto const& command = step.commands[index];
            if (auto const* fk = std::get_if<SqlAlterTableCommands::AddForeignKey>(&command))
                adapt(index, fk->columnName, fk->referencedColumn.tableName, fk->referencedColumn.columnName);
            else if (auto const* composite = std::get_if<SqlAlterTableCommands::AddCompositeForeignKey>(&command))
                for (auto const& [columnName, referencedColumn]:
                     std::views::zip(composite->columns, composite->referencedColumns))
                    adapt(index, columnName, composite->referencedTableName, referencedColumn);
        }

        // Insert back to front so earlier indices stay valid.
        for (auto const& [index, alter]: retypes | std::views::reverse)
            step.commands.insert(step.commands.begin() + static_cast<std::ptrdiff_t>(index), alter);
    }

    /// @brief Applies `fkMatchReferencedText` to a schema step. Returns the step to render
    /// instead of `element` — an adapted copy — or nullopt when nothing applies.
    std::optional<SqlMigrationPlanElement> AdaptForeignKeyTextTypes(SqlQueryFormatter const& formatter,
                                                                    MigrationRenderContext& context,
                                                                    SqlMigrationPlanElement const& element)
    {
        if (!context.fkMatchReferencedText || !formatter.DistinguishesNarrowAndWideText())
            return std::nullopt;
        if (auto const* create = std::get_if<SqlCreateTablePlan>(&element))
        {
            auto copy = *create;
            MatchReferencedText(formatter, context, copy);
            return copy;
        }
        if (auto const* alter = std::get_if<SqlAlterTablePlan>(&element))
        {
            auto copy = *alter;
            MatchReferencedText(formatter, context, copy);
            return copy;
        }
        return std::nullopt;
    }

    /// @brief Decodes the byte length of the UTF-8 sequence whose lead byte is `c`.
    /// A malformed lead byte (continuation byte appearing where a lead is expected) is
    /// treated as a single-byte sequence so the decoder makes forward progress.
    constexpr std::size_t Utf8SequenceLength(unsigned char c) noexcept
    {
        if (c < 0x80)
            return 1;
        if (c < 0xC0)
            return 1; // stray continuation byte: treat as single-byte so we advance
        if (c < 0xE0)
            return 2;
        if (c < 0xF0)
            return 3;
        return 4;
    }

    /// @brief Truncates a character string view so its representation respects a
    /// declared budget. In `Characters` mode the budget counts UTF-8 codepoints; in
    /// `Bytes` mode it counts UTF-8 bytes (and never splits a multi-byte sequence —
    /// we always include or exclude a codepoint whole). Returns the truncated view
    /// (zero-copy — the caller owns the backing storage).
    std::string_view TruncateUtf8(std::string_view s, std::size_t budget, MigrationRenderContext::WidthUnit unit)
    {
        if (unit == MigrationRenderContext::WidthUnit::Bytes && s.size() <= budget)
            return s;

        std::size_t chars = 0;
        std::size_t i = 0;
        while (i < s.size())
        {
            auto const len = Utf8SequenceLength(static_cast<unsigned char>(s[i]));
            if (i + len > s.size())
                break; // malformed tail; stop here
            if (unit == MigrationRenderContext::WidthUnit::Characters && chars >= budget)
                break;
            if (unit == MigrationRenderContext::WidthUnit::Bytes && i + len > budget)
                break;
            i += len;
            ++chars;
        }
        return s.substr(0, i);
    }

    /// @brief Truncates a string-valued `SqlVariant` to fit `width`.
    /// Returns true if truncation happened, and sets `originalSize` to the input length.
    /// Handles all string flavours `SqlVariant` can hold: `std::string`, `std::string_view`,
    /// `std::u16string`, `std::u16string_view`, and `SqlText`. String-view inputs are
    /// materialised into owning `std::string` / `std::u16string` on truncation so the
    /// variant no longer references caller-owned storage. Non-string variants are left
    /// untouched.
    ///
    /// UTF-8 strings respect `width.unit` — `Bytes` for byte-counted columns
    /// (`varchar`/`char` on MSSQL) so multi-byte source data stays within the server's
    /// budget. UTF-16 strings always count code units (`std::u16string::size`), which
    /// matches `nvarchar`/`nchar` semantics.
    bool TruncateIfOversize(SqlVariant& value, MigrationRenderContext::ColumnWidth const width, std::size_t& originalSize)
    {
        originalSize = 0;

        // Mutating the variant's active alternative from inside `std::visit` would
        // invalidate the reference the lambda holds, so for the `_view` alternatives
        // (which must be promoted to owning strings on truncation) we read first, then
        // reassign outside the visit.
        if (auto* v = std::get_if<std::string>(&value.value))
        {
            auto const truncated = TruncateUtf8(*v, width.value, width.unit);
            if (truncated.size() == v->size())
                return false;
            originalSize = v->size();
            v->resize(truncated.size());
            return true;
        }
        if (auto* v = std::get_if<std::string_view>(&value.value))
        {
            auto const truncated = TruncateUtf8(*v, width.value, width.unit);
            if (truncated.size() == v->size())
                return false;
            originalSize = v->size();
            auto owned = std::string(truncated);
            value.value = std::move(owned);
            return true;
        }
        if (auto* v = std::get_if<std::u16string>(&value.value))
        {
            if (v->size() <= width.value)
                return false;
            originalSize = v->size();
            v->resize(width.value);
            return true;
        }
        if (auto* v = std::get_if<std::u16string_view>(&value.value))
        {
            if (v->size() <= width.value)
                return false;
            originalSize = v->size();
            auto owned = std::u16string(v->substr(0, width.value));
            value.value = std::move(owned);
            return true;
        }
        if (auto* v = std::get_if<SqlText>(&value.value))
        {
            auto const truncated = TruncateUtf8(v->value, width.value, width.unit);
            if (truncated.size() == v->value.size())
                return false;
            originalSize = v->value.size();
            v->value.resize(truncated.size());
            return true;
        }
        return false;
    }

    /// @brief Records a single column-level truncation discovered while preparing
    /// an INSERT / UPDATE plan. Decoupled from logging so the warning can be
    /// emitted after the SQL has been rendered, with the rendered statement
    /// attached for investigation.
    struct LupTruncationEvent
    {
        std::string column;
        std::size_t originalSize = 0;
        std::size_t declaredWidth = 0;
        std::string_view unit;
    };

    /// @brief Applies `lup-truncate` to an INSERT / UPDATE plan's `(column, SqlVariant)`
    /// pairs. Returns one event per truncated column. Logging is deferred to the
    /// caller so the warning can include the rendered SQL.
    ///
    /// @param context Render context — mutable so the lazy `widthLookup` callback can
    /// populate cache entries on first miss for tables not declared by the current run.
    [[nodiscard]] std::vector<LupTruncationEvent> ApplyLupTruncate(MigrationRenderContext& context,
                                                                   std::string const& schemaName,
                                                                   std::string const& tableName,
                                                                   std::vector<std::pair<std::string, SqlVariant>>& columns)
    {
        auto events = std::vector<LupTruncationEvent> {};

        // Populate the cache from the live DB if this table hasn't been seen yet — covers
        // pre-existing tables (created by an earlier run) that no `CreateTable` step in
        // this run would otherwise teach us about.
        auto const tableKey = MigrationRenderContext::TableKey { .schema = schemaName, .table = tableName };
        if (context.widthLookup && !context.lookupAttempted.contains(tableKey))
        {
            context.lookupAttempted.insert(tableKey);
            context.widthLookup(context, schemaName, tableName);
        }

        for (auto& [columnName, value]: columns)
        {
            auto const it = context.columnWidths.find(
                MigrationRenderContext::ColumnKey { .schema = schemaName, .table = tableName, .column = columnName });
            if (it == context.columnWidths.end() || it->second.value == 0)
                continue; // not known, or known to have no limit
            std::size_t originalSize = 0;
            if (TruncateIfOversize(value, it->second, originalSize))
            {
                events.push_back(LupTruncationEvent {
                    .column = columnName,
                    .originalSize = originalSize,
                    .declaredWidth = it->second.value,
                    .unit = it->second.unit == MigrationRenderContext::WidthUnit::Bytes ? "bytes" : "chars",
                });
            }
        }
        return events;
    }

    /// @brief Emits one `OnWarning` entry per truncation event. The warning carries
    /// the migration identity (so the user can locate the source migration) and the
    /// rendered SQL statements (so they can see exactly what was sent after clipping).
    void LogLupTruncationEvents(MigrationRenderContext const& context,
                                std::string_view operation,
                                std::string const& schemaName,
                                std::string const& tableName,
                                std::vector<LupTruncationEvent> const& events,
                                std::vector<std::string> const& renderedStatements)
    {
        if (events.empty())
            return;

        auto const migrationLabel =
            context.activeMigrationTimestamp != 0
                ? std::format("{} '{}'", context.activeMigrationTimestamp, context.activeMigrationTitle)
                : std::string { "<unknown>" };

        auto joinedSql = std::string {};
        for (auto const& sql: renderedStatements)
        {
            if (!joinedSql.empty())
                joinedSql += "; ";
            joinedSql += sql;
        }

        for (auto const& ev: events)
        {
            SqlLogger::GetLogger().OnWarning(
                std::format("lup-truncate: migration {}: {} {}.{}.{}: value of size {} exceeded declared width {} {} "
                            "— clipped; statement: {}",
                            migrationLabel,
                            operation,
                            schemaName.empty() ? "<default>" : schemaName.c_str(),
                            tableName,
                            ev.column,
                            ev.originalSize,
                            ev.declaredWidth,
                            ev.unit,
                            joinedSql));
        }
    }

    /// @brief Dispatches a single plan element to the correct SQL-emitting helper. Shared
    /// between the context-less and context-aware `ToSql` overloads.
    std::vector<std::string> RenderStep(SqlQueryFormatter const& formatter, SqlMigrationPlanElement const& element)
    {
        return std::visit(
            [&](auto const& step) -> std::vector<std::string> {
                using T = std::decay_t<decltype(step)>;
                if constexpr (std::is_same_v<T, SqlCreateTablePlan>)
                    return formatter.CreateTable(
                        step.schemaName, step.tableName, step.columns, step.foreignKeys, step.ifNotExists);
                else if constexpr (std::is_same_v<T, SqlAlterTablePlan>)
                    return formatter.AlterTable(step.schemaName, step.tableName, step.commands);
                else if constexpr (std::is_same_v<T, SqlDropTablePlan>)
                    return formatter.DropTable(step.schemaName, step.tableName, step.ifExists, step.cascade);
                else if constexpr (std::is_same_v<T, SqlCreateIndexPlan>)
                    return ToSqlCreateIndex(step);
                else if constexpr (std::is_same_v<T, SqlRawSqlPlan>)
                    return { step.sql };
                else if constexpr (std::is_same_v<T, SqlInsertDataPlan>)
                    return ToSqlInsert(formatter, step);
                else if constexpr (std::is_same_v<T, SqlUpdateDataPlan>)
                    return ToSqlUpdate(formatter, step);
                else if constexpr (std::is_same_v<T, SqlDeleteDataPlan>)
                    return ToSqlDelete(formatter, step);
                else
                    static_assert(detail::AlwaysFalse<T>, "non-exhaustive visitor");
            },
            element);
    }

} // namespace

std::vector<std::string> SqlMigrationPlan::ToSql() const
{
    std::vector<std::string> result;
    for (auto const& step: steps)
    {
        auto sql = Lightweight::ToSql(formatter, step);
        result.insert(result.end(), sql.begin(), sql.end());
    }
    return result;
}

namespace
{
    std::vector<std::string> ToSqlRemembering(SqlQueryFormatter const& formatter,
                                              SqlMigrationPlanElement const& element,
                                              MigrationRenderContext& context);
} // namespace

std::vector<std::string> ToSql(SqlQueryFormatter const& formatter, SqlMigrationPlanElement const& element)
{
    return RenderStep(formatter, element);
}

SqlMigrationPlanElement detail::AdaptMigrationStep(SqlQueryFormatter const& formatter,
                                                   MigrationRenderContext& context,
                                                   SqlMigrationPlanElement element)
{
    if (auto adapted = AdaptForeignKeyTextTypes(formatter, context, element))
        return std::move(*adapted);
    return element;
}

std::vector<std::string> ToSql(SqlQueryFormatter const& formatter,
                               SqlMigrationPlanElement const& element,
                               MigrationRenderContext& context)
{
    // First: let foreign-key columns follow the referenced column's narrow/wide text kind
    // (`fk-match-referenced-text`). The adapted copy is what gets rendered — and remembered.
    auto const adapted = AdaptForeignKeyTextTypes(formatter, context, element);
    if (adapted)
        return ToSqlRemembering(formatter, *adapted, context);
    return ToSqlRemembering(formatter, element, context);
}

namespace
{
    /// @brief Second half of the context-aware `ToSql`: updates the column caches from the
    /// step about to be rendered, then renders it with the value-level compat knobs applied.
    std::vector<std::string> ToSqlRemembering(SqlQueryFormatter const& formatter,
                                              SqlMigrationPlanElement const& element,
                                              MigrationRenderContext& context)
    {
        // Consume schema-affecting steps to keep the width cache current, so INSERT/
        // UPDATE steps that follow within the same migration plan see the column widths the
        // same CREATE/ALTER declared.
        std::visit(detail::overloaded {
                       [&](SqlCreateTablePlan const& step) { RememberColumnWidths(context, step); },
                       [&](SqlAlterTablePlan const& step) { RememberColumnWidths(context, step); },
                       [&](SqlDropTablePlan const& step) { ForgetTableWidths(context, step.schemaName, step.tableName); },
                       [](auto const&) {},
                   },
                   element);

        // Then, for value-carrying steps, apply the active compat knobs. We mutate a local
        // copy when truncation is needed so the caller's plan stays observationally const.
        if (context.lupTruncate)
        {
            if (auto const* ins = std::get_if<SqlInsertDataPlan>(&element); ins && !ins->columns.empty())
            {
                SqlInsertDataPlan mutated = *ins;
                auto const events = ApplyLupTruncate(context, mutated.schemaName, mutated.tableName, mutated.columns);
                auto sql = ToSqlInsert(formatter, mutated);
                LogLupTruncationEvents(context, "INSERT", mutated.schemaName, mutated.tableName, events, sql);
                return sql;
            }
            if (auto const* upd = std::get_if<SqlUpdateDataPlan>(&element); upd && !upd->setColumns.empty())
            {
                SqlUpdateDataPlan mutated = *upd;
                auto const events = ApplyLupTruncate(context, mutated.schemaName, mutated.tableName, mutated.setColumns);
                auto sql = ToSqlUpdate(formatter, mutated);
                LogLupTruncationEvents(context, "UPDATE", mutated.schemaName, mutated.tableName, events, sql);
                return sql;
            }
        }

        return RenderStep(formatter, element);
    }
} // namespace

std::optional<SqlBoundStatement> ToBoundSql(SqlQueryFormatter const& formatter, SqlMigrationPlanElement const& element)
{
    auto const* insert = std::get_if<SqlInsertDataPlan>(&element);
    if (!insert || insert->keyColumns.empty())
        return std::nullopt;
    return ToBoundSqlInsert(formatter, *insert);
}

std::optional<SqlBoundStatement> ToBoundSql(SqlQueryFormatter const& formatter,
                                            SqlMigrationPlanElement const& element,
                                            MigrationRenderContext& context)
{
    auto const* insert = std::get_if<SqlInsertDataPlan>(&element);
    if (!insert || insert->keyColumns.empty())
        return std::nullopt;
    if (!context.lupTruncate || insert->columns.empty())
        return ToBoundSqlInsert(formatter, *insert);

    // The events were already reported when `ToSql` rendered this step with the same context.
    auto truncated = *insert;
    (void) ApplyLupTruncate(context, truncated.schemaName, truncated.tableName, truncated.columns);
    return ToBoundSqlInsert(formatter, truncated);
}

std::vector<std::string> ToSql(std::vector<SqlMigrationPlan> const& plans)
{
    std::vector<std::string> result;

    for (auto const& plan: plans)
    {
        for (auto const& step: plan.steps)
        {
            auto sql = ToSql(plan.formatter, step);
            result.insert(result.end(), sql.begin(), sql.end());
        }
    }

    return result;
}

} // namespace Lightweight
