// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../SqlColumnTypeDefinitions.hpp"
#include "../Utils.hpp"
#include "BasicStringBinder.hpp"
#include "Core.hpp"

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "../Driver/Sqlite3/Statement.hpp"
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace Lightweight
{

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
namespace detail
{
    /// @brief Binds an integral or floating-point @p value on the SQLite3 driver: integers (and @c bool) as a
    /// 64-bit integer, an unsigned 64-bit value keeping its bit pattern, floating-point numbers as a double.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The value; it is bound by value.
    /// @return The result of the bind.
    template <typename T>
        requires(std::integral<T> || std::floating_point<T>)
    [[nodiscard]] SqlResult Sqlite3BindArithmetic(Driver::Sqlite3::Statement& stmt, SqlColumnIndex column, T value) noexcept
    {
        if constexpr (std::floating_point<T>)
            return Driver::Sqlite3::BindDouble(stmt, column, static_cast<double>(value));
        else if constexpr (std::same_as<T, bool>)
            return Driver::Sqlite3::BindInt64(stmt, column, value ? 1 : 0);
        else
            return Driver::Sqlite3::BindInt64(stmt, column, static_cast<std::int64_t>(value));
    }

    /// @brief The number a cell holds, by its storage class (see @c Sqlite3ReadStoredNumber).
    struct Sqlite3StoredNumber
    {
        /// What the cell holds.
        enum class Kind : std::uint8_t
        {
            Null,        //!< NULL, a blob, or text that is not a number in full.
            Integer,     //!< An integer, stored as one or as text that is one in full.
            Real,        //!< A real, stored as one or as text that is one in full.
            WideInteger, //!< Text that is wholly an integer outside the 64-bit signed range.
        };

        Kind kind = Kind::Null;           //!< What the cell holds.
        std::int64_t integer {};          //!< The value of an @c Integer.
        double real {};                   //!< The value of a @c Real; that of a @c WideInteger, rounded to a double.
        std::uint64_t unsignedInteger {}; //!< The value of a @c WideInteger where it fits 64 unsigned bits.
        bool fitsUnsigned = false;        //!< Whether a @c WideInteger fits 64 unsigned bits (@c unsignedInteger).
    };

    /// @param text The text.
    /// @return Whether @p text is wholly a decimal integer: digits, after an optional @c '-'.
    [[nodiscard]] constexpr bool Sqlite3IsIntegerText(std::string_view text) noexcept
    {
        auto const digits = text.starts_with('-') ? text.substr(1) : text;
        return !digits.empty() && std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; });
    }

    /// @brief Parses @p text that is wholly one finite decimal number, the same on every platform: it starts with a
    /// digit, @c '-' or @c '.' (no blank, no @c '+'), is no hexadecimal number (no @c 'x'), and is read in full as an
    /// integer (@c std::from_chars) or else as a real (@c detail::ParseFloat) that is finite and normal or zero.
    /// Anything else ('', 'abc', '12abc', 'nan', 'INF', ' 5', '+5', '0x10', '1e400') holds no number, nor does a real
    /// below the normal range ('1e-310', '1e-400'): @c std::from_chars reads a subnormal where the @c strtod_l
    /// fallback reports a range error, so both are refused alike. All-digit text (an optional '-') outside the 64-bit
    /// signed range is a @c WideInteger: read exactly by an unsigned 64-bit type where it fits, refused with @c 22003
    /// by any other integral type, never through a double. Text with a fraction or an exponent is a @c Real, so
    /// '12345678901234567890.0' read into an integral type is its nearest double, truncated.
    /// @param text The text.
    /// @return The number; @c Kind::Null where the text holds none.
    [[nodiscard]] inline Sqlite3StoredNumber Sqlite3ParseNumberText(std::string_view text) noexcept
    {
        using Kind = Sqlite3StoredNumber::Kind;
        auto const startsNumber = [](char c) {
            return (c >= '0' && c <= '9') || c == '-' || c == '.';
        };
        // The leading byte rules out what the platforms' parsers disagree on (blanks, '+', "inf", "nan"); 'x' rules
        // out the hexadecimal reals strtod_l takes.
        if (text.empty() || !startsNumber(text.front()) || text.find_first_of("xX") != std::string_view::npos)
            return {};
        auto const* const first = text.data();
        auto const* const last = first + text.size();
        auto number = Sqlite3StoredNumber {};
        if (auto const [end, error] = std::from_chars(first, last, number.integer); error == std::errc {} && end == last)
        {
            number.kind = Kind::Integer;
            return number;
        }
        auto const real = ParseFloat<double>(first, last);
        if (!real || !std::isfinite(*real) || std::fpclassify(*real) == FP_SUBNORMAL)
            return {};
        number.real = *real;
        number.kind = Sqlite3IsIntegerText(text) ? Kind::WideInteger : Kind::Real;
        if (number.kind == Kind::WideInteger)
        {
            auto const [end, error] = std::from_chars(first, last, number.unsignedInteger);
            number.fitsUnsigned = error == std::errc {} && end == last;
        }
        return number;
    }

    /// @brief Reads the number column @p column of the current row holds, strictly by its storage class: an integer
    /// or a real as stored; text only where all of it is one number (@ref Sqlite3ParseNumberText); anything else
    /// (other text, a blob) as NULL. SQLite's own coercion ('abc' as 0, '12abc' as 12) is not used, so no value is
    /// made up.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param number Receives the number.
    /// @param indicator Receives the byte length, or @c SqlNullData for a cell that holds no number.
    /// @return @c Success, or @c Error with the diagnostic captured on @p stmt.
    [[nodiscard]] inline SqlResult Sqlite3ReadStoredNumber(Driver::Sqlite3::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           Sqlite3StoredNumber& number,
                                                           SqlIndicator* indicator) noexcept
    {
        using Kind = Sqlite3StoredNumber::Kind;
        number = {};
        switch (Driver::Sqlite3::ColumnStorageClass(stmt, column))
        {
            case Driver::Sqlite3::StorageClass::Float: {
                auto const read = Driver::Sqlite3::ReadDouble(stmt, column, number.real, indicator);
                if (Succeeded(read))
                    number.kind = Kind::Real;
                return read;
            }
            case Driver::Sqlite3::StorageClass::Text: {
                auto text = std::string_view {};
                auto const read = Driver::Sqlite3::ReadText(stmt, column, text, indicator);
                if (!Succeeded(read))
                    return read;
                number = Sqlite3ParseNumberText(text);
                if (number.kind == Kind::Null && indicator)
                    *indicator = SqlNullData;
                return read;
            }
            case Driver::Sqlite3::StorageClass::Blob: {
                // Read for its error (no row, a column out of range), then reported as NULL.
                auto const read = Driver::Sqlite3::ReadInt64(stmt, column, number.integer, indicator);
                if (Succeeded(read) && indicator)
                    *indicator = SqlNullData;
                return read;
            }
            case Driver::Sqlite3::StorageClass::Null:
            case Driver::Sqlite3::StorageClass::Integer:
                break;
        }
        auto const read = Driver::Sqlite3::ReadInt64(stmt, column, number.integer, indicator);
        if (Succeeded(read) && !(indicator && *indicator == SqlNullData))
            number.kind = Kind::Integer;
        return read;
    }

    /// @brief Truncates the real @p real toward zero into the integral type @p T.
    /// @param real The real.
    /// @return The truncated value, or nothing when it is outside @p T.
    template <std::integral T>
    [[nodiscard]] std::optional<T> Sqlite3TruncatedRealAs(double real) noexcept
    {
        // The lowest value (0 or -2^digits) and the highest + 1 (2^digits) are powers of two, exact as doubles.
        constexpr auto lowest = static_cast<double>((std::numeric_limits<T>::min)());
        constexpr auto beyond = static_cast<double>(std::uint64_t { 1 } << (std::numeric_limits<T>::digits - 1)) * 2.0;
        auto const truncated = std::trunc(real);
        if (!(truncated >= lowest && truncated < beyond))
            return std::nullopt;
        return static_cast<T>(truncated);
    }

    /// @brief Converts the stored number @p number to the arithmetic type @p T by the rules of
    /// @ref Sqlite3ReadArithmetic.
    /// @param number The number; not @c Kind::Null.
    /// @return The value, or nothing when it is outside @p T.
    template <typename T>
        requires((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>)
    [[nodiscard]] std::optional<T> Sqlite3StoredNumberAs(Sqlite3StoredNumber const& number) noexcept
    {
        using Kind = Sqlite3StoredNumber::Kind;
        if constexpr (std::floating_point<T>)
        {
            auto const stored = number.kind == Kind::Integer ? static_cast<double>(number.integer) : number.real;
            if (std::isfinite(stored) && std::abs(stored) > static_cast<double>((std::numeric_limits<T>::max)()))
                return std::nullopt;
            return static_cast<T>(stored);
        }
        else if constexpr (std::unsigned_integral<T> && sizeof(T) == sizeof(std::uint64_t))
        {
            // Takes the stored bits of an integer; never a rounded value of a wider one.
            if (number.kind == Kind::WideInteger)
                return number.fitsUnsigned ? std::optional<T> { number.unsignedInteger } : std::nullopt;
            if (number.kind == Kind::Integer)
                return static_cast<T>(number.integer);
            return Sqlite3TruncatedRealAs<T>(number.real);
        }
        else
        {
            if (number.kind == Kind::WideInteger)
                return std::nullopt; // never a rounded value
            if (number.kind == Kind::Integer)
                return std::in_range<T>(number.integer) ? std::optional<T> { static_cast<T>(number.integer) } : std::nullopt;
            return Sqlite3TruncatedRealAs<T>(number.real);
        }
    }

    /// @brief Reads column @p column of the current row into @p result on the SQLite3 driver.
    ///
    /// The number is read strictly (see @ref Sqlite3ReadStoredNumber): text that is not one number in full, and a
    /// blob, read as NULL. (A @c bool has a rule of its own, see @c SqlDataBinder<bool>.) An unsigned 64-bit type
    /// takes the stored 64-bit pattern as is (so it round-trips what @c Sqlite3BindArithmetic bound); every narrower
    /// integral type refuses a stored value outside its range with @c 22003, as does a @c float for a finite double
    /// beyond its range. A real read into an integral type is truncated toward zero, and refused with @c 22003 when
    /// the truncated value is outside the type. Text that is an integer outside the 64-bit signed range is refused
    /// with @c 22003 by an integral type, except by an unsigned 64-bit type where it fits; it is never read rounded
    /// through a double. These are the rules the ODBC path's block prefetch, its default, applies to a cell. A NULL leaves
    /// @p result untouched and reports @c SqlNullData through @p indicator.
    ///
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value.
    /// @param indicator Receives the byte length, or @c SqlNullData; it may be null unless the value is NULL.
    /// @return @c Success, or @c Error with the diagnostic captured on @p stmt.
    template <typename T>
        requires((std::integral<T> && !std::same_as<T, bool>) || std::floating_point<T>)
    [[nodiscard]] SqlResult Sqlite3ReadArithmetic(Driver::Sqlite3::Statement& stmt,
                                                  SqlColumnIndex column,
                                                  T* result,
                                                  SqlIndicator* indicator) noexcept
    {
        auto number = Sqlite3StoredNumber {};
        auto const read = Sqlite3ReadStoredNumber(stmt, column, number, indicator);
        if (!Succeeded(read) || number.kind == Sqlite3StoredNumber::Kind::Null)
            return read;
        auto const value = Sqlite3StoredNumberAs<T>(number);
        if (!value)
            return Driver::Sqlite3::Fail(stmt, "22003", "numeric value out of range");
        *result = *value;
        return read;
    }
} // namespace detail
#endif

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
namespace detail
{
    /// @brief The ODBC C type and SQL type the arithmetic binders bind @p T as (see @ref SqlSimpleDataBinder,
    /// @ref SqlStagedIntegerDataBinder and @ref Int64DataBinderHelper).
    template <typename T>
    struct OdbcArithmeticTypes;

