// SPDX-License-Identifier: Apache-2.0

#pragma once

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include "../Driver/Odbc/ValueStorageLayout.hpp"
#endif
#include "../SqlColumnTypeDefinitions.hpp"
#include "Core.hpp"
#include "SqlDate.hpp"
#include "SqlTime.hpp"
#include "SqlValueStorage.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <ranges>
#include <string_view>
#include <tuple>
#include <vector>

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include <sql.h>
    #include <sqlext.h>
    #include <sqltypes.h>
#endif

namespace Lightweight
{

/// Represents a date and time to efficiently write to or read from a database.
///
/// @see SqlDate, SqlTime
/// @ingroup DataTypes
struct SqlDateTime
{
    /// The native C++ type representing a date-time value.
    using native_type = std::chrono::system_clock::time_point;
    /// The duration type used for arithmetic operations.
    using duration_type = std::chrono::system_clock::duration;
    /// The duration the arithmetic operators compute in: as fine as the fraction's 100 ns and as @ref duration_type,
    /// independent of the tick of @c system_clock (100 ns on MSVC, 1 ns on libstdc++, 1 us on libc++).
    using arithmetic_duration =
        std::common_type_t<duration_type, std::chrono::duration<long long, std::ratio<1, 10'000'000>>>;

    /// Returns the current date and time.
    [[nodiscard]] static LIGHTWEIGHT_FORCE_INLINE SqlDateTime Now() noexcept
    {
        return SqlDateTime { std::chrono::system_clock::now() };
    }

#if !defined(LIGHTWEIGHT_CXX26_REFLECTION)
    /// Return the current date and time in UTC.
    [[nodiscard]] static LIGHTWEIGHT_FORCE_INLINE SqlDateTime NowUTC() noexcept
    {
        // `std::chrono::system_clock` already represents Unix time (UTC, no leap seconds) and is what
        // `SqlDateTime` stores, so it yields the correct UTC value directly and identically on every
        // platform. We deliberately avoid `utc_clock::now().time_since_epoch()` here: it counts leap
        // seconds, so reinterpreting that duration as a `system_clock::time_point` would shift the value
        // ~27s into the future, and `utc_clock` is unavailable on libc++ without a built-in tz database
        // (the Homebrew toolchain on macOS) — both branches would otherwise disagree.
        return SqlDateTime { std::chrono::system_clock::now() };
    }
#endif

    /// Default constructor.
    constexpr SqlDateTime() noexcept = default;
    /// Default move constructor.
    constexpr SqlDateTime(SqlDateTime&&) noexcept = default;
    /// Default move assignment operator.
    constexpr SqlDateTime& operator=(SqlDateTime&&) noexcept = default;
    /// Default copy constructor.
    constexpr SqlDateTime(SqlDateTime const&) noexcept = default;
    /// Default copy assignment operator.
    constexpr SqlDateTime& operator=(SqlDateTime const& other) noexcept = default;
    constexpr ~SqlDateTime() noexcept = default;

    /// Three-way comparison operator.
    ///
    /// Compares the stored fields from the year down to the fraction, which orders every value the clock can
    /// represent as value() does, and every other one too: a time point of @c system_clock overflows outside
    /// about 1678..2262 where it counts nanoseconds (libstdc++, libc++).
    constexpr std::weak_ordering operator<=>(SqlDateTime const& other) const noexcept
    {
        auto const fields = [](SqlTimestampStorage const& v) noexcept {
            return std::tuple { v.year, v.month, v.day, v.hour, v.minute, v.second, v.fraction };
        };
        return fields(sqlValue) <=> fields(other.sqlValue);
    }
    /// Equality comparison operator.
    constexpr bool operator==(SqlDateTime const& other) const noexcept
    {
        return (*this <=> other) == std::weak_ordering::equivalent;
    }

    /// Inequality comparison operator.
    constexpr bool operator!=(SqlDateTime const& other) const noexcept
    {
        return !(*this == other);
    }

