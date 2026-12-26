// SPDX-License-Identifier: Apache-2.0

#include "ColumnDefaults.hpp"
#include "SchemaChangeSteps.hpp"

#include <algorithm>
#include <format>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace Lightweight::detail
{

namespace
{
    using TableName = SchemaChangeSteps::TableName;

    std::string Joined(std::vector<std::string> const& names)
    {
        auto text = std::string {};
        for (auto const& name: names)
            text += std::format("{}{}", text.empty() ? "" : ", ", name);
        return text;
    }

    std::string Qualified(TableName const& table)
    {
        return table.schema.empty() ? table.table : std::format("{}.{}", table.schema, table.table);
    }

    bool HasActions(SqlSchema::ForeignKeyConstraint const& foreignKey)
    {
        return foreignKey.onDelete != SqlForeignKeyAction::NoAction || foreignKey.onUpdate != SqlForeignKeyAction::NoAction;
    }

    std::string DescribeKey(std::vector<std::string> const& columns, SqlSchema::ForeignKeyConstraint const& foreignKey)
    {
        return std::format(
            "({}) -> {}({})", Joined(columns), foreignKey.primaryKey.table.table, Joined(foreignKey.primaryKey.columns));
    }

    bool IsWholeNumber(SqlColumnTypeDefinition const& type)
    {
        using namespace SqlColumnTypeDefinitions;
        return std::holds_alternative<Integer>(type) || std::holds_alternative<Bigint>(type);
    }

    /// Whether DropIndex, which names the column only, finds an index of this name.
    bool HasGeneratedName(std::string const& indexName)
    {
        return indexName.ends_with("_index");
    }
} // namespace

void SchemaChangeSteps::Alterations::Add(TableName const& table, SqlAlterTableCommand command)
{
    auto it = std::ranges::find_if(_plans, [&](SqlAlterTablePlan const& plan) {
        return plan.schemaName == table.schema && plan.tableName == table.table;
    });
    if (it == _plans.end())
        it = _plans.insert(it, { .schemaName = table.schema, .tableName = table.table, .commands = {} });
    it->commands.push_back(std::move(command));
}

bool SchemaChangeSteps::Alterations::Contains(TableName const& table) const
{
    return std::ranges::any_of(_plans, [&](SqlAlterTablePlan const& plan) {
        return plan.schemaName == table.schema && plan.tableName == table.table;
    });
}

void SchemaChangeSteps::Alterations::MoveInto(std::vector<SqlMigrationPlanElement>& steps)
{
    std::ranges::move(_plans, std::back_inserter(steps));
}

TableName SchemaChangeSteps::NameOf(SqlSchema::Table const& live) const
{
    if (auto const it = _declaredNames.find(&live); it != _declaredNames.end())
        return { .catalog = {}, .schema = it->second.schema, .table = it->second.table };
    // A migration leaves out the schema that unqualified names lead to.
    auto const& schemas = _schema.ResolutionSchemas();
    auto const isDefault =
        !_formatter.SupportsSchemas() || (!schemas.empty() && _schema.Key(schemas.front()) == _schema.Key(live.schema));
    return { .catalog = {}, .schema = isDefault ? std::string {} : live.schema, .table = live.name };
}

TableName SchemaChangeSteps::ReferencedTable(TableName const& table, SqlSchema::ForeignKeyConstraint const& foreignKey) const
{
    auto const& name = foreignKey.primaryKey.table;
    auto const* const live = _schema.LiveTable(_formatter.SupportsSchemas() ? name.schema : std::string {}, name.table);
    auto referenced = live ? NameOf(*live) : TableName { .catalog = {}, .schema = name.schema, .table = name.table };
    // Without a schema of its own, a reference leads to the schema of the table that has the key.
    if (referenced.schema == table.schema)
        referenced.schema.clear();
    else if (referenced.schema.empty())
        referenced.schema = name.schema;
    return referenced;
}

SqlColumnTypeDefinition SchemaChangeSteps::TypeOf(SqlSchema::Column const& live) const
{
    return _formatter.ExistingColumnDefinition(live.type, live.dialectDependantTypeString);
}

void SchemaChangeSteps::ByHand(TableName const& table, std::string_view what)
{
    _byHand.push_back(std::format("{}: {}", Qualified(table), what));
}

void SchemaChangeSteps::DropTable(TableName const& table)
{
    _dropped.push_back(table);
}

void SchemaChangeSteps::CreateTable(SqlSchema::Table const& live)
{
    _created.push_back(&live);
}

void SchemaChangeSteps::AddColumn(TableName const& table, SqlSchema::Column const& live)
{
    _addedColumns.Add(table,
                      SqlAlterTableCommands::AddColumn {
                          .columnName = live.name,
                          .columnType = TypeOf(live),
                          .nullable = live.isNullable ? SqlNullable::Null : SqlNullable::NotNull,
                      });
    if (live.isAutoIncrement)
        ByHand(table, std::format("the new column {} counts itself up", live.name));
    else if (!live.defaultValue.empty())
        ByHand(table, std::format("the new column {} has the default {}", live.name, live.defaultValue));
    if (!live.isNullable)
        ByHand(table,
               std::format("the new column {} is NOT NULL, which fails where the table has rows. For these, add it with "
                           "AddNotRequiredColumn, fill it with Update, and then make it required with AlterColumn",
                           live.name));
}

void SchemaChangeSteps::DropColumn(TableName const& table, std::string const& column)
{
    _droppedColumns.Add(table, SqlAlterTableCommands::DropColumn { .columnName = column });
    _droppedColumnNames.emplace(table, column);
}

void SchemaChangeSteps::AlterColumn(TableName const& table, std::string const& column, SqlSchema::Column const& live)
{
    _alteredColumns.Add(table,
                        SqlAlterTableCommands::AlterColumn {
                            .columnName = column,
                            .columnType = TypeOf(live),
                            .nullable = live.isNullable && !live.isPrimaryKey ? SqlNullable::Null : SqlNullable::NotNull,
                        });
}

void SchemaChangeSteps::CreateIndex(TableName const& table, SqlSchema::IndexDefinition const& index)
{
    if (index.isPartial || !index.descendingColumns.empty())
    {
        ByHand(table,
               std::format("the new index {} on ({}) {}",
                           index.name,
                           Joined(index.columns),
                           index.isPartial ? "covers some of the rows only; its condition is not known"
                                           : "has descending columns"));
        return;
    }
    // SQLite names the index of a constraint itself, and nobody else may use such a name.
    auto name = index.name.starts_with("sqlite_") ? std::string {} : index.name;
    if (name.empty())
    {
        name = "idx_" + table.table;
        for (auto const& column: index.columns)
            name += "_" + column;
    }
    _createdIndexes.emplace_back(SqlCreateIndexPlan {
        .schemaName = table.schema,
        .indexName = std::move(name),
        .tableName = table.table,
        .columns = index.columns,
        .unique = index.isUnique,
    });
}

void SchemaChangeSteps::DropIndex(TableName const& table, SqlCreateIndexPlan const& index)
{
    if (index.columns.size() == 1 && HasGeneratedName(index.indexName))
        _droppedIndexes.Add(table, SqlAlterTableCommands::DropIndex { .columnName = index.columns.front() });
    else
        _undroppableIndexes.emplace_back(table, index);
}

void SchemaChangeSteps::AddForeignKey(TableName const& table,
                                      std::vector<std::string> const& columns,
                                      SqlSchema::ForeignKeyConstraint const& foreignKey)
{
    auto const referenced = ReferencedTable(table, foreignKey);
    auto const& referencedColumns = foreignKey.primaryKey.columns;
    if (columns.size() == 1 && referencedColumns.size() == 1)
        _addedForeignKeys.Add(table,
                              SqlAlterTableCommands::AddForeignKey {
                                  .columnName = columns.front(),
                                  .referencedColumn = { .tableName = referenced.table,
                                                        .columnName = referencedColumns.front(),
                                                        .onDelete = foreignKey.onDelete,
                                                        .onUpdate = foreignKey.onUpdate,
                                                        .schemaName = referenced.schema },
                              });
    else if (HasActions(foreignKey) || !referenced.schema.empty())
        ByHand(table,
               std::format("the new foreign key {} has {}",
                           DescribeKey(columns, foreignKey),
                           HasActions(foreignKey) ? "ON DELETE or ON UPDATE actions"
                                                  : "its referenced table in another schema"));
    else
        _addedForeignKeys.Add(table,
                              SqlAlterTableCommands::AddCompositeForeignKey {
                                  .columns = columns,
                                  .referencedTableName = referenced.table,
                                  .referencedColumns = referencedColumns,
                              });
}

void SchemaChangeSteps::DropForeignKey(TableName const& table, SqlCompositeForeignKeyConstraint const& foreignKey)
{
    if (foreignKey.columns.size() == 1)
        _droppedForeignKeys.Add(table, SqlAlterTableCommands::DropForeignKey { .columnName = foreignKey.columns.front() });
    else
        ByHand(table,
               std::format(
                   "the foreign key on ({}) to {} is gone", Joined(foreignKey.columns), foreignKey.referencedTableName));
}

void SchemaChangeSteps::DeclareForeignKeys(SqlSchema::Table const& live,
                                           std::set<TableName> const& notYetCreated,
                                           SqlCreateTablePlan& plan)
{
    auto const table = TableName { .catalog = {}, .schema = plan.schemaName, .table = plan.tableName };
    plan.foreignKeys.clear();
    for (auto& column: plan.columns)
        column.foreignKey.reset();

    for (auto const& foreignKey: live.foreignKeys)
    {
        auto const& columns = foreignKey.foreignKey.columns;
        auto referenced = ReferencedTable(table, foreignKey);
        auto created = referenced;
        if (created.schema.empty())
            created.schema = table.schema;
        auto const column = std::ranges::find(plan.columns, columns.front(), &SqlColumnDeclaration::name);
        auto const isSingle = columns.size() == 1 && foreignKey.primaryKey.columns.size() == 1;
        if (!isSingle || column == plan.columns.end() || column->foreignKey || notYetCreated.contains(created))
            AddForeignKey(table, columns, foreignKey);
        else
            column->foreignKey = { .tableName = std::move(referenced.table),
                                   .columnName = foreignKey.primaryKey.columns.front(),
                                   .onDelete = foreignKey.onDelete,
                                   .onUpdate = foreignKey.onUpdate,
                                   .schemaName = std::move(referenced.schema) };
    }
}

bool SchemaChangeSteps::RefersToOneOf(std::set<TableName> const& tables, SqlSchema::Table const& live) const
{
    auto const table = NameOf(live);
    return std::ranges::any_of(live.foreignKeys, [&](auto const& foreignKey) {
        auto referenced = ReferencedTable(table, foreignKey);
        if (referenced.schema.empty())
            referenced.schema = table.schema;
        return referenced != table && tables.contains(referenced);
    });
}

void SchemaChangeSteps::DeclareColumns(SqlSchema::Table const& live, SqlCreateTablePlan& plan) const
{
    for (auto& column: plan.columns)
    {
        if (auto const* const liveColumn = _schema.LiveColumn(live, column.name))
            column.type = TypeOf(*liveColumn);
        if (!column.defaultValue.empty())
            column.defaultValue = TranslateColumnDefault(_formatter, column.type, column.defaultValue);
    }
}

void SchemaChangeSteps::CreateIndexes(TableName const& table, SqlSchema::Table const& live)
{
    for (auto const& index: live.indexes)
    {
        auto const* const column = index.columns.size() == 1 ? _schema.LiveColumn(live, index.columns.front()) : nullptr;
        // The uniqueness of a column is declared with it.
        auto const isDeclared = index.isUnique && !index.isPartial && column && column->isUnique;
        if (!isDeclared)
            CreateIndex(table, index);
    }
}

void SchemaChangeSteps::NoteUnknown(TableName const& table, SqlSchema::Table const& live)
{
    for (auto const& description: live.undescribed)
        ByHand(table, description);
    if (_formatter.SupportsIdentityColumns() || live.primaryKeys.size() != 1)
        return;
    auto const* const key = _schema.LiveColumn(live, live.primaryKeys.front());
    if (key && IsWholeNumber(key->type))
        ByHand(table,
               std::format("SQLite does not tell whether the key {} counts itself up. If it does, declare it with "
                           "PrimaryKeyWithAutoIncrement",
                           key->name));
}

void SchemaChangeSteps::MoveCreatedTablesInto(std::vector<SqlMigrationPlanElement>& steps)
{
    auto notYetCreated = std::set<TableName> {};
    for (auto const* live: _created)
        notYetCreated.insert(NameOf(*live));

    while (!_created.empty())
    {
        // Referenced tables come first. In a cycle, the first table does, and its key is added later.
        auto it = std::ranges::find_if_not(
            _created, [&](SqlSchema::Table const* live) { return RefersToOneOf(notYetCreated, *live); });
        if (it == _created.end())
            it = _created.begin();
        auto const& live = **it;
        _created.erase(it);

        auto const table = NameOf(live);
        notYetCreated.erase(table);
        auto plan = SqlSchema::MakeCreateTablePlan(live);
        plan.schemaName = table.schema;
        DeclareColumns(live, plan);
        DeclareForeignKeys(live, notYetCreated, plan);
        CreateIndexes(table, live);
        NoteUnknown(table, live);
        steps.emplace_back(std::move(plan));
    }
}

void SchemaChangeSteps::SuggestRenames()
{
    if (!_dropped.empty() && !_created.empty())
        _byHand.emplace_back("A renamed table shows as one dropped and one created, which loses its rows. Replace the two "
                             "steps with RenameTo");
    auto suggested = std::set<TableName> {};
    for (auto const& [table, column]: _droppedColumnNames)
        if (_addedColumns.Contains(table) && suggested.insert(table).second)
            ByHand(table,
                   "a renamed column shows as one dropped and one added, which loses its values. Replace the two steps with "
                   "RenameColumn");
}

void SchemaChangeSteps::MoveInto(DatabaseChanges& changes) &&
{
    SuggestRenames();
    for (auto const& [table, index]: _undroppableIndexes)
    {
        // An index goes with its column.
        auto const goes = std::ranges::any_of(
            index.columns, [&](auto const& column) { return _droppedColumnNames.contains(std::pair { table, column }); });
        if (!goes)
            ByHand(table,
                   std::format("the {} on ({}) is gone",
                               index.indexName.empty() ? "UNIQUE constraint" : "index " + index.indexName,
                               Joined(index.columns)));
    }

    // The keys found while creating tables join those of the altered tables.
    auto createdTables = std::vector<SqlMigrationPlanElement> {};
    MoveCreatedTablesInto(createdTables);

    auto& steps = changes.steps;
    _droppedForeignKeys.MoveInto(steps);
    _droppedIndexes.MoveInto(steps);
    for (auto const& table: _dropped | std::views::reverse)
        steps.emplace_back(SqlDropTablePlan { .schemaName = table.schema, .tableName = table.table });
    _droppedColumns.MoveInto(steps);
    std::ranges::move(createdTables, std::back_inserter(steps));
    _addedColumns.MoveInto(steps);
    _alteredColumns.MoveInto(steps);
    std::ranges::move(_createdIndexes, std::back_inserter(steps));
    _addedForeignKeys.MoveInto(steps);
    changes.byHand = std::move(_byHand);
}

} // namespace Lightweight::detail
