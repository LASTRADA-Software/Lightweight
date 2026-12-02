// SPDX-License-Identifier: Apache-2.0

#pragma once

// <sql.h> below needs a few symbols resolved first — see SqlOdbcPrelude.hpp's header comment.
#include "../../Api.hpp"
#include "../../SqlBindingTypes.hpp"
#include "../../SqlError.hpp"
#include "../Concept.hpp"
#include "Handles.hpp"
#include "SqlOdbcPrelude.hpp"

#include <expected>
#include <string>
#include <string_view>

#include <sql.h>
#include <sqlext.h>

/// @file
/// The catalog operations of the ODBC driver: the ODBC catalog functions (@c SQLTables, @c SQLColumns,
/// @c SQLPrimaryKeys, @c SQLForeignKeys, @c SQLStatistics) that SqlSchema runs to read a database's schema.
/// Each opens the catalog result set on the statement and leaves it there; the caller reads it by column
/// position, as the ODBC specification lays it out.
///
/// Every function is a thin wrapper: the same ODBC call with the same arguments as the code it was moved
/// from, and the return code handed back as @c Lightweight::SqlResult so that the caller keeps its check
/// at the same point. Text arguments go to the W entry point as UTF-16 when @p wideText is set, otherwise
/// to the ANSI entry point with the UTF-8 bytes unchanged (see SqlConnection::AcceptsWideQueryText()).
/// An empty text argument is passed as a null pointer with length 0.

