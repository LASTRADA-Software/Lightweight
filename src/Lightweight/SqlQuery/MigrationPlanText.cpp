// SPDX-License-Identifier: Apache-2.0

#include "../DataBinder/UnicodeConverter.hpp"
#include "MigrationPlanText.hpp"

#include <concepts>
#include <format>
#include <iterator>
#include <string_view>
#include <type_traits>
#include <utility>

namespace Lightweight::detail
{

namespace
{

    // The names below end up in stored checksums, so they are spelled out here instead of being taken from the
    // enumerators, and must not change.

    std::string_view NameOf(SqlPrimaryKeyType type)
    {
        switch (type)
        {
            case SqlPrimaryKeyType::NONE:
                return "none";
            case SqlPrimaryKeyType::MANUAL:
                return "manual";
            case SqlPrimaryKeyType::AUTO_INCREMENT:
                return "auto-increment";
            case SqlPrimaryKeyType::GUID:
                return "guid";
        }
        std::unreachable();
    }

    std::string_view NameOf(SqlForeignKeyAction action)
    {
        switch (action)
        {
            case SqlForeignKeyAction::NoAction:
                return "no-action";
            case SqlForeignKeyAction::Restrict:
                return "restrict";
            case SqlForeignKeyAction::Cascade:
                return "cascade";
            case SqlForeignKeyAction::SetNull:
                return "set-null";
            case SqlForeignKeyAction::SetDefault:
                return "set-default";
        }
        std::unreachable();
    }

    /// Appends steps to a text. An object is `name{...}` and a value `name=<length>:<bytes>;`; the length keeps values
    /// that contain such characters themselves unambiguous.
    ///
    /// Each step is taken apart with a structured binding, so that a member added to it later does not compile until it
    /// is written here too.
    class MigrationStepWriter
    {
      public:
        void Write(SqlMigrationPlanElement const& element)
        {
            std::visit([this](auto const& step) { WriteStep(step); }, element);
        }

        [[nodiscard]] std::string TakeText() &&
        {
            return std::move(_text);
        }

      private:
        // {{{ Building blocks
        void Open(std::string_view name)
        {
            _text += name;
            _text += '{';
        }

        void Close()
        {
            _text += '}';
        }

        void Value(std::string_view name, std::string_view value)
        {
            std::format_to(std::back_inserter(_text), "{}={}:", name, value.size());
            _text += value;
            _text += ';';
        }

        void Number(std::string_view name, std::integral auto value)
        {
            Value(name, std::to_string(value));
        }

        void OptionalValue(std::string_view name, std::string_view value)
        {
            if (!value.empty())
                Value(name, value);
        }

        void Flag(std::string_view name, bool value)
        {
            if (value)
                Value(name, "true");
        }

        void Names(std::string_view name, std::span<std::string const> values)
        {
            Open(name);
            for (auto const& value: values)
                Value("name", value);
            Close();
        }

        void Action(std::string_view name, SqlForeignKeyAction action)
        {
            if (action != SqlForeignKeyAction::NoAction)
                Value(name, NameOf(action));
        }
        // }}}

        // {{{ Column types
        template <typename T>
            requires std::is_empty_v<T>
        void PlainType(T const& /*type*/, std::string_view name)
        {
            Open(name);
            Close();
        }

        void SizedType(std::string_view name, std::size_t size, bool legacyLob = false, bool rowVersion = false)
        {
            Open(name);
            Number("size", size);
            Flag("legacy-lob", legacyLob);
            Flag("row-version", rowVersion);
            Close();
        }

        void WriteType(SqlColumnTypeDefinitions::Bigint const& type)
        {
            PlainType(type, "bigint");
        }

        void WriteType(SqlColumnTypeDefinitions::Binary const& type)
        {
            auto const& [size] = type;
            SizedType("binary", size);
        }

        void WriteType(SqlColumnTypeDefinitions::Bool const& type)
        {
            PlainType(type, "bool");
        }

        void WriteType(SqlColumnTypeDefinitions::Char const& type)
        {
            auto const& [size] = type;
            SizedType("char", size);
        }

        void WriteType(SqlColumnTypeDefinitions::Date const& type)
        {
            PlainType(type, "date");
        }

        void WriteType(SqlColumnTypeDefinitions::DateTime const& type)
        {
            PlainType(type, "datetime");
        }

        void WriteType(SqlColumnTypeDefinitions::Decimal const& type)
        {
            auto const& [precision, scale] = type;
            Open("decimal");
            Number("precision", precision);
            Number("scale", scale);
            Close();
        }

        void WriteType(SqlColumnTypeDefinitions::Guid const& type)
        {
            PlainType(type, "guid");
        }

