// SPDX-License-Identifier: Apache-2.0

#pragma once

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include "../Driver/Odbc/ValueStorageLayout.hpp"
#endif
#include "../SqlColumnTypeDefinitions.hpp"
#include "Core.hpp"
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
#include <utility>

namespace Lightweight
{

/// Represents a date to efficiently write to or read from a database.
///
/// @ingroup DataTypes
struct SqlDate
{
    /// Holds the underlying SQL date structure.
    SqlDateStorage sqlValue {};

    /// Default constructor.
    constexpr SqlDate() noexcept = default;
    /// Default move constructor.
    constexpr SqlDate(SqlDate&&) noexcept = default;
    /// Default move assignment operator.
    constexpr SqlDate& operator=(SqlDate&&) noexcept = default;
    /// Default copy constructor.
    constexpr SqlDate(SqlDate const&) noexcept = default;
    /// Default copy assignment operator.
    constexpr SqlDate& operator=(SqlDate const&) noexcept = default;
    constexpr ~SqlDate() noexcept = default;

    /// Returns the current date.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE constexpr std::chrono::year_month_day value() const noexcept
    {
        return ConvertToNative(sqlValue);
    }

    /// Equality comparison operator.
    LIGHTWEIGHT_FORCE_INLINE constexpr bool operator==(SqlDate const& other) const noexcept
    {
        return sqlValue.year == other.sqlValue.year && sqlValue.month == other.sqlValue.month
               && sqlValue.day == other.sqlValue.day;
    }

    /// Inequality comparison operator.
    LIGHTWEIGHT_FORCE_INLINE constexpr bool operator!=(SqlDate const& other) const noexcept
    {
        return !(*this == other);
    }

    /// Constructs a date from individual std::chrono::year_month_day.
    constexpr SqlDate(std::chrono::year_month_day value) noexcept:
        sqlValue { SqlDate::ConvertToSqlValue(value) }
    {
    }

    /// Constructs a date from individual components.
    constexpr SqlDate(std::chrono::year year, std::chrono::month month, std::chrono::day day) noexcept:
        SqlDate(std::chrono::year_month_day { year, month, day })
    {
    }

    /// Returns the current date.
    [[nodiscard]] static LIGHTWEIGHT_FORCE_INLINE SqlDate Today() noexcept
    {
        return SqlDate { std::chrono::year_month_day {
            std::chrono::floor<std::chrono::days>(std::chrono::system_clock::now()),
        } };
    }

    /// Converts a std::chrono::year_month_day to the underlying SQL date structure.
    static LIGHTWEIGHT_FORCE_INLINE constexpr SqlDateStorage ConvertToSqlValue(std::chrono::year_month_day value) noexcept
    {
        return SqlDateStorage {
            .year = (std::int16_t) (int) value.year(),
            .month = (std::uint16_t) (unsigned) value.month(),
            .day = (std::uint16_t) (unsigned) value.day(),
        };
    }

    /// Converts a SQL date structure to std::chrono::year_month_day.
    static LIGHTWEIGHT_FORCE_INLINE constexpr std::chrono::year_month_day ConvertToNative(
        SqlDateStorage const& value) noexcept
    {
        return std::chrono::year_month_day { std::chrono::year { value.year },
                                             std::chrono::month { static_cast<unsigned>(value.month) },
                                             std::chrono::day { static_cast<unsigned>(value.day) } };
    }
};

} // namespace Lightweight

template <>
struct std::formatter<Lightweight::SqlDate>: std::formatter<std::string>
{
    auto format(Lightweight::SqlDate const& value, std::format_context& ctx) const -> std::format_context::iterator
    {
        return std::formatter<std::string>::format(
            std::format("{:04}-{:02}-{:02}", value.sqlValue.year, value.sqlValue.month, value.sqlValue.day), ctx);
    }
};

namespace Lightweight
{

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
namespace detail
{
    /// @brief Parses exactly @p Width ASCII decimal digits (no sign, no space, nothing else).
    /// @param text The candidate digits.
    /// @return The value, or no value when @p text is not exactly @p Width digits.
    template <std::size_t Width>
    [[nodiscard]] std::optional<unsigned> Sqlite3ParseDigits(std::string_view text) noexcept
    {
        if (text.size() != Width)
            return std::nullopt;
        auto value = 0U;
        auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc {} || end != text.data() + text.size())
            return std::nullopt;
        return value;
    }

    /// The longest date text a valid date formats to: a five-digit year, @c -MM-DD.
    inline constexpr std::size_t Sqlite3DateTextCapacity = 11;

