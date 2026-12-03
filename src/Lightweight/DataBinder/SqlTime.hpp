// SPDX-License-Identifier: Apache-2.0

#pragma once

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include "../Driver/Odbc/SqlServerTime2.hpp"
    #include "../Driver/Odbc/ValueStorageLayout.hpp"
#endif
#include "../SqlColumnTypeDefinitions.hpp"
#include "Core.hpp"
#include "SqlDate.hpp"
#include "SqlValueStorage.hpp"

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "../Driver/Sqlite3/Statement.hpp"
#endif

#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <string_view>

namespace Lightweight
{

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
namespace detail
{
    /// The longest time text a valid time formats to: @c HH:MM:SS.
    inline constexpr std::size_t Sqlite3TimeTextCapacity = 8;
} // namespace detail
#endif

/// Stores the time (of the day) to efficiently write to or read from a database.
///
/// @ingroup DataTypes
struct SqlTime
{
    /// The native C++ type for time representation.
    using native_type = std::chrono::hh_mm_ss<std::chrono::microseconds>;

    /// The storage type bound to the driver (layout-identical to the SQL Server TIME2 struct).
    using sql_type = SqlTime2Storage;

    /// The underlying SQL value for ODBC binding.
    sql_type sqlValue {};

    /// Default constructor.
    constexpr SqlTime() noexcept = default;
    /// Move constructor.
    constexpr SqlTime(SqlTime&&) noexcept = default;
    /// Move assignment operator.
    constexpr SqlTime& operator=(SqlTime&&) noexcept = default;
    /// Copy constructor.
    constexpr SqlTime(SqlTime const&) noexcept = default;
    /// Copy assignment operator.
    constexpr SqlTime& operator=(SqlTime const&) noexcept = default;
    constexpr ~SqlTime() noexcept = default;

    /// Returns the native time value.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE constexpr native_type value() const noexcept
    {
        return ConvertToNative(sqlValue);
    }

    /// Equality comparison operator.
    LIGHTWEIGHT_FORCE_INLINE constexpr bool operator==(SqlTime const& other) const noexcept
    {
        return value().to_duration().count() == other.value().to_duration().count();
    }

    /// Inequality comparison operator.
    LIGHTWEIGHT_FORCE_INLINE constexpr bool operator!=(SqlTime const& other) const noexcept
    {
        return !(*this == other);
    }

    /// Constructs a SqlTime from a native time value.
    LIGHTWEIGHT_FORCE_INLINE constexpr SqlTime(native_type value) noexcept:
        sqlValue { SqlTime::ConvertToSqlValue(value) }
    {
    }

    /// Constructs a SqlTime from hours, minutes, seconds, and optional microseconds.
    LIGHTWEIGHT_FORCE_INLINE constexpr SqlTime(std::chrono::hours hour,
                                               std::chrono::minutes minute,
                                               std::chrono::seconds second,
                                               std::chrono::microseconds micros = {}) noexcept:
        SqlTime(native_type { hour + minute + second + micros })
    {
    }

    /// Converts a native time value to the SQL representation.
    static LIGHTWEIGHT_FORCE_INLINE constexpr sql_type ConvertToSqlValue(native_type value) noexcept
    {
        return sql_type {
            .hour = (std::uint16_t) value.hours().count(),
            .minute = (std::uint16_t) value.minutes().count(),
            .second = (std::uint16_t) value.seconds().count(),
            .fraction = (std::uint32_t) value.subseconds().count(),
        };
    }