    /// @brief The ODBC types of one arithmetic type.
    /// @tparam TheCType The C type that binds the type in place.
    /// @tparam TheSqlType The SQL type declared for an input parameter; wide enough for the type's whole range.
    template <SQLSMALLINT TheCType, SQLINTEGER TheSqlType>
    struct OdbcArithmeticTypesOf
    {
        /// The C type that binds the type in place.
        static constexpr SQLSMALLINT CType = TheCType;
        /// The SQL type declared for an input parameter.
        static constexpr SQLINTEGER SqlType = TheSqlType;
    };

    // clang-format off
    template <> struct OdbcArithmeticTypes<std::int8_t>: OdbcArithmeticTypesOf<SQL_C_STINYINT, SQL_SMALLINT> {};
    template <> struct OdbcArithmeticTypes<std::uint8_t>: OdbcArithmeticTypesOf<SQL_C_UTINYINT, SQL_TINYINT> {};
    template <> struct OdbcArithmeticTypes<std::int16_t>: OdbcArithmeticTypesOf<SQL_C_SSHORT, SQL_SMALLINT> {};
    template <> struct OdbcArithmeticTypes<std::uint16_t>: OdbcArithmeticTypesOf<SQL_C_USHORT, SQL_INTEGER> {};
    template <> struct OdbcArithmeticTypes<std::int32_t>: OdbcArithmeticTypesOf<SQL_C_SLONG, SQL_INTEGER> {};
    template <> struct OdbcArithmeticTypes<std::uint32_t>: OdbcArithmeticTypesOf<SQL_C_ULONG, SQL_BIGINT> {};
    template <> struct OdbcArithmeticTypes<float>: OdbcArithmeticTypesOf<SQL_C_FLOAT, SQL_REAL> {};
    template <> struct OdbcArithmeticTypes<double>: OdbcArithmeticTypesOf<SQL_C_DOUBLE, SQL_DOUBLE> {};
    // clang-format on

    /// @brief Every signed 64-bit integer type (@c int64_t, and @c long @c long where it is another type).
    template <typename T>
        requires(std::signed_integral<T> && sizeof(T) == sizeof(std::int64_t))
    struct OdbcArithmeticTypes<T>: OdbcArithmeticTypesOf<SQL_C_SBIGINT, SQL_BIGINT>
    {
    };

