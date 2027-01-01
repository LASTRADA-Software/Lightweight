// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../DataMapper/BelongsTo.hpp"
#include "../DataMapper/Field.hpp"
#include "../DataMapper/Record.hpp"
#include "../Utils.hpp"
#include "Core.hpp"
#include "MigrationPlan.hpp"

#include <reflection-cpp/reflection.hpp>

namespace Lightweight
{

/// @brief Index type for simplified CreateIndex API.
/// @ingroup QueryBuilder
enum class IndexType : std::uint8_t
{
    NonUnique, ///< Regular (non-unique) index
    Unique     ///< Unique index
};

namespace detail
{
    /// @brief Turns a value that only views its text into one that owns it.
    ///
    /// A migration plan is executed after the function that built it has returned, so it must not refer to the
    /// texts of that function.
    /// @param value The value.
    /// @return The value, with a string view replaced by a string.
    [[nodiscard]] LIGHTWEIGHT_API SqlVariant OwningVariant(SqlVariant value);
} // namespace detail

/// @brief Optional settings for `SqlMigrationQueryBuilder::CreateIndex`.
///
/// Designed for designated initialisers, so a call only spells out what it needs:
///
/// @code
/// migration.CreateIndex("idx_queue_key", "queue", { "dedup_key" },
///                       { .type = IndexType::Unique, .whereExpression = R"("dedup_key" <> '')" });
/// @endcode
///
/// @ingroup QueryBuilder
struct SqlCreateIndexOptions
{
    /// Whether the index enforces uniqueness.
    IndexType type = IndexType::NonUnique;

    /// Predicate body of a partial (PostgreSQL / SQLite) or filtered (SQL Server) index,
    /// without the leading `WHERE`. Empty creates a regular index over every row.
    /// The text is emitted verbatim; the caller is responsible for dialect-safe quoting
    /// and for staying within what every target DBMS accepts (SQL Server only takes
    /// simple comparisons, `IS [NOT] NULL` and `IN` lists joined by `AND`).
    std::string whereExpression {};
};

/// @brief Query builder for building CREATE TABLE queries.
///
/// @see SqlQueryBuilder
/// @ingroup QueryBuilder
class [[nodiscard]] SqlCreateTableQueryBuilder final
{
  public:
    /// Constructs a CREATE TABLE query builder.
    explicit SqlCreateTableQueryBuilder(SqlCreateTablePlan& plan):
        _plan { plan }
    {
    }

    /// Adds a new column to the table.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& Column(SqlColumnDeclaration column);

    /// Creates a new nullable column.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& Column(std::string columnName, SqlColumnTypeDefinition columnType);

    /// Creates a new column that is non-nullable.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& RequiredColumn(std::string columnName, SqlColumnTypeDefinition columnType);

    /// Adds the created_at and updated_at columns to the table.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& Timestamps();

    /// Creates a new primary key column.
    /// Primary keys are always required, unique, have an index, and are non-nullable.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& PrimaryKey(std::string columnName, SqlColumnTypeDefinition columnType);

    /// Creates a new primary key column with auto-increment.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& PrimaryKeyWithAutoIncrement(
        std::string columnName, SqlColumnTypeDefinition columnType = SqlColumnTypeDefinitions::Bigint {});

    /// Creates a new nullable foreign key column.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& ForeignKey(std::string columnName,
                                                           SqlColumnTypeDefinition columnType,
                                                           SqlForeignKeyReferenceDefinition foreignKey);

    /// Creates a new non-nullable foreign key column.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& RequiredForeignKey(std::string columnName,
                                                                   SqlColumnTypeDefinition columnType,
                                                                   SqlForeignKeyReferenceDefinition foreignKey);

    /// Adds a composite foreign key constraint.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& ForeignKey(std::vector<std::string> columns,
                                                           std::string referencedTableName,
                                                           std::vector<std::string> referencedColumns);

    /// Enables the UNIQUE constraint on the last declared column.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& Unique();

    /// Enables the INDEX constraint on the last declared column.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& Index();

    /// Enables the UNIQUE and INDEX constraint on the last declared column and makes it an index.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder& UniqueIndex();

  private:
    SqlCreateTablePlan& _plan;
};

