// SPDX-License-Identifier: Apache-2.0

#pragma once

// <sql.h> below needs a few symbols resolved first — see SqlOdbcPrelude.hpp's header comment.
#include "../../Api.hpp"
#include "../../SqlBindingTypes.hpp"
#include "../../SqlError.hpp"
#include "Diagnostics.hpp"
#include "Handles.hpp"
#include "SqlOdbcPrelude.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sql.h>
#include <sqlext.h>

/// @file
/// The statement operations of the ODBC driver: everything SqlStatement and its cursors ask an ODBC
/// statement handle to do. The first group is the statement half of the @ref Lightweight::Driver::SqlDriver
/// concept; the second group is ODBC-only (parameter and row arrays, column binding, describing), used
/// by code paths that exist only for the ODBC driver.
///
/// Every function is a thin wrapper: the same ODBC calls with the same arguments in the same order as
/// the code it was moved from, and the return code handed back as @c Lightweight::SqlResult so that the
/// caller decides how to check it (and keeps the fault seam of @c RequireSuccess at its call site).

namespace Lightweight::Driver::Odbc
{

/// @brief The count a driver writes back through a parameter-array or row-array attribute pointer
/// (@c SQL_ATTR_PARAMS_PROCESSED_PTR, @c SQL_ATTR_ROWS_FETCHED_PTR).
using ProcessedCount = SQLULEN;

/// @brief One element of a parameter-status or row-status array (@c SQL_ATTR_PARAM_STATUS_PTR,
/// @c SQL_ATTR_ROW_STATUS_PTR).
using RowStatus = SQLUSMALLINT;

/// @brief The parameter status of a parameter set the driver did not process (@c SQL_PARAM_UNUSED).
inline constexpr RowStatus ParamStatusUnused = SQL_PARAM_UNUSED;

/// @brief The parameter status of a parameter set that failed (@c SQL_PARAM_ERROR).
inline constexpr RowStatus ParamStatusError = SQL_PARAM_ERROR;

/// @brief The row status of a fetched row the driver could not convert (@c SQL_ROW_ERROR).
inline constexpr RowStatus RowStatusError = SQL_ROW_ERROR;

/// @brief The declared SQL type @c DescribeParameterTypes reports for a parameter it could not describe.
inline constexpr std::int16_t UnknownParameterType = SQL_UNKNOWN_TYPE;

/// @brief What @ref DescribeColumn reports about a result column.
struct ColumnDescription
{
    /// The @c SQL_* type code of the column.
    std::int16_t sqlType {};