    /// Converts a SQL time value to the native representation.
    static LIGHTWEIGHT_FORCE_INLINE constexpr native_type ConvertToNative(sql_type const& value) noexcept
    {
        // clang-format off
        return native_type { std::chrono::hours { (int) value.hour }
                             + std::chrono::minutes { (unsigned) value.minute }
                             + std::chrono::seconds { (unsigned) value.second }
                             + std::chrono::microseconds { value.fraction }

        };
        // clang-format on
    }
};

template <>
struct SqlDataBinder<SqlTime>
{
    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Time {};

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             SqlTime const& value,
                                                             SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_TYPE_TIME,
                                                       SQL_TYPE_TIME,
                                                       0,
                                                       0,
                                                       (SQLPOINTER) &value.sqlValue,
                                                       0,
                                                       nullptr));
    }

    /// Binds an array of times as an input parameter for native row-wise batch
    /// execution. @p values points at the first element; the driver strides by the statement's
    /// SQL_ATTR_PARAM_BIND_TYPE. @p indicators optionally supplies per-row NULL flags.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                                  SqlColumnIndex column,
                                                                  SqlTime const* values,
                                                                  size_t /*rowCount*/,
                                                                  SqlDataBinderCallback& /*cb*/,
                                                                  SqlIndicator* indicators = nullptr) noexcept
    {
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_TYPE_TIME,
                                                       SQL_TYPE_TIME,
                                                       0,
                                                       0,
                                                       (SQLPOINTER) &values->sqlValue,
                                                       sizeof(values->sqlValue),
                                                       indicators));
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           SqlTime* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& /*cb*/) noexcept
    {
        // SQL_C_TYPE_TIME carries no fraction of a second: the driver writes hour, minute and second only,
        // so the fraction is zeroed once here rather than left holding what the variable held before.
        result->sqlValue.fraction = 0;
        return Driver::Odbc::ToResult(
            SQLBindCol(stmt.handle, column, SQL_C_TYPE_TIME, &result->sqlValue, sizeof(result->sqlValue), indicator));
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        SqlTime* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& /*cb*/) noexcept
    {
        result->sqlValue.fraction = 0; // not transferred by SQL_C_TYPE_TIME, see OutputColumn()
        return Driver::Odbc::ToResult(
            SQLGetData(stmt.handle, column, SQL_C_TYPE_TIME, &result->sqlValue, sizeof(result->sqlValue), indicator));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the time as text @c HH:MM:SS, the spelling the ODBC SQLite driver stores; an hour, minute or second
    /// outside its range is @c 22008. The fraction is not stored.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The time.
    /// @param cb Provides the parameter's staging slot the text lives in, as long as the binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    SqlTime const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        if (!detail::Sqlite3IsWritableTime(value.sqlValue.hour, value.sqlValue.minute, value.sqlValue.second))
            return Driver::Sqlite3::Fail(stmt, "22008", detail::Sqlite3FieldOutOfRange);
        return detail::Sqlite3BindFormatted<detail::Sqlite3TimeTextCapacity>(
            stmt, column, cb, "{:02}:{:02}:{:02}", value.sqlValue.hour, value.sqlValue.minute, value.sqlValue.second);
    }

    /// Registers the reader of @p column, filling @p result on every fetch.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the time; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  SqlTime* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as stored time text @c HH:MM[:SS[.f]]; a fraction of a second in
    /// the text is dropped, as the ODBC path reads a time (@c SQL_C_TYPE_TIME carries none): a @c SqlTime read holds
    /// whole seconds on every driver.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the time; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error (@c 22007 for a cell that is not a time).
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               SqlTime* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadTemporal(
            stmt, column, indicator, [result](std::string_view text) noexcept { return Sqlite3FromText(text, *result); });
    }

    /// Stores the time of day stored text @p text spells (@c HH:MM[:SS[.f]]) in @p result, in whole seconds (see
    /// @ref GetColumn).
    /// @param text The stored text.
    /// @param result Receives the time; left untouched when @p text is no time.
    /// @return Whether @p text is a time.
    [[nodiscard]] static bool Sqlite3FromText(std::string_view text, SqlTime& result) noexcept
    {
        auto const time = detail::Sqlite3ParseTime(text);
        if (time)
            result.sqlValue = SqlTime::sql_type {
                .hour = static_cast<std::uint16_t>(time->hour),
                .minute = static_cast<std::uint16_t>(time->minute),
                .second = static_cast<std::uint16_t>(time->second),
                .fraction = 0,
            };
        return time.has_value();
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(SqlTime const& value) noexcept
    {
        return std::format("{:02}:{:02}:{:02}.{:06}",
                           value.sqlValue.hour,
                           value.sqlValue.minute,
                           value.sqlValue.second,
                           value.sqlValue.fraction);
    }
};

template <>
inline constexpr bool SqlIsNativeRowBindableValue<SqlTime> = true;

} // namespace Lightweight

template <>
struct std::formatter<Lightweight::SqlTime>: std::formatter<std::string>
{
    auto format(Lightweight::SqlTime const& value, std::format_context& ctx) const -> std::format_context::iterator
    {
        return std::formatter<std::string>::format(std::format("{:02}:{:02}:{:02}.{:06}",
                                                               value.sqlValue.hour,
                                                               value.sqlValue.minute,
                                                               value.sqlValue.second,
                                                               value.sqlValue.fraction),
                                                   ctx);
    }
};