    /// The diagnostic of a date whose year the stored text cannot carry (a negative year).
    inline constexpr auto Sqlite3YearOutOfRange = std::string_view { "year out of range" };

    /// The diagnostic of a date or time field outside its range (month 13, day 32, minute 75, ...).
    inline constexpr auto Sqlite3FieldOutOfRange = std::string_view { "date or time field out of range" };

    /// @return Whether @p year, @p month and @p day name a day of the calendar (the year not negative): what
    ///         @ref Sqlite3ParseDate accepts back.
    /// @param year The year.
    /// @param month The month, 1-12.
    /// @param day The day of the month.
    [[nodiscard]] inline bool Sqlite3IsWritableDate(int year, unsigned month, unsigned day) noexcept
    {
        return year >= 0
               && std::chrono::year_month_day {
                      std::chrono::year { year }, std::chrono::month { month }, std::chrono::day { day }
                  }.ok();
    }

    /// @return Whether @p hour, @p minute and @p second are a time of day (no leap second): what the time parser
    ///         accepts back.
    /// @param hour The hour, 0-23.
    /// @param minute The minute, 0-59.
    /// @param second The second, 0-59.
    [[nodiscard]] inline bool Sqlite3IsWritableTime(unsigned hour, unsigned minute, unsigned second) noexcept
    {
        return hour < 24 && minute < 60 && second < 60;
    }

    /// @brief Parses the stored date spelling @c YYYY-MM-DD, requiring a date that exists in the calendar.
    ///
    /// The year has four digits, or five when it is above 9999 (what the ODBC SQLite driver writes and reads back);
    /// a negative year, and a five-digit year below 10000 (@c 02025), is refused.
    ///
    /// @param text The stored text.
    /// @return The date, or no value for any other spelling or an impossible date.
    [[nodiscard]] inline std::optional<std::chrono::year_month_day> Sqlite3ParseDate(std::string_view text) noexcept
    {
        constexpr auto MaxYear = 32767U; // what SqlDate's 16-bit year holds
        if (text.size() != 10 && text.size() != 11)
            return std::nullopt;
        auto const yearDigits = text.size() - 6;
        if (text[yearDigits] != '-' || text[yearDigits + 3] != '-')
            return std::nullopt;
        auto const year =
            yearDigits == 4 ? Sqlite3ParseDigits<4>(text.substr(0, 4)) : Sqlite3ParseDigits<5>(text.substr(0, 5));
        auto const month = Sqlite3ParseDigits<2>(text.substr(yearDigits + 1, 2));
        auto const day = Sqlite3ParseDigits<2>(text.substr(yearDigits + 4, 2));
        // A five-digit year is one above 9999: no driver writes a leading zero, so 02025 is not a spelling of 2025.
        if (!year || !month || !day || *year > MaxYear || (yearDigits == 5 && *year < 10000))
            return std::nullopt;
        auto const date = std::chrono::year_month_day { std::chrono::year { static_cast<int>(*year) },
                                                        std::chrono::month { *month },
                                                        std::chrono::day { *day } };
        if (!date.ok())
            return std::nullopt;
        return date;
    }

    /// @brief Formats a value into the statement's staging storage and binds it as text.
    ///
    /// A statement without result columns binds text by reference, so the bytes live in storage the statement
    /// owns for as long as the parameter is bound to it (a staging slot, see
    /// @c SqlDataBinderCallback::ProvideBatchStagingBuffer), never on the stack or in the callback.
    ///
    /// @tparam Capacity The size of the staging buffer: the longest text a valid value formats to. The callers refuse
    ///         a field outside its range before formatting; text that still does not fit is @c 22008, never bound
    ///         cut off.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param cb The callback that provides the staging storage.
    /// @param format The format string.
    /// @param arguments The values to format.
    /// @return The result of the bind.
    template <std::size_t Capacity, typename... Args>
    [[nodiscard]] SqlResult Sqlite3BindFormatted(Driver::Sqlite3::Statement& stmt,
                                                 SqlColumnIndex column,
                                                 SqlDataBinderCallback& cb,
                                                 std::format_string<Args...> format,
                                                 Args&&... arguments) noexcept
    {
        auto* const buffer = reinterpret_cast<char*>(cb.ProvideBatchStagingBuffer(Capacity));
        auto const end =
            std::format_to_n(buffer, static_cast<std::ptrdiff_t>(Capacity), format, std::forward<Args>(arguments)...);
        if (std::cmp_greater(end.size, Capacity))
            return Driver::Sqlite3::Fail(stmt, "22008", "date or time field out of range");
        return Driver::Sqlite3::BindText(
            stmt, column, std::string_view { buffer, static_cast<std::size_t>(end.out - buffer) });
    }

