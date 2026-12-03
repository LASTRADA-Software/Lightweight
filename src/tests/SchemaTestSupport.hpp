// SPDX-License-Identifier: Apache-2.0
//
// Support for the tests of SqlSchema that read a database through the native SQLite3 driver: a temporary database file
// with no ODBC involved, and the texts a schema reading is compared by. Shared by Sqlite3SchemaTests.cpp (every build with
// the SQLite3 driver) and the cross-driver tests (builds with both drivers).

#pragma once

#include "UniqueTempPath.hpp"
#include "Utils.hpp"

#include <Lightweight/SqlColumnTypeDefinitions.hpp>
#include <Lightweight/SqlConnectInfo.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlQuery/Migrate.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// A fresh SQLite database file, created by running @p setupSql through the native driver; removed in the destructor.
/// Open() gives a native connection to it. No ODBC is involved.
class NativeTemporaryDatabase
{
  public:
    /// Creates the database file, unique to this object, and runs @p setupSql on it.
    /// @param setupSql The statements to run, separated by semicolons; none when empty.
    explicit NativeTemporaryDatabase(std::string_view setupSql = {})
    {
        auto connection = Open();
        if (!setupSql.empty())
            (void) Lightweight::SqlStatement { connection }.ExecuteDirect(setupSql);
    }

    NativeTemporaryDatabase(NativeTemporaryDatabase const&) = delete;
    NativeTemporaryDatabase(NativeTemporaryDatabase&&) = delete;
    NativeTemporaryDatabase& operator=(NativeTemporaryDatabase const&) = delete;
    NativeTemporaryDatabase& operator=(NativeTemporaryDatabase&&) = delete;
    ~NativeTemporaryDatabase() = default;

    /// Opens a native connection on the database file.
    /// @param settings The SQLite settings of the connection.
    /// @return The open connection.
    [[nodiscard]] Lightweight::SqlConnection Open(Lightweight::SqliteConnectionSettings settings = {}) const
    {
        return Lightweight::SqlConnection {
            Lightweight::SqliteConnectInfo { .database = Utf8Path(Path()) },
            settings,
        };
    }

    /// @return The database file.
    [[nodiscard]] std::filesystem::path const& Path() const noexcept
    {
        return m_file.Path();
    }

  private:
    /// @return A number unique within the process, so that no two databases of one run share a file.
    static unsigned NextId() noexcept
    {
        static auto counter = std::atomic<unsigned> { 0 };
        return ++counter;
    }

    /// The database file, removed with its side files when destroyed; the first member, so the file goes even when
    /// the constructor fails after creating it.
    ScopedDatabaseFile m_file { UniqueTempPath(std::format("lightweight-native-schema-{}", NextId()), ".db") };
};