    /// Constructs a date and time from individual components.
    LIGHTWEIGHT_FORCE_INLINE constexpr SqlDateTime(std::chrono::year_month_day ymd,
                                                   std::chrono::hh_mm_ss<duration_type> time) noexcept:
        sqlValue {
            .year = (std::int16_t) (int) ymd.year(),
            .month = (std::uint16_t) (unsigned) ymd.month(),
            .day = (std::uint16_t) (unsigned) ymd.day(),
            .hour = (std::uint16_t) time.hours().count(),
            .minute = (std::uint16_t) time.minutes().count(),
            .second = (std::uint16_t) time.seconds().count(),
            .fraction =
                (std::uint32_t) (std::chrono::duration_cast<std::chrono::nanoseconds>(time.subseconds()).count() / 100)
                * 100,
        }
    {
    }

    /// Constructs a date and time from individual components.
    LIGHTWEIGHT_FORCE_INLINE constexpr SqlDateTime(
        std::chrono::year year,
        std::chrono::month month,
        std::chrono::day day,
        std::chrono::hours hour,
        std::chrono::minutes minute,
        std::chrono::seconds second,
        std::chrono::nanoseconds nanosecond = std::chrono::nanoseconds(0)) noexcept:
        sqlValue {
            .year = (std::int16_t) (int) year,
            .month = (std::uint16_t) (unsigned) month,
            .day = (std::uint16_t) (unsigned) day,
            .hour = (std::uint16_t) hour.count(),
            .minute = (std::uint16_t) minute.count(),
            .second = (std::uint16_t) second.count(),
            .fraction = (std::uint32_t) (nanosecond.count() / 100) * 100,
        }
    {
    }

    /// Constructs a date and time from a time point.
    LIGHTWEIGHT_FORCE_INLINE constexpr SqlDateTime(std::chrono::system_clock::time_point value) noexcept:
        sqlValue { ConvertToSqlValue(value) }
    {
    }

    // NOLINTBEGIN(readability-identifier-naming)

    /// Returns the year of this date-time object.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE std::chrono::year year() const noexcept
    {
        return std::chrono::year(static_cast<int>(sqlValue.year));
    }

    /// Returns the month of this date-time object.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE std::chrono::month month() const noexcept
    {
        return std::chrono::month(static_cast<unsigned>(sqlValue.month));
    }

    /// Returns the day of this date-time object.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE std::chrono::day day() const noexcept
    {
        return std::chrono::day(static_cast<unsigned>(sqlValue.day));
    }

    /// Returns the hour of this date-time object.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE std::chrono::hours hour() const noexcept
    {
        return std::chrono::hours(static_cast<unsigned>(sqlValue.hour));
    }

    /// Returns the minute of this date-time object.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE std::chrono::minutes minute() const noexcept
    {
        return std::chrono::minutes(static_cast<unsigned>(sqlValue.minute));
    }

    /// Returns the second of this date-time object.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE std::chrono::seconds second() const noexcept
    {
        return std::chrono::seconds(static_cast<unsigned>(sqlValue.second));
    }

    /// Returns the nanosecond of this date-time object.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE std::chrono::nanoseconds nanosecond() const noexcept
    {
        return std::chrono::nanoseconds(static_cast<unsigned>(sqlValue.fraction));
    }

    // NOLINTEND(readability-identifier-naming)

    /// Converts this SqlDateTime to its native time_point representation (within the range value() documents).
    LIGHTWEIGHT_FORCE_INLINE constexpr operator native_type() const noexcept
    {
        return value();
    }

    /// @brief Constructs only a date from a SQL date-time structure.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE SqlDate Date() const noexcept
    {
        return SqlDate { year(), month(), day() };
    }

    /// @brief Constructs only a time from a SQL date-time structure.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE SqlTime Time() const noexcept
    {
        return SqlTime { std::chrono::hours { hour() },
                         std::chrono::minutes { minute() },
                         std::chrono::seconds { second() },
                         std::chrono::microseconds { std::chrono::duration_cast<std::chrono::microseconds>(nanosecond()) } };
    }