/// @brief Query builder for building ALTER TABLE queries.
///
/// @see SqlQueryBuilder
/// @ingroup QueryBuilder
class [[nodiscard]] SqlAlterTableQueryBuilder final
{
  public:
    /// Constructs an ALTER TABLE query builder.
    explicit SqlAlterTableQueryBuilder(SqlAlterTablePlan& plan):
        _plan { plan }
    {
    }

    /// Renames the table.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& RenameTo(std::string_view newTableName);

    /// Adds a new column to the table that is non-nullable.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddColumn(std::string columnName, SqlColumnTypeDefinition columnType);

    /// Adds a new column to the table that is non-nullable.
    ///
    /// @tparam MemberPointer The pointer to the member field in the record.
    ///
    /// @see AddColumn(std::string, SqlColumnTypeDefinition)
    template <auto MemberPointer>
    SqlAlterTableQueryBuilder& AddColumn()
    {
        return AddColumn(std::string(FieldNameOf<MemberPointer>),
                         SqlColumnTypeDefinitionOf<ReferencedFieldTypeOf<MemberPointer>>);
    }

    /// Adds a new column to the table that is nullable.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddNotRequiredColumn(std::string columnName,
                                                                    SqlColumnTypeDefinition columnType);

    /// Adds a new column to the table that is nullable.
    ///
    /// @tparam MemberPointer The pointer to the member field in the record.
    ///
    /// @see AddNotRequiredColumn(std::string, SqlColumnTypeDefinition)
    template <auto MemberPointer>
    SqlAlterTableQueryBuilder& AddNotRequiredColumn()
    {
        return AddNotRequiredColumn(std::string(FieldNameOf<MemberPointer>),
                                    SqlColumnTypeDefinitionOf<ReferencedFieldTypeOf<MemberPointer>>);
    }

    /// @brief Alters the column to have a new non-nullable type.
    ///
    /// @param columnName The name of the column to alter.
    /// @param columnType The new type of the column.
    /// @param nullable The new nullable state of the column.
    ///
    /// @return The current query builder for chaining.
    ///
    /// @see SqlColumnTypeDefinition
    ///
    /// @note On SQLite, `ALTER COLUMN` has no native SQL form: it is applied by rebuilding the table,
    /// which only happens through @ref SqlMigration::MigrationManager. Executing the generated `ToSql()`
    /// text yourself (the formatter emits a `-- LIGHTWEIGHT_SQLITE_GUARD:` sentinel comment for SQLite)
    /// would silently do nothing — apply the migration via the manager, as shown below.
    ///
    /// @code
    /// auto widen = SqlMigration::Migration<202602010001>(
    ///     "widen column",
    ///     [](SqlMigrationQueryBuilder& plan) {
    ///         plan.AlterTable("Table").AlterColumn("column", Integer {}, SqlNullable::NotNull);
    ///     },
    ///     [](SqlMigrationQueryBuilder&) {});
    ///
    /// auto& manager = SqlMigration::MigrationManager::GetInstance();
    /// manager.CreateMigrationHistory();
    /// manager.ApplyPendingMigrations();
    /// @endcode
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AlterColumn(std::string columnName,
                                                           SqlColumnTypeDefinition columnType,
                                                           SqlNullable nullable);

    /// Renames a column.
    /// @param oldColumnName The old column name.
    /// @param newColumnName The new column name.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& RenameColumn(std::string_view oldColumnName, std::string_view newColumnName);

    /// Drops a column from the table.
    /// @param columnName The name of the column to drop.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& DropColumn(std::string_view columnName);

    /// Adds a new column to the table only if it does not already exist.
    ///
    /// @note Database support varies:
    /// - PostgreSQL: Native IF NOT EXISTS support
    /// - SQL Server: Uses conditional IF NOT EXISTS query
    /// - SQLite: Limited support (may require raw SQL)
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddColumnIfNotExists(std::string columnName,
                                                                    SqlColumnTypeDefinition columnType);

    /// Adds a new nullable column to the table only if it does not already exist.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddNotRequiredColumnIfNotExists(std::string columnName,
                                                                               SqlColumnTypeDefinition columnType);

    /// Drops a column from the table only if it exists.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& DropColumnIfExists(std::string_view columnName);

    /// Add an index to the table for the specified column.
    /// @param columnName The name of the column to index.
    ///
    /// @code
    /// SqlQueryBuilder q;
    /// q.Migration().AlterTable("Table").AddIndex("column");
    /// // Will execute CREATE INDEX "Table_column_index" ON "Table" ("column");
    /// @endcode
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddIndex(std::string_view columnName);

    /// Add an index to the table for the specified column that is unique.
    /// @param columnName The name of the column to index.
    ///
    /// @code
    /// SqlQueryBuilder q;
    /// q.Migration().AlterTable("Table").AddUniqueIndex("column");
    /// // Will execute CREATE UNIQUE INDEX "Table_column_index" ON "Table" ("column");
    /// @endcode
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddUniqueIndex(std::string_view columnName);

    /// Drop an index from the table for the specified column.
    /// @param columnName The name of the column to drop the index from.
    ///
    /// @code
    /// SqlQueryBuilder q;
    /// q.Migration().AlterTable("Table").DropIndex("column");
    /// // Will execute DROP INDEX "Table_column_index";
    /// @endcode
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& DropIndex(std::string_view columnName);

    /// Drop an index from the table only if it exists.
    /// @param columnName The name of the column to drop the index from.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& DropIndexIfExists(std::string_view columnName);

    /// Adds a foreign key column @p columnName to @p referencedColumn to an existing column.
    ///
    /// @param columnName The name of the column to add.
    /// @param referencedColumn The column to reference.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddForeignKey(std::string columnName,
                                                             SqlForeignKeyReferenceDefinition referencedColumn);

    /// Adds a foreign key column @p columnName of type @p columnType to @p referencedColumn.
    ///
    /// @param columnName The name of the column to add.
    /// @param columnType The type of the column to add.
    /// @param referencedColumn The column to reference.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddForeignKeyColumn(std::string columnName,
                                                                   SqlColumnTypeDefinition columnType,
                                                                   SqlForeignKeyReferenceDefinition referencedColumn);

    /// Adds a nullable foreign key column @p columnName of type @p columnType to @p referencedColumn.
    ///
    /// @param columnName The name of the column to add.
    /// @param columnType The type of the column to add.
    /// @param referencedColumn The column to reference.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddNotRequiredForeignKeyColumn(
        std::string columnName, SqlColumnTypeDefinition columnType, SqlForeignKeyReferenceDefinition referencedColumn);

    /// Drops a foreign key for the column @p columnName from the table.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& DropForeignKey(std::string columnName);

    /// Adds a composite foreign key constraint.
    ///
    /// @param columns The columns in the current table.
    /// @param referencedTableName The referenced table name.
    /// @param referencedColumns The referenced columns in the referenced table.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder& AddCompositeForeignKey(std::vector<std::string> columns,
                                                                      std::string referencedTableName,
                                                                      std::vector<std::string> referencedColumns);

  private:
    SqlAlterTablePlan& _plan;
};

