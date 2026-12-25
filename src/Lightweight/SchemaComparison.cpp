// SPDX-License-Identifier: Apache-2.0

#include "AsciiCase.hpp"
#include "ColumnDefaults.hpp"
#include "SchemaComparison.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace Lightweight::detail
{

namespace
{
    using Comparison = SqlMigration::MigrationManager::SchemaComparison;
    using Difference = SqlMigration::MigrationManager::SchemaDifference;
    using Fold = SqlMigration::MigrationManager::PlanFoldingResult;

    /// The definitions of the indexes or foreign keys of a table, by the form they are matched under.
    using Definitions = std::map<std::string, std::string>;

    /// A column as it is compared, whichever side it comes from.
    struct ColumnShape
    {
        std::string type;
        std::string defaultValue;
        bool isRequired = false;
        bool countsUp = false;
    };

    std::string Joined(std::vector<std::string> const& names)
    {
        auto text = std::string {};
        for (auto const& name: names)
            text += std::format("{}{}", text.empty() ? "" : ", ", name);
        return text;
    }

    /// The schema to look a table up in: none where the database has no schemas and ignores the one that is named.
    std::string UsedSchema(SqlQueryFormatter const& formatter, std::string const& schemaName)
    {
        return formatter.SupportsSchemas() ? schemaName : std::string {};
    }

    std::string WithoutSpaces(std::string text)
    {
        std::erase(text, ' ');
        return text;
    }

    bool IsNumeric(SqlColumnTypeDefinition const& type)
    {
        using namespace SqlColumnTypeDefinitions;
        return std::visit([]<typename T>(T const&) { return OneOf<T, Bigint, Decimal, Integer, Real, Smallint, Tinyint>; },
                          type);
    }

    /// Brings a default into the form it is compared in: the catalogs add parentheses and casts, and PostgreSQL reports
    /// a negative number as `'-1'::integer`.
    std::string ComparableDefault(SqlQueryFormatter const& formatter,
                                  SqlColumnTypeDefinition const& type,
                                  std::string_view expression)
    {
        auto value = TranslateColumnDefault(formatter, type, expression);
        if (IsNumeric(type) && value.size() > 2 && value.starts_with('\'') && value.ends_with('\''))
            value = value.substr(1, value.size() - 2);
        // Without a text in it, neither case nor spaces count.
        if (!value.contains('\''))
            value = WithoutSpaces(ToAsciiLower(value));
        return value;
    }

    std::string Describe(ColumnShape const& column)
    {
        return std::format("{}{}{}{}",
                           column.type,
                           column.isRequired ? " NOT NULL" : "",
                           column.countsUp ? " AUTO INCREMENT" : "",
                           column.defaultValue.empty() ? std::string {} : std::format(" DEFAULT {}", column.defaultValue));
    }

    /// The columns of a declared table as CREATE TABLE makes them. In a key of several columns, one that counts itself up
    /// is an identity column, where the database has these.
    std::vector<SqlColumnDeclaration> CreatedColumns(std::vector<SqlColumnDeclaration> columns,
                                                     SqlQueryFormatter const& formatter)
    {
        auto const keyColumnCount =
            std::ranges::count_if(columns, [](auto const& column) { return column.primaryKey != SqlPrimaryKeyType::NONE; });
        for (auto& column: columns)
        {
            if (keyColumnCount > 1 && column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT)
            {
                column.primaryKey = SqlPrimaryKeyType::MANUAL;
                column.identity = column.identity.value_or(SqlIdentityDefinition {});
            }
            if (!formatter.SupportsIdentityColumns())
                column.identity.reset();
        }
        return columns;
    }

    /// The key columns in the order of the key: those with a position first, then the others as declared.
    std::vector<std::string> DeclaredPrimaryKey(std::vector<SqlColumnDeclaration> const& columns)
    {
        auto keyColumns = std::vector<SqlColumnDeclaration const*> {};
        for (auto const& column: columns)
            if (column.primaryKey != SqlPrimaryKeyType::NONE)
                keyColumns.push_back(&column);
        std::ranges::stable_sort(keyColumns, {}, [](SqlColumnDeclaration const* column) {
            return std::pair { column->primaryKeyIndex == 0, column->primaryKeyIndex };
        });
        auto names = std::vector<std::string> {};
        for (auto const* column: keyColumns)
            names.push_back(column->name);
        return names;
    }

    /// Compares one declared table with its live one and adds what differs to a comparison.
    class TableComparer
    {
      public:
        TableComparer(Comparison& result,
                      LiveSchemaIndex const& schema,
                      SqlQueryFormatter const& formatter,
                      SqlSchema::FullyQualifiedTableName const& declaredName,
                      SqlSchema::Table const& live):
            _result { result },
            _schema { schema },
            _formatter { formatter },
            _declaredName { declaredName },
            _live { live }
        {
        }

        void Run(Fold const& fold)
        {
            auto const& declared = fold.tables.at(_declaredName);
            auto const columns = CreatedColumns(declared.columns, _formatter);
            auto const primaryKey = DeclaredPrimaryKey(columns);

            CompareColumns(columns);
            if (_schema.Key(Joined(primaryKey)) != _schema.Key(Joined(_live.primaryKeys)))
                Add(Difference::Part::PrimaryKey, {}, Parenthesized(primaryKey), Parenthesized(_live.primaryKeys));
            CompareDefinitions(Difference::Part::Index, DeclaredIndexes(fold.indexes, columns, primaryKey), LiveIndexes());
            CompareDefinitions(Difference::Part::ForeignKey,
                               DeclaredForeignKeys(columns, declared.compositeForeignKeys),
                               LiveForeignKeys());
            for (auto const& description: _live.undescribed)
                _result.notCompared.push_back(std::format("{}: {}", _live.name, description));
        }

      private:
        static std::string Parenthesized(std::vector<std::string> const& columns)
        {
            return columns.empty() ? std::string {} : std::format("({})", Joined(columns));
        }

        /// Adds a difference; the empty one of @p declared and @p existing is the side that lacks the part.
        void Add(Difference::Part part, std::string column, std::string declared, std::string existing)
        {
            auto kind = Difference::Kind::Changed;
            if (declared.empty())
                kind = Difference::Kind::OnlyInDatabase;
            else if (existing.empty())
                kind = Difference::Kind::OnlyInMigrations;
            _result.differences.push_back(Difference {
                .kind = kind,
                .part = part,
                .table = { .catalog = {}, .schema = _live.schema, .table = _live.name },
                .column = std::move(column),
                .declared = std::move(declared),
                .existing = std::move(existing),
            });
        }

        void CompareDefinitions(Difference::Part part, Definitions const& declared, Definitions const& existing)
        {
            for (auto const& [key, definition]: declared)
                if (!existing.contains(key))
                    Add(part, {}, definition, {});
            for (auto const& [key, definition]: existing)
                if (!declared.contains(key))
                    Add(part, {}, {}, definition);
        }

        [[nodiscard]] ColumnShape ShapeOf(SqlColumnDeclaration const& column) const
        {
            auto const countsUp = column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT || column.identity.has_value();
            return ColumnShape {
                .type = _formatter.CreatedColumnType(column),
                .defaultValue = countsUp ? std::string {} : column.defaultValue,
                .isRequired = column.required || column.primaryKey != SqlPrimaryKeyType::NONE,
                .countsUp = countsUp,
            };
        }

        [[nodiscard]] ColumnShape ShapeOf(SqlSchema::Column const& column) const
        {
            return ColumnShape {
                .type = _formatter.ExistingColumnType(column.type, column.dialectDependantTypeString),
                // That of a column that counts itself up draws from its sequence.
                .defaultValue = column.isAutoIncrement ? std::string {} : column.defaultValue,
                // SQLite lets key columns be NULL unless told otherwise.
                .isRequired = !column.isNullable || column.isPrimaryKey,
                .countsUp = column.isAutoIncrement,
            };
        }

        void CompareColumns(std::vector<SqlColumnDeclaration> const& columns)
        {
            // SqlSchema does not tell which column SQLite counts up.
            auto const reportsCounting = _formatter.SupportsIdentityColumns();
            auto matched = std::set<SqlSchema::Column const*> {};
            for (auto const& column: columns)
            {
                auto const declared = ShapeOf(column);
                auto const* const live = _schema.LiveColumn(_live, column.name);
                if (!live)
                {
                    Add(Difference::Part::Column, column.name, Describe(declared), {});
                    continue;
                }
                matched.insert(live);
                auto const existing = ShapeOf(*live);
                auto const isSame = WithoutSpaces(declared.type) == WithoutSpaces(existing.type)
                                    && declared.isRequired == existing.isRequired
                                    && (declared.countsUp == existing.countsUp || !reportsCounting)
                                    && ComparableDefault(_formatter, column.type, declared.defaultValue)
                                           == ComparableDefault(_formatter, column.type, existing.defaultValue);
                if (!isSame)
                    Add(Difference::Part::Column, live->name, Describe(declared), Describe(existing));
            }
            for (auto const& live: _live.columns)
                if (!matched.contains(&live))
                    Add(Difference::Part::Column, live.name, {}, Describe(ShapeOf(live)));
        }

        void AddIndex(Definitions& definitions, std::string const& columns, bool isUnique, bool isPartial) const
        {
            auto definition =
                std::format("{}({}){}", isUnique ? "UNIQUE " : "", columns, isPartial ? " for some of the rows" : "");
            auto key = _schema.Key(definition);
            definitions.emplace(std::move(key), std::move(definition));
        }

        [[nodiscard]] Definitions DeclaredIndexes(std::vector<SqlCreateIndexPlan> const& indexes,
                                                  std::vector<SqlColumnDeclaration> const& columns,
                                                  std::vector<std::string> const& primaryKey) const
        {
            auto definitions = Definitions {};
            for (auto const& column: columns)
                if (column.primaryKey == SqlPrimaryKeyType::NONE && (column.index || column.unique))
                    AddIndex(definitions, column.name, column.unique, /*isPartial=*/false);
            for (auto const& index: indexes)
            {
                if (_schema.Key(index.tableName) != _schema.Key(_declaredName.table)
                    || _schema.Key(index.schemaName) != _schema.Key(_declaredName.schema))
                    continue;
                auto const columnNames = Joined(index.columns);
                auto const isPartial = !index.whereExpression.empty();
                // SqlSchema reports no index on the columns of the primary key.
                if (isPartial || _schema.Key(columnNames) != _schema.Key(Joined(primaryKey)))
                    AddIndex(definitions, columnNames, index.unique, isPartial);
            }
            return definitions;
        }

        [[nodiscard]] Definitions LiveIndexes() const
        {
            auto definitions = Definitions {};
            for (auto const& index: _live.indexes)
            {
                auto columns = index.columns;
                for (auto& column: columns)
                    if (std::ranges::contains(index.descendingColumns, column))
                        column += " DESC";
                AddIndex(definitions, Joined(columns), index.isUnique, index.isPartial);
            }
            // The index of a UNIQUE constraint on one column is reported at the column alone.
            for (auto const& column: _live.columns)
                if (column.isUnique && !std::ranges::equal(_live.primaryKeys, std::array { column.name }))
                    AddIndex(definitions, column.name, /*isUnique=*/true, /*isPartial=*/false);
            return definitions;
        }

        [[nodiscard]] std::string ActionClause(std::string_view event, SqlForeignKeyAction action) const
        {
            switch (action)
            {
                case SqlForeignKeyAction::NoAction:
                    break;
                case SqlForeignKeyAction::Restrict:
                    return _formatter.SupportsForeignKeyRestrict() ? std::format(" ON {} RESTRICT", event) : std::string {};
                case SqlForeignKeyAction::Cascade:
                    return std::format(" ON {} CASCADE", event);
                case SqlForeignKeyAction::SetNull:
                    return std::format(" ON {} SET NULL", event);
                case SqlForeignKeyAction::SetDefault:
                    return std::format(" ON {} SET DEFAULT", event);
            }
            return {};
        }

        void AddForeignKey(Definitions& definitions, SqlCompositeForeignKeyConstraint const& foreignKey) const
        {
            // Both sides name the live table, so that a schema left out on one side makes no difference.
            auto const referencedSchema = UsedSchema(_formatter, foreignKey.referencedSchemaName);
            auto const* const referenced = _schema.LiveTable(referencedSchema, foreignKey.referencedTableName);
            auto const& schemaName = referenced ? referenced->schema : referencedSchema;
            auto const& tableName = referenced ? referenced->name : foreignKey.referencedTableName;
            auto definition =
                std::format("({}) -> {}{}({}){}{}",
                            Joined(foreignKey.columns),
                            schemaName.empty() || schemaName == _live.schema ? std::string {} : schemaName + ".",
                            tableName,
                            Joined(foreignKey.referencedColumns),
                            ActionClause("DELETE", foreignKey.onDelete),
                            ActionClause("UPDATE", foreignKey.onUpdate));
            auto key = _schema.Key(definition);
            definitions.emplace(std::move(key), std::move(definition));
        }

        [[nodiscard]] Definitions DeclaredForeignKeys(
            std::vector<SqlColumnDeclaration> const& columns,
            std::vector<SqlCompositeForeignKeyConstraint> const& compositeForeignKeys) const
        {
            auto definitions = Definitions {};
            auto const add = [&](SqlCompositeForeignKeyConstraint foreignKey) {
                if (foreignKey.referencedSchemaName.empty())
                    foreignKey.referencedSchemaName = _declaredName.schema;
                AddForeignKey(definitions, foreignKey);
            };
            for (auto const& column: columns)
                if (column.foreignKey)
                    add({ .columns = { column.name },
                          .referencedTableName = column.foreignKey->tableName,
                          .referencedColumns = { column.foreignKey->columnName },
                          .onDelete = column.foreignKey->onDelete,
                          .onUpdate = column.foreignKey->onUpdate,
                          .referencedSchemaName = column.foreignKey->schemaName });
            std::ranges::for_each(compositeForeignKeys, add);
            return definitions;
        }

        [[nodiscard]] Definitions LiveForeignKeys() const
        {
            auto definitions = Definitions {};
            for (auto const& foreignKey: _live.foreignKeys)
                AddForeignKey(definitions,
                              { .columns = foreignKey.foreignKey.columns,
                                .referencedTableName = foreignKey.primaryKey.table.table,
                                .referencedColumns = foreignKey.primaryKey.columns,
                                .onDelete = foreignKey.onDelete,
                                .onUpdate = foreignKey.onUpdate,
                                .referencedSchemaName = foreignKey.primaryKey.table.schema });
            return definitions;
        }

        Comparison& _result;
        LiveSchemaIndex const& _schema;
        SqlQueryFormatter const& _formatter;
        SqlSchema::FullyQualifiedTableName const& _declaredName;
        SqlSchema::Table const& _live;
    };
} // namespace

Comparison CompareSchema(Fold const& fold,
                         SqlSchema::TableList const& liveTables,
                         LiveSchemaIndex const& schema,
                         SqlQueryFormatter const& formatter)
{
    auto result = Comparison {};
    auto declaredTables = std::set<SqlSchema::Table const*> {};
    auto usedSchemas = std::set<std::string> {};
    for (auto const& name: schema.ResolutionSchemas())
        usedSchemas.insert(schema.Key(name));

    for (auto const& declared: fold.creationOrder)
    {
        auto const resolution = schema.Resolve(UsedSchema(formatter, declared.schema), declared.table);
        if (!resolution.ambiguous.empty())
            throw std::runtime_error(schema.AmbiguityMessage(declared.table, resolution.ambiguous));
        if (!declared.schema.empty())
            usedSchemas.insert(schema.Key(declared.schema));
        if (!resolution.table)
        {
            result.differences.push_back(Difference {
                .kind = Difference::Kind::OnlyInMigrations,
                .part = Difference::Part::Table,
                .table = declared,
            });
            continue;
        }
        declaredTables.insert(resolution.table);
        usedSchemas.insert(schema.Key(resolution.table->schema));
        TableComparer { result, schema, formatter, declared, *resolution.table }.Run(fold);
    }

    auto ignoredSchemas = std::set<std::string> {};
    for (auto const& table: liveTables)
    {
        if (declaredTables.contains(&table))
            continue;
        if (formatter.SupportsSchemas() && !usedSchemas.contains(schema.Key(table.schema)))
        {
            ignoredSchemas.insert(table.schema);
            continue;
        }
        result.differences.push_back(Difference {
            .kind = Difference::Kind::OnlyInDatabase,
            .part = Difference::Part::Table,
            .table = { .catalog = {}, .schema = table.schema, .table = table.name },
        });
    }
    result.ignoredSchemas.assign(ignoredSchemas.begin(), ignoredSchemas.end());
    return result;
}

} // namespace Lightweight::detail
