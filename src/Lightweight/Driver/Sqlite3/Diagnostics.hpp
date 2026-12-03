// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../../Api.hpp"
#include "../../SqlError.hpp"

#include <string_view>

/// @file
/// The diagnostics of the SQLite3 driver: how a SQLite result code becomes a @ref Lightweight::SqlErrorInfo.
///
/// SQLite reports a result code and a message, no SQLSTATE. The driver derives one from a descriptor table, so
/// the library's error classification (@c SqlErrorDetection.hpp, the retry policies) answers for the native
/// driver as it does for an ODBC driver: constraint violations land in class 23, a busy or locked database in
/// the retryable @c 40001, a failed open in @c HY000.

namespace Lightweight::Driver::Sqlite3
{

/// @brief The SQLSTATE of a SQLite failure.
///
/// Looked up in a table ordered most specific first: a row matches the full extended result code, or only
/// its primary code (the low 8 bits) where the row says so; the rows for @c SQLITE_ERROR also look for a
/// fragment of SQLite's message (@c "no such table", @c "no such column", @c "already exists",
/// @c "syntax error"), since SQLite reports those with no more specific code.
///
/// @param extendedResultCode The extended result code of the failure.
/// @param message SQLite's message for it.
/// @return The SQLSTATE of the first matching row; @c "HY000" when no row matches.
[[nodiscard]] LIGHTWEIGHT_API std::string_view SqlStateFromResultCode(int extendedResultCode,
                                                                      std::string_view message) noexcept;

/// @brief The diagnostics of a SQLite failure.
/// @param extendedResultCode The extended result code of the failure; it becomes the native error code.
/// @param message SQLite's message for it, verbatim.
/// @return The diagnostics, with the SQLSTATE of @c SqlStateFromResultCode.
[[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo MakeErrorInfo(int extendedResultCode, std::string_view message);

} // namespace Lightweight::Driver::Sqlite3