        void WriteType(SqlColumnTypeDefinitions::Integer const& type)
        {
            PlainType(type, "integer");
        }

        void WriteType(SqlColumnTypeDefinitions::NChar const& type)
        {
            auto const& [size] = type;
            SizedType("nchar", size);
        }

        void WriteType(SqlColumnTypeDefinitions::NVarchar const& type)
        {
            auto const& [size, legacyLob] = type;
            SizedType("nvarchar", size, legacyLob);
        }

        void WriteType(SqlColumnTypeDefinitions::Real const& type)
        {
            auto const& [precision] = type;
            Open("real");
            Number("precision", precision);
            Close();
        }

        void WriteType(SqlColumnTypeDefinitions::Tinyint const& type)
        {
            PlainType(type, "tinyint");
        }

        void WriteType(SqlColumnTypeDefinitions::Smallint const& type)
        {
            PlainType(type, "smallint");
        }

        void WriteType(SqlColumnTypeDefinitions::Text const& type)
        {
            auto const& [size] = type;
            SizedType("text", size);
        }

        void WriteType(SqlColumnTypeDefinitions::Time const& type)
        {
            PlainType(type, "time");
        }

        void WriteType(SqlColumnTypeDefinitions::Timestamp const& type)
        {
            auto const& [fractionDigits, withTimeZone] = type;
            Open("timestamp");
            if (fractionDigits)
                Number("fraction-digits", *fractionDigits);
            Flag("with-time-zone", withTimeZone);
            Close();
        }

        void WriteType(SqlColumnTypeDefinitions::VarBinary const& type)
        {
            auto const& [size, legacyLob, rowVersion] = type;
            SizedType("varbinary", size, legacyLob, rowVersion);
        }

        void WriteType(SqlColumnTypeDefinitions::Varchar const& type)
        {
            auto const& [size, legacyLob] = type;
            SizedType("varchar", size, legacyLob);
        }

        void Type(SqlColumnTypeDefinition const& definition)
        {
            Open("type");
            std::visit([this](auto const& type) { WriteType(type); }, definition);
            Close();
        }
        // }}}

        // {{{ Values
        /// Writes what a value holds, not which C++ type holds it: the width of an integer and the encoding of a text
        /// do not matter to the database, and may differ between platforms.
        void Data(SqlVariant const& value)
        {
            // clang-format off
            std::visit(overloaded {
                [&](SqlNullType) { Value("null", {}); },
                [&](SqlGuid const& v) { Value("guid", std::format("{}", v)); },
                [&](bool v) { Value("bool", v ? "true" : "false"); },
                [&]<std::integral T>(T v) { Number("integer", v); },
                [&]<std::floating_point T>(T v) { Value("real", std::format("{}", v)); },
                [&](std::string_view v) { Value("text", v); },
                [&](std::string const& v) { Value("text", v); },
                [&](std::u16string_view v) { WideText(v); },
                [&](std::u16string const& v) { WideText(v); },
                [&](SqlText const& v) { Value("text", v.value); },
                [&](SqlDynamicNumeric const& v) { Value("decimal", v.ToString()); },
                [&](SqlBinary const& v) { Binary(v); },
                [&](SqlDate const& v) { Value("date", std::format("{}", v)); },
                [&](SqlTime const& v) { Value("time", std::format("{}", v)); },
                [&](SqlDateTime const& v) { Value("datetime", std::format("{}", v)); }
            }, value.value);
            // clang-format on
        }

        void WideText(std::u16string_view value)
        {
            auto const utf8 = ToUtf8(value);
            Value("text", std::string(utf8.begin(), utf8.end()));
        }

        void Binary(SqlBinary const& value)
        {
            Value("binary", std::string(value.begin(), value.end()));
        }

        void Assignments(std::string_view name, std::span<std::pair<std::string, SqlVariant> const> assignments)
        {
            Open(name);
            for (auto const& [column, value]: assignments)
            {
                Value("column", column);
                Data(value);
            }
            Close();
        }
        // }}}

        // {{{ Columns and keys
        void ForeignKey(SqlForeignKeyReferenceDefinition const& reference)
        {
            auto const& [tableName, columnName, onDelete, onUpdate, schemaName] = reference;
            Open("references");
            OptionalValue("schema", schemaName);
            Value("table", tableName);
            Value("column", columnName);
            Action("on-delete", onDelete);
            Action("on-update", onUpdate);
            Close();
        }

        void Identity(SqlIdentityDefinition const& identity)
        {
            auto const& [start, increment, generatedAlways] = identity;
            Open("identity");
            Number("start", start);
            Number("increment", increment);
            Flag("always", generatedAlways);
            Close();
        }

