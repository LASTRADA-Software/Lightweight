// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../Api.hpp"
#include "../SqlQueryFormatter.hpp"
#include "../SqlSchema.hpp"
#include "../SqlStatement.hpp"
#include "SqlBackup.hpp"

#include <expected>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace Lightweight::SqlBackup::detail
{

/// Tells whether a backup reads the values of a column as text that the source database reads as the same values again.
///
/// So are the columns of a SQLite type that the driver would round or misread, and those that hold a value their type
/// cannot represent (SqlSchema::Column::holdsForeignValues).
/// @param formatter The formatter of the source database.
/// @param column The column.
/// @return Whether the column is read with SqlQueryFormatter::VerbatimColumnExpression().
[[nodiscard]] LIGHTWEIGHT_API bool IsReadVerbatim(SqlQueryFormatter const& formatter, SqlSchema::Column const& column);

/// Names a table in a query that reads the rows to back up: without those of tables that inherit from it.
/// @param formatter The formatter of the source database.
/// @param table The table.
/// @return The quoted name, with `ONLY` in front where it takes that.
[[nodiscard]] LIGHTWEIGHT_API std::string SourceTableReference(SqlQueryFormatter const& formatter,
                                                               SqlSchema::Table const& table);

/// Adapts the tables a schema scan found to what an archive can hold.
///
/// Drops the partitions of a table that is backed up itself, whose rows it has, and the defaults that draw from a
/// sequence, which is not archived; notes in SqlSchema::Table::undescribed what a restore will not bring back.
/// @param stmt A statement on the source database.
/// @param tables The tables; adapted in place.
/// @param progress Receives a warning when the database cannot be asked.
LIGHTWEIGHT_API void AdaptTablesToArchive(SqlStatement& stmt, SqlSchema::TableList& tables, ProgressManager& progress);

/// Finds the columns with a value that their type cannot represent (SqlQueryFormatter::ForeignValuesCondition()), and
/// sets SqlSchema::Column::holdsForeignValues for them. Reads every row of a table with a column that could have one.
/// @param stmt A statement on the source database.
/// @param tables The tables; adapted in place.
/// @param progress Receives a warning when a table cannot be read.
LIGHTWEIGHT_API void FindForeignValues(SqlStatement& stmt, SqlSchema::TableList& tables, ProgressManager& progress);

/// Writes a column default of one database the way another one does.
///
/// Knows the clock and UUID functions, booleans, the casts of PostgreSQL, string prefixes and the outer parentheses of
/// SQL Server. Everything else is returned as it is, for SqlQueryFormatter::ColumnDefaultProblem() to judge.
/// @param target The formatter of the target database.
/// @param type The type of the column.
/// @param expression The default, as the catalog of the source database reports it.
/// @return The default for the target database.
[[nodiscard]] LIGHTWEIGHT_API std::string TranslateColumnDefault(SqlQueryFormatter const& target,
                                                                 SqlColumnTypeDefinition const& type,
                                                                 std::string_view expression);

/// Adapts the tables of an archive to the database they are restored into: the names of schemas, the types of text,
/// and column defaults.
/// @param tableMap The tables of the archive; adapted in place. The keys stay.
/// @param sourceServerType The DBMS the archive was taken from.
/// @param target The formatter of the target database.
/// @param progress Receives a warning for what is left out.
/// @return Nothing, or why the tables cannot be restored into the target.
[[nodiscard]] LIGHTWEIGHT_API std::expected<void, std::string> AdaptTablesToTarget(
    std::map<std::string, TableInfo>& tableMap,
    SqlServerType sourceServerType,
    SqlQueryFormatter const& target,
    ProgressManager& progress);

/// Tells whether a decimal keeps its digits in a column that stores it as a `double`.
/// @param text The decimal, in plain notation.
/// @return Whether the digits come back; @c true for a text that is no such decimal.
[[nodiscard]] LIGHTWEIGHT_API bool SurvivesAsDouble(std::string_view text);

} // namespace Lightweight::SqlBackup::detail