    /// The column size (maximum character count for character columns); 0 when the driver cannot bound it.
    std::size_t columnSize {};
};

namespace detail
{
    /// @brief Packs an integral ODBC statement-attribute value into the @c SQLPOINTER ABI slot.
    ///
    /// @c SQLSetStmtAttr takes its value argument as @c SQLPOINTER. For attributes whose value is an
    /// integer (e.g. @c SQL_ATTR_ROW_ARRAY_SIZE, @c SQL_ATTR_ROW_BIND_TYPE), ODBC's documented
    /// convention is to pass the integer in the pointer slot. The bit-pattern is copied with
    /// @c std::memcpy instead of a cast so there is no integer-to-pointer conversion to reason about.
    ///
    /// @param value The integral attribute value to convey to ODBC.
    /// @return A @c SQLPOINTER carrying the same bit-pattern as @p value.
    [[nodiscard]] inline SQLPOINTER OdbcIntAttr(SQLULEN value) noexcept
    {
        static_assert(sizeof(SQLPOINTER) >= sizeof(SQLULEN),
                      "SQLPOINTER must be wide enough to carry an integral ODBC attribute value");
        SQLPOINTER ptr = nullptr;
        std::memcpy(static_cast<void*>(&ptr), &value, sizeof(value));
        return ptr;
    }
} // namespace detail

// {{{ The statement half of the SqlDriver concept

/// @brief Allocates a statement handle on @p connection.
/// @param connection The connection to allocate on.
/// @param stmt Receives the handle; it is written whatever the result (null on failure).
/// @return The result of @c SQLAllocHandle.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Allocate(Connection const& connection, Statement& stmt) noexcept;

/// @brief Frees the statement handle and leaves @p stmt empty.
/// @param stmt The statement to free; may be empty.
LIGHTWEIGHT_API void Free(Statement& stmt) noexcept;

/// @brief Gives up a statement handle whose connection session ended, and leaves @p stmt empty.
///
/// The driver freed the handle with the session (Close(), a re-connect), so it is not freed again: only the
/// record that its diagnostics are read through the ANSI entry points is dropped.
/// @param stmt The statement; may be empty.
LIGHTWEIGHT_API void Abandon(Statement& stmt) noexcept;

/// @brief Prepares @p query on the statement.
/// @param stmt The statement.
/// @param query The SQL text, UTF-8.
/// @param wideQueryText Whether to hand the text to the W entry point (as UTF-16); otherwise the ANSI
///                      entry point gets the UTF-8 bytes unchanged (see SqlConnection::AcceptsWideQueryText()).
/// @return The result of @c SQLPrepare.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Prepare(Statement& stmt, std::string_view query, bool wideQueryText);

/// @brief Executes the prepared statement with the currently bound parameters.
/// @param stmt The statement.
/// @return The result of @c SQLExecute; @c SqlResult::NoData for a searched UPDATE/DELETE that matched no rows.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE SqlResult Execute(Statement& stmt) noexcept
{
    return ToResult(SQLExecute(stmt.handle));
}

/// @brief Executes @p query directly, without preparing it.
/// @param stmt The statement.
/// @param query The SQL text, UTF-8.
/// @param wideQueryText As for @c Prepare.
/// @return The result of @c SQLExecDirect.
[[nodiscard]] LIGHTWEIGHT_API SqlResult ExecuteDirect(Statement& stmt, std::string_view query, bool wideQueryText);

/// @brief Fetches the next row of the result set into the bound columns.
/// @param stmt The statement.
/// @return The result of @c SQLFetch; @c SqlResult::NoData past the last row.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE SqlResult Fetch(Statement& stmt) noexcept
{
    return ToResult(SQLFetch(stmt.handle));
}

/// @brief Advances to the next pending result set.
/// @param stmt The statement.
/// @return The result of @c SQLMoreResults; @c SqlResult::NoData when none is pending.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE SqlResult MoreResults(Statement& stmt) noexcept
{
    return ToResult(SQLMoreResults(stmt.handle));
}

/// @brief Closes the cursor of a result set that was read to its end (@c SQLCloseCursor). Pending result
/// sets are left alone; the result is not reported.
/// @param stmt The statement.
LIGHTWEIGHT_API void CloseCursor(Statement& stmt) noexcept;

/// @brief Closes any open cursor and discards its pending rows (@c SQLFreeStmt with @c SQL_CLOSE), so the
/// handle can run another query. Pending result sets are left alone; the result is not reported.
/// @param stmt The statement.
/// @note Not part of the @ref Lightweight::Driver::SqlDriver concept: @c DiscardResults covers it there.
LIGHTWEIGHT_API void ReleaseCursor(Statement& stmt) noexcept;

/// @brief Hands the error of a result that nobody asked for to the @c SqlLogger (@c OnError), if the server reported it:
/// a statement of a batch failed unnoticed.
/// @param stmt The statement whose last call failed.
LIGHTWEIGHT_API void ReportDiscardedError(Statement const& stmt) noexcept;

/// @brief Drains every pending result set (@c SQLMoreResults until @c SQL_NO_DATA or an error), then closes
/// the cursor (@c ReleaseCursor), so the handle can run another query. An error met while draining ends
/// the drain; it reaches the logger only (@c ReportDiscardedError).
/// @param stmt The statement.
inline void DiscardResults(Statement& stmt) noexcept
{
    while (true)
    {
        auto const rc = MoreResults(stmt);
        if (rc == SqlResult::NoData)
            break;
        if (!Succeeded(rc))
        {
            ReportDiscardedError(stmt);
            break;
        }
    }
    ReleaseCursor(stmt);
}

/// @brief Unbinds every bound result column (@c SQLFreeStmt with @c SQL_UNBIND).
/// @param stmt The statement.
/// @return The result of @c SQLFreeStmt.
[[nodiscard]] LIGHTWEIGHT_API SqlResult UnbindColumns(Statement& stmt) noexcept;

/// @brief Drops every parameter binding (@c SQLFreeStmt with @c SQL_RESET_PARAMS).
/// @param stmt The statement.
/// @return The result of @c SQLFreeStmt.
[[nodiscard]] LIGHTWEIGHT_API SqlResult ResetParameters(Statement& stmt) noexcept;

/// @brief Restores single-row, column-bound parameter binding (the ODBC default) and unbinds the
/// parameter status and processed-count pointers. The results are not reported: resetting to defaults on
/// a live handle does not meaningfully fail.
/// @param stmt The statement.
LIGHTWEIGHT_API void ResetParameterArrays(Statement& stmt) noexcept;

/// @brief Reports the number of columns of the current result set.
/// @param stmt The statement.
/// @param count Receives the column count (0 for a statement that produced no result set).
/// @return The result of @c SQLNumResultCols.
[[nodiscard]] LIGHTWEIGHT_API SqlResult NumResultColumns(Statement const& stmt, std::int16_t& count) noexcept;

/// @brief Reports the number of parameters of the prepared statement.
/// @param stmt The statement.
/// @param count Receives the parameter count.
/// @return The result of @c SQLNumParams.
[[nodiscard]] LIGHTWEIGHT_API SqlResult NumParameters(Statement const& stmt, std::int16_t& count) noexcept;

/// @brief Reports the number of rows the last executed statement affected.
/// @param stmt The statement.
/// @param count Receives the row count; -1 when the driver cannot tell.
/// @return The result of @c SQLRowCount.
[[nodiscard]] LIGHTWEIGHT_API SqlResult NumRowsAffected(Statement const& stmt, std::ptrdiff_t& count) noexcept;

/// @brief The name of a result column, as the driver describes it.
/// @param stmt The statement, with a result set.
/// @param column The 1-based result column.
/// @return The column name in UTF-8, or the statement's diagnostics if the column cannot be described.
/// @note Not part of the @ref Lightweight::Driver::SqlDriver concept: no driver-neutral caller needs it.
[[nodiscard]] LIGHTWEIGHT_API std::expected<std::string, SqlErrorInfo> ColumnName(Statement const& stmt,
                                                                                  SqlColumnIndex column);

/// @brief The SQL data type of a result column, as the driver describes it.
/// @param stmt The statement, with a result set.
/// @param column The 1-based result column.
/// @return The type, @c SqlResultColumnType::Unknown for a type without an enumerator, or the statement's
///         diagnostics if the column cannot be described.
[[nodiscard]] LIGHTWEIGHT_API std::expected<SqlResultColumnType, SqlErrorInfo> ColumnType(Statement const& stmt,
                                                                                          SqlColumnIndex column);

/// @brief Maps an ODBC @c SQL_* type code onto the driver-neutral @c SqlResultColumnType.
/// @param sqlType The @c SQL_* type code, as @c DescribeColumn reports it.
/// @return The mapped type, @c SqlResultColumnType::Unknown for a code without an enumerator.
[[nodiscard]] LIGHTWEIGHT_API SqlResultColumnType ToResultColumnType(std::int16_t sqlType) noexcept;

/// @brief Sets the query timeout of the statement.
/// @param stmt The statement.
/// @param timeout The timeout; zero means none.
/// @return The result of @c SQLSetStmtAttr.
[[nodiscard]] LIGHTWEIGHT_API SqlResult SetQueryTimeout(Statement& stmt, std::chrono::seconds timeout) noexcept;

/// @brief Reports the query timeout of the statement.
/// @param stmt The statement.
/// @param timeout Receives the timeout; zero means none.
/// @return The result of @c SQLGetStmtAttr.
[[nodiscard]] LIGHTWEIGHT_API SqlResult QueryTimeout(Statement const& stmt, std::chrono::seconds& timeout) noexcept;

/// Asks the driver for the concise SQL type of result column @p column with @c SQLDescribeColW.
///
/// SQLDescribeCol reports the concise SQL type code (e.g. SQL_TYPE_DATE, SQL_TYPE_TIME, SQL_TYPE_TIMESTAMP). It
/// is asked rather than SQLColAttribute(SQL_DESC_CONCISE_TYPE), which the SQLite driver answers with SQL_WCHAR
/// for a BLOB column. The W variant keeps the ODBC call surface on the Unicode-app path the rest of the library
/// uses. The column name is not needed, but a real buffer with its true length is passed: psqlODBC under
/// unixODBC fails a null or zero-length name buffer with HY001 ("Could not allocate memory for column name").
/// On the stack, and a name longer than it is only truncated (01004, a success).
/// @param stmt The statement handle.
/// @param column The 1-based column index.
/// @param columnType Receives the SQL type.
/// @return The driver's return code.
inline SQLRETURN DescribeResultColumnSqlType(SQLHSTMT stmt, SqlColumnIndex column, SQLSMALLINT* columnType) noexcept
{
    SQLULEN columnSize {};
    SQLSMALLINT decimalDigits {};
    SQLSMALLINT nullable {};
    auto columnName = std::array<SQLWCHAR, 64> {};
    SQLSMALLINT columnNameLength {};
    return SQLDescribeColW(stmt,
                           column,
                           columnName.data(),
                           static_cast<SQLSMALLINT>(columnName.size()),
                           &columnNameLength,
                           columnType,
                           &columnSize,
                           &decimalDigits,
                           &nullable);
}

/// Asks the driver for the concise SQL type of result column @p column (see the overload above).
/// @param stmt The statement handle.
/// @param column The 1-based column index.
/// @return The SQL type, or @c std::nullopt when the driver cannot describe the column.
inline std::optional<SQLSMALLINT> DescribeResultColumnSqlType(SQLHSTMT stmt, SqlColumnIndex column) noexcept
{
    SQLSMALLINT columnType {};
    if (!SQL_SUCCEEDED(DescribeResultColumnSqlType(stmt, column, &columnType)))
        return std::nullopt;
    return columnType;
}

/// Asks the driver for the concise SQL type of result column @p column (see the overloads above): the
/// @ref Lightweight::Driver::SqlDriver concept's form, which SqlStatement caches for the leaf binders.
/// @param stmt The statement.
/// @param column The 1-based column index.
/// @return The SQL type, or @c std::nullopt when the driver cannot describe the column.
[[nodiscard]] inline std::optional<std::int16_t> DescribeResultColumnSqlType(Statement const& stmt,
                                                                             SqlColumnIndex column) noexcept
{
    return DescribeResultColumnSqlType(stmt.handle, column);
}

/// The layout of the parameter array that is being bound.
struct ParameterArrayLayout
{
    /// The byte distance from one row's value to the next.
    std::size_t rowStride {};
    /// The number of rows.
    std::size_t rowCount {};
};

/// Reads the layout of the parameter array the statement is bound with.
///
/// @param stmt The statement whose parameters are being bound.
/// @param valueSize The size of one value, which is the stride of a column-wise array.
/// @param columnWiseRowCount The row count of a column-wise (or single-row) binding.
/// @return The row size and parameter set size of a row-wise binding, otherwise the column-wise layout.
[[nodiscard]] inline ParameterArrayLayout CurrentParameterArrayLayout(Statement const& stmt,
                                                                      std::size_t valueSize,
                                                                      std::size_t columnWiseRowCount) noexcept
{
    auto bindType = SQLULEN { SQL_PARAM_BIND_BY_COLUMN };
    if (!SQL_SUCCEEDED(SQLGetStmtAttr(stmt.handle, SQL_ATTR_PARAM_BIND_TYPE, &bindType, 0, nullptr))
        || bindType == SQL_PARAM_BIND_BY_COLUMN)
        return { .rowStride = valueSize, .rowCount = columnWiseRowCount };

    auto parameterSetSize = SQLULEN { 1 };
    if (!SQL_SUCCEEDED(SQLGetStmtAttr(stmt.handle, SQL_ATTR_PARAMSET_SIZE, &parameterSetSize, 0, nullptr)))
        parameterSetSize = 1;
    return { .rowStride = static_cast<std::size_t>(bindType), .rowCount = static_cast<std::size_t>(parameterSetSize) };
}

// Diagnose(Statement const&) and RequireSuccess(Statement const&, ...), also part of the concept, are in
// Diagnostics.hpp.

/// @brief The non-throwing, fault-seam-aware verdict on @p result (see detail::CheckOdbcCall()).
/// @param stmt The statement @p result came from.
/// @param result The result to check.
/// @param sourceLocation Where the check originated; forwarded to the fault source.
/// @return The verdict, plus the injected diagnostic when one was injected.
[[nodiscard]] inline detail::OdbcCallOutcome CheckResult(Statement const& stmt,
                                                         SqlResult result,
                                                         std::source_location sourceLocation)
{
    return detail::CheckOdbcCall(std::to_underlying(result), stmt.handle, sourceLocation);
}

/// @brief The type a @c DATA_TYPE code of a catalog result set (@c SQLColumns, ...) stands for: the code mapped as
/// @c ToResultColumnType maps a code @c SQLDescribeCol reports.
/// @param stmt The statement holding the catalog result set (unused: the codes are ODBC's).
/// @param dataType The @c SQL_* code, as read from the result set.
/// @return The mapped type; @c SqlResultColumnType::Unknown for a code without an enumerator, or outside the
///         range of an @c SQLSMALLINT.
[[nodiscard]] inline SqlResultColumnType CatalogColumnType([[maybe_unused]] Statement const& stmt, int dataType) noexcept
{
    if (!std::in_range<std::int16_t>(dataType))
        return SqlResultColumnType::Unknown;
    return ToResultColumnType(static_cast<std::int16_t>(dataType));
}

/// @brief The declared length of output column @p column as a bound buffer size: between
/// @c detail::DefaultBoundColumnSize and @c detail::MaxDeclaredBoundColumnSize, and
/// @c detail::DefaultBoundColumnSize for a length the driver does not report or one above the maximum (a MAX or
/// LONG column). One @c SQLColAttribute call.
///
/// @param stmt The statement holding the result set.
/// @param column The 1-based column index.
/// @param length Which declared length to ask for.
/// @return The number of elements to bind, without a terminator.
[[nodiscard]] LIGHTWEIGHT_API std::size_t DeclaredBoundColumnSize(Statement const& stmt,
                                                                  SqlColumnIndex column,
                                                                  SqlOutputColumnLength length) noexcept;

/// @brief Describes a result column (@c SQLDescribeCol): the @ref Lightweight::Driver::SqlDriver concept's form,
/// with the type mapped by @c ToResultColumnType.
/// @param stmt The statement, with a result set.
/// @param column The 1-based result column.
/// @param description Receives the description.
/// @return The result of @c SQLDescribeCol.
[[nodiscard]] inline SqlResult DescribeColumn(Statement const& stmt,
                                              SqlColumnIndex column,
                                              SqlColumnDescription& description) noexcept;

// }}}

// {{{ ODBC-only statement operations

/// @brief Records @p stmt as belonging to a connection whose driver takes text only through the ANSI
/// entry points, so that its diagnostics are read through those as well.
/// @param stmt The freshly allocated statement.
/// @param connection The connection it was allocated on.
LIGHTWEIGHT_API void RegisterAnsiOnly(Statement const& stmt, Connection const& connection) noexcept;

/// @brief Restores single-row, column-bound fetching and unbinds the row status and rows-fetched
/// pointers. The results are not reported. Part of the @ref Lightweight::Driver::SqlDriver concept.
/// @param stmt The statement.
LIGHTWEIGHT_API void ResetRowArrayAttributes(Statement& stmt) noexcept;

/// @brief Sets up column-wise parameter-array binding of @p rowCount parameter sets.
/// @param stmt The statement.
/// @param rowCount The number of parameter sets.
/// @param bindOffset The @c SQL_ATTR_PARAM_BIND_OFFSET_PTR value.
/// @param check Called with each attribute's result, right after setting it; throwing stops the setup.
template <typename Check>
void SetColumnWiseParameterArray(Statement& stmt, std::size_t rowCount, void* bindOffset, Check const& check)
{
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAMSET_SIZE, detail::OdbcIntAttr(rowCount), 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_BIND_OFFSET_PTR, bindOffset, 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_BIND_TYPE, SQL_PARAM_BIND_BY_COLUMN, 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_OPERATION_PTR, SQL_PARAM_PROCEED, 0)));
}

