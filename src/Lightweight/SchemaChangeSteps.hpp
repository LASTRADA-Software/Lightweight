// SPDX-License-Identifier: Apache-2.0
//
// Collects the migration steps that make up for the differences between the migrations and a database. Internal to the
// library.

#pragma once

#include "LiveSchemaIndex.hpp"
#include "SqlMigration.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlSchema.hpp"

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Lightweight::detail
{

/// Collects migration steps in the order they must run in, whatever order they are found in.
///
/// Every step leads from what the migrations declare to what the database has. What the migration builders cannot
/// express is collected as a sentence instead.
class SchemaChangeSteps
{
  public:
    using DatabaseChanges = SqlMigration::MigrationManager::DatabaseChanges;
    using Fold = SqlMigration::MigrationManager::PlanFoldingResult;
    using TableName = SqlSchema::FullyQualifiedTableName;

    /// @param schema The index over the declared and the live tables.
    /// @param formatter The formatter of the database.
    SchemaChangeSteps(LiveSchemaIndex const& schema, SqlQueryFormatter const& formatter):
        _schema { schema },
        _formatter { formatter }
    {
    }

    /// Notes that @p declared is the name under which the migrations know @p live.
    void Match(TableName const& declared, SqlSchema::Table const& live)
    {
        _declaredNames.emplace(&live, declared);
    }

    /// Drops a declared table. Tables are to be added in the order the migrations create them in.
    void DropTable(TableName const& table);

    /// Creates a table that only the database has, with its keys and indexes.
    void CreateTable(SqlSchema::Table const& live);

    /// Adds a column that only the database has.
    void AddColumn(TableName const& table, SqlSchema::Column const& live);

    /// Drops a declared column, with the indexes on it.
    void DropColumn(TableName const& table, std::string const& column);

    /// Gives a declared column the type and nullability of @p live.
    void AlterColumn(TableName const& table, std::string const& column, SqlSchema::Column const& live);

    /// Creates an index that only the database has.
    /// @param table The declared table.
    /// @param index The index, its columns spelled as the migrations do.
    void CreateIndex(TableName const& table, SqlSchema::IndexDefinition const& index);

    /// Drops a declared index.
    /// @param table The declared table.
    /// @param index The index; its name is empty for a UNIQUE constraint.
    void DropIndex(TableName const& table, SqlCreateIndexPlan const& index);

    /// Adds a foreign key that only the database has.
    /// @param table The declared table.
    /// @param columns The columns of the key, spelled as the migrations do.
    /// @param foreignKey The key.
    void AddForeignKey(TableName const& table,
                       std::vector<std::string> const& columns,
                       SqlSchema::ForeignKeyConstraint const& foreignKey);

    /// Drops a declared foreign key.
    void DropForeignKey(TableName const& table, SqlCompositeForeignKeyConstraint const& foreignKey);

    /// Adds a sentence about a change that must be written by hand.
    void ByHand(TableName const& table, std::string_view what);

    /// Puts the steps in order.
    /// @param[out] changes Receives the steps and the sentences.
    void MoveInto(DatabaseChanges& changes) &&;

  private:
    /// The alterations of the tables, in the order the tables were first altered in.
    class Alterations
    {
      public:
        void Add(TableName const& table, SqlAlterTableCommand command);
        [[nodiscard]] bool Contains(TableName const& table) const;
        void MoveInto(std::vector<SqlMigrationPlanElement>& steps);

      private:
        std::vector<SqlAlterTablePlan> _plans;
    };

    [[nodiscard]] TableName NameOf(SqlSchema::Table const& live) const;
    [[nodiscard]] TableName ReferencedTable(TableName const& table, SqlSchema::ForeignKeyConstraint const& foreignKey) const;
    [[nodiscard]] SqlColumnTypeDefinition TypeOf(SqlSchema::Column const& live) const;
    /// Whether @p live has a foreign key to one of @p tables other than itself.
    [[nodiscard]] bool RefersToOneOf(std::set<TableName> const& tables, SqlSchema::Table const& live) const;
    void DeclareColumns(SqlSchema::Table const& live, SqlCreateTablePlan& plan) const;
    void CreateIndexes(TableName const& table, SqlSchema::Table const& live);
    void NoteUndescribed(TableName const& table, SqlSchema::Table const& live);
    void MoveCreatedTablesInto(std::vector<SqlMigrationPlanElement>& steps);
    void DeclareForeignKeys(SqlSchema::Table const& live,
                            std::set<TableName> const& notYetCreated,
                            SqlCreateTablePlan& plan);
    void SuggestRenames();

    LiveSchemaIndex const& _schema;
    SqlQueryFormatter const& _formatter;
    std::map<SqlSchema::Table const*, TableName> _declaredNames;
    std::vector<SqlSchema::Table const*> _created;
    std::vector<TableName> _dropped;
    Alterations _droppedForeignKeys;
    Alterations _droppedIndexes;
    Alterations _droppedColumns;
    Alterations _addedColumns;
    Alterations _alteredColumns;
    Alterations _addedForeignKeys;
    std::vector<SqlMigrationPlanElement> _createdIndexes;
    std::set<std::pair<TableName, std::string>> _droppedColumnNames;
    std::vector<std::pair<TableName, std::vector<std::string>>> _undroppableConstraints;
    std::vector<std::string> _byHand;
};

} // namespace Lightweight::detail