    /// @brief Every unsigned 64-bit integer type (@c uint64_t, and @c unsigned @c long @c long or @c std::size_t
    /// where it is another type), bound unsigned so a value above @c INT64_MAX keeps its bits.
    template <typename T>
        requires(std::unsigned_integral<T> && sizeof(T) == sizeof(std::uint64_t))
    struct OdbcArithmeticTypes<T>: OdbcArithmeticTypesOf<SQL_C_UBIGINT, SQL_BIGINT>
    {
    };
} // namespace detail
#endif

/// Binds an arithmetic type @p T in place, by the driver's own conversion.
///
/// @tparam T The arithmetic type.
/// @tparam TheColumnType The column type the DataMapper creates for @p T.
template <typename T, auto TheColumnType>
struct SqlSimpleDataBinder
{
    /// The column type the DataMapper creates for @p T.
    static constexpr SqlColumnTypeDefinition ColumnType = TheColumnType;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// The ODBC C type @p T binds as.
    static constexpr SQLSMALLINT TheCType = detail::OdbcArithmeticTypes<T>::CType;
    /// The ODBC SQL type declared for an input parameter.
    static constexpr SQLINTEGER TheSqlType = detail::OdbcArithmeticTypes<T>::SqlType;

    /// Binds @p value as an input parameter on the ODBC driver, by address.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The value; bound by address, so the driver reads it at every execution of the binding.
    /// @return The result of the bind.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             T const& value,
                                                             SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Odbc::ToResult(SQLBindParameter(
            stmt.handle, column, SQL_PARAM_INPUT, TheCType, TheSqlType, 0, 0, (SQLPOINTER) &value, 0, nullptr));
    }

    /// Binds a contiguous (column-wise) or row-strided (row-wise) array of values as an input parameter.
    ///
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param values The first value; the array must stay alive until the batch has executed.
    /// @param indicators Optional per-row NULL/length indicator array. Passed straight to ODBC as the
    /// StrLen_or_IndPtr; defaults to nullptr (no NULLs). For row-wise binding the driver strides it by
    /// the statement's SQL_ATTR_PARAM_BIND_TYPE, matching the value stride.
    /// @return The result of the bind.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                                  SqlColumnIndex column,
                                                                  T const* values,
                                                                  size_t /*rowCount*/,
                                                                  SqlDataBinderCallback& /*cb*/,
                                                                  SqlIndicator* indicators = nullptr) noexcept
    {
        return Driver::Odbc::ToResult(SQLBindParameter(
            stmt.handle, column, SQL_PARAM_INPUT, TheCType, TheSqlType, 0, 0, (SQLPOINTER) values, sizeof(T), indicators));
    }

    /// Binds @p result to @p column on the ODBC driver; every fetch writes the column's value into it.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the bind.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           T* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& /*unused*/) noexcept
    {
        return Driver::Odbc::ToResult(SQLBindCol(stmt.handle, column, TheCType, result, 0, indicator));
    }

    /// Reads column @p column of the current row on the ODBC driver, converted by the driver to @p T.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the read.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        T* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return Driver::Odbc::ToResult(SQLGetData(stmt.handle, column, TheCType, result, 0, indicator));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds @p value on the SQLite3 driver, by value.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The value.
    /// @return The result of the bind.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             T const& value,
                                                             SqlDataBinderCallback& /*cb*/) noexcept
    {
        return detail::Sqlite3BindArithmetic(stmt, column, value);
    }

    /// Registers the reader of @p column, filling @p result on every fetch.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           T* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row; see @c detail::Sqlite3ReadArithmetic.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error (@c 22003 for a stored value out of the type's range).
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        T* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadArithmetic(stmt, column, result, indicator);
    }
#endif

    /// Formats @p value for logs and traces.
    /// @param value The value.
    /// @return @p value in decimal.
    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(T value)
    {
        return std::to_string(value);
    }
};

/// Binds an integer type whose C type not every driver converts over the type's full range.
///
/// Where @c SqlQueryFormatter::ConvertsNarrowIntegerCTypes holds (SQL Server, PostgreSQL) it binds in place
/// exactly like @c SqlSimpleDataBinder. Where it does not (SQLite, whose driver stores an @c SQL_C_STINYINT -1
/// as 255 and an @c SQL_C_ULONG above @c INT32_MAX as negative), each value goes through a @p WideType staging
/// copy bound as @p WideType's own C type: an input parameter takes one of the statement's parameter staging slots, a
/// column-wise batch one buffer for the whole column, an output column the statement's staging slot of that
/// column (reused when the column is bound again) plus a copy per row, and a @c GetColumn a stack copy. A
/// staged value outside @p T's range fails the read with 22003, and a NULL resets a bound @p T to 0, as the
/// block prefetch does. Deciding between the two costs one virtual call per bind or read.
///
/// The SQLite3 driver stores and reads the true value without staging; it reads the rows earlier versions
/// stored through ODBC the same way (see @ref NarrowStaged), fails any other value outside @p T with 22003, and
/// resets a bound @p T to 0 on NULL, as the ODBC path does.
///
/// @tparam T The integer type.
/// @tparam WideType The staging type, holding @p T's whole range.
/// @tparam TheColumnType The column type the DataMapper creates for @p T.
template <typename T, typename WideType, auto TheColumnType>
struct SqlStagedIntegerDataBinder
{
    /// The column type the DataMapper creates for @p T.
    static constexpr SqlColumnTypeDefinition ColumnType = TheColumnType;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// The C type that binds @p T in place.
    static constexpr SQLSMALLINT TheCType = detail::OdbcArithmeticTypes<T>::CType;
    /// The SQL type declared for an input parameter; wide enough for @p T's whole range.
    static constexpr SQLINTEGER TheSqlType = detail::OdbcArithmeticTypes<T>::SqlType;
    /// The C type of @p WideType.
    static constexpr SQLSMALLINT WideCType = detail::OdbcArithmeticTypes<WideType>::CType;