/// @brief Sets up row-wise parameter-array binding of @p rowCount parameter sets, @p rowStride bytes apart.
/// @param stmt The statement.
/// @param rowCount The number of parameter sets.
/// @param rowStride The byte distance between two consecutive parameter sets.
/// @param processedCount Receives the number of parameter sets the driver processed.
/// @param check Called with each attribute's result, right after setting it; throwing stops the setup.
template <typename Check>
void SetRowWiseParameterArray(
    Statement& stmt, std::size_t rowCount, std::size_t rowStride, ProcessedCount* processedCount, Check const& check)
{
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAMSET_SIZE, detail::OdbcIntAttr(rowCount), 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_BIND_TYPE, detail::OdbcIntAttr(rowStride), 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_BIND_OFFSET_PTR, nullptr, 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_OPERATION_PTR, SQL_PARAM_PROCEED, 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAMS_PROCESSED_PTR, processedCount, 0)));
}

/// @brief Binds the arrays the driver reports per-parameter-set status and the processed count into.
/// @param stmt The statement.
/// @param paramStatus Receives one status per parameter set.
/// @param processedCount Receives the number of parameter sets the driver processed.
/// @param check Called with each attribute's result, right after setting it; throwing stops the setup.
template <typename Check>
void SetParameterStatusArrays(Statement& stmt, RowStatus* paramStatus, ProcessedCount* processedCount, Check const& check)
{
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_STATUS_PTR, paramStatus, 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAMS_PROCESSED_PTR, processedCount, 0)));
}

