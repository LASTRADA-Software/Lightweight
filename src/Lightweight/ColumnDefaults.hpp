// SPDX-License-Identifier: Apache-2.0
//
// How the default of a column is written in one database and in another. Internal to the library.

#pragma once

#include "Api.hpp"
#include "SqlColumnTypeDefinitions.hpp"
#include "SqlQueryFormatter.hpp"

#include <string>
#include <string_view>

namespace Lightweight::detail
{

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

} // namespace Lightweight::detail