    /// Binds @p value as an input parameter.
    /// @return The driver's result.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             T const& value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        if (cb.ConvertsNarrowIntegerCTypes())
            return Driver::Odbc::ToResult(SQLBindParameter(
                stmt.handle, column, SQL_PARAM_INPUT, TheCType, TheSqlType, 0, 0, (SQLPOINTER) &value, 0, nullptr));
        auto* const staged = StageInput(cb, std::span { &value, 1 });
        return Driver::Odbc::ToResult(
            SQLBindParameter(stmt.handle, column, SQL_PARAM_INPUT, WideCType, TheSqlType, 0, 0, staged, 0, nullptr));
    }

    /// Binds a contiguous (column-wise) or row-strided (row-wise) array of values as an input parameter.
    /// A row-wise batch on a driver that needs the staging copy never gets here: it takes the per-row path
    /// (see @c SqlStatement::ExecuteBatch).
    /// @return The driver's result.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                                  SqlColumnIndex column,
                                                                  T const* values,
                                                                  size_t rowCount,
                                                                  SqlDataBinderCallback& cb,
                                                                  SqlIndicator* indicators = nullptr) noexcept
    {
        if (cb.ConvertsNarrowIntegerCTypes())
            return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                           column,
                                                           SQL_PARAM_INPUT,
                                                           TheCType,
                                                           TheSqlType,
                                                           0,
                                                           0,
                                                           (SQLPOINTER) values,
                                                           sizeof(T),
                                                           indicators));
        auto* const staged = StageInput(cb, std::span { values, rowCount });
        return Driver::Odbc::ToResult(SQLBindParameter(
            stmt.handle, column, SQL_PARAM_INPUT, WideCType, TheSqlType, 0, 0, staged, sizeof(WideType), indicators));
    }

    /// Binds @p result as an output column.
    /// @return The driver's result.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           T* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& cb) noexcept
    {
        if (cb.ConvertsNarrowIntegerCTypes())
            return OutputColumnInPlace(stmt, column, result, indicator);
        static_assert(sizeof(WideType) <= sizeof(SqlOutputColumnStaging::value));
        auto* const staged = detail::PlanStagedOutputColumn<&ConvertStaged>(cb,
                                                                            SqlOutputColumnStaging {
                                                                                .value = {},
                                                                                .target = result,
                                                                                .indicator = indicator,
                                                                                .column = column,
                                                                                .kind = 0,
                                                                                .booleanTrueMayBeMinusOne = false,
                                                                            });
        return Driver::Odbc::ToResult(SQLBindCol(stmt.handle, column, WideCType, staged, 0, indicator));
    }

    /// Binds @p result in place as @c TheCType, for the row-wise array fetch, which strides the bound
    /// address per row and so cannot stage.
    /// @return The driver's result.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumnInPlace(Driver::Odbc::Statement& stmt,
                                                                  SqlColumnIndex column,
                                                                  T* result,
                                                                  SqlIndicator* indicator) noexcept
    {
        return Driver::Odbc::ToResult(SQLBindCol(stmt.handle, column, TheCType, result, 0, indicator));
    }

    /// Reads column @p column of the current row into @p result.
    /// @return The driver's result.
    /// @throws SqlException 22003 for a staged value outside @p T's range.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        T* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& cb)
    {
        if (cb.ConvertsNarrowIntegerCTypes())
            return Driver::Odbc::ToResult(SQLGetData(stmt.handle, column, TheCType, result, 0, indicator));
        auto staged = WideType {};
        auto const rv = SQLGetData(stmt.handle, column, WideCType, &staged, 0, indicator);
        if (SQL_SUCCEEDED(rv) && *indicator != SqlNullData)
            *result = NarrowStaged(staged, column);
        return Driver::Odbc::ToResult(rv);
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds @p value on the SQLite3 driver, by value: the driver stores the true value, nothing is staged.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The value.
    /// @return The result of the bind.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             T const& value,
                                                             SqlDataBinderCallback& /*cb*/) noexcept
    {
        return detail::Sqlite3BindArithmetic(stmt, column, value);
    }

    /// Registers the reader of @p column, filling @p result on every fetch; a NULL resets @p result to 0, as a
    /// bound column of this type reads NULL on the ODBC path.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           T* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as the 64-bit integer it stores, as @p T; the rows earlier
    /// versions stored through ODBC read back as written (see @ref NarrowStaged).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error (@c 22003 for a stored value in neither range).
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               T* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        // A real, text and a blob read as every integral type reads them (no earlier version stored one of these).
        if (Driver::Sqlite3::ColumnStorageClass(stmt, column) != Driver::Sqlite3::StorageClass::Integer)
            return detail::Sqlite3ReadArithmetic(stmt, column, result, indicator);
        auto stored = std::int64_t {};
        auto const read = Driver::Sqlite3::ReadInt64(stmt, column, stored, indicator);
        if (!Succeeded(read) || (indicator && *indicator == SqlNullData))
            return read;
        auto const value = NarrowStagedValue(stored);
        if (!value)
            return Driver::Sqlite3::Fail(stmt, "22003", "numeric value out of range");
        *result = *value;
        return read;
    }
#endif

    /// @p staged, a value read through the wider C type, as @p T, or none for a value in neither range (see
    /// @ref NarrowStaged).
    /// @param staged The value as read.
    /// @return The value as @p T.
    template <std::integral Staged>
    [[nodiscard]] static constexpr std::optional<T> NarrowStagedValue(Staged staged) noexcept
    {
        using Legacy = std::conditional_t<std::is_signed_v<T>, std::make_unsigned_t<T>, std::make_signed_t<T>>;
        if (std::in_range<T>(staged))
            return static_cast<T>(staged);
        if (std::in_range<Legacy>(staged))
            return static_cast<T>(static_cast<Legacy>(staged));
        return std::nullopt;
    }

    /// @p staged, a value read through the wider C type, as @p T. Accepts @p T's range and the form earlier
    /// versions stored on SQLite, which bound @p T's own C type in place: the same bits read with the other signedness
    /// (an @c int8_t -1 stored as 255, a @c uint32_t 4294967295 stored as -1). The block prefetch applies the
    /// same decision on a dialect that stages (see @c SqlStatement::ConvertCell).
    /// @param staged The value as read.
    /// @param column The 1-based column index, for the error.
    /// @return The value as @p T.
    /// @throws SqlException 22003 for a value in neither range, as SQL Server reports one outside the type.
    template <std::integral Staged>
    static T NarrowStaged(Staged staged, SqlColumnIndex column)
    {
        using Legacy = std::conditional_t<std::is_signed_v<T>, std::make_unsigned_t<T>, std::make_signed_t<T>>;
        if (auto const value = NarrowStagedValue(staged))
            return *value;
        detail::ThrowNumericValueOutOfRange(
            column,
            staged,
            std::min<std::int64_t>(std::numeric_limits<T>::min(), std::numeric_limits<Legacy>::min()),
            std::max<std::int64_t>(std::numeric_limits<T>::max(), std::numeric_limits<Legacy>::max()));
    }

    /// @return @p value as text.
    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(T value)
    {
        return std::to_string(value);
    }

  private:
    /// Stores the value the driver staged for a bound column into its variable: 0 for NULL, as the block prefetch
    /// gives it.
    static void ConvertStaged(SqlOutputColumnStaging const& staging)
    {
        auto& target = *static_cast<T*>(staging.target);
        if (*staging.indicator == SqlNullData)
        {
            target = T {};
            return;
        }
        auto staged = WideType {};
        std::memcpy(&staged, staging.value.data(), sizeof(staged));
        target = NarrowStaged(staged, staging.column);
    }

    /// Copies @p values into a staging buffer of @p WideType that lives as long as the parameter bound to it can be
    /// executed (see @c SqlDataBinderCallback::ProvideBatchStagingBuffer).
    static WideType* StageInput(SqlDataBinderCallback& cb, std::span<T const> values)
    {
        auto* const staged = reinterpret_cast<WideType*>(cb.ProvideBatchStagingBuffer(values.size() * sizeof(WideType)));
        std::ranges::copy(values, staged);
        return staged;
    }
};