/// @brief Sets up row-array fetching of up to @p arrayDepth rows per @c FetchNextBlock.
/// @param stmt The statement.
/// @param rowBindType The @c SQL_ATTR_ROW_BIND_TYPE: 0 (@c SQL_BIND_BY_COLUMN) for column-wise binding,
///                    otherwise the byte distance between two consecutive bound rows.
/// @param arrayDepth The number of rows per block.
/// @param rowStatus Receives one status per fetched row.
/// @param rowsFetched Receives the number of rows of the last fetched block.
/// @param check Called with each attribute's result, right after setting it; throwing stops the setup.
template <typename Check>
void SetRowArray(Statement& stmt,
                 std::size_t rowBindType,
                 std::size_t arrayDepth,
                 RowStatus* rowStatus,
                 ProcessedCount* rowsFetched,
                 Check const& check)
{
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_ROW_BIND_TYPE, detail::OdbcIntAttr(rowBindType), 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_ROW_ARRAY_SIZE, detail::OdbcIntAttr(arrayDepth), 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_ROW_STATUS_PTR, rowStatus, 0)));
    check(ToResult(SQLSetStmtAttr(stmt.handle, SQL_ATTR_ROWS_FETCHED_PTR, rowsFetched, 0)));
}

/// @brief Binds a result column to a buffer (@c SQLBindCol).
/// @param stmt The statement.
/// @param column The 1-based result column.
/// @param cType The @c SQL_C_* type to bind as.
/// @param buffer The (first row's) value buffer.
/// @param bufferLength The byte length of one row's value buffer; ignored for fixed-size C types.
/// @param indicators The (first row's) length indicator.
/// @return The result of @c SQLBindCol.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE SqlResult BindColumn(Statement& stmt,
                                                                   SqlColumnIndex column,
                                                                   std::int16_t cType,
                                                                   void* buffer,
                                                                   SqlIndicator bufferLength,
                                                                   SqlIndicator* indicators) noexcept
{
    return ToResult(SQLBindCol(stmt.handle, column, cType, buffer, bufferLength, indicators));
}

