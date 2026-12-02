// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Core.hpp"
#include "SqlNullValue.hpp"

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "../Driver/Sqlite3/Statement.hpp"
#endif

#include <cstddef>
#include <memory>
#include <optional>
#include <ranges>
#include <string>

namespace Lightweight
{

namespace detail
{
    /// Whether @p T's binder exposes an optional-aware row-wise batch binder
    /// (@c BatchRowWiseInputParameterOptional). True for length-bearing inline inner types
    /// (fixed-capacity strings), which need a per-row length indicator; false for plain fixed-width inner
    /// types (primitives, date/time), which carry only a NULL indicator and bind via
    /// @c BatchInputParameter. @p Stmt is the statement handle struct of the driver that binds the batch.
    template <typename T, typename Stmt>
    concept SqlHasOptionalRowWiseBatchBinder = requires(
        Stmt& stmt, SqlColumnIndex column, std::optional<T> const* elem0, std::size_t rowCount, SqlDataBinderCallback& cb) {
        SqlDataBinder<T>::BatchRowWiseInputParameterOptional(stmt, column, elem0, rowCount, rowCount, cb);
    };
} // namespace detail

/// @brief Binds @c std::optional<T> through the binder of @p T, mapping a disengaged optional to SQL NULL.
///
/// Only an inner type with a binder (one declaring a @c ColumnType) has one, so that an optional of a type
/// without a binder is no binder either, rather than a hard error when the binder concepts probe it.
template <typename T>
    requires requires { SqlDataBinder<T>::ColumnType; }
struct SqlDataBinder<std::optional<T>>
{
    using OptionalValue = std::optional<T>;

    static constexpr auto ColumnType = SqlDataBinder<T>::ColumnType;

    /// The year of the engaged value of @p value if it cannot be written (see detail::IsWritableYear()).
    /// @param value The value to write.
    /// @return Its year if the value is refused, otherwise @c std::nullopt (also for @c std::nullopt).
    [[nodiscard]] static constexpr std::optional<std::int16_t> UnwritableYear(OptionalValue const& value) noexcept
        requires SqlBinderChecksYear<T>
    {
        if (!value.has_value())
            return std::nullopt;
        return SqlDataBinder<T>::UnwritableYear(*value);
    }

    // Every generic member is offered only for a statement its inner binder supports, so that the binder
    // concepts and the Driver:: binder dispatch see through the optional to the inner type.

    static LIGHTWEIGHT_FORCE_INLINE SqlResult
    InputParameter(auto& stmt, SqlColumnIndex column, OptionalValue const& value, SqlDataBinderCallback& cb) noexcept
        requires requires {
            SqlDataBinder<T>::InputParameter(stmt, column, *value, cb);
            SqlDataBinder<SqlNullType>::InputParameter(stmt, column, SqlNullValue, cb);
        }
    {
        if (value.has_value())
            return SqlDataBinder<T>::InputParameter(stmt, column, *value, cb);
        else
            return SqlDataBinder<SqlNullType>::InputParameter(stmt, column, SqlNullValue, cb);
    }