namespace detail
{
    template <typename Record>
    void PopulateCreateTableBuilder(SqlCreateTableQueryBuilder& builder)
    {
        static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
        constexpr auto ctx = std::meta::access_context::current();
        template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
        {
            using FieldType = typename[:std::meta::type_of(el):];
            if constexpr (FieldWithStorage<FieldType>)
            {
                if constexpr (IsAutoIncrementPrimaryKey<FieldType>)
                    builder.PrimaryKeyWithAutoIncrement(
                        std::string(FieldNameOf<el>),
                        detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value);
                else if constexpr (FieldType::IsPrimaryKey)
                    builder.PrimaryKey(std::string(FieldNameOf<el>),
                                       detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value);
                else if constexpr (IsBelongsTo<FieldType>)
                {
                    constexpr size_t referencedFieldIndex = []() constexpr -> size_t {
                        auto index = size_t(-1);
                        EnumerateRecordMembers<typename FieldType::ReferencedRecord>(
                            [&index]<size_t J, typename ReferencedFieldType>() constexpr -> void {
                                if constexpr (IsField<ReferencedFieldType>)
                                    if constexpr (ReferencedFieldType::IsPrimaryKey)
                                        index = J;
                            });
                        return index;
                    }();
                    builder.ForeignKey(
                        std::string(FieldNameOf<el>),
                        detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value,
                        SqlForeignKeyReferenceDefinition {
                            .tableName = std::string { RecordTableName<typename FieldType::ReferencedRecord> },
                            .columnName = std::string { FieldNameOf<FieldType::ReferencedField> } });
                    // A foreign key is the column every HasMany load filters on, and none of the
                    // supported engines indexes one implicitly - only MySQL does. Without this the
                    // relation query is a full table scan per owner, which measured 36x slower on
                    // SQLite (6270 ms vs 174 ms for 1000 owners x 10 children).
                    builder.Index();
                }
                else if constexpr (FieldType::IsMandatory)
                    builder.RequiredColumn(std::string(FieldNameOf<el>),
                                           detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value);
                else
                    builder.Column(std::string(FieldNameOf<el>),
                                   detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value);
            }
        }
#else
        EnumerateRecordMembers<Record>([&builder]<size_t I, typename FieldType>() {
            if constexpr (FieldWithStorage<FieldType>)
            {
                if constexpr (IsAutoIncrementPrimaryKey<FieldType>)
                    builder.PrimaryKeyWithAutoIncrement(
                        std::string(FieldNameAt<I, Record>()),
                        detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value);
                else if constexpr (FieldType::IsPrimaryKey)
                    builder.PrimaryKey(std::string(FieldNameAt<I, Record>()),
                                       detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value);
                else if constexpr (IsBelongsTo<FieldType>)
                {
                    constexpr size_t referencedFieldIndex = []() constexpr -> size_t {
                        auto index = size_t(-1);
                        EnumerateRecordMembers<typename FieldType::ReferencedRecord>(
                            [&index]<size_t J, typename ReferencedFieldType>() constexpr -> void {
                                if constexpr (IsField<ReferencedFieldType>)
                                    if constexpr (ReferencedFieldType::IsPrimaryKey)
                                        index = J;
                            });
                        return index;
                    }();
                    builder.ForeignKey(
                        std::string(FieldNameAt<I, Record>()),
                        detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value,
                        SqlForeignKeyReferenceDefinition {
                            .tableName = std::string { RecordTableName<typename FieldType::ReferencedRecord> },
                            .columnName =
                                std::string { FieldNameAt<referencedFieldIndex, typename FieldType::ReferencedRecord>() } });
                    // See the comment in the reflection branch above: an unindexed foreign key turns
                    // every HasMany load into a full table scan.
                    builder.Index();
                }
                else if constexpr (FieldType::IsMandatory)
                    builder.RequiredColumn(std::string(FieldNameAt<I, Record>()),
                                           detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value);
                else
                    builder.Column(std::string(FieldNameAt<I, Record>()),
                                   detail::SqlColumnTypeDefinitionOf<typename FieldType::ValueType>::value);
            }
        });
#endif
    }
} // namespace detail