        void Column(SqlColumnDeclaration const& column)
        {
            auto const& [name,
                         type,
                         primaryKey,
                         foreignKey,
                         required,
                         unique,
                         defaultValue,
                         index,
                         primaryKeyIndex,
                         identity,
                         collation] = column;
            Open("column");
            Value("name", name);
            Type(type);
            if (primaryKey != SqlPrimaryKeyType::NONE)
                Value("primary-key", NameOf(primaryKey));
            if (foreignKey)
                ForeignKey(*foreignKey);
            Flag("required", required);
            Flag("unique", unique);
            OptionalValue("default", defaultValue);
            Flag("index", index);
            if (primaryKeyIndex != 0)
                Number("primary-key-index", primaryKeyIndex);
            if (identity)
                Identity(*identity);
            OptionalValue("collation", collation);
            Close();
        }

        void CompositeForeignKey(SqlCompositeForeignKeyConstraint const& key)
        {
            auto const& [columns,
                         referencedTableName,
                         referencedColumns,
                         onDelete,
                         onUpdate,
                         constraintName,
                         referencedSchemaName] = key;
            Open("foreign-key");
            OptionalValue("name", constraintName);
            Names("columns", columns);
            OptionalValue("schema", referencedSchemaName);
            Value("table", referencedTableName);
            Names("referenced-columns", referencedColumns);
            Action("on-delete", onDelete);
            Action("on-update", onUpdate);
            Close();
        }
        // }}}

        // {{{ ALTER TABLE commands
        void AddedColumn(std::string_view command,
                         std::string_view columnName,
                         SqlColumnTypeDefinition const& type,
                         SqlNullable nullable)
        {
            Open(command);
            Value("column", columnName);
            Type(type);
            Flag("not-null", nullable == SqlNullable::NotNull);
            Close();
        }

        void DroppedColumn(std::string_view command, std::string_view columnName)
        {
            Open(command);
            Value("column", columnName);
            Close();
        }

        /// The column that an index or foreign key is on, and the name of the object if the step gives one.
        void ObjectOnColumn(std::string_view columnName, std::string_view objectName)
        {
            Value("column", columnName);
            OptionalValue("name", objectName);
        }

        void WriteCommand(SqlAlterTableCommands::RenameTable const& command)
        {
            auto const& [newTableName] = command;
            Open("rename-table");
            Value("to", newTableName);
            Close();
        }

        void WriteCommand(SqlAlterTableCommands::AddColumn const& command)
        {
            auto const& [columnName, columnType, nullable] = command;
            AddedColumn("add-column", columnName, columnType, nullable);
        }

        void WriteCommand(SqlAlterTableCommands::AddColumnIfNotExists const& command)
        {
            auto const& [columnName, columnType, nullable] = command;
            AddedColumn("add-column-if-not-exists", columnName, columnType, nullable);
        }

        void WriteCommand(SqlAlterTableCommands::AlterColumn const& command)
        {
            auto const& [columnName, columnType, nullable] = command;
            AddedColumn("alter-column", columnName, columnType, nullable);
        }

        void WriteCommand(SqlAlterTableCommands::AddIndex const& command)
        {
            auto const& [columnName, unique] = command;
            Open("add-index");
            Value("column", columnName);
            Flag("unique", unique);
            Close();
        }

        void WriteCommand(SqlAlterTableCommands::RenameColumn const& command)
        {
            auto const& [oldColumnName, newColumnName] = command;
            Open("rename-column");
            Value("from", oldColumnName);
            Value("to", newColumnName);
            Close();
        }

        void WriteCommand(SqlAlterTableCommands::DropColumn const& command)
        {
            auto const& [columnName] = command;
            DroppedColumn("drop-column", columnName);
        }

        void WriteCommand(SqlAlterTableCommands::DropColumnIfExists const& command)
        {
            auto const& [columnName] = command;
            DroppedColumn("drop-column-if-exists", columnName);
        }

        void WriteCommand(SqlAlterTableCommands::DropIndex const& command)
        {
            auto const& [columnName, indexName] = command;
            Open("drop-index");
            ObjectOnColumn(columnName, indexName);
            Close();
        }

        void WriteCommand(SqlAlterTableCommands::DropIndexIfExists const& command)
        {
            auto const& [columnName, indexName] = command;
            Open("drop-index-if-exists");
            ObjectOnColumn(columnName, indexName);
            Close();
        }

        void WriteCommand(SqlAlterTableCommands::AddForeignKey const& command)
        {
            auto const& [columnName, referencedColumn, constraintName] = command;
            Open("add-foreign-key");
            OptionalValue("name", constraintName);
            Value("column", columnName);
            ForeignKey(referencedColumn);
            Close();
        }