    /// @brief Reads column @p column as a stored date/time text and hands it to @p parse.
    ///
    /// A NULL cell reports @c SqlNullData through @p indicator and leaves the target alone; a cell that is not
    /// text (a number, a blob) or whose text @p parse refuses is @c 22007.
    ///
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param indicator Receives the byte length, or @c SqlNullData; may be null unless the cell is NULL.
    /// @param parse Called with the text, which is valid only during the call; returns whether it accepted it
    ///        (and stored the value).
    /// @return @c Success, or @c Error with the diagnostic captured on @p stmt.
    template <typename Parse>
    [[nodiscard]] SqlResult Sqlite3ReadTemporal(Driver::Sqlite3::Statement& stmt,
                                                SqlColumnIndex column,
                                                SqlIndicator* indicator,
                                                Parse const& parse) noexcept
    {
        using Driver::Sqlite3::StorageClass;
        constexpr auto Message = std::string_view { "invalid date or time value" };
        auto const storage = Driver::Sqlite3::ColumnStorageClass(stmt, column);
        if (storage != StorageClass::Null && storage != StorageClass::Text)
            return Driver::Sqlite3::Fail(stmt, "22007", Message);
        auto text = std::string_view {};
        auto const read = Driver::Sqlite3::ReadText(stmt, column, text, indicator);
        if (!Succeeded(read) || storage == StorageClass::Null)
            return read;
        return parse(text) ? read : Driver::Sqlite3::Fail(stmt, "22007", Message);
    }
    /// The fields of a parsed stored time text.
    struct Sqlite3ParsedTime
    {
        /// Hour of the day, 0-23.
        unsigned hour {};
        /// Minute, 0-59.
        unsigned minute {};
        /// Second, 0-59 (a leap second is refused).
        unsigned second {};
        /// The fraction of the second, in nanoseconds.
        unsigned nanosecond {};
    };

    /// @brief Parses the stored time spelling @c HH:MM[:SS[.f]], with 1 to 9 fractional digits.
    ///
    /// Strict: no sign, no space, no trailing text, hour below 24, minute and second below 60.
    ///
    /// @param text The stored text.
    /// @return The fields, or no value for any other spelling.
    [[nodiscard]] inline std::optional<Sqlite3ParsedTime> Sqlite3ParseTime(std::string_view text) noexcept
    {
        constexpr auto Powers = std::array<unsigned, 10> {
            1, 10, 100, 1'000, 10'000, 100'000, 1'000'000, 10'000'000, 100'000'000, 1'000'000'000,
        };
        if (text.size() < 5 || text[2] != ':')
            return std::nullopt;
        auto const hour = Sqlite3ParseDigits<2>(text.substr(0, 2));
        auto const minute = Sqlite3ParseDigits<2>(text.substr(3, 2));
        if (!hour || !minute || *hour > 23 || *minute > 59)
            return std::nullopt;

        auto parsed = Sqlite3ParsedTime { .hour = *hour, .minute = *minute };
        auto rest = text.substr(5);
        if (rest.empty())
            return parsed;
        if (rest.size() < 3 || rest[0] != ':')
            return std::nullopt;
        auto const second = Sqlite3ParseDigits<2>(rest.substr(1, 2));
        if (!second || *second > 59)
            return std::nullopt;
        parsed.second = *second;
        rest = rest.substr(3);
        if (rest.empty())
            return parsed;

        // '.' followed by 1 to 9 digits.
        if (rest.size() < 2 || rest.size() > 10 || rest[0] != '.')
            return std::nullopt;
        auto const digits = rest.substr(1);
        auto fraction = 0U;
        auto const [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), fraction);
        if (error != std::errc {} || end != digits.data() + digits.size())
            return std::nullopt;
        parsed.nanosecond = fraction * Powers[9 - digits.size()];
        return parsed;
    }

    /// @brief Parses the date of a stored date or timestamp text: @c YYYY-MM-DD, optionally followed by @c ' ' or
    /// @c 'T' and a time (see @ref Sqlite3ParseTime), whose time of day is dropped. This is what the ODBC
    /// conversion rules prescribe for a timestamp read as a date, and what the ODBC SQLite driver reads.
    /// @param text The stored text.
    /// @return The date, or no value for any other spelling.
    [[nodiscard]] inline std::optional<std::chrono::year_month_day> Sqlite3ParseDateOfTimestamp(
        std::string_view text) noexcept
    {
        auto const separator = text.find_first_of(" T");
        if (separator != std::string_view::npos && !Sqlite3ParseTime(text.substr(separator + 1)))
            return std::nullopt;
        return Sqlite3ParseDate(text.substr(0, separator));
    }
} // namespace detail
#endif