/// Binds a @c bool as @c SQL_BIT. A read goes through a value the statement stages, never straight into the
/// @c bool, and applies the rule of the block prefetch, so a read gives the same with and without it: a number
/// reads 0 as @c false and 1 as @c true, -1 as @c true where the driver reports a boolean true so
/// (@c SqlQueryFormatter::BooleanTrueMayBeMinusOne, PostgreSQL), and fails with SQLSTATE 22003 otherwise; a
/// floating-point number reads as its integral part where it is in [0, 2). The C type follows the column's
/// described SQL type: @c SQL_C_SBIGINT for an integer or bit column (the drivers write the number itself, where
/// @c SQL_C_BIT gets PostgreSQL's low byte and SQLite's "positive is 1"), @c SQL_C_DOUBLE for a floating-point or
/// decimal column (SQLite answers a fraction through @c SQL_C_SBIGINT as NULL), and @c SQL_C_BIT for text and any
/// other type (the drivers parse 'true' only there). A NULL read into a bound @c bool sets it to @c false, as
/// the block prefetch does.
///
/// The SQLite3 driver applies the same rule by the value's storage class, with nothing to stage: an integer 0/1,
/// a real in [0, 2), and anything else 22003 (see @ref GetColumn for text).
template <>
struct SqlDataBinder<bool>
{
    /// The column type the DataMapper creates for @c bool.
    static constexpr SqlColumnTypeDefinition ColumnType = SqlColumnTypeDefinitions::Bool {};

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Binds @p value as an input parameter.
    /// @return The driver's result.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             bool const& value,
                                                             SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Odbc::ToResult(SQLBindParameter(
            stmt.handle, column, SQL_PARAM_INPUT, SQL_C_BIT, SQL_BIT, 0, 0, (SQLPOINTER) &value, 0, nullptr));
    }

    /// Binds a contiguous (column-wise) or row-strided (row-wise) array of values as an input parameter.
    /// @return The driver's result.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                                  SqlColumnIndex column,
                                                                  bool const* values,
                                                                  size_t /*rowCount*/,
                                                                  SqlDataBinderCallback& /*cb*/,
                                                                  SqlIndicator* indicators = nullptr) noexcept
    {
        return Driver::Odbc::ToResult(SQLBindParameter(
            stmt.handle, column, SQL_PARAM_INPUT, SQL_C_BIT, SQL_BIT, 0, 0, (SQLPOINTER) values, sizeof(bool), indicators));
    }

    /// Binds @p result as an output column, through the statement's staging of @p column.
    /// @return The driver's result.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           bool* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& cb) noexcept
    {
        auto const source = SourceOf(stmt, column, cb);
        auto* const staged =
            detail::PlanStagedOutputColumn<&ConvertStaged>(cb,
                                                           SqlOutputColumnStaging {
                                                               .value = {},
                                                               .target = result,
                                                               .indicator = indicator,
                                                               .column = column,
                                                               .kind = std::to_underlying(source),
                                                               .booleanTrueMayBeMinusOne = cb.BooleanTrueMayBeMinusOne(),
                                                           });
        return Driver::Odbc::ToResult(SQLBindCol(stmt.handle, column, CTypeOf(source), staged, 0, indicator));
    }

    /// Binds @p result in place as @c SQL_C_BIT, for the row-wise array fetch, which strides the bound address
    /// per row and so cannot stage; the fetch checks each byte the driver wrote (@c SqlStatement::CheckRowWiseBool).
    /// Not named @c OutputColumnInPlace: that name marks a binder that stages (see @c SqlColumnMayStage).
    /// @return The driver's result.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputBitColumnInPlace(Driver::Odbc::Statement& stmt,
                                                                     SqlColumnIndex column,
                                                                     bool* result,
                                                                     SqlIndicator* indicator) noexcept
    {
        return Driver::Odbc::ToResult(SQLBindCol(stmt.handle, column, SQL_C_BIT, result, 0, indicator));
    }

    /// Reads column @p column of the current row into @p result.
    /// @return The driver's result.
    /// @throws SqlException 22003 for a value that stands for neither @c false nor @c true.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        bool* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& cb)
    {
        auto const source = SourceOf(stmt, column, cb);
        auto staging = SqlOutputColumnStaging {
            .value = {},
            .target = result,
            .indicator = indicator,
            .column = column,
            .kind = std::to_underlying(source),
            .booleanTrueMayBeMinusOne = cb.BooleanTrueMayBeMinusOne(),
        };
        auto const rv = SQLGetData(stmt.handle, column, CTypeOf(source), staging.value.data(), 0, indicator);
        if (SQL_SUCCEEDED(rv) && *indicator != SqlNullData)
            *result = FromStaged(staging);
        return Driver::Odbc::ToResult(rv);
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds @p value on the SQLite3 driver as the integer 0 or 1, by value.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The value.
    /// @return The result of the bind.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             bool const& value,
                                                             SqlDataBinderCallback& /*cb*/) noexcept
    {
        return detail::Sqlite3BindArithmetic(stmt, column, value);
    }

    /// Registers the reader of @p column, filling @p result on every fetch; a NULL sets @p result to @c false, as
    /// a bound @c bool reads NULL on the ODBC path. Nothing is staged: the reader converts the stored value itself.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           bool* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row by the value's storage class, by the rule of the ODBC path: an
    /// integer 0 is @c false and 1 is @c true, a real in [0, 2) is its integral part, and any other number fails
    /// with 22003. Text and a blob read as NULL in every column, as the SQLite ODBC driver reports a cell it cannot
    /// give as a number in a column described as integer or bit (@c 'true' in a @c BOOLEAN column). In a column
    /// described as text (@c VARCHAR, @c TEXT, @c SELECT @c 'Y') the ODBC driver parses the text leniently through
    /// @c SQL_C_BIT ('true', 'T', 'Y' and '1'..'9' as @c true, any other text as @c false); that is not copied, so a
    /// text cell is never read as a @c bool here.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error (@c 22003 for a number that stands for neither @c false nor @c true).
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               bool* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        constexpr auto OutOfRange = std::string_view { "numeric value out of range" };
        switch (Driver::Sqlite3::ColumnStorageClass(stmt, column))
        {
            case Driver::Sqlite3::StorageClass::Float: {
                auto stored = 0.0;
                auto const read = Driver::Sqlite3::ReadDouble(stmt, column, stored, indicator);
                if (!Succeeded(read))
                    return read;
                if (!(stored >= 0.0 && stored < 2.0))
                    return Driver::Sqlite3::Fail(stmt, "22003", OutOfRange);
                *result = stored >= 1.0;
                return read;
            }
            case Driver::Sqlite3::StorageClass::Text:
            case Driver::Sqlite3::StorageClass::Blob: {
                // Read for its error (no row, a column out of range), then reported as NULL.
                auto stored = std::int64_t {};
                auto const read = Driver::Sqlite3::ReadInt64(stmt, column, stored, indicator);
                if (Succeeded(read) && indicator)
                    *indicator = SqlNullData;
                return read;
            }
            case Driver::Sqlite3::StorageClass::Null:
            case Driver::Sqlite3::StorageClass::Integer:
                break;
        }
        auto stored = std::int64_t {};
        auto const read = Driver::Sqlite3::ReadInt64(stmt, column, stored, indicator);
        if (!Succeeded(read) || (indicator && *indicator == SqlNullData))
            return read;
        if (stored != 0 && stored != 1)
            return Driver::Sqlite3::Fail(stmt, "22003", OutOfRange);
        *result = stored == 1;
        return read;
    }
