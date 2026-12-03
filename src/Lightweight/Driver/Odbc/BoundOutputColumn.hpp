// SPDX-License-Identifier: Apache-2.0

#pragma once

// <sql.h> below needs a few symbols resolved first — see SqlOdbcPrelude.hpp's header comment.
#include "../../DataBinder/Core.hpp"
#include "../../SqlBindingTypes.hpp"
#include "../../SqlError.hpp"
#include "../Dispatch.hpp"
#include "Diagnostics.hpp"
#include "Handles.hpp"
#include "SqlOdbcPrelude.hpp"

#include <algorithm>
#include <cstddef>
#include <format>
#include <string>
#include <utility>

#include <sql.h>
#include <sqlext.h>

/// @file
/// The ODBC driver's part of binding an output column straight into a growable container: the pre-fetch step
/// that restores the bound buffer before every fetch, the declared-length lookup that sizes it where the driver
/// cannot read a bound column again, and the re-read of a bound value of unknown length. The leaf binders'
/// ODBC overloads (strings, binary) use them; the native SQLite3 driver reads every bound column afresh for each
/// row and needs none of them.

namespace Lightweight::Driver::Odbc
{

/// @brief The pre-fetch step of @c PlanBoundBufferRestore: grows the container back to the bound size
/// and re-binds the column if its storage moved.
/// @tparam Ops @c SqlBasicStringOperations-shaped buffer operations of @p Container.
/// @tparam UnitBytes Bytes per element of the bound buffer.
/// @tparam TerminatorUnits Elements the bound buffer has beyond its size for the driver's terminator.
/// @param step The planned step.
/// @param statement The statement the column is bound on (an ODBC statement: only the ODBC binders plan the step).
/// @return @c SqlResult::Success, or the result of re-binding the column.
/// @throws std::bad_alloc When growing the container back allocates (its storage was moved out); the
///         fetch reports that as HY001.
template <typename Ops, typename Container, std::size_t UnitBytes, std::size_t TerminatorUnits>
SqlResult RestoreBoundBuffer(SqlOutputColumnPreFetch& step, ::Lightweight::Driver::StatementHandle& statement)
{
    return VisitRequired(statement, "restoring a bound output column", [&step](Statement& stmt) -> SqlResult {
        auto* const result = static_cast<Container*>(step.target);
        auto const size = static_cast<std::size_t>(Ops::Size(result));
        if (static_cast<void const*>(Ops::Data(result)) != step.boundData)
            step.boundSize = (std::max) (step.boundSize, size);
        if (size != step.boundSize)
        {
            // The driver overwrites the regrown part, so where the container can skip initializing it
            // (std::basic_string), it does: a long value grows the bound size, and every later row would
            // otherwise zero-fill up to it. A vector (binary) zero-fills up to the bound size.
            if constexpr (requires { Ops::ResizeForOverwrite(result, step.boundSize); })
                Ops::ResizeForOverwrite(result, step.boundSize);
            else
                Ops::Resize(result, static_cast<SQLLEN>(step.boundSize));
        }
        auto* const data = Ops::Data(result);
        if (static_cast<void const*>(data) == step.boundData)
            return SqlResult::Success;
        auto const rc = SQLBindCol(stmt.handle,
                                   step.column,
                                   step.cType,
                                   static_cast<SQLPOINTER>(data),
                                   static_cast<SQLLEN>((step.boundSize + TerminatorUnits) * UnitBytes),
                                   step.indicator);
        // Recorded only once bound: after a failed bind the next fetch must try again, not fetch through the
        // binding of the storage that moved away.
        if (SQL_SUCCEEDED(rc))
            step.boundData = data;
        return ToResult(rc);
    });
}

// DeclaredBoundColumnSize(), part of the SqlDriver concept, is in Statement.hpp.

/// @brief Fails the fetch of a bound value longer than its buffer that the driver cannot read again.
///
/// The binders' post-processing reads such a value with @c SQLGetData; a driver without
/// @c SQL_GD_BOUND (MS SQL Server) refuses that for a bound column. Rather than return the value
/// truncated to the buffer, the fetch fails with this error (SQLSTATE 22001).
///
/// @param stmt The statement the column is bound on (its diagnostic names the driver's reason).
/// @param column The 1-based column index.
/// @param totalLength The value's length as the driver reported it, in bytes, or @c SQL_NO_TOTAL.
[[noreturn]] inline void ThrowBoundValueNotReadable(SQLHSTMT stmt, SqlColumnIndex column, SQLLEN totalLength)
{
    auto info = Diagnose(Statement { .handle = stmt });
    // 22001 (string data, right truncation) names what happened to the value; the driver's own
    // state for the refused re-read (e.g. 07009 on SQL Server) only says why it could not be avoided.
    info.sqlState = "22001";
    info.nativeErrorCode = 0;
    auto const length =
        totalLength == SQL_NO_TOTAL ? std::string { "length unknown" } : std::format("{} bytes", totalLength);
    info.message = std::format("Column {}: the value ({}) is longer than its bound buffer, and the driver cannot "
                               "read a bound column again (no SQL_GD_BOUND). Read the column with GetColumn(), or "
                               "size the bound variable to the longest value before binding it. ({})",
                               column,
                               length,
                               info.message);
    throw SqlException(std::move(info));
}

/// @brief Reads a bound value again in full that the driver reported longer than its buffer without
/// saying how long (@c SQL_NO_TOTAL), in chunks through @p getData, doubling @p result as it goes.
///
/// Only a row whose value overflowed its bound buffer gets here. The container keeps its grown size, so
/// the caller decides what the value's length means for it, and re-binds the column if the container's
/// storage moved (see @c PlanBoundBufferRestore), also when this throws.
///
/// @tparam Ops @c SqlBasicStringOperations-shaped buffer operations of @p Container.
/// @tparam UnitBytes Bytes per element of the buffer.
/// @tparam TerminatorUnits Elements the bound buffer has beyond its size for the driver's terminator.
/// @param stmt The statement the column is bound on (for the driver's diagnostic).
/// @param column The 1-based column index.
/// @param cType The C data type the column is bound as; a character type takes one element of each
///              chunk for its terminator.
/// @param result The bound container.
/// @param indicator The column's length/indicator buffer; set to the value's length in bytes.
/// @param getData Reads the next chunk: @c SQLGetData of the column as @p cType, given the target, its
///                length in bytes and the indicator.
/// @param maxBytes The most bytes the container grows to.
/// @return The value's length in elements; 0 for a NULL, which leaves @p indicator at @c SQL_NULL_DATA (a
///         column unbound after a failed re-bind is read through here, NULL rows included).
/// @throws SqlException 22001 when the driver cannot read the bound column again (see
///         @c ThrowBoundValueNotReadable) or the value exceeds @p maxBytes; HY000 when the driver reports
///         a length that contradicts the call.
template <typename Ops, std::size_t UnitBytes, std::size_t TerminatorUnits, typename Container, typename GetData>
std::size_t ReadBoundValueOfUnknownLength(SQLHSTMT stmt,
                                          SqlColumnIndex column,
                                          SQLSMALLINT cType,
                                          Container* result,
                                          SQLLEN* indicator,
                                          GetData const& getData,
                                          std::size_t maxBytes = ::Lightweight::detail::MaxUnknownLengthValueBytes)
{
    using ::Lightweight::detail::DefaultBoundColumnSize;
    using ::Lightweight::detail::ThrowBoundValueMisread;
    auto const terminatorUnits = std::size_t { cType == SQL_C_BINARY ? 0U : 1U };
    if (Ops::Size(result) < DefaultBoundColumnSize)
        Ops::Resize(result, static_cast<SQLLEN>(DefaultBoundColumnSize));
    auto read = std::size_t { 0 };
    auto first = true;
    while (true)
    {
        auto const units = Ops::Size(result) - read + TerminatorUnits;
        auto const rv =
            getData(static_cast<SQLPOINTER>(Ops::Data(result) + read), static_cast<SQLLEN>(units * UnitBytes), indicator);
        if (rv == SQL_NO_DATA)
        {
            // All of it was delivered by the previous chunk. On the first call nothing was: the driver
            // does not read the bound column again.
            if (first)
                ThrowBoundValueNotReadable(stmt, column, SQL_NO_TOTAL);
            break;
        }
        if (!SQL_SUCCEEDED(rv))
            ThrowBoundValueNotReadable(stmt, column, SQL_NO_TOTAL);
        if (first && *indicator == SQL_NULL_DATA)
            return 0; // a NULL: nothing to read, the indicator says so
        first = false;
        if (rv == SQL_SUCCESS)
        {
            // The last chunk: its indicator is its length, which fits what was offered.
            if (*indicator < 0 || std::cmp_greater(*indicator, (units - terminatorUnits) * UnitBytes))
                ThrowBoundValueMisread(column, "HY000", std::format("the driver reported {} bytes", *indicator));
            read += static_cast<std::size_t>(*indicator) / UnitBytes;
            break;
        }
        read += units - terminatorUnits; // a full chunk: there is more
        if (Ops::Size(result) * 2 * UnitBytes > maxBytes)
            ThrowBoundValueMisread(column, "22001", std::format("it is longer than {} bytes", maxBytes));
        Ops::Resize(result, static_cast<SQLLEN>(Ops::Size(result) * 2));
    }
    *indicator = static_cast<SQLLEN>(read * UnitBytes);
    return read;
}

/// @brief @c ReadBoundValueOfUnknownLength reading through @c SQLGetData.
/// @return The value's length in elements.
template <typename Ops, std::size_t UnitBytes, std::size_t TerminatorUnits, typename Container>
std::size_t ReadBoundValueOfUnknownLength(
    SQLHSTMT stmt, SqlColumnIndex column, SQLSMALLINT cType, Container* result, SQLLEN* indicator)
{
    return ReadBoundValueOfUnknownLength<Ops, UnitBytes, TerminatorUnits>(
        stmt, column, cType, result, indicator, [&](SQLPOINTER target, SQLLEN length, SQLLEN* lengthIndicator) {
            return SQLGetData(stmt, column, cType, target, length, lengthIndicator);
        });
}

/// @brief Keeps an output column that is bound straight into a growable container bound for every
/// fetch of the result set.
///
/// The binder's post-processing shrinks the container to each row's length, so before the next
/// fetch it is grown back to the bound size. When its storage moved — a truncation re-fetch grew it,
/// or the caller moved the value out — the column is re-bound to the new storage, at the larger of
/// the old bound size and the container's current size. Per row this is a size compare and a pointer
/// compare when nothing changed; growing back within the retained capacity allocates nothing, and
/// planning the step allocates nothing either (see @c SqlOutputColumnPreFetch).
///
/// @tparam Ops @c SqlBasicStringOperations-shaped buffer operations of @p Container.
/// @tparam UnitBytes Bytes per element of the bound buffer.
/// @tparam TerminatorUnits Elements the bound buffer has beyond its size for the driver's terminator.
/// @param column The 1-based column index.
/// @param cType The C data type the column is bound as.
/// @param result The bound container.
/// @param indicator The column's length/indicator buffer.
/// @param cb The binder callback the step is planned on.
template <typename Ops, std::size_t UnitBytes, std::size_t TerminatorUnits, typename Container>
void PlanBoundBufferRestore(
    SqlColumnIndex column, SQLSMALLINT cType, Container* result, SQLLEN* indicator, SqlDataBinderCallback& cb)
{
    auto step = SqlOutputColumnPreFetch {
        .run = &RestoreBoundBuffer<Ops, Container, UnitBytes, TerminatorUnits>,
        .target = result,
        .boundData = static_cast<void const*>(Ops::Data(result)),
        .boundSize = static_cast<std::size_t>(Ops::Size(result)),
        .column = column,
        .cType = cType,
    };
    step.indicator = indicator; // the driver writes through it: the step re-binds the column with it
    cb.PlanPreFetchOutputColumn(step);
}

} // namespace Lightweight::Driver::Odbc
