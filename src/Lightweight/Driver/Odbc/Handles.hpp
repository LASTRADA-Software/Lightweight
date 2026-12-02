// SPDX-License-Identifier: Apache-2.0

#pragma once

// <sql.h> below needs a few symbols resolved first — see SqlOdbcPrelude.hpp's header comment.
#include "../../Api.hpp"
#include "../../SqlBindingTypes.hpp"
#include "../../SqlError.hpp"
#include "../Concept.hpp"
#include "SqlOdbcPrelude.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>

#include <sql.h>
#include <sqlext.h>
#include <sqlspi.h>
#include <sqltypes.h>

namespace Lightweight
{
class SqlConnection;
class SqlStatement;
} // namespace Lightweight

namespace Lightweight::Driver::Odbc
{

/// @brief The native ODBC statement handle type (@c SQLHSTMT), for ODBC-only API outside this directory.
using NativeStatementHandle = SQLHSTMT;

/// @brief The native ODBC connection handle type (@c SQLHDBC), for ODBC-only API outside this directory.
using NativeConnectionHandle = SQLHDBC;

/// @brief The native ODBC return code type (@c SQLRETURN), for ODBC-only API outside this directory.
using NativeResult = SQLRETURN;

/// @brief The ODBC driver's statement handle struct.
struct Statement
{
    /// The native ODBC statement handle.
    SQLHSTMT handle {};

    /// Compares the native handles.
    bool operator==(Statement const&) const = default;
};

/// @brief The ODBC driver's connection handle struct.
struct Connection
{
    /// The native ODBC environment handle; null for a borrowed connection.
    SQLHENV env {};

    /// The native ODBC connection handle.
    SQLHDBC dbc {};

    /// Compares the native handles.
    bool operator==(Connection const&) const = default;
};

/// @brief The ODBC driver: names its handle structs and its driver id.
struct Driver
{
    /// The statement handle struct.
    using Statement = Odbc::Statement;

    /// The connection handle struct.
    using Connection = Odbc::Connection;

    /// The id the tagged handles carry for this driver.
    static constexpr SqlDriverId Id = SqlDriverId::Odbc;

    /// The driver's name, as error messages show it.
    static constexpr std::string_view Name = "ODBC";

    /// Parameter arrays (@c SQL_ATTR_PARAMSET_SIZE > 1) execute a whole batch in one @c SQLExecute.
    static constexpr bool SupportsParameterArrays = true;

    /// Row arrays (@c SQL_ATTR_ROW_ARRAY_SIZE > 1 with @c SQLFetchScroll) fetch a block of rows per call.
    static constexpr bool SupportsRowArrayFetch = true;

    /// Whether closing a connection destroys its statement handles, so that they must not be freed afterwards.
    /// True for ODBC: @c SQLFreeHandle on the connection frees the statements allocated on it.
    static constexpr bool StatementsDieWithConnection = true;

    /// Narrow (@c SQL_C_CHAR) text may be transcoded through the client codepage (psqlODBC does), so whether it
    /// round-trips byte-exact depends on the backend.
    static constexpr bool TranscodesNarrowText = true;

    /// The catalog is read with the ODBC catalog functions (@c SQLTables, @c SQLColumns, @c SQLStatistics, ...).
    static constexpr bool HasCatalogFunctions = true;
};

// static_assert(SqlDriver<Driver>) is in Connection.hpp, after the operations the concept requires.

/// @brief The native ODBC statement handle of @p stmt.
/// @param stmt Any statement, including a moved-from one.
/// @return The native handle, or @c SQL_NULL_HSTMT when the statement's handle is empty or belongs to
///         another driver.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE NativeStatementHandle NativeHandle(SqlStatement const& stmt) noexcept;

/// @brief The native ODBC connection handle of @p connection.
/// @param connection Any connection, including a closed or moved-from one.
/// @return The native handle, or @c SQL_NULL_HDBC when the connection's handle is empty or belongs to
///         another driver.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE NativeConnectionHandle NativeHandle(SqlConnection const& connection) noexcept;

// The neutral vocabulary must be bit-identical to ODBC's, so the ODBC driver converts for free.
static_assert(std::same_as<SqlColumnIndex, SQLUSMALLINT>, "SqlColumnIndex must be SQLUSMALLINT");
static_assert(std::same_as<SqlIndicator, SQLLEN>,
              "SqlIndicator must be the same type as SQLLEN on this platform; indicators are passed to ODBC by pointer");
static_assert(SqlNullData == SQL_NULL_DATA);
static_assert(SqlUnknownParameterType == SQL_UNKNOWN_TYPE);
// Driver-neutral code spells these ODBC integer types with the fixed-width standard types they are.
static_assert(std::same_as<std::int16_t, SQLSMALLINT>, "std::int16_t must be SQLSMALLINT");
static_assert(std::same_as<std::uint16_t, SQLUSMALLINT>, "std::uint16_t must be SQLUSMALLINT");
static_assert(std::same_as<std::size_t, SQLULEN>, "std::size_t must be SQLULEN; string binder sizes are passed to ODBC");
static_assert(std::to_underlying(SqlResult::Success) == SQL_SUCCESS);
static_assert(std::to_underlying(SqlResult::SuccessWithInfo) == SQL_SUCCESS_WITH_INFO);
static_assert(std::to_underlying(SqlResult::StillExecuting) == SQL_STILL_EXECUTING);
static_assert(std::to_underlying(SqlResult::NeedData) == SQL_NEED_DATA);
static_assert(std::to_underlying(SqlResult::NoData) == SQL_NO_DATA);
static_assert(std::to_underlying(SqlResult::ParamDataAvailable) == SQL_PARAM_DATA_AVAILABLE);
static_assert(std::to_underlying(SqlResult::Error) == SQL_ERROR);
static_assert(std::to_underlying(SqlResult::InvalidHandle) == SQL_INVALID_HANDLE);
static_assert(sizeof(SqlResult) == sizeof(SQLRETURN));
static_assert(std::to_underlying(SqlIsolationMode::ReadUncommitted) == SQL_TXN_READ_UNCOMMITTED);
static_assert(std::to_underlying(SqlIsolationMode::ReadCommitted) == SQL_TXN_READ_COMMITTED);
static_assert(std::to_underlying(SqlIsolationMode::RepeatableRead) == SQL_TXN_REPEATABLE_READ);
static_assert(std::to_underlying(SqlIsolationMode::Serializable) == SQL_TXN_SERIALIZABLE);

// SqlError's return-code enumerators carry ODBC's values, so an error_code built from either compares equal.
static_assert(std::to_underlying(SqlError::SUCCESS) == SQL_SUCCESS);
static_assert(std::to_underlying(SqlError::SUCCESS_WITH_INFO) == SQL_SUCCESS_WITH_INFO);
static_assert(std::to_underlying(SqlError::NODATA) == SQL_NO_DATA);
static_assert(std::to_underlying(SqlError::FAILURE) == SQL_ERROR);
static_assert(std::to_underlying(SqlError::INVALID_HANDLE) == SQL_INVALID_HANDLE);
static_assert(std::to_underlying(SqlError::STILL_EXECUTING) == SQL_STILL_EXECUTING);
static_assert(std::to_underlying(SqlError::NEED_DATA) == SQL_NEED_DATA);
static_assert(std::to_underlying(SqlError::PARAM_DATA_AVAILABLE) == SQL_PARAM_DATA_AVAILABLE);
static_assert(std::to_underlying(SqlError::NO_DATA_FOUND) == SQL_NO_DATA_FOUND);

} // namespace Lightweight::Driver::Odbc