template <>
struct SqlDataBinder<SqlDate>
{
    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Date {};

    /// The year of @p value if it cannot be written (see detail::IsWritableYear()).
    /// @param value The value to write.
    /// @return Its year if the value is refused, otherwise @c std::nullopt.
    [[nodiscard]] static constexpr std::optional<std::int16_t> UnwritableYear(SqlDate const& value) noexcept
    {
        return detail::UnwritableYearOf(value.sqlValue.year);
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             SqlDate const& value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        if (detail::RefuseUnwritableYear(value.sqlValue.year, cb))
            return SqlResult::Error;
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_TYPE_DATE,
                                                       SQL_TYPE_DATE,
                                                       0,
                                                       0,
                                                       (SQLPOINTER) &value.sqlValue,
                                                       0,
                                                       nullptr));
    }

    /// Binds an array of dates as an input parameter for native (row-wise or column-wise) batch
    /// execution. @p values points at the first element; the driver strides by the statement's
    /// SQL_ATTR_PARAM_BIND_TYPE. @p indicators optionally supplies per-row NULL flags.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                                  SqlColumnIndex column,
                                                                  SqlDate const* values,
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
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_TYPE_DATE,
                                                       SQL_TYPE_DATE,
                                                       0,
                                                       0,
                                                       (SQLPOINTER) &values->sqlValue,
                                                       sizeof(values->sqlValue),
                                                       indicators));
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           SqlDate* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Odbc::ToResult(
            SQLBindCol(stmt.handle, column, SQL_C_TYPE_DATE, &result->sqlValue, sizeof(result->sqlValue), indicator));
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        SqlDate* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return Driver::Odbc::ToResult(
            SQLGetData(stmt.handle, column, SQL_C_TYPE_DATE, &result->sqlValue, sizeof(result->sqlValue), indicator));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the date as text @c YYYY-MM-DD, the spelling the ODBC SQLite driver stores. A negative year, or a
    /// month and day that are no day of the calendar, is @c 22008: the text could not be read back.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The date.
    /// @param cb Provides the parameter's staging slot the text lives in, as long as the binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    SqlDate const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        if (value.sqlValue.year < 0)
            return Driver::Sqlite3::Fail(stmt, "22008", detail::Sqlite3YearOutOfRange);
        if (!detail::Sqlite3IsWritableDate(value.sqlValue.year, value.sqlValue.month, value.sqlValue.day))
            return Driver::Sqlite3::Fail(stmt, "22008", detail::Sqlite3FieldOutOfRange);
        return detail::Sqlite3BindFormatted<detail::Sqlite3DateTextCapacity>(
            stmt, column, cb, "{:04}-{:02}-{:02}", value.sqlValue.year, value.sqlValue.month, value.sqlValue.day);
    }

    /// Registers the reader of @p column, filling @p result on every fetch.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the date; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  SqlDate* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as stored date text @c YYYY-MM-DD; stored timestamp text reads as
    /// its date (see @c detail::Sqlite3ParseDateOfTimestamp), as the ODBC path reads a timestamp as a date.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the date; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error (@c 22007 for a cell that is neither a date nor a timestamp).
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               SqlDate* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadTemporal(stmt, column, indicator, [result](std::string_view text) noexcept {
            auto const date = detail::Sqlite3ParseDateOfTimestamp(text);
            if (date)
                *result = SqlDate { *date };
            return date.has_value();
        });
    }

    /// Stores the date stored text @p text spells (@c YYYY-MM-DD) in @p result.
    /// @param text The stored text.
    /// @param result Receives the date; left untouched when @p text is no date.
    /// @return Whether @p text is a date.
    [[nodiscard]] static bool Sqlite3FromText(std::string_view text, SqlDate& result) noexcept
    {
        auto const date = detail::Sqlite3ParseDate(text);
        if (date)
            result = SqlDate { *date };
        return date.has_value();
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(SqlDate const& value) noexcept
    {
        return std::format("{}", value);
    }
};

template <>
inline constexpr bool SqlIsNativeRowBindableValue<SqlDate> = true;

} // namespace Lightweight