/// @brief Query builder for building INSERT queries in migrations.
///
/// @see SqlMigrationQueryBuilder
/// @ingroup QueryBuilder
class [[nodiscard]] SqlMigrationInsertBuilder final
{
  public:
    /// Constructs a migration INSERT builder.
    explicit SqlMigrationInsertBuilder(SqlInsertDataPlan& plan):
        _plan { plan }
    {
    }

    /// Sets a column value for the INSERT.
    template <typename T>
    SqlMigrationInsertBuilder& Set(std::string columnName, T const& value)
    {
        _plan.columns.emplace_back(std::move(columnName), detail::OwningVariant(SqlVariant(value)));
        return *this;
    }

    /// @brief Makes the INSERT skip its row when a row with the same key values already exists.
    ///
    /// Renders `INSERT INTO t (...) SELECT ... WHERE NOT EXISTS (SELECT 1 FROM t WHERE key = ...)`,
    /// so a seed row a database already holds no longer fails the migration. An existing row is
    /// left as it is, even when its non-key columns differ from the values given here.
    /// Rendering the plan throws `std::invalid_argument` when a key column is not one of the
    /// `Set` columns or its value is NULL.
    ///
    /// @param keyColumns The columns identifying the row; must not be empty.
    /// @return This builder, for chaining.
    /// @throws std::invalid_argument @p keyColumns is empty.
    LIGHTWEIGHT_API SqlMigrationInsertBuilder& IfNotExists(std::vector<std::string> keyColumns);