    /// Converts a native time_point to the underlying SQL timestamp structure.
    static LIGHTWEIGHT_FORCE_INLINE SqlTimestampStorage constexpr ConvertToSqlValue(native_type value) noexcept
    {
        using namespace std::chrono;
        auto const totalDays = floor<days>(value);
        auto const ymd = year_month_day { totalDays };
        auto const hms =
            hh_mm_ss<duration_type> { std::chrono::duration_cast<duration_type>(floor<nanoseconds>(value - totalDays)) };
        return ConvertToSqlValue(ymd, hms);
    }

    /// Converts year_month_day and hh_mm_ss components to the underlying SQL timestamp structure.
    static LIGHTWEIGHT_FORCE_INLINE SqlTimestampStorage constexpr ConvertToSqlValue(
        std::chrono::year_month_day ymd, std::chrono::hh_mm_ss<duration_type> hms) noexcept
    {
        // clang-format off
        // NB: The fraction field is in 100ns units.
        return SqlTimestampStorage {
            .year = (std::int16_t) (int) ymd.year(),
            .month = (std::uint16_t) (unsigned) ymd.month(),
            .day = (std::uint16_t) (unsigned) ymd.day(),
            .hour = (std::uint16_t) hms.hours().count(),
            .minute = (std::uint16_t) hms.minutes().count(),
            .second = (std::uint16_t) hms.seconds().count(),
            .fraction = (std::uint32_t) (((static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(hms.to_duration()).count()) % 1'000'000'000LLU) / 100) * 100)
        };
        // clang-format on
    }

    /// Converts a SQL timestamp structure to the native time_point representation.
    static LIGHTWEIGHT_FORCE_INLINE native_type constexpr ConvertToNative(SqlTimestampStorage const& time) noexcept
    {
        // clang-format off
        using namespace std::chrono;
        auto const ymd = year_month_day { std::chrono::year { time.year } / std::chrono::month { time.month } / std::chrono::day { time.day } };
        auto const hms = hh_mm_ss<duration_type> {
            duration_cast<duration_type>(
                hours { time.hour }
                + minutes { time.minute }
                + seconds { time.second }
                + nanoseconds { time.fraction }
            )
        };
        return sys_days { ymd } + hms.to_duration();
        // clang-format on
    }

    /// Returns the stored date and time as a time point of @c std::chrono::system_clock.
    ///
    /// Only dates the clock can count are representable: where it counts nanoseconds in 64 bits (libstdc++,
    /// libc++) that is about 1677-09-21 to 2262-04-11; MSVC's 100 ns clock reaches years 1 to 9999. A date
    /// outside that range overflows, so read such a value through its fields (year(), month(), ...) instead.
    [[nodiscard]] constexpr LIGHTWEIGHT_FORCE_INLINE native_type value() const noexcept
    {
        return ConvertToNative(sqlValue);
    }

    /// Adds a duration to this date-time.
    ///
    /// The sum is taken in days and the time of day, the latter in @ref arithmetic_duration, so the fraction keeps its
    /// 100 ns digits whatever @c system_clock counts in (microseconds on libc++), and the date may be one that
    /// @ref value() cannot return, such as 9999-12-31.
    LIGHTWEIGHT_FORCE_INLINE constexpr SqlDateTime& operator+=(duration_type duration) noexcept
    {
        auto const wholeDays = std::chrono::duration_cast<std::chrono::days>(duration);
        *this = Shifted(wholeDays, duration - wholeDays);
        return *this;
    }

    /// Subtracts a duration from this date-time, keeping the fraction's 100 ns digits (see operator+=()).
    LIGHTWEIGHT_FORCE_INLINE constexpr SqlDateTime& operator-=(duration_type duration) noexcept
    {
        auto const wholeDays = std::chrono::duration_cast<std::chrono::days>(duration);
        *this = Shifted(-wholeDays, -arithmetic_duration { duration - wholeDays });
        return *this;
    }

    /// Returns @p dateTime plus @p duration, keeping the fraction's 100 ns digits (see operator+=()).
    friend LIGHTWEIGHT_FORCE_INLINE constexpr SqlDateTime operator+(SqlDateTime dateTime, duration_type duration) noexcept
    {
        return dateTime += duration;
    }

    /// Returns @p dateTime minus @p duration, keeping the fraction's 100 ns digits (see operator+=()).
    friend LIGHTWEIGHT_FORCE_INLINE constexpr SqlDateTime operator-(SqlDateTime dateTime, duration_type duration) noexcept
    {
        return dateTime -= duration;
    }

    /// Holds the underlying SQL timestamp structure.
    SqlTimestampStorage sqlValue {};

  private:
    /// This date and time, moved by whole days and by less than a day; its fraction is rounded down to 100 ns as every
    /// constructor does.
    [[nodiscard]] constexpr SqlDateTime Shifted(std::chrono::days wholeDays, arithmetic_duration rest) const noexcept
    {
        using namespace std::chrono;
        // The fraction is a whole number of 100 ns, so this cast is exact.
        auto const time =
            rest
            + duration_cast<arithmetic_duration>(hours { sqlValue.hour } + minutes { sqlValue.minute }
                                                 + seconds { sqlValue.second } + nanoseconds { sqlValue.fraction });
        auto const carriedDays = floor<days>(time);
        auto const ymd =
            year_month_day { sys_days { std::chrono::year { sqlValue.year } / std::chrono::month { sqlValue.month }
                                        / std::chrono::day { sqlValue.day } }
                             + wholeDays + carriedDays };
        auto const timeOfDay = hh_mm_ss<arithmetic_duration> { time - carriedDays };
        auto result = SqlDateTime {};
        result.sqlValue = SqlTimestampStorage {
            .year = static_cast<std::int16_t>(static_cast<int>(ymd.year())),
            .month = static_cast<std::uint16_t>(static_cast<unsigned>(ymd.month())),
            .day = static_cast<std::uint16_t>(static_cast<unsigned>(ymd.day())),
            .hour = static_cast<std::uint16_t>(timeOfDay.hours().count()),
            .minute = static_cast<std::uint16_t>(timeOfDay.minutes().count()),
            .second = static_cast<std::uint16_t>(timeOfDay.seconds().count()),
            .fraction = static_cast<std::uint32_t>((duration_cast<nanoseconds>(timeOfDay.subseconds()).count() / 100) * 100),
        };
        return result;
    }
};

} // namespace Lightweight

template <>
struct std::formatter<Lightweight::SqlDateTime>: std::formatter<std::string>
{
    LIGHTWEIGHT_FORCE_INLINE auto format(Lightweight::SqlDateTime const& value, std::format_context& ctx) const
        -> std::format_context::iterator
    {
        // This can be used manually to format the date and time inside sql query builder,
        // that is why we need to use iso standard 8601, also millisecond precision is used for the formatting
        //
        // internally fraction is stored in nanoseconds, here we need to get it in milliseconds
        auto const milliseconds = value.sqlValue.fraction / 1'000'000;
        return std::formatter<std::string>::format(std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}",
                                                               value.sqlValue.year,
                                                               value.sqlValue.month,
                                                               value.sqlValue.day,
                                                               value.sqlValue.hour,
                                                               value.sqlValue.minute,
                                                               value.sqlValue.second,
                                                               milliseconds),
                                                   ctx);
    }
};