        void WriteCommand(SqlAlterTableCommands::AddCompositeForeignKey const& command)
        {
            auto const& [columns,
                         referencedTableName,
                         referencedColumns,
                         referencedSchemaName,
                         onDelete,
                         onUpdate,
                         constraintName] = command;
            Open("add-composite-foreign-key");
            CompositeForeignKey({ .columns = columns,
                                  .referencedTableName = referencedTableName,
                                  .referencedColumns = referencedColumns,
                                  .onDelete = onDelete,
                                  .onUpdate = onUpdate,
                                  .constraintName = constraintName,
                                  .referencedSchemaName = referencedSchemaName });
            Close();
        }

        void WriteCommand(SqlAlterTableCommands::DropForeignKey const& command)
        {
            auto const& [columnName, constraintName] = command;
            Open("drop-foreign-key");
            ObjectOnColumn(columnName, constraintName);
            Close();
        }
        // }}}

        // {{{ Steps
        void Table(std::string_view schemaName, std::string_view tableName)
        {
            OptionalValue("schema", schemaName);
            Value("table", tableName);
        }

        void Condition(std::string_view column, std::string_view op, SqlVariant const& value, std::string_view expression)
        {
            if (!column.empty())
            {
                Open("where");
                Value("column", column);
                Value("operator", op);
                Data(value);
                Close();
            }
            OptionalValue("where-expression", expression);
        }

        void WriteStep(SqlCreateTablePlan const& step)
        {
            auto const& [schemaName, tableName, columns, foreignKeys, ifNotExists] = step;
            Open("create-table");
            Table(schemaName, tableName);
            for (auto const& column: columns)
                Column(column);
            for (auto const& key: foreignKeys)
                CompositeForeignKey(key);
            Flag("if-not-exists", ifNotExists);
            Close();
        }

        void WriteStep(SqlAlterTablePlan const& step)
        {
            auto const& [schemaName, tableName, commands] = step;
            Open("alter-table");
            Table(schemaName, tableName);
            for (auto const& command: commands)
                std::visit([this](auto const& alternative) { WriteCommand(alternative); }, command);
            Close();
        }

        void WriteStep(SqlDropTablePlan const& step)
        {
            auto const& [schemaName, tableName, ifExists, cascade] = step;
            Open("drop-table");
            Table(schemaName, tableName);
            Flag("if-exists", ifExists);
            Flag("cascade", cascade);
            Close();
        }

        void WriteStep(SqlCreateIndexPlan const& step)
        {
            auto const& [schemaName, indexName, tableName, columns, unique, ifNotExists, whereExpression] = step;
            Open("create-index");
            Value("name", indexName);
            Table(schemaName, tableName);
            Names("columns", columns);
            Flag("unique", unique);
            Flag("if-not-exists", ifNotExists);
            OptionalValue("where-expression", whereExpression);
            Close();
        }

        void WriteStep(SqlRawSqlPlan const& step)
        {
            auto const& [sql] = step;
            Open("raw-sql");
            Value("sql", sql);
            Close();
        }

        void WriteStep(SqlInsertDataPlan const& step)
        {
            auto const& [schemaName, tableName, columns, keyColumns] = step;
            Open("insert");
            Table(schemaName, tableName);
            Assignments("values", columns);
            if (!keyColumns.empty())
                Names("if-not-exists", keyColumns);
            Close();
        }

        void WriteStep(SqlUpdateDataPlan const& step)
        {
            auto const& [schemaName,
                         tableName,
                         setColumns,
                         setExpressions,
                         whereColumn,
                         whereOp,
                         whereValue,
                         whereExpression,
                         furtherConditions] = step;
            Open("update");
            Table(schemaName, tableName);
            Assignments("set", setColumns);
            for (auto const& [column, expression]: setExpressions)
            {
                Open("set-expression");
                Value("column", column);
                Value("expression", expression);
                Close();
            }
            Condition(whereColumn, whereOp, whereValue, whereExpression);
            for (auto const& [column, op, value]: furtherConditions)
                Condition(column, op, value, {});
            Close();
        }

        void WriteStep(SqlDeleteDataPlan const& step)
        {
            auto const& [schemaName, tableName, whereColumn, whereOp, whereValue, whereExpression, furtherConditions] = step;
            Open("delete");
            Table(schemaName, tableName);
            Condition(whereColumn, whereOp, whereValue, whereExpression);
            for (auto const& [column, op, value]: furtherConditions)
                Condition(column, op, value, {});
            Close();
        }
        // }}}

        std::string _text;
    };

} // namespace

std::string DescribeMigrationSteps(std::span<SqlMigrationPlanElement const> steps)
{
    auto writer = MigrationStepWriter {};
    for (auto const& step: steps)
        writer.Write(step);
    return std::move(writer).TakeText();
}

} // namespace Lightweight::detail