#endif

    /// @return @p value as text.
    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(bool value)
    {
        return std::to_string(value);
    }

  private:
    /// The C type a @c bool column is read through.
    enum class Source : std::uint8_t
    {
        Bit,           //!< @c SQL_C_BIT, for text and any type not listed below.
        Integer,       //!< @c SQL_C_SBIGINT, for an integer or bit column.
        FloatingPoint, //!< @c SQL_C_DOUBLE, for a floating-point or decimal column.
    };

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// The ODBC C type of each @c Source.
    static constexpr auto SourceCTypes = std::array<SQLSMALLINT, 3> { SQL_C_BIT, SQL_C_SBIGINT, SQL_C_DOUBLE };

    /// @return The ODBC C type of @p source.
    static constexpr SQLSMALLINT CTypeOf(Source source) noexcept
    {
        return SourceCTypes[std::to_underlying(source)];
    }

    /// The source a column of SQL type @p type is read through.
    static constexpr Source SourceOfSqlType(std::optional<SQLSMALLINT> type) noexcept
    {
        switch (type.value_or(SQL_UNKNOWN_TYPE))
        {
            case SQL_BIT:
            case SQL_TINYINT:
            case SQL_SMALLINT:
            case SQL_INTEGER:
            case SQL_BIGINT:
                return Source::Integer;
            case SQL_REAL:
            case SQL_FLOAT:
            case SQL_DOUBLE:
            case SQL_NUMERIC:
            case SQL_DECIMAL:
                return Source::FloatingPoint;
            default:
                return Source::Bit;
        }
    }

    /// The source result column @p column is read through, by the SQL type the driver describes for it (the
    /// statement's, asked once per result set and column).
    static Source SourceOf(Driver::Odbc::Statement const& stmt,
                           SqlColumnIndex column,
                           SqlDataBinderCallback const& cb) noexcept
    {
        auto type = cb.DescribeResultColumnType(column);
        if (!type)
            type = Driver::Odbc::DescribeResultColumnSqlType(stmt.handle, column);
        return SourceOfSqlType(type);
    }
#endif

    /// Stores the staged value of a bound column into its @c bool: @c false for NULL.
    static void ConvertStaged(SqlOutputColumnStaging const& staging)
    {
        *static_cast<bool*>(staging.target) = *staging.indicator != SqlNullData && FromStaged(staging);
    }

    /// The @c bool the staged value stands for, by the C type it was read through.
    /// @throws SqlException 22003 for a value that stands for neither @c false nor @c true.
    static bool FromStaged(SqlOutputColumnStaging const& staging)
    {
        switch (static_cast<Source>(staging.kind))
        {
            case Source::Integer: {
                auto value = std::int64_t {};
                std::memcpy(&value, staging.value.data(), sizeof(value));
                return detail::BoolFromInteger(value, staging.column, staging.booleanTrueMayBeMinusOne);
            }
            case Source::FloatingPoint: {
                auto value = 0.0;
                std::memcpy(&value, staging.value.data(), sizeof(value));
                return detail::BoolFromFloatingPoint(value, staging.column);
            }
            case Source::Bit:
                break;
        }
        // SQL_C_BIT: the byte 0xFF is a boolean true reported as -1.
        auto const byte = std::to_integer<unsigned char>(staging.value[0]);
        auto const value =
            byte == std::numeric_limits<unsigned char>::max() ? std::int64_t { -1 } : static_cast<std::int64_t>(byte);
        return detail::BoolFromInteger(value, staging.column, staging.booleanTrueMayBeMinusOne);
    }
};

/// Binds a 64-bit integer type; on ODBC as @c SqlSimpleDataBinder does, through one out-of-line function per
/// operation.
///
/// @tparam Int64Type The signed or unsigned 64-bit integer type.
template <typename Int64Type>
struct Int64DataBinderHelper
{
    /// The column type the DataMapper creates: @c BIGINT.
    static constexpr SqlColumnTypeDefinition ColumnType = SqlColumnTypeDefinitions::Bigint {};

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Binds @p value as an input parameter on the ODBC driver, as @c SqlSimpleDataBinder does.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The value; bound by address, so the driver reads it at every execution of the binding.
    /// @param cb The binder callback; its server type indexes a per-server table, every entry of which is the
    ///           @c SqlSimpleDataBinder function of the same name.
    /// @return The result of the bind.
    static LIGHTWEIGHT_API SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                    SqlColumnIndex column,
                                                    Int64Type const& value,
                                                    SqlDataBinderCallback& cb) noexcept;

    /// Binds an array of values as an input parameter on the ODBC driver, as @c SqlSimpleDataBinder does.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param values The first value; the array must stay alive until the batch has executed.
    /// @param rowCount The number of rows in the batch.
    /// @param cb The binder callback; its server type indexes a per-server table, every entry of which is the
    ///           @c SqlSimpleDataBinder function of the same name.
    /// @param indicators Optional per-row NULL/length indicator array; nullptr means no NULLs.
    /// @return The result of the bind.
    static LIGHTWEIGHT_API SqlResult BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                         SqlColumnIndex column,
                                                         Int64Type const* values,
                                                         size_t rowCount,
                                                         SqlDataBinderCallback& cb,
                                                         SqlIndicator* indicators = nullptr) noexcept;

    /// Binds @p result to @p column on the ODBC driver, as @c SqlSimpleDataBinder does.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @param cb The binder callback; its server type indexes a per-server table, every entry of which is the
    ///           @c SqlSimpleDataBinder function of the same name.
    /// @return The result of the bind.
    static LIGHTWEIGHT_API SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                                  SqlColumnIndex column,
                                                  Int64Type* result,
                                                  SqlIndicator* indicator,
                                                  SqlDataBinderCallback& cb) noexcept;

    /// Reads column @p column of the current row on the ODBC driver, as @c SqlSimpleDataBinder does.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @param cb The binder callback; its server type indexes a per-server table, every entry of which is the
    ///           @c SqlSimpleDataBinder function of the same name.
    /// @return The result of the read.
    static LIGHTWEIGHT_API SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                               SqlColumnIndex column,
                                               Int64Type* result,
                                               SqlIndicator* indicator,
                                               SqlDataBinderCallback const& cb) noexcept;
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds @p value on the SQLite3 driver, by value (an unsigned value keeps its bit pattern).
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The value.
    /// @return The result of the bind.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             Int64Type const& value,
                                                             SqlDataBinderCallback& /*cb*/) noexcept
    {
        return detail::Sqlite3BindArithmetic(stmt, column, value);
    }

    /// Registers the reader of @p column, filling @p result on every fetch.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           Int64Type* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as the 64-bit integer it stores (no range check: an unsigned
    /// type takes the stored bit pattern).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        Int64Type* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadArithmetic(stmt, column, result, indicator);
    }
#endif

    /// Formats @p value for logs and traces.
    /// @param value The value.
    /// @return @p value in decimal.
    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(Int64Type value)
    {
        return std::to_string(value);
    }
};