/// @brief Binds a result column to a narrow character buffer (@c SQL_C_CHAR).
/// @param stmt The statement.
/// @param column The 1-based result column.
/// @param buffer The (first row's) character buffer.
/// @param bufferLength The byte length of one row's buffer, including the NUL terminator.
/// @param indicators The (first row's) length indicator.
/// @return The result of @c SQLBindCol.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE SqlResult BindTextColumn(
    Statement& stmt, SqlColumnIndex column, char* buffer, SqlIndicator bufferLength, SqlIndicator* indicators) noexcept
{
    return BindColumn(stmt, column, SQL_C_CHAR, buffer, bufferLength, indicators);
}

/// @brief Binds UTF-16 text as an input parameter of SQL type @c SQL_WVARCHAR (@c SQLBindParameter with
/// @c SQL_C_WCHAR). @p lengthIndicator serves as both the buffer length and the length indicator.
/// @param stmt The statement.
/// @param parameter The 1-based parameter.
/// @param text The text; must stay alive until the statement is executed.
/// @param columnSize The declared column size of the parameter.
/// @param lengthIndicator The byte length of @p text; must stay alive until the statement is executed. Shared code
///                        passes a length >= 0 only: the other drivers do not give ODBC's special lengths a meaning
///                        (the native SQLite3 driver fails a negative one with HY090).
/// @return The result of @c SQLBindParameter.
/// @note Part of the @ref Lightweight::Driver::SqlDriver concept: SqlSchema binds the names of its SQL Server
///       catalog queries (@c sys.*) through it, without naming the driver.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE SqlResult BindUtf16TextParameter(
    Statement& stmt, std::uint16_t parameter, char16_t* text, std::size_t columnSize, SqlIndicator& lengthIndicator) noexcept
{
    return ToResult(SQLBindParameter(stmt.handle,
                                     parameter,
                                     SQL_PARAM_INPUT,
                                     SQL_C_WCHAR,
                                     SQL_WVARCHAR,
                                     static_cast<SQLULEN>(columnSize),
                                     0,
                                     text,
                                     lengthIndicator,
                                     &lengthIndicator));
}

