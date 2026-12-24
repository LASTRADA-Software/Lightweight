// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Driver/Concept.hpp"
#include "SqlError.hpp"
#include "SqlServerType.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace Lightweight
{

/// Detects if an error indicates "table already exists".
///
/// @param error The SQL error info
/// @param serverType The database server type
/// @return true if this is a "table already exists" error
[[nodiscard]] inline bool IsTableAlreadyExistsError(SqlErrorInfo const& error, SqlServerType serverType) noexcept
{
    switch (serverType)
    {
        case SqlServerType::MICROSOFT_SQL:
            // SQLSTATE 42S01 = Base table or view already exists
            // Native error 2714 = "There is already an object named '...' in the database"
            return error.sqlState == "42S01" || error.nativeErrorCode == 2714;
        case SqlServerType::POSTGRESQL:
            // SQLSTATE 42P07 = duplicate_table
            return error.sqlState == "42P07";
        case SqlServerType::SQLITE:
            // SQLite uses generic SQLSTATE, check message
            return error.message.contains("already exists");
        case SqlServerType::MYSQL:
            // SQLSTATE 42S01 = Base table or view already exists
            // Native error 1050 = "Table '...' already exists"
            return error.sqlState == "42S01" || error.nativeErrorCode == 1050;
        default:
            // Fallback: check message for common pattern
            return error.message.contains("already exists");
    }
}

/// Detects if an error indicates "table not found".
///
/// @param error The SQL error info
/// @param serverType The database server type
/// @return true if this is a "table not found" error
[[nodiscard]] inline bool IsTableNotFoundError(SqlErrorInfo const& error, SqlServerType serverType) noexcept
{
    switch (serverType)
    {
        case SqlServerType::MICROSOFT_SQL:
            // SQLSTATE 42S02 = Base table or view not found
            // Native error 208 = "Invalid object name '...'"
            return error.sqlState == "42S02" || error.nativeErrorCode == 208;
        case SqlServerType::POSTGRESQL:
            // SQLSTATE 42P01 = undefined_table
            return error.sqlState == "42P01";
        case SqlServerType::SQLITE:
            // SQLite uses generic SQLSTATE, check message
            return error.message.contains("no such table");
        case SqlServerType::MYSQL:
            // SQLSTATE 42S02 = Base table or view not found
            // Native error 1146 = "Table '...' doesn't exist"
            return error.sqlState == "42S02" || error.nativeErrorCode == 1146;
        default:
            // Fallback: check message for common patterns
            return error.message.contains("not found") || error.message.contains("no such")
                   || error.message.contains("does not exist");
    }
}

/// Detects if an error is bind-class: the driver cannot bind or convert a parameter of the statement,
/// which fails every row of a batch alike, so retrying or isolating rows would only repeat it.
///
/// @param error The SQL error info
/// @return true for SQLSTATE `HYC00` (optional feature not implemented), `HY003` (invalid application
///         buffer type), `HY004` (invalid SQL data type) and `07006` (restricted data type attribute
///         violation)
[[nodiscard]] inline bool IsBindClassError(SqlErrorInfo const& error) noexcept
{
    constexpr auto BindClassStates = std::array<std::string_view, 4> { "HYC00", "HY003", "HY004", "07006" };
    return std::ranges::contains(BindClassStates, std::string_view { error.sqlState });
}

/// Detects if an operation failed because the driver the statement or connection is bound to does not
/// provide it (see @c Driver::NotSupportedByDriver).
///
/// A real ODBC driver manager reports the same SQLSTATE for a function its driver lacks ("driver does not
/// support this function"), and that matches too.
///
/// @param error The SQL error info
/// @return true for SQLSTATE `IM001` (@ref SqlStateNotSupportedByDriver)
[[nodiscard]] inline bool IsNotSupportedByDriverError(SqlErrorInfo const& error) noexcept
{
    return error.sqlState == SqlStateNotSupportedByDriver;
}

/// Detects if a statement failed because its query timeout expired (see @c SqlStatement::SetQueryTimeout).
///
/// SQL Server reports SQLSTATE `HYT00`. psqlODBC implements the timeout through PostgreSQL's `statement_timeout`,
/// so PostgreSQL reports `57014` (query_canceled), which it also reports for an explicit cancel: the only text
/// telling those two apart is the server's message, and that is translated by `lc_messages`. A statement that
/// is never cancelled by hand therefore sees `57014` only from its timeout.
///
/// @param error The SQL error info
/// @return true for SQLSTATE `HYT00` and `57014`
[[nodiscard]] inline bool IsQueryTimeoutError(SqlErrorInfo const& error) noexcept
{
    constexpr auto QueryTimeoutStates = std::array<std::string_view, 2> { "HYT00", "57014" };
    return std::ranges::contains(QueryTimeoutStates, std::string_view { error.sqlState });
}

/// Detects if an error is transient (retryable).
///
/// Transient errors are temporary conditions that may succeed if retried,
/// such as connection issues, timeouts, or database locks.
///
/// A login that the server refused is not transient.
///
/// @param error The SQL error info
/// @return true if this is a transient error that may be retried
[[nodiscard]] inline bool IsTransientError(SqlErrorInfo const& error) noexcept
{
    std::string_view state = error.sqlState;

    // Connection errors (SQLSTATE Class 08)
    // 08001 = Unable to connect
    // 08003 = Connection does not exist
    // 08004 = Connection rejected
    // 08006 = Connection failure
    // 08007 = Transaction resolution unknown
    //
    // psqlODBC reports a refused login with 08001 as well. Trying again does not make the credentials right,
    // and repeated failures may lock the account.
    if (state.starts_with("08"))
    {
        constexpr auto RefusedLoginMessages = std::array<std::string_view, 3> {
            "authentication failed",
            "no password supplied",
            "no pg_hba.conf entry",
        };
        return std::ranges::none_of(RefusedLoginMessages,
                                    [&](std::string_view text) { return error.message.contains(text); });
    }

    // Timeout errors
    // HYT00 = Timeout expired
    // HYT01 = Connection timeout expired
    if (state == "HYT00" || state == "HYT01")
        return true;

    // Transaction rollback (SQLSTATE Class 40)
    // 40001 = Serialization failure (deadlock)
    // 40002 = Transaction integrity constraint violation
    // 40003 = Statement completion unknown
    if (state.starts_with("40"))
        return true;

    // SQLite-specific busy/locked conditions
    if (error.message.contains("database is locked"))
        return true;
    if (error.message.contains("database table is locked"))
        return true;
    if (error.message.contains("SQLITE_BUSY"))
        return true;
    if (error.message.contains("SQLITE_LOCKED"))
        return true;

    // SQL Server specific transient errors
    // Native error codes for transient conditions
    switch (error.nativeErrorCode)
    {
        case 1205: // Deadlock victim (SQL Server)
        case 1222: // Lock request timeout (SQL Server)
        case -2:   // Timeout (SQL Server)
            return true;
        default:
            break;
    }

    return false;
}

/// Detects if an error indicates a unique constraint violation.
///
/// @param error The SQL error info
/// @param serverType The database server type
/// @return true if this is a unique constraint violation error
[[nodiscard]] inline bool IsUniqueConstraintViolation(SqlErrorInfo const& error, SqlServerType serverType) noexcept
{
    switch (serverType)
    {
        case SqlServerType::MICROSOFT_SQL:
            // SQLSTATE 23000 = Integrity constraint violation
            // Native error 2627 = Violation of UNIQUE KEY constraint
            // Native error 2601 = Cannot insert duplicate key row
            return error.nativeErrorCode == 2627 || error.nativeErrorCode == 2601;
        case SqlServerType::POSTGRESQL:
            // SQLSTATE 23505 = unique_violation
            return error.sqlState == "23505";
        case SqlServerType::SQLITE:
            // SQLite uses generic SQLSTATE, check message
            return error.message.contains("UNIQUE constraint failed");
        case SqlServerType::MYSQL:
            // Native error 1062 = Duplicate entry for key
            return error.nativeErrorCode == 1062;
        default:
            return error.sqlState == "23000" || error.sqlState == "23505";
    }
}

/// Detects if an error indicates a foreign key constraint violation.
///
/// @param error The SQL error info
/// @param serverType The database server type
/// @return true if this is a foreign key constraint violation error
[[nodiscard]] inline bool IsForeignKeyViolation(SqlErrorInfo const& error, SqlServerType serverType) noexcept
{
    switch (serverType)
    {
        case SqlServerType::MICROSOFT_SQL:
        {
            // Native error 547 = The INSERT/UPDATE/DELETE statement conflicted with the FOREIGN KEY, REFERENCE or
            // CHECK constraint "name". The kind stands in front of the name, which may contain any text.
            auto const description = std::string_view { error.message }.substr(0, error.message.find('"'));
            return error.nativeErrorCode == 547
                   && (description.contains("FOREIGN KEY") || description.contains("REFERENCE"));
        }
        case SqlServerType::POSTGRESQL:
            // SQLSTATE 23503 = foreign_key_violation
            return error.sqlState == "23503";
        case SqlServerType::SQLITE:
            // SQLite uses generic SQLSTATE, check message
            return error.message.contains("FOREIGN KEY constraint failed");
        case SqlServerType::MYSQL:
            // Native error 1451 = Cannot delete or update a parent row
            // Native error 1452 = Cannot add or update a child row
            return error.nativeErrorCode == 1451 || error.nativeErrorCode == 1452;
        default:
            return error.sqlState == "23503";
    }
}

} // namespace Lightweight
