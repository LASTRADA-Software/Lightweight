// SPDX-License-Identifier: Apache-2.0

#include "Catalog.hpp"
#include "Diagnostics.hpp"
#include "SqlOdbcWide.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <expected>
#include <string>
#include <string_view>

namespace Lightweight::Driver::Odbc
{

using ::Lightweight::detail::CallWithOdbcText;
using ::Lightweight::detail::OdbcEntryPoint;

SqlResult OpenTablesCatalog(Statement const& stmt, CatalogObjectName const& tables, bool wideText)
{
    return ToResult(CallWithOdbcText(
        wideText,
        [&]<typename Text>(Text& catalogName, Text& schemaName, Text& tableNameText) {
            return OdbcEntryPoint<Text>(&SQLTablesW, &SQLTables)(stmt.handle,
                                                                 catalogName.data(),
                                                                 catalogName.length(),
                                                                 schemaName.data(),
                                                                 schemaName.length(),
                                                                 tableNameText.data(),
                                                                 tableNameText.length(),
                                                                 nullptr,
                                                                 0);
        },
        tables.catalog,
        tables.schema,
        tables.name));
}

SqlResult OpenColumnsCatalog(Statement const& stmt, CatalogObjectName const& table, bool wideText)
{
    return ToResult(CallWithOdbcText(
        wideText,
        [&]<typename Text>(Text& catalogName, Text& schemaName, Text& describedTable) {
            return OdbcEntryPoint<Text>(&SQLColumnsW, &SQLColumns)(stmt.handle,
                                                                   catalogName.data(),
                                                                   catalogName.length(),
                                                                   schemaName.data(),
                                                                   schemaName.length(),
                                                                   describedTable.data(),
                                                                   describedTable.length(),
                                                                   nullptr /* column name */,
                                                                   0 /* column name length */);
        },
        table.catalog,
        table.schema,
        table.name));
}

SqlResult OpenPrimaryKeysCatalog(Statement const& stmt, CatalogObjectName const& table, bool wideText)
{
    return ToResult(CallWithOdbcText(
        wideText,
        [&]<typename Text>(Text& catalogName, Text& schemaName, Text& tableName) {
            return OdbcEntryPoint<Text>(&SQLPrimaryKeysW, &SQLPrimaryKeys)(stmt.handle,
                                                                           catalogName.data(),
                                                                           catalogName.length(),
                                                                           schemaName.data(),
                                                                           schemaName.length(),
                                                                           tableName.data(),
                                                                           tableName.length());
        },
        table.catalog,
        table.schema,
        table.name));
}

SqlResult OpenForeignKeysCatalog(Statement const& stmt,
                                 CatalogObjectName const& primaryKeyTable,
                                 CatalogObjectName const& foreignKeyTable,
                                 bool wideText)
{
    return ToResult(CallWithOdbcText(
        wideText,
        [&]<typename Text>(
            Text& pkCatalog, Text& pkSchemaName, Text& pkTableName, Text& fkCatalog, Text& fkSchemaName, Text& fkTableName) {
            return OdbcEntryPoint<Text>(&SQLForeignKeysW, &SQLForeignKeys)(stmt.handle,
                                                                           pkCatalog.data(),
                                                                           pkCatalog.length(),
                                                                           pkSchemaName.data(),
                                                                           pkSchemaName.length(),
                                                                           pkTableName.data(),
                                                                           pkTableName.length(),
                                                                           fkCatalog.data(),
                                                                           fkCatalog.length(),
                                                                           fkSchemaName.data(),
                                                                           fkSchemaName.length(),
                                                                           fkTableName.data(),
                                                                           fkTableName.length());
        },
        primaryKeyTable.catalog,
        primaryKeyTable.schema,
        primaryKeyTable.name,
        foreignKeyTable.catalog,
        foreignKeyTable.schema,
        foreignKeyTable.name));
}

SqlResult OpenStatisticsCatalog(Statement const& stmt, CatalogObjectName const& table, bool uniqueOnly, bool wideText)
{
    auto const indexType = static_cast<SQLUSMALLINT>(uniqueOnly ? SQL_INDEX_UNIQUE : SQL_INDEX_ALL);
    return ToResult(CallWithOdbcText(
        wideText,
        [&]<typename Text>(Text& catalogName, Text& schemaName, Text& tableName) {
            return OdbcEntryPoint<Text>(&SQLStatisticsW, &SQLStatistics)(stmt.handle,
                                                                         catalogName.data(),
                                                                         catalogName.length(),
                                                                         schemaName.data(),
                                                                         schemaName.length(),
                                                                         tableName.data(),
                                                                         tableName.length(),
                                                                         indexType,
                                                                         SQL_ENSURE);
        },
        table.catalog,
        table.schema,
        table.name));
}

std::expected<std::string, SqlErrorInfo> SearchPatternEscape(Connection const& connection)
{
    auto buffer = std::array<SQLCHAR, 32> {};
    auto length = SQLSMALLINT {};
    if (!SQL_SUCCEEDED(SQLGetInfo(
            connection.dbc, SQL_SEARCH_PATTERN_ESCAPE, buffer.data(), static_cast<SQLSMALLINT>(buffer.size()), &length)))
        return std::string {};
    auto const size = std::min(static_cast<std::size_t>(std::max<SQLSMALLINT>(length, 0)), buffer.size() - 1);
    return std::string { reinterpret_cast<char const*>(buffer.data()), size };
}

SqlResult OpenCatalog(Statement const& stmt, SqlCatalogRequest const& request)
{
    using enum SqlCatalogRequest::Kind;
    auto const table = CatalogObjectName { .catalog = request.catalog, .schema = request.schema, .name = request.table };
    // Every path calls a catalog function, so a failure always leaves that function's diagnostic on the statement.
    // The switch names every kind and has no default, so a kind added to SqlCatalogRequest::Kind is a -Wswitch error
    // here rather than a silent SQLStatistics call; only a value outside the enumeration reaches the call after it.
    switch (request.kind)
    {
        case Tables:
            return OpenTablesCatalog(stmt, table, request.wideText);
        case Columns:
            return OpenColumnsCatalog(stmt, table, request.wideText);
        case PrimaryKeys:
            return OpenPrimaryKeysCatalog(stmt, table, request.wideText);
        case ForeignKeys:
            return OpenForeignKeysCatalog(
                stmt,
                table,
                { .catalog = request.foreignCatalog, .schema = request.foreignSchema, .name = request.foreignTable },
                request.wideText);
        case Statistics:
            break;
    }
    return OpenStatisticsCatalog(stmt, table, request.uniqueOnly, request.wideText);
}

} // namespace Lightweight::Driver::Odbc