namespace SchemaTestSupport
{

/// @return @p value as text for a schema difference.
inline std::string SchemaText(std::string const& value)
{
    return std::format("'{}'", value);
}

/// @return @p value as text for a schema difference.
inline std::string SchemaText(bool value)
{
    return value ? "true" : "false";
}

/// @return @p value as text for a schema difference.
inline std::string SchemaText(std::size_t value)
{
    return std::to_string(value);
}

/// @return @p value as text for a schema difference.
inline std::string SchemaText(unsigned short value)
{
    return std::to_string(value);
}

/// @return @p value as text for a schema difference.
inline std::string SchemaText(Lightweight::SqlColumnTypeDefinition const& value)
{
    return Lightweight::SqlColumnTypeDefinitions::ColumnTypeText(value);
}

/// @return @p columns as text for a schema difference: `(column, ...)`.
inline std::string ColumnListText(std::vector<std::string> const& columns)
{
    auto text = std::string { "(" };
    for (auto const& column: columns)
        text += std::format("{}{}", text.size() == 1 ? "" : ", ", column);
    return text + ")";
}

/// @return @p value as text for a schema difference: `catalog.schema.table(column, ...)`.
inline std::string SchemaText(Lightweight::SqlSchema::ColumnIdentifierSequence const& value)
{
    return std::format(
        "{}.{}.{}{}", value.table.catalog, value.table.schema, value.table.table, ColumnListText(value.columns));
}

/// @return @p value as text for a schema difference: `foreign key -> primary key`.
inline std::string SchemaText(Lightweight::SqlSchema::ForeignKeyConstraint const& value)
{
    return std::format("{} -> {}", SchemaText(value.foreignKey), SchemaText(value.primaryKey));
}

/// @return @p value as text for a schema difference.
inline std::string SchemaText(std::optional<Lightweight::SqlSchema::ForeignKeyConstraint> const& value)
{
    return value ? SchemaText(*value) : std::string { "none" };
}

/// @return @p value as text for a schema difference: `name(column, ...)`, then ` unique` for a unique index.
inline std::string SchemaText(Lightweight::SqlSchema::IndexDefinition const& value)
{
    return std::format("{}{}{}", value.name, ColumnListText(value.columns), value.isUnique ? " unique" : "");
}

/// @return @p values as text for a schema difference: `[a, b, ...]`, in order.
template <typename T>
std::string SchemaText(std::vector<T> const& values)
{
    auto text = std::string { "[" };
    for (auto const& value: values)
        text += std::format("{}{}", text.size() == 1 ? "" : ", ", SchemaText(value));
    return text + "]";
}

/// @return The names of @p items (tables or columns), in order.
template <typename T>
std::vector<std::string> NamesOf(std::vector<T> const& items)
{
    auto names = std::vector<std::string> {};
    names.reserve(items.size());
    for (auto const& item: items)
        names.push_back(item.name);
    return names;
}

/// @return The item of @p items named @p name, or nullptr.
template <typename T>
T const* FindNamed(std::vector<T> const& items, std::string const& name)
{
    auto const found = std::ranges::find(items, name, &T::name);
    return found == items.end() ? nullptr : &*found;
}

/// Creates the schema of the parity test (every column type Lightweight creates) through @p connection, a native one:
/// every SqlColumnTypeDefinition alternative, a required and a nullable column, a default, an auto-increment key, a
/// composite key, a unique column and a foreign key.
/// @param connection The native connection to create the tables with.
inline void CreateLightweightTypesSchema(Lightweight::SqlConnection& connection)
{
    auto stmt = Lightweight::SqlStatement { connection };
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        using namespace Lightweight;
        using namespace Lightweight::SqlColumnTypeDefinitions;
        migration.CreateTable("Parent").PrimaryKeyWithAutoIncrement("id", Bigint {});
        migration.CreateTable("AllTypes")
            .PrimaryKeyWithAutoIncrement("id", Bigint {})
            .Column("c_bigint", Bigint {})
            .Column("c_binary", Binary { 16 })
            .Column("c_bool", Bool {})
            .Column("c_char", Char { 3 })
            .Column("c_date", Date {})
            .Column("c_datetime", DateTime {})
            .Column("c_decimal", Decimal { .precision = 10, .scale = 2 })
            .Column("c_guid", Guid {})
            .Column("c_integer", Integer {})
            .Column("c_nchar", NChar { 4 })
            .Column("c_nvarchar", NVarchar { .size = 30 })
            .Column("c_real24", Real { .precision = 24 })
            .Column("c_real53", Real { .precision = 53 })
            .Column("c_smallint", Smallint {})
            .Column("c_text", Text {})
            .Column("c_time", Time {})
            .Column("c_timestamp", Timestamp {})
            .Column("c_tinyint", Tinyint {})
            .Column("c_varbinary", VarBinary { .size = 50 })
            .RequiredColumn("c_varchar", Varchar { .size = 20 })
            .Column(SqlColumnDeclaration { .name = "c_default", .type = Integer {}, .defaultValue = "42" })
            .ForeignKey(
                "parent_id", Bigint {}, SqlForeignKeyReferenceDefinition { .tableName = "Parent", .columnName = "id" });
        migration.CreateTable("Composite")
            .Column(SqlColumnDeclaration { .name = "a",
                                           .type = Integer {},
                                           .primaryKey = SqlPrimaryKeyType::MANUAL,
                                           .required = true,
                                           .primaryKeyIndex = 1 })
            .Column(SqlColumnDeclaration { .name = "b",
                                           .type = Varchar { .size = 10 },
                                           .primaryKey = SqlPrimaryKeyType::MANUAL,
                                           .required = true,
                                           .primaryKeyIndex = 2 })
            .Column("u", Integer {})
            .Unique();
    });
}

/// @return The table of @p tables named @p table; fails the test when there is none.
inline Lightweight::SqlSchema::Table const& TableNamed(Lightweight::SqlSchema::TableList const& tables,
                                                       std::string_view table)
{
    auto const found = std::ranges::find(tables, table, &Lightweight::SqlSchema::Table::name);
    REQUIRE(found != tables.end());
    return *found;
}

/// @return The column of @p table named @p name; fails the test when there is none.
inline Lightweight::SqlSchema::Column const& ColumnNamed(Lightweight::SqlSchema::Table const& table, std::string_view name)
{
    auto const found = std::ranges::find(table.columns, name, &Lightweight::SqlSchema::Column::name);
    REQUIRE(found != table.columns.end());
    return *found;
}

/// @return The column @p column of the table of @p tables named @p table; fails the test when there is none.
inline Lightweight::SqlSchema::Column const& ColumnNamed(Lightweight::SqlSchema::TableList const& tables,
                                                         std::string_view table,
                                                         std::string_view column)
{
    return ColumnNamed(TableNamed(tables, table), column);
}

/// @return @p table summarized for a comparison: its columns, primary keys, unique columns and indexes.
inline std::string TableSummary(Lightweight::SqlSchema::Table const& table)
{
    auto uniqueColumns = std::vector<std::string> {};
    for (auto const& column: table.columns)
        if (column.isUnique)
            uniqueColumns.push_back(column.name);
    return std::format("{}: columns {}, primary keys {}, unique {}, indexes {}, foreign keys {}, external {}",
                       table.name,
                       SchemaText(NamesOf(table.columns)),
                       SchemaText(table.primaryKeys),
                       SchemaText(uniqueColumns),
                       SchemaText(table.indexes),
                       SchemaText(table.foreignKeys),
                       SchemaText(table.externalForeignKeys));
}

/// @return @p tables summarized for a comparison, one TableSummary per table, separated by "; ".
inline std::string SchemaSummary(Lightweight::SqlSchema::TableList const& tables)
{
    auto text = std::string {};
    for (auto const& table: tables)
        text += std::format("{}{}", text.empty() ? "" : "; ", TableSummary(table));
    return text;
}

/// @param text A text to put between single quotes of an SQL string literal.
/// @return @p text with every single quote doubled, so a temp path holding one does not end the literal.
inline std::string EscapedForLiteral(std::string const& text)
{
    auto result = std::string {};
    for (auto const ch: text)
    {
        if (ch == '\'')
            result += '\'';
        result += ch;
    }
    return result;
}

} // namespace SchemaTestSupport
