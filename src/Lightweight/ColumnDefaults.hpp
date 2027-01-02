// SPDX-License-Identifier: Apache-2.0
//
// How the default of a column is written in one database and in another. Internal to the library.

#pragma once

#include "Api.hpp"
#include "SqlColumnTypeDefinitions.hpp"
#include "SqlQueryFormatter.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace Lightweight::detail
{

/// Writes a column default of one database the way another one does.
///
/// Knows the clock and UUID functions, booleans, the casts of PostgreSQL, string prefixes and the outer parentheses of
/// SQL Server, binary literals, and, for a target that stores dates as text, how it writes them. Everything else is returned
/// as it is, for SqlQueryFormatter::ColumnDefaultProblem() to judge.
/// @param target The formatter of the target database.
/// @param type The type of the column.
/// @param expression The default, as the catalog of the source database reports it.
/// @return The default for the target database.
[[nodiscard]] LIGHTWEIGHT_API std::string TranslateColumnDefault(SqlQueryFormatter const& target,
                                                                 SqlColumnTypeDefinition const& type,
                                                                 std::string_view expression);

/// Writes the literal of a date, or of a date and time, the way SQLite stores a bound value of the type.
/// @param type The type of the column.
/// @param literal The literal, such as `'20240102'` or `'2024-01-02T03:04'`.
/// @return `'2024-01-02'`, or `'2024-01-02 03:04:00.000'` for a type with a time of day; nothing for another type, one
/// with a time zone, and another literal.
[[nodiscard]] LIGHTWEIGHT_API std::optional<std::string> CanonicalTemporalLiteral(SqlColumnTypeDefinition const& type,
                                                                                  std::string_view literal);

} // namespace Lightweight::detail
