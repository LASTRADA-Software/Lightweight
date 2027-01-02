// SPDX-License-Identifier: Apache-2.0

#include "AsciiCase.hpp"
#include "ColumnDefaults.hpp"
#include "SchemaChangeSteps.hpp"
#include "SchemaComparison.hpp"
#include "Utils.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <functional>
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

    /// The definition of an index or foreign key.
    struct Definition
    {
        /// The definition, as it is shown.
        std::string text;
        /// Adds the migration step for a definition that only one side has: a declared one is dropped, a live one created.
        std::function<void()> addStep;
    };

    /// The definitions of the indexes or foreign keys of a table, by the form they are matched under.
    using Definitions = std::map<std::string, Definition>;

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

    /// Writes a decimal number with @p scale digits after the point, rounded half away from zero, and without the zeros at
    /// its end and its start.
    /// @param number The number.
    /// @param scale How many digits after the point count.
    /// @return The number; nothing if it has another form, such as an exponent.
    std::optional<std::string> RoundedDecimal(std::string_view number, std::size_t scale)
    {
        auto const isNegative = number.starts_with('-');
        if (isNegative || number.starts_with('+'))
            number.remove_prefix(1);
        auto const point = std::min(number.find('.'), number.size());
        auto digits = std::string { number.substr(0, point) };
        auto fraction = std::string { number.substr(std::min(point + 1, number.size())) };
        auto const isDigit = [](char c) {
            return c >= '0' && c <= '9';
        };
        if (digits.size() + fraction.size() == 0 || !std::ranges::all_of(digits, isDigit)
            || !std::ranges::all_of(fraction, isDigit))
            return std::nullopt;

        auto const roundsUp = fraction.size() > scale && fraction[scale] >= '5';
        fraction.resize(scale, '0');
        digits = std::format("0{}{}", digits, fraction);
        if (roundsUp)
        {
            auto const lastOther = digits.find_last_not_of('9'); // There is one: the zero in front.
            ++digits[lastOther];
            std::ranges::fill(digits | std::views::drop(lastOther + 1), '0');
        }

        auto const split = digits.size() - scale;
        auto whole = digits.substr(std::min(digits.find_first_not_of('0'), split), std::string::npos);
        whole.resize(whole.size() - scale);
        auto rest = digits.substr(split);
        rest.resize(rest.find_last_not_of('0') + 1); // npos + 1 is 0
        if (whole.empty())
            whole = "0";
        auto const isZero = whole == "0" && rest.empty();
        return std::format("{}{}{}{}", isNegative && !isZero ? "-" : "", whole, rest.empty() ? "" : ".", rest);
    }

    /// Writes a number the way the type of its column holds it. PostgreSQL converts a default when the type changes:
    /// `1.50` is then `1.5000` in a column with more decimals, and `2` in an integer column.
    /// @param type The type of the column, a numeric one.
    /// @param number The number.
    /// @return The number; as it is where it has another form.
    std::string ComparableNumber(SqlColumnTypeDefinition const& type, std::string_view number)
    {
        if (std::holds_alternative<SqlColumnTypeDefinitions::Real>(type))
        {
            auto const value = ParseFloat<double>(number.data(), number.data() + number.size());
            return value ? std::format("{}", *value) : std::string { number };
        }
        auto const* const decimal = std::get_if<SqlColumnTypeDefinitions::Decimal>(&type);
        auto scale = decimal ? decimal->scale : std::size_t { 0 };
        if (decimal && decimal->precision == 0)
            scale = number.size(); // A PostgreSQL NUMERIC without a precision keeps every digit.
        return RoundedDecimal(number, scale).value_or(std::string { number });
    }

    /// Brings a default into the form it is compared in: the catalogs add parentheses and casts, and PostgreSQL reports
    /// a negative number as `'-1'::integer` and, after a change of the type, a value of the new one.
    std::string ComparableDefault(SqlQueryFormatter const& formatter,
                                  SqlColumnTypeDefinition const& type,
                                  std::string_view expression)
    {
        auto value = TranslateColumnDefault(formatter, type, expression);
        if (SqlQueryFormatter::IsNumericType(type) && value.size() > 2 && value.starts_with('\'') && value.ends_with('\''))
            value = value.substr(1, value.size() - 2);
        // Without a text in it, neither case nor spaces count, and the case of a UUID never does.
        if (!value.contains('\''))
            value = WithoutSpaces(ToAsciiLower(value));
        else if (std::holds_alternative<SqlColumnTypeDefinitions::Guid>(type))
            value = ToAsciiLower(value);
        if (SqlQueryFormatter::IsNumericType(type))
            return ComparableNumber(type, value);
        return CanonicalTemporalLiteral(type, value).value_or(value);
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
                      SchemaChangeSteps& steps,
                      LiveSchemaIndex const& schema,
                      SqlQueryFormatter const& formatter,
                      SqlSchema::FullyQualifiedTableName const& declaredName,
                      SqlSchema::Table const& live):
            _result { result },
            _steps { steps },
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
            {
                Add(Difference::Part::PrimaryKey, {}, Parenthesized(primaryKey), Parenthesized(_live.primaryKeys));
                _steps.ByHand(_declaredName,
                              _live.primaryKeys.empty()
                                  ? std::string { "the primary key is gone" }
                                  : std::format("the primary key is now {}", Parenthesized(_live.primaryKeys)));
            }
            CompareDefinitions(
                Difference::Part::Index, DeclaredIndexes(fold.indexes, columns, primaryKey), LiveIndexes(columns));
            CompareDefinitions(Difference::Part::ForeignKey,
                               DeclaredForeignKeys(columns, declared.compositeForeignKeys),
                               LiveForeignKeys(columns));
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
            {
                if (existing.contains(key))
                    continue;
                Add(part, {}, definition.text, {});
                definition.addStep();
            }
            for (auto const& [key, definition]: existing)
            {
                if (declared.contains(key))
                    continue;
                Add(part, {}, {}, definition.text);
                definition.addStep();
            }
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
            auto matched = std::set<SqlSchema::Column const*> {};
            for (auto const& column: columns)
            {
                auto const declared = ShapeOf(column);
                auto const* const live = _schema.LiveColumn(_live, column.name);
                if (!live)
                {
                    Add(Difference::Part::Column, column.name, Describe(declared), {});
                    _steps.DropColumn(_declaredName, column.name);
                    continue;
                }
                matched.insert(live);
                auto const existing = ShapeOf(*live);
                auto const sameType =
                    _formatter.IsSameColumnType(declared.type, live->type, live->dialectDependantTypeString)
                    && declared.isRequired == existing.isRequired;
                auto const sameCounting = declared.countsUp == existing.countsUp;
                auto const sameDefault = ComparableDefault(_formatter, column.type, declared.defaultValue)
                                         == ComparableDefault(_formatter, column.type, existing.defaultValue);
                if (sameType && sameCounting && sameDefault)
                    continue;
                Add(Difference::Part::Column, live->name, Describe(declared), Describe(existing));
                if (!sameType)
                    _steps.AlterColumn(_declaredName, column.name, *live);
                if (!sameCounting)
                    _steps.ByHand(_declaredName,
                                  std::format("the column {} {} itself up",
                                              column.name,
                                              existing.countsUp ? "now counts" : "no longer counts"));
                if (!sameDefault)
                    _steps.ByHand(
                        _declaredName,
                        existing.defaultValue.empty()
                            ? std::format("the default of the column {} is gone", column.name)
                            : std::format("the default of the column {} is now {}", column.name, existing.defaultValue));
            }
            for (auto const& live: _live.columns)
            {
                if (matched.contains(&live))
                    continue;
                Add(Difference::Part::Column, live.name, {}, Describe(ShapeOf(live)));
                _steps.AddColumn(_declaredName, live);
            }
        }

        /// The live @p names as the migrations spell them; a name they do not declare stays as it is.
        [[nodiscard]] std::vector<std::string> DeclaredSpelling(std::vector<SqlColumnDeclaration> const& columns,
                                                                std::vector<std::string> names) const
        {
            for (auto& name: names)
                if (auto const it = std::ranges::find_if(
                        columns, [&](auto const& column) { return _schema.Key(column.name) == _schema.Key(name); });
                    it != columns.end())
                    name = it->name;
            return names;
        }

        void AddIndex(Definitions& definitions,
                      std::string const& columns,
                      bool isUnique,
                      bool isPartial,
                      std::string_view peculiarity,
                      std::function<void()> addStep) const
        {
            auto text = std::format("{}({}){}{}{}",
                                    isUnique ? "UNIQUE " : "",
                                    columns,
                                    isPartial ? " for some of the rows" : "",
                                    peculiarity.empty() ? "" : ", which ",
                                    peculiarity);
            auto key = _schema.Key(text);
            definitions.emplace(std::move(key), Definition { .text = std::move(text), .addStep = std::move(addStep) });
        }

        void AddDeclaredIndex(Definitions& definitions, SqlCreateIndexPlan const& index) const
        {
            AddIndex(definitions, Joined(index.columns), index.unique, !index.whereExpression.empty(), {}, [this, index] {
                _steps.DropIndex(_declaredName, index);
            });
        }

        [[nodiscard]] Definitions DeclaredIndexes(std::vector<SqlCreateIndexPlan> const& indexes,
                                                  std::vector<SqlColumnDeclaration> const& columns,
                                                  std::vector<std::string> const& primaryKey) const
        {
            auto definitions = Definitions {};
            for (auto const& column: columns)
                if (column.primaryKey == SqlPrimaryKeyType::NONE && (column.index || column.unique))
                    AddDeclaredIndex(definitions,
                                     { .schemaName = _declaredName.schema,
                                       .indexName = column.index ? SqlQueryFormatter::IndexName(_declaredName.schema,
                                                                                                _declaredName.table,
                                                                                                column.name)
                                                                 : std::string {},
                                       .tableName = _declaredName.table,
                                       .columns = { column.name },
                                       .unique = column.unique });
            for (auto const& index: indexes)
            {
                if (_schema.Key(index.tableName) != _schema.Key(_declaredName.table)
                    || _schema.Key(index.schemaName) != _schema.Key(_declaredName.schema))
                    continue;
                // SqlSchema reports no index on the columns of the primary key.
                if (!index.whereExpression.empty() || _schema.Key(Joined(index.columns)) != _schema.Key(Joined(primaryKey)))
                    AddDeclaredIndex(definitions, index);
            }
            return definitions;
        }

        [[nodiscard]] Definitions LiveIndexes(std::vector<SqlColumnDeclaration> const& declaredColumns) const
        {
            auto definitions = Definitions {};
            auto const add = [&](SqlSchema::IndexDefinition index) {
                auto columns = index.columns;
                for (auto& column: columns)
                    if (std::ranges::contains(index.descendingColumns, column))
                        column += " DESC";
                index.columns = DeclaredSpelling(declaredColumns, std::move(index.columns));
                AddIndex(definitions, Joined(columns), index.isUnique, index.isPartial, index.peculiarity, [this, index] {
                    _steps.CreateIndex(_declaredName, index);
                });
            };
            std::ranges::for_each(_live.indexes, add);
            // The index of a UNIQUE constraint on one column is reported at the column alone.
            for (auto const& column: _live.columns)
                if (column.isUnique && !std::ranges::equal(_live.primaryKeys, std::array { column.name }))
                    add({ .name = {}, .columns = { column.name }, .isUnique = true });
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

        void AddForeignKey(Definitions& definitions,
                           SqlCompositeForeignKeyConstraint const& foreignKey,
                           std::function<void()> addStep) const
        {
            // Both sides name the live table, so that a schema left out on one side makes no difference.
            auto const referencedSchema = UsedSchema(_formatter, foreignKey.referencedSchemaName);
            auto const* const referenced = _schema.LiveTable(referencedSchema, foreignKey.referencedTableName);
            auto const& schemaName = referenced ? referenced->schema : referencedSchema;
            auto const& tableName = referenced ? referenced->name : foreignKey.referencedTableName;
            auto text = std::format("({}) -> {}{}({}){}{}",
                                    Joined(foreignKey.columns),
                                    schemaName.empty() || schemaName == _live.schema ? std::string {} : schemaName + ".",
                                    tableName,
                                    Joined(foreignKey.referencedColumns),
                                    ActionClause("DELETE", foreignKey.onDelete),
                                    ActionClause("UPDATE", foreignKey.onUpdate));
            auto key = _schema.Key(text);
            definitions.emplace(std::move(key), Definition { .text = std::move(text), .addStep = std::move(addStep) });
        }

        [[nodiscard]] Definitions DeclaredForeignKeys(
            std::vector<SqlColumnDeclaration> const& columns,
            std::vector<SqlCompositeForeignKeyConstraint> const& compositeForeignKeys) const
        {
            auto definitions = Definitions {};
            auto const add = [&](SqlCompositeForeignKeyConstraint foreignKey) {
                if (foreignKey.referencedSchemaName.empty())
                    foreignKey.referencedSchemaName = _declaredName.schema;
                AddForeignKey(
                    definitions, foreignKey, [this, foreignKey] { _steps.DropForeignKey(_declaredName, foreignKey); });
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

        [[nodiscard]] Definitions LiveForeignKeys(std::vector<SqlColumnDeclaration> const& declaredColumns) const
        {
            auto definitions = Definitions {};
            for (auto const& foreignKey: _live.foreignKeys)
                AddForeignKey(
                    definitions,
                    { .columns = foreignKey.foreignKey.columns,
                      .referencedTableName = foreignKey.primaryKey.table.table,
                      .referencedColumns = foreignKey.primaryKey.columns,
                      .onDelete = foreignKey.onDelete,
                      .onUpdate = foreignKey.onUpdate,
                      .referencedSchemaName = foreignKey.primaryKey.table.schema },
                    [this, &foreignKey, columns = DeclaredSpelling(declaredColumns, foreignKey.foreignKey.columns)] {
                        _steps.AddForeignKey(_declaredName, columns, foreignKey);
                    });
            return definitions;
        }

        Comparison& _result;
        SchemaChangeSteps& _steps;
        LiveSchemaIndex const& _schema;
        SqlQueryFormatter const& _formatter;
        SqlSchema::FullyQualifiedTableName const& _declaredName;
        SqlSchema::Table const& _live;
    };
} // namespace

SqlMigration::MigrationManager::DatabaseChanges PlanSchemaChanges(Fold const& fold,
                                                                  SqlSchema::TableList const& liveTables,
                                                                  LiveSchemaIndex const& schema,
                                                                  SqlQueryFormatter const& formatter)
{
    auto changes = SqlMigration::MigrationManager::DatabaseChanges {};
    auto& result = changes.comparison;
    auto steps = SchemaChangeSteps { schema, formatter };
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
            steps.DropTable(declared);
            continue;
        }
        declaredTables.insert(resolution.table);
        steps.Match(declared, *resolution.table);
        usedSchemas.insert(schema.Key(resolution.table->schema));
        TableComparer { result, steps, schema, formatter, declared, *resolution.table }.Run(fold);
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
        steps.CreateTable(table);
    }
    result.ignoredSchemas.assign(ignoredSchemas.begin(), ignoredSchemas.end());
    std::move(steps).MoveInto(changes);
    return changes;
}

} // namespace Lightweight::detail