/// Binds a single @c char as a one-character @c CHAR(1) value.
///
/// Unlike the numeric primitives, @c char maps to a character type (@c SQL_C_CHAR / @c SQL_CHAR), whose
/// ODBC contract differs from fixed-width data in three ways, each of which this binder honours:
/// - On input, the column size is the length in characters and must not be zero (MS SQL Server rejects
///   zero with HY104 "Invalid precision value").
/// - On input, the value is not NUL-terminated, so its length must be passed through the indicator —
///   without one the driver reads the value as a NUL-terminated string, past the end of the @c char.
/// - On output, the driver NUL-terminates what it writes, so the buffer needs room for one more byte
///   than the value; a one-byte buffer receives nothing.
///
/// Where the connection converts narrow text with the process code page
/// (@c detail::NarrowTextBinding::WideFromProcessCodePage), the character goes through @c SQL_C_WCHAR instead.
template <>
struct SqlDataBinder<char>
{
    /// The column type a @c char maps to.
    static constexpr SqlColumnTypeDefinition ColumnType = SqlColumnTypeDefinitions::Char { 1 };

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Binds a single @c char as an input parameter.
    ///
    /// @param stmt The ODBC statement.
    /// @param column The 1-based parameter index.
    /// @param value The character to bind; it must outlive the statement's execution.
    /// @param cb Provides the length indicator, which must also outlive the execution.
    /// @return The ODBC return code of @c SQLBindParameter.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             char const& value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        if (auto const binding = cb.NarrowTextBindingMode(); binding == detail::NarrowTextBinding::WideFromProcessCodePage)
            return detail::BindNarrowTextAsUtf16(stmt, column, std::string_view { &value, 1 }, binding, cb);

        auto* const indicator = cb.ProvideInputIndicator();
        *indicator = CharLength;
        return Driver::Odbc::ToResult(SQLBindParameter(
            stmt.handle, column, SQL_PARAM_INPUT, SQL_C_CHAR, SQL_CHAR, ColumnSize, 0, (SQLPOINTER) &value, 0, indicator));
    }

    /// Binds a contiguous (column-wise) array of characters as an input parameter.
    ///
    /// @param stmt The ODBC statement.
    /// @param column The 1-based parameter index.
    /// @param values The first of @p rowCount characters; they must outlive the statement's execution.
    /// @param rowCount The number of rows in the batch.
    /// @param cb Provides the per-row length indicators when @p indicators is not given.
    /// @param indicators Optional per-row indicator array (the length, or @c SQL_NULL_DATA). When null,
    ///                   every row is bound as one character, converted where the connection converts narrow
    ///                   text; given indicators keep the narrow bind.
    /// @return The ODBC return code of @c SQLBindParameter.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                                  SqlColumnIndex column,
                                                                  char const* values,
                                                                  size_t rowCount,
                                                                  SqlDataBinderCallback& cb,
                                                                  SqlIndicator* indicators = nullptr) noexcept
    {
        if (auto const binding = cb.NarrowTextBindingMode();
            !indicators && binding == detail::NarrowTextBinding::WideFromProcessCodePage)
            return BatchInputParameterAsUtf16(stmt, column, values, rowCount, binding, cb);

        if (!indicators)
        {
            indicators = cb.ProvideInputIndicators(rowCount);
            std::ranges::fill(std::span { indicators, rowCount }, CharLength);
        }
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_CHAR,
                                                       SQL_CHAR,
                                                       ColumnSize,
                                                       0,
                                                       (SQLPOINTER) values,
                                                       sizeof(char),
                                                       indicators));
    }

    /// Binds a column-wise array of characters as @c SQL_C_WCHAR, converted to UTF-16 as @p binding prescribes.
    static SqlResult BatchInputParameterAsUtf16(Driver::Odbc::Statement& stmt,
                                                SqlColumnIndex column,
                                                char const* values,
                                                size_t rowCount,
                                                detail::NarrowTextBinding binding,
                                                SqlDataBinderCallback& cb) noexcept
    {
        // One UTF-16 code unit per character (a single byte of an ANSI code page), plus a terminator per row.
        constexpr auto rowStride = size_t { 2 };
        auto buffer = std::make_shared<std::u16string>(rowCount * rowStride, u'\0');
        auto* const indicators = cb.ProvideInputIndicators(rowCount);
        for (auto const rowIndex: std::views::iota(size_t { 0 }, rowCount))
        {
            auto const wide = detail::NarrowTextToUtf16(std::string_view { values + rowIndex, 1 }, binding);
            (*buffer)[rowIndex * rowStride] = wide.empty() ? u'?' : wide.front();
            indicators[rowIndex] = static_cast<SQLLEN>(sizeof(char16_t));
        }
        return detail::KeepAliveIfBound(
            cb,
            column,
            buffer,
            Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                    column,
                                                    SQL_PARAM_INPUT,
                                                    SQL_C_WCHAR,
                                                    SQL_WCHAR,
                                                    ColumnSize,
                                                    0,
                                                    (SQLPOINTER) buffer->data(),
                                                    static_cast<SQLLEN>(rowStride * sizeof(char16_t)),
                                                    indicators)));
    }

    /// Binds @p result as the output column @p column, filled in on every fetch.
    ///
    /// The driver writes into a NUL-terminated staging buffer, which a post-process callback copies into
    /// @p result; a NULL leaves @p result untouched here (the statement resets a bound @c char to @c '\0' on it,
    /// see @c SqlStatement::BindOutputColumnNow, and @c std::optional<char> resets itself).
    ///
    /// @param stmt The ODBC statement.
    /// @param column The 1-based column index.
    /// @param result Receives the character; it must outlive the fetches.
    /// @param indicator Receives the length, or @c SQL_NULL_DATA.
    /// @param cb Holds the staging buffer and runs the copy after each fetch.
    /// @return The ODBC return code of @c SQLBindCol.
    static SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                  SqlColumnIndex column,
                                  char* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& cb) noexcept
    {
        if (auto const binding = cb.NarrowTextBindingMode(); binding == detail::NarrowTextBinding::WideFromProcessCodePage)
        {
            auto wideBuffer = std::make_shared<WideBuffer>();
            auto const sqlReturn =
                SQLBindCol(stmt.handle, column, SQL_C_WCHAR, wideBuffer->data(), WideBufferSize, indicator);
            cb.PlanPostProcessOutputColumn([wideBuffer, result, indicator, binding]() {
                if (*indicator != SQL_NULL_DATA)
                    *result = ToNarrowCharacter(*wideBuffer, *indicator, binding);
            });
            return Driver::Odbc::ToResult(sqlReturn);
        }

        auto buffer = std::make_shared<Buffer>();
        auto const sqlReturn = SQLBindCol(stmt.handle, column, SQL_C_CHAR, buffer->data(), BufferSize, indicator);
        cb.PlanPostProcessOutputColumn([buffer, result, indicator]() {
            if (*indicator != SQL_NULL_DATA)
                *result = buffer->front();
        });
        return Driver::Odbc::ToResult(sqlReturn);
    }

    /// Reads the character in column @p column of the current row.
    ///
    /// @param stmt The ODBC statement.
    /// @param column The 1-based column index.
    /// @param result Receives the character; left untouched on NULL.
    /// @param indicator Receives the length, or @c SQL_NULL_DATA.
    /// @param cb Tells how the connection binds narrow text.
    /// @return The ODBC return code of @c SQLGetData.
    static SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                               SqlColumnIndex column,
                               char* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb) noexcept
    {
        if (auto const binding = cb.NarrowTextBindingMode(); binding == detail::NarrowTextBinding::WideFromProcessCodePage)
        {
            auto wideBuffer = WideBuffer {};
            auto const sqlReturn =
                SQLGetData(stmt.handle, column, SQL_C_WCHAR, wideBuffer.data(), WideBufferSize, indicator);
            if (SQL_SUCCEEDED(sqlReturn) && *indicator != SQL_NULL_DATA)
                *result = ToNarrowCharacter(wideBuffer, *indicator, binding);
            return Driver::Odbc::ToResult(sqlReturn);
        }

        auto buffer = Buffer {};
        auto const sqlReturn = SQLGetData(stmt.handle, column, SQL_C_CHAR, buffer.data(), BufferSize, indicator);
        if (SQL_SUCCEEDED(sqlReturn) && *indicator != SQL_NULL_DATA)
            *result = buffer.front();
        return Driver::Odbc::ToResult(sqlReturn);
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds a single @c char as one byte of text on the SQLite3 driver.
    ///
    /// The byte is referenced, not copied: a statement without result columns binds text by reference for as long
    /// as the binding is executed, so the bound pointer is that of @p value, which (as for ODBC) must outlive every
    /// execution of the binding; no temporary or member of @p cb is involved.
    ///
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The character to bind; it must outlive the statement's execution.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    char const& value,
                                    SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::BindText(stmt, column, std::string_view { &value, 1 });
    }

    /// Registers the reader of @p column, filling @p result on every fetch.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the character; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  char* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads the first byte of the text in column @p column of the current row: the first character of what a
    /// string binder reads from the cell, as on ODBC.
    ///
    /// The text view is only valid until the next fetch; the byte is copied out at once. An empty text reads as
    /// a NUL character. A number reads as the first character of its text (@c 42 reads @c '4'). A blob reads as the
    /// first character of its SQL literal @c X'..', so always @c 'X', with the literal's length as the indicator:
    /// the string binders read a blob as that literal, and so does the SQLite ODBC driver for a @c char.
    ///
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the character; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error.
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               char* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        if (Driver::Sqlite3::ColumnStorageClass(stmt, column) == Driver::Sqlite3::StorageClass::Blob)
        {
            // The start of a blob's SQL literal X'<hex digits>', which a blob reads as.
            constexpr auto BlobLiteralPrefix = std::string_view { "X'" };
            auto bytes = std::span<std::byte const> {};
            auto const read = Driver::Sqlite3::ReadBlob(stmt, column, bytes, indicator);
            if (!Succeeded(read))
                return read;
            *result = BlobLiteralPrefix.front();
            if (indicator)
                *indicator = static_cast<SqlIndicator>(BlobLiteralPrefix.size() + 1 + (2 * bytes.size()));
            return read;
        }
        auto text = std::string_view {};
        auto const read = Driver::Sqlite3::ReadText(stmt, column, text, indicator);
        if (!Succeeded(read) || (indicator && *indicator == SqlNullData))
            return read;
        *result = text.empty() ? '\0' : text.front();
        return read;
    }