namespace Lightweight::Driver::Odbc
{

/// @brief The three-part name of a catalog object (a table, or a search pattern for tables), so that the
/// parts are passed by name rather than as adjacent strings that could be swapped silently.
struct CatalogObjectName
{
    /// The catalog (database) name; empty for none.
    std::string_view catalog;
    /// The schema name; empty for none.
    std::string_view schema;
    /// The object name or search pattern; what an empty one means is documented per function.
    std::string_view name;
};

/// @brief Opens the @c SQLTables result set of the tables of @p tables' catalog and schema, narrowed to its
/// name search pattern. No table type is passed (null pointer, length 0).
/// @param stmt The statement to open the result set on.
/// @param tables The catalog name, the schema name and the table name search pattern (empty for all tables).
/// @param wideText Whether to call @c SQLTablesW rather than @c SQLTables.
/// @return The result of @c SQLTables.
/// @note Reached through the concept's @c OpenCatalog (see @c OpenCatalog below), which shared code calls with a
///       @ref Lightweight::Driver::SqlCatalogRequest.
[[nodiscard]] LIGHTWEIGHT_API SqlResult OpenTablesCatalog(Statement const& stmt,
                                                          CatalogObjectName const& tables,
                                                          bool wideText);

/// @brief Opens the @c SQLColumns result set of every column of @p table (no column name: null pointer,
/// length 0).
/// @param stmt The statement to open the result set on.
/// @param table The catalog name, the schema name and the table name.
/// @param wideText Whether to call @c SQLColumnsW rather than @c SQLColumns.
/// @return The result of @c SQLColumns.
/// @note Reached through the concept's @c OpenCatalog (see @c OpenCatalog below), which shared code calls with a
///       @ref Lightweight::Driver::SqlCatalogRequest.
[[nodiscard]] LIGHTWEIGHT_API SqlResult OpenColumnsCatalog(Statement const& stmt,
                                                           CatalogObjectName const& table,
                                                           bool wideText);

/// @brief Opens the @c SQLPrimaryKeys result set of @p table.
/// @param stmt The statement to open the result set on.
/// @param table The catalog name, the schema name and the table name.
/// @param wideText Whether to call @c SQLPrimaryKeysW rather than @c SQLPrimaryKeys.
/// @return The result of @c SQLPrimaryKeys.
/// @note Reached through the concept's @c OpenCatalog (see @c OpenCatalog below), which shared code calls with a
///       @ref Lightweight::Driver::SqlCatalogRequest.
[[nodiscard]] LIGHTWEIGHT_API SqlResult OpenPrimaryKeysCatalog(Statement const& stmt,
                                                               CatalogObjectName const& table,
                                                               bool wideText);

/// @brief Opens the @c SQLForeignKeys result set of the foreign keys between the primary-key table and the
/// foreign-key table; an empty table name leaves that side open.
/// @param stmt The statement to open the result set on.
/// @param primaryKeyTable The catalog name, the schema name and the name (empty for any) of the
///                        primary-key table.
/// @param foreignKeyTable The catalog name, the schema name and the name (empty for any) of the
///                        foreign-key table.
/// @param wideText Whether to call @c SQLForeignKeysW rather than @c SQLForeignKeys.
/// @return The result of @c SQLForeignKeys.
/// @note Reached through the concept's @c OpenCatalog (see @c OpenCatalog below), which shared code calls with a
///       @ref Lightweight::Driver::SqlCatalogRequest.
[[nodiscard]] LIGHTWEIGHT_API SqlResult OpenForeignKeysCatalog(Statement const& stmt,
                                                               CatalogObjectName const& primaryKeyTable,
                                                               CatalogObjectName const& foreignKeyTable,
                                                               bool wideText);

/// @brief Opens the @c SQLStatistics result set of the indexes of @p table, with @c SQL_ENSURE.
/// @param stmt The statement to open the result set on.
/// @param table The catalog name, the schema name and the table name.
/// @param uniqueOnly @c SQL_INDEX_UNIQUE when set, otherwise @c SQL_INDEX_ALL.
/// @param wideText Whether to call @c SQLStatisticsW rather than @c SQLStatistics.
/// @return The result of @c SQLStatistics.
/// @note Reached through the concept's @c OpenCatalog (see @c OpenCatalog below), which shared code calls with a
///       @ref Lightweight::Driver::SqlCatalogRequest.
[[nodiscard]] LIGHTWEIGHT_API SqlResult OpenStatisticsCatalog(Statement const& stmt,
                                                              CatalogObjectName const& table,
                                                              bool uniqueOnly,
                                                              bool wideText);

/// @brief Reads the driver's @c SQL_SEARCH_PATTERN_ESCAPE string through the ANSI @c SQLGetInfo, into a
/// 32-byte buffer.
/// @param connection The connection to ask.
/// @return The escape string, or an empty string when the driver does not report it; never an error.
/// @note Part of the @ref Lightweight::Driver::SqlDriver concept, which every driver implements: it escapes the
///       search patterns of the catalog functions above. A driver without catalog functions
///       (Driver::HasCatalogFunctions is false) answers with the not-supported error: SqlSchema reads its catalog with
///       SQL, and the dialect's SqlCatalogQueries::searchPatternEscape states the escape, see
///       SqlQueryFormatter::CatalogQueries().
[[nodiscard]] LIGHTWEIGHT_API std::expected<std::string, SqlErrorInfo> SearchPatternEscape(Connection const& connection);

/// @brief Opens the catalog result set @p request names: calls @c OpenTablesCatalog, @c OpenColumnsCatalog,
/// @c OpenPrimaryKeysCatalog, @c OpenForeignKeysCatalog or @c OpenStatisticsCatalog with its arguments.
/// @param stmt The statement to open the result set on.
/// @param request The catalog function and its arguments; @c wideText chooses the W entry point.
/// @return The result of the catalog function.
/// @note Part of the @ref Lightweight::Driver::SqlDriver concept, which every driver implements: shared code reaches
///       the catalog functions only through it. A driver without catalog functions (Driver::HasCatalogFunctions is
///       false) fails it with the not-supported error; SqlSchema reads that driver's catalog with SQL instead, see
///       SqlQueryFormatter::CatalogQueries().
[[nodiscard]] LIGHTWEIGHT_API SqlResult OpenCatalog(Statement const& stmt, SqlCatalogRequest const& request);

} // namespace Lightweight::Driver::Odbc