template <>
struct std::formatter<std::optional<Lightweight::SqlDateTime>>: std::formatter<std::string>
{
    LIGHTWEIGHT_FORCE_INLINE auto format(std::optional<Lightweight::SqlDateTime> const& value,
                                         std::format_context& ctx) const -> std::format_context::iterator
    {
        if (!value.has_value())
            return std::formatter<std::string>::format("nullopt", ctx);
        return std::formatter<std::string>::format(std::format("{}", value.value()), ctx);
    }
};

namespace Lightweight
{

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
namespace detail
{
    /// The longest timestamp text a valid timestamp formats to: a five-digit year, @c -MM-DD HH:MM:SS.fff.
    inline constexpr std::size_t Sqlite3TimestampTextCapacity = 24;

    /// @brief Parses the stored timestamp spelling: @c YYYY-MM-DD, optionally followed by @c ' ' or @c 'T' and a time
    /// (see @ref Sqlite3ParseTime); a date alone is midnight.
    /// @param text The stored text.
    /// @return The timestamp (the fraction in units of 100 ns), or no value for any other spelling.
    [[nodiscard]] inline std::optional<SqlTimestampStorage> Sqlite3ParseDateTime(std::string_view text) noexcept
    {
        auto const separator = text.find_first_of(" T");
        auto const date = Sqlite3ParseDate(text.substr(0, separator));
        if (!date)
            return std::nullopt;
        auto time = Sqlite3ParsedTime {};
        if (separator != std::string_view::npos)
        {
            auto const parsed = Sqlite3ParseTime(text.substr(separator + 1));
            if (!parsed)
                return std::nullopt;
            time = *parsed;
        }
        return SqlTimestampStorage {
            .year = static_cast<std::int16_t>(static_cast<int>(date->year())),
            .month = static_cast<std::uint16_t>(static_cast<unsigned>(date->month())),
            .day = static_cast<std::uint16_t>(static_cast<unsigned>(date->day())),
            .hour = static_cast<std::uint16_t>(time.hour),
            .minute = static_cast<std::uint16_t>(time.minute),
            .second = static_cast<std::uint16_t>(time.second),
            .fraction = (time.nanosecond / 100) * 100,
        };
    }