/// @brief Fetches the next block of rows into the row-array bound columns (@c SQLFetchScroll, @c SQL_FETCH_NEXT).
/// @param stmt The statement.
/// @return The result of @c SQLFetchScroll; @c SqlResult::NoData past the last row.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE SqlResult FetchNextBlock(Statement& stmt) noexcept
{
    return ToResult(SQLFetchScroll(stmt.handle, SQL_FETCH_NEXT, 0));
}

/// @brief Describes a result column (@c SQLDescribeCol).
/// @param stmt The statement, with a result set.
/// @param column The 1-based result column.
/// @param description Receives the description.
/// @return The result of @c SQLDescribeCol.
[[nodiscard]] LIGHTWEIGHT_API SqlResult DescribeColumn(Statement const& stmt,
                                                       SqlColumnIndex column,
                                                       ColumnDescription& description) noexcept;

inline SqlResult DescribeColumn(Statement const& stmt, SqlColumnIndex column, SqlColumnDescription& description) noexcept
{
    auto odbcDescription = ColumnDescription {};
    auto const result = DescribeColumn(stmt, column, odbcDescription);
    description = SqlColumnDescription { .type = ToResultColumnType(odbcDescription.sqlType),
                                         .columnSize = odbcDescription.columnSize };
    return result;
}

/// @brief Describes the declared SQL type of each of the first @p count parameters (@c SQLDescribeParam).
/// @param stmt The prepared statement.
/// @param count The number of parameters to describe.
/// @return One @c SQL_* type per parameter, @c UnknownParameterType where the driver could not say.
[[nodiscard]] LIGHTWEIGHT_API std::vector<std::int16_t> DescribeParameterTypes(Statement const& stmt, std::size_t count);

/// @brief The number of parameters currently bound on the statement, read from its application
/// parameter descriptor.
/// @param stmt The statement.
/// @return The bound parameter count, or -1 if the descriptor cannot be read.
[[nodiscard]] LIGHTWEIGHT_API std::int16_t BoundParameterCount(Statement const& stmt) noexcept;

// }}}

// static_assert(SqlDriver<Driver>) is in Connection.hpp, after the connection operations the concept requires.

} // namespace Lightweight::Driver::Odbc