  private:
    SqlInsertDataPlan& _plan;
};

namespace detail
{
    /// @brief Adds a condition that the rows of an UPDATE or DELETE must meet as well.
    /// @param plan The plan of the step.
    /// @param condition The condition.
    template <typename Plan>
    void AddDataCondition(Plan& plan, SqlDataCondition condition)
    {
        if (!plan.whereColumn.empty())
        {
            plan.furtherConditions.push_back(std::move(condition));
            return;
        }
        plan.whereColumn = std::move(condition.column);
        plan.whereOp = std::move(condition.op);
        plan.whereValue = std::move(condition.value);
    }

    /// @brief Adds a pre-rendered condition that the rows of an UPDATE or DELETE must meet as well.
    /// @param plan The plan of the step.
    /// @param expression The condition, as SQL text.
    template <typename Plan>
    void AddDataExpression(Plan& plan, std::string expression)
    {
        if (plan.whereExpression.empty())
            plan.whereExpression = std::move(expression);
        else if (!expression.empty())
            plan.whereExpression = "(" + plan.whereExpression + ") AND (" + expression + ")";
    }
} // namespace detail

/// @brief Query builder for building UPDATE queries in migrations.
///
/// @see SqlMigrationQueryBuilder
/// @ingroup QueryBuilder
class [[nodiscard]] SqlMigrationUpdateBuilder final
{
  public:
    /// Constructs a migration UPDATE builder.
    explicit SqlMigrationUpdateBuilder(SqlUpdateDataPlan& plan):
        _plan { plan }
    {
    }

    /// Sets a column value for the UPDATE.
    template <typename T>
    SqlMigrationUpdateBuilder& Set(std::string columnName, T const& value)
    {
        _plan.setColumns.emplace_back(std::move(columnName), detail::OwningVariant(SqlVariant(value)));
        return *this;
    }

    /// @brief Sets a column to a raw SQL expression — for column-to-column copies
    /// or arithmetic that cannot be represented as a literal value.
    ///
    /// @param columnName The target column.
    /// @param expression The raw SQL fragment (e.g. `"OTHER_COL"`, `"CTR" + 1`) emitted
    ///                   verbatim after the `=`. The caller is responsible for any
    ///                   identifier quoting.
    SqlMigrationUpdateBuilder& SetExpression(std::string columnName, std::string expression)
    {
        _plan.setExpressions.emplace_back(std::move(columnName), std::move(expression));
        return *this;
    }

    /// @brief Adds a WHERE condition to the UPDATE. Called more than once, or together with WhereExpression(), a row
    /// must meet every condition.
    ///
    /// @param columnName The column to compare.
    /// @param op The comparison operator. Comparing with NULL by `=` or `<>` tests for NULL.
    /// @param value The value to compare with.
    template <typename T>
    SqlMigrationUpdateBuilder& Where(std::string columnName, std::string op, T const& value)
    {
        detail::AddDataCondition(
            _plan,
            { .column = std::move(columnName), .op = std::move(op), .value = detail::OwningVariant(SqlVariant(value)) });
        return *this;
    }

    /// @brief Supplies a pre-rendered WHERE-clause body for cases that don't fit the
    /// simple `(column, op, value)` form — composite `AND`/`OR`/`NOT`, `IS NULL`,
    /// `IN (subquery)`, `EXISTS (subquery)`, etc.
    ///
    /// The text is emitted verbatim after `WHERE` at execution time; the caller is
    /// responsible for dialect-safe quoting.
    /// @param expression Pre-rendered SQL clause body (without the leading `WHERE`).
    SqlMigrationUpdateBuilder& WhereExpression(std::string expression)
    {
        detail::AddDataExpression(_plan, std::move(expression));
        return *this;
    }

  private:
    SqlUpdateDataPlan& _plan;
};

/// @brief Query builder for building DELETE queries in migrations.
///
/// @see SqlMigrationQueryBuilder
/// @ingroup QueryBuilder
class [[nodiscard]] SqlMigrationDeleteBuilder final
{
  public:
    /// Constructs a migration DELETE builder.
    explicit SqlMigrationDeleteBuilder(SqlDeleteDataPlan& plan):
        _plan { plan }
    {
    }