    /// Binds an optional column of a native row-wise batch zero-copy, supplying per-row NULL-ness via a
    /// temporary row-strided indicator buffer.
    ///
    /// Dispatches on the inner type @p T:
    /// - Length-bearing inline types (fixed-capacity strings): delegates to @p T's binder, which fills
    ///   the per-row length-or-@c SQL_NULL_DATA indicator and binds the inline character buffers.
    /// - Plain fixed-width types (primitives, date/time): the contained value of each row is bound in
    ///   place (no copy); the driver strides by the statement's @c SQL_ATTR_PARAM_BIND_TYPE (== @p
    ///   rowStride). For rows whose optional is disengaged the indicator is @c SQL_NULL_DATA so the
    ///   (indeterminate) value bytes are ignored — the value storage is never dereferenced as a @c T,
    ///   only its address is taken.
    ///
    /// @note PRE (guaranteed by the caller): the statement is in row-wise binding mode with
    /// @c SQL_ATTR_PARAM_BIND_TYPE == @p rowStride, and @c rowStride % alignof(SQLLEN) == 0 so the
    /// indicator slots at @c i*rowStride stay aligned and non-overlapping.
    ///
    /// @param stmt The driver statement.
    /// @param column The 1-based parameter column index.
    /// @param elem0 Address of the @c std::optional<T> within row 0 of the contiguous record array.
    /// @param rowStride The row-wise bind stride (== sizeof of the row element).
    /// @param rowCount The number of rows in the batch.
    /// @param cb The data binder callback (provides the temporary indicator buffer).
    /// @return The ODBC return code of the underlying bind.
    static SqlResult BatchRowWiseInputParameter(auto& stmt,
                                                SqlColumnIndex column,
                                                OptionalValue const* elem0,
                                                std::size_t rowStride,
                                                std::size_t rowCount,
                                                SqlDataBinderCallback& cb) noexcept
    {
        if constexpr (detail::SqlHasOptionalRowWiseBatchBinder<T, std::remove_reference_t<decltype(stmt)>>)
        {
            // Length-bearing inline inner type (fixed-capacity string): its binder owns the
            // NULL-or-length indicator fill and the zero-copy bind.
            return SqlDataBinder<T>::BatchRowWiseInputParameterOptional(stmt, column, elem0, rowStride, rowCount, cb);
        }
        else
        {
            // Offset of the contained value within std::optional<T> (see detail::OptionalValueOffset).
            auto const valueOffset = detail::OptionalValueOffset<T>();

            // Row-strided indicator buffer: ODBC reads the indicator for row i at base + i*rowStride. The
            // optionals themselves are embedded in the row structs, so they are also addressed at
            // sourceBytes + i*rowStride (NOT elem0[i], which would stride by sizeof(std::optional<T>)).
            auto const* sourceBytes = reinterpret_cast<std::byte const*>(elem0);
            auto* const indicatorBytes = cb.ProvideBatchStagingBuffer(((rowCount - 1) * rowStride) + sizeof(SqlIndicator));
            for (auto const i: std::views::iota(std::size_t { 0 }, rowCount))
            {
                // The optional and its indicator slot for row i both live at offset i*rowStride (row-wise).
                auto const& optional = *reinterpret_cast<OptionalValue const*>(sourceBytes + (i * rowStride));
                auto* const indicatorSlot = reinterpret_cast<SqlIndicator*>(indicatorBytes + (i * rowStride));
                *indicatorSlot = optional.has_value() ? SqlIndicator { 0 } : SqlIndicator { SqlNullData };
            }

            // Zero-copy value bind: point at row 0's contained value; T's batch binder issues the
            // SQLBindParameter (taking only the address, never forming a T& to possibly-disengaged storage).
            auto const* valueBase = reinterpret_cast<T const*>(reinterpret_cast<std::byte const*>(elem0) + valueOffset);
            return SqlDataBinder<T>::BatchInputParameter(
                stmt, column, valueBase, rowCount, cb, reinterpret_cast<SqlIndicator*>(indicatorBytes));
        }
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(auto& stmt,
                                                           SqlColumnIndex column,
                                                           OptionalValue* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& cb) noexcept
        requires requires { SqlDataBinder<T>::OutputColumn(stmt, column, &result->emplace(), indicator, cb); }
    {
        if (!result)
            return SqlResult::Error;

        // An engaged value is bound as it is: re-engaging it would drop the storage it kept from the
        // previous row, and a column bound anew for every row would then allocate on every row.
        auto* const value = result->has_value() ? &result->value() : &result->emplace();
        auto const sqlReturn = SqlDataBinder<T>::OutputColumn(stmt, column, value, indicator, cb);
        cb.PlanPostProcessOutputColumn([result, indicator]() {
            if (indicator && *indicator == SqlNullData)
                *result = std::nullopt;
        });
        // A NULL row disengaged the optional; re-engage it before the next fetch so the driver writes into
        // a live contained value (same address: std::optional stores it in place). Registered after the
        // inner binder's callbacks, so it runs before the inner binder restores its own buffer.
        cb.PlanPreFetchOutputColumn(SqlOutputColumnPreFetch { .run = &Reengage, .target = result, .column = column });
        return sqlReturn;
    }

    /// The pre-fetch step of @ref OutputColumn: engages the optional again after a NULL row.
    /// @param step The planned step; its target is the bound optional.
    /// @return @c SqlResult::Success.
    static SqlResult Reengage(SqlOutputColumnPreFetch& step, Driver::StatementHandle& /*statement*/)
    {
        auto* const result = static_cast<OptionalValue*>(step.target);
        if (!result->has_value())
            result->emplace();
        return SqlResult::Success;
    }

    /// @throws Whatever `SqlDataBinder<T>::GetColumn` throws — this forwards to an arbitrary binder
    ///         and cannot promise more than the one it wraps. `SqlDynamicNumeric` reports a value too
    ///         wide for its carrier that way, and `SqlNumeric` a failed descriptor call.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(
        auto& stmt, SqlColumnIndex column, OptionalValue* result, SqlIndicator* indicator, SqlDataBinderCallback const& cb)
        requires requires { SqlDataBinder<T>::GetColumn(stmt, column, &result->emplace(), indicator, cb); }
    {
        auto const sqlReturn = SqlDataBinder<T>::GetColumn(stmt, column, &result->emplace(), indicator, cb);
        if (indicator && *indicator == SqlNullData)
            *result = std::nullopt;
        return sqlReturn;
    }

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Registers the reader of @p column on the optional itself, filling @p result on every fetch: each row
    /// engages it and reads the value (see @ref GetColumn), or disengages it on NULL. No post-process callback is
    /// involved, so a bound-once optional is correct on every row, and no reader ever targets a destroyed value.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value or @c std::nullopt; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration; @c Error with @c HY009 when @p result is null.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  OptionalValue* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
        requires requires(T* value, SqlDataBinderCallback const& readerCallback) {
            SqlDataBinder<T>::GetColumn(stmt, column, value, indicator, readerCallback);
        }
    {
        if (!result)
            return Driver::Sqlite3::Fail(stmt, "HY009", "invalid use of null pointer");
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row into the optional: an engaged optional is read into in place
    /// (so a string keeps its storage), a disengaged one is engaged first; NULL disengages it.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value or @c std::nullopt.
    /// @param indicator Receives the byte length, or @c SqlNullData; must not be null for a NULL value.
    /// @param cb Handed on to the value's binder.
    /// @return What the value's binder returns.
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               OptionalValue* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb)
        requires requires(T* value) { SqlDataBinder<T>::GetColumn(stmt, column, value, indicator, cb); }
    {
        auto* const value = result->has_value() ? std::addressof(**result) : std::addressof(result->emplace());
        auto const sqlReturn = SqlDataBinder<T>::GetColumn(stmt, column, value, indicator, cb);
        if (indicator && *indicator == SqlNullData)
            *result = std::nullopt;
        return sqlReturn;
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(OptionalValue const& value) noexcept
    {
        if (!value)
            return "NULL";
        else
            return std::string(SqlDataBinder<T>::Inspect(*value));
    }
};

} // namespace Lightweight
