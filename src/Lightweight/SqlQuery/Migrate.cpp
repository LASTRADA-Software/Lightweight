// SPDX-License-Identifier: Apache-2.0

#include "../SqlQueryFormatter.hpp"
#include "Migrate.hpp"

#include <format>
#include <stdexcept>

namespace Lightweight
{

SqlVariant detail::OwningVariant(SqlVariant value)
{
    if (auto const* text = std::get_if<std::string_view>(&value.value))
        return SqlVariant { std::string { *text } };
    if (auto const* text = std::get_if<std::u16string_view>(&value.value))
        return SqlVariant { std::u16string { *text } };
    return value;
}

SqlMigrationPlan const& SqlMigrationQueryBuilder::GetPlan() const&
{
    return _migrationPlan;
}

SqlMigrationPlan SqlMigrationQueryBuilder::GetPlan() &&
{
    return std::move(_migrationPlan);
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::DropTable(std::string_view tableName)
{
    _migrationPlan.steps.emplace_back(SqlDropTablePlan {
        .schemaName = _schemaName,
        .tableName = std::string(tableName),
        .ifExists = false,
    });
    return *this;
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::DropTableIfExists(std::string_view tableName)
{
    _migrationPlan.steps.emplace_back(SqlDropTablePlan {
        .schemaName = _schemaName,
        .tableName = std::string(tableName),
        .ifExists = true,
    });
    return *this;
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::DropTableCascade(std::string_view tableName)
{
    _migrationPlan.steps.emplace_back(SqlDropTablePlan {
        .schemaName = _schemaName,
        .tableName = std::string(tableName),
        .ifExists = true,
        .cascade = true,
    });
    return *this;
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::WithSchema(std::string schemaName)
{
    _schemaName = std::move(schemaName);
    return *this;
}

SqlCreateTableQueryBuilder SqlMigrationQueryBuilder::CreateTable(std::string_view tableName)
{
    _migrationPlan.steps.emplace_back(SqlCreateTablePlan {
        .schemaName = _schemaName,
        .tableName = std::string(tableName),
        .columns = {},
        .foreignKeys = {},
        .ifNotExists = false,
    });
    return SqlCreateTableQueryBuilder { std::get<SqlCreateTablePlan>(_migrationPlan.steps.back()) };
}

SqlCreateTableQueryBuilder SqlMigrationQueryBuilder::CreateTableIfNotExists(std::string_view tableName)
{
    _migrationPlan.steps.emplace_back(SqlCreateTablePlan {
        .schemaName = _schemaName,
        .tableName = std::string(tableName),
        .columns = {},
        .foreignKeys = {},
        .ifNotExists = true,
    });
    return SqlCreateTableQueryBuilder { std::get<SqlCreateTablePlan>(_migrationPlan.steps.back()) };
}

SqlAlterTableQueryBuilder SqlMigrationQueryBuilder::AlterTable(std::string_view tableName)
{
    _migrationPlan.steps.emplace_back(SqlAlterTablePlan {
        .schemaName = _schemaName,
        .tableName = std::string(tableName),
        .commands = {},
    });
    return SqlAlterTableQueryBuilder { std::get<SqlAlterTablePlan>(_migrationPlan.steps.back()) };
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::RenameTo(std::string_view newTableName)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::RenameTable {
        .newTableName = std::string(newTableName),
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddColumn(std::string columnName, SqlColumnTypeDefinition columnType)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::AddColumn {
        .columnName = std::move(columnName),
        .columnType = columnType,
        .nullable = SqlNullable::NotNull,
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddNotRequiredColumn(std::string columnName,
                                                                           SqlColumnTypeDefinition columnType)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::AddColumn {
        .columnName = std::move(columnName),
        .columnType = columnType,
        .nullable = SqlNullable::Null,
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AlterColumn(std::string columnName,
                                                                  SqlColumnTypeDefinition columnType,
                                                                  SqlNullable nullable)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::AlterColumn {
        .columnName = std::move(columnName),
        .columnType = columnType,
        .nullable = nullable,
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::RenameColumn(std::string_view oldColumnName,
                                                                   std::string_view newColumnName)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::RenameColumn {
        .oldColumnName = std::string(oldColumnName),
        .newColumnName = std::string(newColumnName),
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::DropColumn(std::string_view columnName)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::DropColumn {
        .columnName = std::string(columnName),
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddIndex(std::string_view columnName)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::AddIndex {
        .columnName = std::string(columnName),
        .unique = false,
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddUniqueIndex(std::string_view columnName)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::AddIndex {
        .columnName = std::string(columnName),
        .unique = true,
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::DropIndex(std::string_view columnName)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::DropIndex {
        .columnName = std::string(columnName),
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddColumnIfNotExists(std::string columnName,
                                                                           SqlColumnTypeDefinition columnType)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::AddColumnIfNotExists {
        .columnName = std::move(columnName),
        .columnType = columnType,
        .nullable = SqlNullable::NotNull,
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddNotRequiredColumnIfNotExists(std::string columnName,
                                                                                      SqlColumnTypeDefinition columnType)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::AddColumnIfNotExists {
        .columnName = std::move(columnName),
        .columnType = columnType,
        .nullable = SqlNullable::Null,
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::DropColumnIfExists(std::string_view columnName)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::DropColumnIfExists {
        .columnName = std::string(columnName),
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::DropIndexIfExists(std::string_view columnName)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::DropIndexIfExists {
        .columnName = std::string(columnName),
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddForeignKey(std::string columnName,
                                                                    SqlForeignKeyReferenceDefinition referencedColumn)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::AddForeignKey {
        .columnName = std::move(columnName),
        .referencedColumn = std::move(referencedColumn),
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddForeignKeyColumn(std::string columnName,
                                                                          SqlColumnTypeDefinition columnType,
                                                                          SqlForeignKeyReferenceDefinition referencedColumn)
{
    return AddColumn(columnName, columnType).AddForeignKey(std::move(columnName), std::move(referencedColumn));
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddNotRequiredForeignKeyColumn(
    std::string columnName, SqlColumnTypeDefinition columnType, SqlForeignKeyReferenceDefinition referencedColumn)
{
    AddNotRequiredColumn(columnName, columnType);
    AddForeignKey(std::move(columnName), std::move(referencedColumn));
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::DropForeignKey(std::string columnName)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::DropForeignKey {
        .columnName = std::move(columnName),
    });
    return *this;
}

SqlAlterTableQueryBuilder& SqlAlterTableQueryBuilder::AddCompositeForeignKey(std::vector<std::string> columns,
                                                                             std::string referencedTableName,
                                                                             std::vector<std::string> referencedColumns)
{
    _plan.commands.emplace_back(SqlAlterTableCommands::AddCompositeForeignKey {
        .columns = std::move(columns),
        .referencedTableName = std::move(referencedTableName),
        .referencedColumns = std::move(referencedColumns),
        .referencedSchemaName = {},
    });
    return *this;
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::Column(SqlColumnDeclaration column)
{
    _plan.columns.emplace_back(std::move(column));
    return *this;
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::Column(std::string columnName, SqlColumnTypeDefinition columnType)
{
    return Column(SqlColumnDeclaration {
        .name = std::move(columnName),
        .type = columnType,
        .defaultValue = {},
    });
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::RequiredColumn(std::string columnName,
                                                                       SqlColumnTypeDefinition columnType)
{
    return Column(SqlColumnDeclaration {
        .name = std::move(columnName),
        .type = columnType,
        .required = true,
        .defaultValue = {},
    });
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::Timestamps()
{
    RequiredColumn("created_at", SqlColumnTypeDefinitions::DateTime {}).Index();
    RequiredColumn("updated_at", SqlColumnTypeDefinitions::DateTime {}).Index();
    return *this;
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::PrimaryKey(std::string columnName,
                                                                   SqlColumnTypeDefinition columnType)
{
    return Column(SqlColumnDeclaration {
        .name = std::move(columnName),
        .type = columnType,
        .primaryKey = SqlPrimaryKeyType::MANUAL,
        .required = true,
        .unique = true,
        .defaultValue = {},
        .index = true,
    });
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::PrimaryKeyWithAutoIncrement(std::string columnName,
                                                                                    SqlColumnTypeDefinition columnType)
{
    return Column(SqlColumnDeclaration {
        .name = std::move(columnName),
        .type = columnType,
        .primaryKey = SqlPrimaryKeyType::AUTO_INCREMENT,
        .required = true,
        .unique = true,
        .defaultValue = {},
        .index = true,
    });
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::ForeignKey(std::string columnName,
                                                                   SqlColumnTypeDefinition columnType,
                                                                   SqlForeignKeyReferenceDefinition foreignKey)
{
    return Column(SqlColumnDeclaration {
        .name = std::move(columnName),
        .type = columnType,
        .primaryKey = SqlPrimaryKeyType::NONE,
        .foreignKey = std::move(foreignKey),
        .required = false,
        .defaultValue = {},
    });
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::RequiredForeignKey(std::string columnName,
                                                                           SqlColumnTypeDefinition columnType,
                                                                           SqlForeignKeyReferenceDefinition foreignKey)
{
    return Column(SqlColumnDeclaration {
        .name = std::move(columnName),
        .type = columnType,
        .primaryKey = SqlPrimaryKeyType::NONE,
        .foreignKey = std::move(foreignKey),
        .required = true,
        .defaultValue = {},
    });
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::ForeignKey(std::vector<std::string> columns,
                                                                   std::string referencedTableName,
                                                                   std::vector<std::string> referencedColumns)
{
    _plan.foreignKeys.emplace_back(SqlCompositeForeignKeyConstraint {
        .columns = std::move(columns),
        .referencedTableName = std::move(referencedTableName),
        .referencedColumns = std::move(referencedColumns),
    });
    return *this;
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::Unique()
{
    _plan.columns.back().unique = true;
    return *this;
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::Index()
{
    _plan.columns.back().index = true;
    return *this;
}

SqlCreateTableQueryBuilder& SqlCreateTableQueryBuilder::UniqueIndex()
{
    _plan.columns.back().index = true;
    _plan.columns.back().unique = true;
    return *this;
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::RawSql(std::string_view sql)
{
    _migrationPlan.steps.emplace_back(SqlRawSqlPlan {
        .sql = std::string(sql),
    });
    return *this;
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::CreateIndex(std::string indexName,
                                                                std::string tableName,
                                                                std::vector<std::string> columns,
                                                                bool unique)
{
    return CreateIndex(std::move(indexName),
                       std::move(tableName),
                       std::move(columns),
                       SqlCreateIndexOptions { .type = unique ? IndexType::Unique : IndexType::NonUnique });
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::CreateIndex(std::string indexName,
                                                                std::string tableName,
                                                                std::vector<std::string> columns,
                                                                SqlCreateIndexOptions options)
{
    _migrationPlan.steps.emplace_back(SqlCreateIndexPlan {
        .schemaName = _schemaName,
        .indexName = std::move(indexName),
        .tableName = std::move(tableName),
        .columns = std::move(columns),
        .unique = options.type == IndexType::Unique,
        .ifNotExists = false,
        .whereExpression = std::move(options.whereExpression),
    });
    return *this;
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::CreateUniqueIndex(std::string indexName,
                                                                      std::string tableName,
                                                                      std::vector<std::string> columns)
{
    return CreateIndex(std::move(indexName), std::move(tableName), std::move(columns), true);
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::CreateIndex(std::string tableName,
                                                                std::vector<std::string> columns,
                                                                IndexType type)
{
    // Generate index name as idx_{tableName}_{col1}_{col2}_...
    auto indexName = std::string("idx_") + tableName;
    for (auto const& col: columns)
        indexName += "_" + col;

    return CreateIndex(std::move(indexName), std::move(tableName), std::move(columns), type == IndexType::Unique);
}

SqlMigrationInsertBuilder SqlMigrationQueryBuilder::Insert(std::string_view tableName)
{
    _migrationPlan.steps.emplace_back(SqlInsertDataPlan {
        .schemaName = _schemaName,
        .tableName = std::string(tableName),
        .columns = {},
        .keyColumns = {},
    });
    return SqlMigrationInsertBuilder { std::get<SqlInsertDataPlan>(_migrationPlan.steps.back()) };
}

SqlMigrationInsertBuilder& SqlMigrationInsertBuilder::IfNotExists(std::vector<std::string> keyColumns)
{
    if (keyColumns.empty())
        throw std::invalid_argument(
            std::format(R"(IfNotExists on INSERT INTO "{}" needs at least one key column)", _plan.tableName));
    _plan.keyColumns = std::move(keyColumns);
    return *this;
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::DropIndex(std::string indexName, std::string tableName)
{
    _migrationPlan.steps.emplace_back(SqlAlterTablePlan {
        .schemaName = _schemaName,
        .tableName = std::move(tableName),
        .commands = { SqlAlterTableCommands::DropIndex { .columnName = {}, .indexName = std::move(indexName) } },
    });
    return *this;
}

SqlMigrationQueryBuilder& SqlMigrationQueryBuilder::DropIndexIfExists(std::string indexName, std::string tableName)
{
    _migrationPlan.steps.emplace_back(SqlAlterTablePlan {
        .schemaName = _schemaName,
        .tableName = std::move(tableName),
        .commands = { SqlAlterTableCommands::DropIndexIfExists { .columnName = {}, .indexName = std::move(indexName) } },
    });
    return *this;
}

SqlMigrationUpdateBuilder SqlMigrationQueryBuilder::Update(std::string_view tableName)
{
    _migrationPlan.steps.emplace_back(SqlUpdateDataPlan {
        .schemaName = _schemaName,
        .tableName = std::string(tableName),
        .setColumns = {},
        .setExpressions = {},
        .whereColumn = {},
        .whereOp = {},
        .whereValue = {},
        .whereExpression = {},
    });
    return SqlMigrationUpdateBuilder { std::get<SqlUpdateDataPlan>(_migrationPlan.steps.back()) };
}

SqlMigrationDeleteBuilder SqlMigrationQueryBuilder::Delete(std::string_view tableName)
{
    _migrationPlan.steps.emplace_back(SqlDeleteDataPlan {
        .schemaName = _schemaName,
        .tableName = std::string(tableName),
        .whereColumn = {},
        .whereOp = {},
        .whereValue = {},
        .whereExpression = {},
    });
    return SqlMigrationDeleteBuilder { std::get<SqlDeleteDataPlan>(_migrationPlan.steps.back()) };
}

} // namespace Lightweight