    /// @brief Adds a WHERE condition to the DELETE. Called more than once, or together with WhereExpression(), a row
    /// must meet every condition.
    ///
    /// @param columnName The column to compare.
    /// @param op The comparison operator. Comparing with NULL by `=` or `<>` tests for NULL.
    /// @param value The value to compare with.
    template <typename T>
    SqlMigrationDeleteBuilder& Where(std::string columnName, std::string op, T const& value)
    {
        detail::AddDataCondition(
            _plan,
            { .column = std::move(columnName), .op = std::move(op), .value = detail::OwningVariant(SqlVariant(value)) });
        return *this;
    }

    /// Pre-rendered WHERE-clause body. See `SqlMigrationUpdateBuilder::WhereExpression`.
    SqlMigrationDeleteBuilder& WhereExpression(std::string expression)
    {
        detail::AddDataExpression(_plan, std::move(expression));
        return *this;
    }

  private:
    SqlDeleteDataPlan& _plan;
};

/// @brief Query builder for building SQL migration queries.
/// @ingroup QueryBuilder
class [[nodiscard]] SqlMigrationQueryBuilder final
{
  public:
    /// Constructs a migration query builder.
    explicit SqlMigrationQueryBuilder(SqlQueryFormatter const& formatter):
        _formatter { formatter },
        _migrationPlan { .formatter = formatter }
    {
    }

    /// Sets the schema name for the migration.
    ///
    /// On SQL Server and PostgreSQL, `CreateTable` then creates the table in that schema, which must
    /// exist. On PostgreSQL this differs from earlier releases, which created it in the `search_path`
    /// schema, so the SQL-based checksums that those releases stored for such migrations no longer match
    /// (see `dbtool rewrite-checksums`).
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& WithSchema(std::string schemaName);

    /// Creates a new database.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& CreateDatabase(std::string_view databaseName);

    /// Drops a database.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& DropDatabase(std::string_view databaseName);

    /// Creates a new table.
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder CreateTable(std::string_view tableName);

    /// Creates a new table only if it does not already exist.
    ///
    /// @note Database support:
    /// - SQLite: Native CREATE TABLE IF NOT EXISTS
    /// - PostgreSQL: Native CREATE TABLE IF NOT EXISTS
    /// - SQL Server: Uses conditional IF NOT EXISTS block
    LIGHTWEIGHT_API SqlCreateTableQueryBuilder CreateTableIfNotExists(std::string_view tableName);

    /// Alters an existing table.
    LIGHTWEIGHT_API SqlAlterTableQueryBuilder AlterTable(std::string_view tableName);

    /// Drops a table.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& DropTable(std::string_view tableName);

    /// Drops a table if it exists.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& DropTableIfExists(std::string_view tableName);

    /// Drops a table and all foreign key constraints referencing it.
    /// On PostgreSQL, uses CASCADE. On MS SQL, drops FK constraints first.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& DropTableCascade(std::string_view tableName);

    /// Creates a new table for the given record type.
    template <typename Record>
    SqlCreateTableQueryBuilder CreateTable()
    {
        static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

        auto builder = CreateTable(RecordTableName<Record>);
        detail::PopulateCreateTableBuilder<Record>(builder);
        return builder;
    }

    /// Alters an existing table.
    template <typename Record>
    SqlAlterTableQueryBuilder AlterTable()
    {
        static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
        return AlterTable(RecordTableName<Record>);
    }

    /// Executes raw SQL.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& RawSql(std::string_view sql);

    /// Creates an index on a table.
    ///
    /// @param indexName The name of the index to create.
    /// @param tableName The name of the table to create the index on.
    /// @param columns The columns to include in the index.
    /// @param unique If true, creates a UNIQUE index.
    ///
    /// @code
    /// SqlQueryBuilder q;
    /// q.Migration().CreateIndex("idx_user_email", "users", {"email"});
    /// // Will execute CREATE INDEX "idx_user_email" ON "users" ("email");
    /// @endcode
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& CreateIndex(std::string indexName,
                                                          std::string tableName,
                                                          std::vector<std::string> columns,
                                                          bool unique = false);