    /// @brief Binds a timestamp as text @c YYYY-MM-DD HH:MM:SS.fff, the spelling the ODBC SQLite driver stores.
    ///
    /// A negative year, a date that is no day of the calendar, a time field outside its range or a fraction of a
    /// second or more is @c 22008.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The timestamp.
    /// @param cb Provides the parameter's staging slot the text lives in, as long as the binding.
    /// @return The result of the bind.
    [[nodiscard]] inline SqlResult Sqlite3BindTimestamp(Driver::Sqlite3::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        SqlTimestampStorage const& value,
                                                        SqlDataBinderCallback& cb) noexcept
    {
        if (value.year < 0)
            return Driver::Sqlite3::Fail(stmt, "22008", Sqlite3YearOutOfRange);
        if (!Sqlite3IsWritableDate(value.year, value.month, value.day)
            || !Sqlite3IsWritableTime(value.hour, value.minute, value.second) || value.fraction >= 1'000'000'000U)
            return Driver::Sqlite3::Fail(stmt, "22008", Sqlite3FieldOutOfRange);
        return Sqlite3BindFormatted<Sqlite3TimestampTextCapacity>(stmt,
                                                                  column,
                                                                  cb,
                                                                  "{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}",
                                                                  value.year,
                                                                  value.month,
                                                                  value.day,
                                                                  value.hour,
                                                                  value.minute,
                                                                  value.second,
                                                                  value.fraction / 1'000'000);
    }
} // namespace detail
#endif

template <>
struct SqlDataBinder<SqlDateTime::native_type>
{

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Reads column @p column of the current row as a stored timestamp text (see @c detail::Sqlite3ParseDateTime).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the time point; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error (@c 22007 for a cell that is not a timestamp).
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               SqlDateTime::native_type* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadTemporal(stmt, column, indicator, [result](std::string_view text) noexcept {
            auto const timestamp = detail::Sqlite3ParseDateTime(text);
            if (timestamp)
                *result = SqlDateTime::ConvertToNative(*timestamp);
            return timestamp.has_value();
        });
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        SqlDateTime::native_type* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& /*cb*/) noexcept
    {
        SqlTimestampStorage sqlValue {};
        auto const rc = SQLGetData(stmt.handle, column, SQL_C_TYPE_TIMESTAMP, &sqlValue, sizeof(sqlValue), indicator);
        if (SQL_SUCCEEDED(rc))
            *result = SqlDateTime::ConvertToNative(sqlValue);
        return Driver::Odbc::ToResult(rc);
    }
#endif
};

namespace detail
{
    /// Whether the statement runs on the legacy in-box SQL Server ODBC driver (SQLSRV32.DLL).
    ///
    /// That driver predates `datetime2`: it rejects the 27/7 timestamp binding with HY104, and it cannot
    /// describe a parameter once another one is bound, so date-times bind there as `datetime` (23/3).
    [[nodiscard]] inline bool IsLegacySqlServerDriver(SqlDataBinderCallback const& cb) noexcept
    {
        using namespace std::string_view_literals;
        return cb.ServerType() == SqlServerType::MICROSOFT_SQL && cb.DriverName() == "SQLSRV32.DLL"sv;
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Binds the timestamps at @p first as `datetime` (23/3) for the legacy in-box SQL Server ODBC driver.
    ///
    /// The driver rejects fractions finer than the bound scale, so this binds a copy truncated to whole
    /// milliseconds, laid out like the source and kept alive for as long as the parameter is bound to it.
    ///
    /// @param stmt The statement to bind to.
    /// @param column The 1-based parameter index.
    /// @param first The first row's timestamp.
    /// @param layout The stride and row count of the timestamps starting at @p first.
    /// @param cb The data binder callback that keeps the copy alive.
    /// @param indicators The NULL indicators, or @c nullptr when no value is NULL.
    /// @return The ODBC return code of the bind.
    [[nodiscard]] inline SQLRETURN BindLegacySqlServerDateTimes(Driver::Odbc::Statement& stmt,
                                                                SqlColumnIndex column,
                                                                SqlTimestampStorage const* first,
                                                                Driver::Odbc::ParameterArrayLayout const& layout,
                                                                SqlDataBinderCallback& cb,
                                                                SqlIndicator* indicators) noexcept
    {
        constexpr auto NanosecondsPerMillisecond = SQLUINTEGER { 1'000'000 };
        auto const rowCount = (std::max) (layout.rowCount, std::size_t { 1 });
        // A statement slot, reused by the next execute rather than allocated anew for each one.
        auto* const staged = cb.ProvideBatchStagingBuffer(((rowCount - 1) * layout.rowStride) + sizeof(SqlTimestampStorage));
        auto const* sourceBytes = reinterpret_cast<std::byte const*>(first);
        for (auto const row: std::views::iota(std::size_t { 0 }, rowCount))
        {
            // Copied bytewise, since the NULL row of an optional holds no value to read through.
            auto value = SqlTimestampStorage {};
            std::memcpy(&value, sourceBytes + (row * layout.rowStride), sizeof(value));
            value.fraction -= value.fraction % NanosecondsPerMillisecond;
            std::memcpy(staged + (row * layout.rowStride), &value, sizeof(value));
        }

        return SQLBindParameter(stmt.handle,
                                column,
                                SQL_PARAM_INPUT,
                                SQL_C_TIMESTAMP,
                                SQL_TYPE_TIMESTAMP,
                                23,
                                3,
                                static_cast<SQLPOINTER>(staged),
                                sizeof(SqlTimestampStorage),
                                indicators);
    }
#endif
} // namespace detail

template <>
struct LIGHTWEIGHT_API SqlDataBinder<SqlDateTime>
{
    /// Not SqlColumnTypeDefinitions::DateTime: SQL Server's `DATETIME` rounds to 1/300 second, so the value read from
    /// such a column does not equal the one in it.
    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Timestamp {};