#endif

    /// @param value The character to render.
    /// @return @p value as a one-character string.
    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(char value)
    {
        return { value };
    }

  private:
    // One character plus the NUL terminator the driver appends to SQL_C_CHAR output.
    using Buffer = std::array<char, 2>;
    // The same for SQL_C_WCHAR output; a character outside the BMP is a surrogate pair.
    using WideBuffer = std::array<char16_t, 3>;
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static constexpr SQLLEN WideBufferSize = sizeof(WideBuffer);

    /// The first narrow character of the UTF-16 text in @p buffer, whose length in bytes @p indicator gives.
    static char ToNarrowCharacter(WideBuffer const& buffer, SQLLEN indicator, detail::NarrowTextBinding binding)
    {
        auto const length = indicator == SQL_NO_TOTAL
                                ? buffer.size() - 1
                                : (std::min) (buffer.size() - 1, static_cast<size_t>(indicator) / sizeof(char16_t));
        auto const narrow = detail::Utf16ToNarrowText(std::u16string_view { buffer.data(), length }, binding);
        return narrow.empty() ? '\0' : narrow.front();
    }
    static constexpr SQLLEN CharLength = 1;
    static constexpr SQLULEN ColumnSize = 1;
    static constexpr SQLLEN BufferSize = sizeof(Buffer);
#endif
};

// The column type of an integer holds every value of it: SMALLINT and INTEGER are signed on every database, and the
// TINYINT of SQL Server is unsigned.
// clang-format off
template <> struct SqlDataBinder<int8_t>: SqlStagedIntegerDataBinder<int8_t, int64_t, SqlColumnTypeDefinitions::Smallint {}> {};
template <> struct SqlDataBinder<uint8_t>: SqlSimpleDataBinder<uint8_t, SqlColumnTypeDefinitions::Tinyint {}> {};
template <> struct SqlDataBinder<int16_t>: SqlSimpleDataBinder<int16_t, SqlColumnTypeDefinitions::Smallint {}> {};
template <> struct SqlDataBinder<uint16_t>: SqlSimpleDataBinder<uint16_t, SqlColumnTypeDefinitions::Integer {}> {};
template <> struct SqlDataBinder<int32_t>: SqlSimpleDataBinder<int32_t, SqlColumnTypeDefinitions::Integer {}> {};
template <> struct SqlDataBinder<uint32_t>: SqlStagedIntegerDataBinder<uint32_t, int64_t, SqlColumnTypeDefinitions::Bigint {}> {};
template <> struct SqlDataBinder<int64_t>: Int64DataBinderHelper<int64_t> {};
template <> struct SqlDataBinder<uint64_t>: Int64DataBinderHelper<uint64_t> {};
template <> struct SqlDataBinder<float>: SqlSimpleDataBinder<float, SqlColumnTypeDefinitions::Real { .precision = 24 }> {};
template <> struct SqlDataBinder<double>: SqlSimpleDataBinder<double, SqlColumnTypeDefinitions::Real { .precision = 53 }> {};
#if !defined(_WIN32) && !defined(__APPLE__)
template <> struct SqlDataBinder<long long>: Int64DataBinderHelper<long long> {};
template <> struct SqlDataBinder<unsigned long long>: Int64DataBinderHelper<unsigned long long> {};
#endif
#if defined(__APPLE__) // size_t is a different type on macOS
// std::size_t is unsigned, so it binds with the unsigned C type (matching SqlDataBinder<uint64_t> above);
// SQL_C_SBIGINT would sign-corrupt values above INT64_MAX.
template <> struct SqlDataBinder<std::size_t>: SqlSimpleDataBinder<std::size_t, SqlColumnTypeDefinitions::Bigint {}> {};
#endif

// These fixed-width primitives bind via a plain SQLBindParameter and are eligible for native row-wise
// batch binding (see SqlIsNativeRowBindableValue in Core.hpp). A single constrained partial
// specialization, keyed on detail::IsAnyOf, covers them all.
//
// char is deliberately absent: row-wise binding strides the value in place, but a char needs a per-row
// length on input and a NUL-terminated staging buffer on output (see SqlDataBinder<char>), so records
// carrying one take the per-row paths instead.
template <typename T>
    requires detail::IsAnyOf<T, bool, int8_t, uint8_t, int16_t, uint16_t, int32_t, uint32_t, int64_t, uint64_t,
                             float, double
#if !defined(_WIN32) && !defined(__APPLE__)
                             , long long, unsigned long long
#endif
#if defined(__APPLE__)
                             , std::size_t
#endif
                             >
inline constexpr bool SqlIsNativeRowBindableValue<T> = true;
// clang-format on

} // namespace Lightweight