    /// Creates an index on a table, optionally unique and/or partial.
    ///
    /// A non-empty `options.whereExpression` renders a partial / filtered index,
    /// `CREATE [UNIQUE] INDEX ... ON t (cols) WHERE <expression>`, which SQLite,
    /// PostgreSQL and SQL Server all support.
    ///
    /// @note SQL Server creates a filtered index, and accepts writes to its table, only with
    ///       `ANSI_WARNINGS ON`, i.e. on connections using @ref SqlStringTruncationMode::Error;
    ///       the default @ref SqlStringTruncationMode::Truncate fails them with error 1934.
    ///
    /// @param indexName The name of the index to create.
    /// @param tableName The name of the table to create the index on.
    /// @param columns The columns to include in the index.
    /// @param options Uniqueness and the optional index predicate.
    ///
    /// @code
    /// SqlQueryBuilder q;
    /// q.Migration().CreateIndex("idx_queue_key", "queue", {"dedup_key"},
    ///                           {.type = IndexType::Unique, .whereExpression = R"("dedup_key" <> '')"});
    /// // Will execute CREATE UNIQUE INDEX "idx_queue_key" ON "queue" ("dedup_key") WHERE "dedup_key" <> ''
    /// @endcode
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& CreateIndex(std::string indexName,
                                                          std::string tableName,
                                                          std::vector<std::string> columns,
                                                          SqlCreateIndexOptions options);

    /// Creates a unique index on a table.
    ///
    /// @param indexName The name of the index to create.
    /// @param tableName The name of the table to create the index on.
    /// @param columns The columns to include in the index.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& CreateUniqueIndex(std::string indexName,
                                                                std::string tableName,
                                                                std::vector<std::string> columns);

    /// @brief Drops an index by its name, such as one that CreateIndex() made.
    ///
    /// `AlterTable(...).DropIndex(column)` drops the index that AddIndex() made for a column instead.
    /// @param indexName The name of the index.
    /// @param tableName The table the index is on.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& DropIndex(std::string indexName, std::string tableName);

    /// @brief Drops an index by its name if it exists.
    /// @param indexName The name of the index.
    /// @param tableName The table the index is on.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& DropIndexIfExists(std::string indexName, std::string tableName);

    /// Creates an index on a table with auto-generated name.
    ///
    /// The index name is automatically generated as `idx_{tableName}_{col1}_{col2}_...`
    ///
    /// @param tableName The name of the table to create the index on.
    /// @param columns The columns to include in the index.
    /// @param type The type of index (NonUnique or Unique).
    ///
    /// @code
    /// SqlQueryBuilder q;
    /// q.Migration().CreateIndex("users", {"email"}, IndexType::Unique);
    /// // Will execute CREATE UNIQUE INDEX "idx_users_email" ON "users" ("email");
    /// @endcode
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& CreateIndex(std::string tableName,
                                                          std::vector<std::string> columns,
                                                          IndexType type = IndexType::NonUnique);

    /// Creates an INSERT statement for the migration.
    LIGHTWEIGHT_API SqlMigrationInsertBuilder Insert(std::string_view tableName);

    /// Creates an UPDATE statement for the migration.
    LIGHTWEIGHT_API SqlMigrationUpdateBuilder Update(std::string_view tableName);

    /// Creates a DELETE statement for the migration.
    LIGHTWEIGHT_API SqlMigrationDeleteBuilder Delete(std::string_view tableName);

    /// Starts a transaction.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& BeginTransaction();

    /// Commits a transaction.
    LIGHTWEIGHT_API SqlMigrationQueryBuilder& CommitTransaction();

    /// Gets the migration plan.
    [[nodiscard]] LIGHTWEIGHT_API SqlMigrationPlan const& GetPlan() const&;

    /// Gets the migration plan.
    ///
    /// @note This method is destructive and will invalidate the current builder.
    LIGHTWEIGHT_API SqlMigrationPlan GetPlan() &&;

  private:
    SqlQueryFormatter const& _formatter;
    std::string _schemaName;
    SqlMigrationPlan _migrationPlan;
};

} // namespace Lightweight