    /// The year of @p value if it cannot be written (see detail::IsWritableYear()).
    /// @param value The value to write.
    /// @return Its year if the value is refused, otherwise @c std::nullopt.
    [[nodiscard]] static constexpr std::optional<std::int16_t> UnwritableYear(SqlDateTime const& value) noexcept
    {
        return detail::UnwritableYearOf(value.sqlValue.year);
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             SqlDateTime const& value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        if (detail::RefuseUnwritableYear(value.sqlValue.year, cb))
            return SqlResult::Error;
        // A row-wise batch binds row 0 through here, so the layout comes from the statement.
        if (detail::IsLegacySqlServerDriver(cb))
            return Driver::Odbc::ToResult(
                detail::BindLegacySqlServerDateTimes(stmt,
                                                     column,
                                                     &value.sqlValue,
                                                     Driver::Odbc::CurrentParameterArrayLayout(stmt, sizeof(value), 1),
                                                     cb,
                                                     nullptr));

        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_TIMESTAMP,
                                                       SQL_TYPE_TIMESTAMP,
                                                       27,
                                                       7,
                                                       (SQLPOINTER) &value.sqlValue,
                                                       sizeof(value),
                                                       nullptr));
    }

    /// Binds an array of timestamps as an input parameter for native (row-wise or column-wise) batch
    /// execution. @p values points at the first element; the driver strides by the statement's
    /// SQL_ATTR_PARAM_BIND_TYPE. @p indicators optionally supplies per-row NULL flags.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                                  SqlColumnIndex column,
                                                                  SqlDateTime const* values,
                                                                  size_t rowCount,
                                                                  SqlDataBinderCallback& cb,
                                                                  SqlIndicator* indicators = nullptr) noexcept
    {
        // Once per batch: the layout (column- or row-wise) comes from the statement.
        if (detail::RefuseUnwritableYears(
                values,
                Driver::Odbc::CurrentParameterArrayLayout(stmt, sizeof(*values), rowCount).rowStride,
                rowCount,
                indicators,
                cb))
            return SqlResult::Error;
        if (detail::IsLegacySqlServerDriver(cb))
        {
            auto const layout = Driver::Odbc::ParameterArrayLayout {
                .rowStride = Driver::Odbc::CurrentParameterArrayLayout(stmt, sizeof(*values), rowCount).rowStride,
                .rowCount = rowCount,
            };
            return Driver::Odbc::ToResult(
                detail::BindLegacySqlServerDateTimes(stmt, column, &values->sqlValue, layout, cb, indicators));
        }

        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_TIMESTAMP,
                                                       SQL_TYPE_TIMESTAMP,
                                                       27,
                                                       7,
                                                       (SQLPOINTER) &values->sqlValue,
                                                       sizeof(*values),
                                                       indicators));
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           SqlDateTime* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& /*cb*/) noexcept
    {
        // The driver leaves the value untouched on a NULL row; a bound variable is reset to SqlDateTime{} there by the
        // statement (see detail::ResetsBoundValueOnNull), as every value bound in place.
        *indicator = sizeof(result->sqlValue);
        return Driver::Odbc::ToResult(
            SQLBindCol(stmt.handle, column, SQL_C_TYPE_TIMESTAMP, &result->sqlValue, 0, indicator));
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        SqlDateTime* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return Driver::Odbc::ToResult(
            SQLGetData(stmt.handle, column, SQL_C_TYPE_TIMESTAMP, &result->sqlValue, sizeof(result->sqlValue), indicator));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the timestamp as text @c YYYY-MM-DD HH:MM:SS.fff, the spelling the ODBC SQLite driver stores.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The timestamp.
    /// @param cb Provides the parameter's staging slot the text lives in, as long as the binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    SqlDateTime const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::Sqlite3BindTimestamp(stmt, column, value.sqlValue, cb);
    }

    /// Registers the reader of @p column, filling @p result on every fetch.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the timestamp; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  SqlDateTime* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as a stored timestamp text (see @c detail::Sqlite3ParseDateTime).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the timestamp; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error (@c 22007 for a cell that is not a timestamp).
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               SqlDateTime* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadTemporal(
            stmt, column, indicator, [result](std::string_view text) noexcept { return Sqlite3FromText(text, *result); });
    }

    /// Stores the timestamp stored text @p text spells (see @c detail::Sqlite3ParseDateTime) in @p result.
    /// @param text The stored text.
    /// @param result Receives the timestamp; left untouched when @p text is no timestamp.
    /// @return Whether @p text is a timestamp.
    [[nodiscard]] static bool Sqlite3FromText(std::string_view text, SqlDateTime& result) noexcept
    {
        auto const timestamp = detail::Sqlite3ParseDateTime(text);
        if (timestamp)
            result.sqlValue = *timestamp;
        return timestamp.has_value();
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(SqlDateTime const& value) noexcept
    {
        return std::format("{}", value);
    }
};

template <>
inline constexpr bool SqlIsNativeRowBindableValue<SqlDateTime> = true;

} // namespace Lightweight
