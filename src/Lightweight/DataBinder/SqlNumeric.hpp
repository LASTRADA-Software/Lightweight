// SPDX-License-Identifier: Apache-2.0

#pragma once

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include "../Driver/Odbc/Diagnostics.hpp"
    #include "../Driver/Odbc/ValueStorageLayout.hpp"
#endif
#include "../SqlColumnTypeDefinitions.hpp"
#include "../SqlError.hpp"
#include "Int128.hpp"
#include "Primitives.hpp"
#include "SqlValueStorage.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <new>
#include <source_location>
#include <string>

namespace Lightweight
{

static_assert(sizeof(Int128) == sizeof(SqlNumericStorage::val));

namespace detail
{

    /// Number of whole decimal digits that fit into a binary magnitude of `bits` bits.
    ///
    /// `floor(bits * log10(2))`, evaluated with integer arithmetic (`log10(2) ~= 0.30103`) so that
    /// it stays usable in a constant expression without pulling in `<cmath>` at compile time.
    ///
    /// @param bits Width of the binary magnitude, excluding any sign bit.
    /// @return Number of decimal digits that magnitude represents without loss.
    [[nodiscard]] constexpr std::size_t DecimalDigitsForBits(std::size_t bits) noexcept
    {
        return (bits * 30103) / 100'000;
    }

} // namespace detail

/// Widest `Precision` a `SqlNumeric` may declare, in decimal digits.
///
/// **This is the same value on every toolchain.** A column's precision is a property of the
/// database schema, so the type that maps it must not depend on which compiler builds the client:
/// a `ddl2cpp`-generated record has to compile everywhere or the generator is useless. `Int128`
/// exists to make that true — it is `__int128_t` where the compiler has one and a software
/// stand-in (`detail::Int128Soft`) where it does not, so the unscaled carrier is 128 bits wide
/// under MSVC and clang-cl as well.
///
/// The bound is deliberately *not* derived from `SQL_MAX_NUMERIC_LEN`. That macro is the size **in
/// bytes** of `SQL_NUMERIC_STRUCT::val` (16, i.e. a 128-bit mantissa), not a decimal precision;
/// comparing a digit count against it is a category error that rejects perfectly ordinary columns
/// such as `DECIMAL(18, 2)`.
///
/// Bounding by the mantissa's theoretical capacity instead (128 bits -> 38 digits) is the same
/// category error in the other direction: 38 is what the ODBC *struct* can hold, not what this
/// implementation can read back. What narrows it is the **readable width**: every accessor except
/// `ToUnscaledValue()` and `ToString()` — that is, `ToFloat`, `ToDouble` and `ToLongDouble` —
/// divides through `long double`, so no more digits can be read back through those than that
/// type's significand holds. The widest one in use is the 80-bit x87 `long double`, whose 64-bit
/// significand gives `DecimalDigitsForBits(64)` == 19; beyond that nothing is readable on *any*
/// platform, e.g. a fetched `SqlNumeric<20, 0>` holding 99999999999999999999 reads back as
/// 100000000000000000000.
///
/// Hence 19, everywhere. `DECIMAL(18, s)` and MS SQL Server's `money` (`DECIMAL(19, 4)`) both
/// compile on every supported toolchain; a wider column must be read as a string.
///
/// NB: 19 is the point past which nothing is readable *anywhere*. It is emphatically not a promise
/// that any given platform delivers 19 digits through the *floating-point* accessors: those are
/// bounded by the width of `long double`, which is 53 bits on MSVC and on Clang for Apple Silicon.
/// The width they guarantee everywhere is `std::numeric_limits<double>::digits10`. Above that,
/// `ToUnscaledValue()` and `ToString()` are the accessors to rely on: neither divides through a
/// floating-point type, so both carry all 19 digits on every toolchain.
/// `docs/data-binder.md` tabulates what each accessor delivers.
///
/// NB: `inline` is load-bearing. At namespace scope `constexpr` implies `const`, hence internal
/// linkage, and an exported template in the module interface (`SqlNumeric`, via its static_assert)
/// may not reference an internal-linkage entity.
inline constexpr std::size_t SqlMaxNumericPrecision =
    detail::DecimalDigitsForBits(64); // 19 — bounded by the `long double` significand every accessor divides through

/// Represents a fixed-point number with a given precision and scale.
///
/// Precision is *exactly* the total number of digits in the number,
/// including the digits after the decimal point.
///
/// Scale is the number of digits after the decimal point, and may be anywhere in `[0, Precision]`.
/// `Scale == Precision` denotes a purely fractional number, e.g. `SqlNumeric<4, 4>` covers
/// `[0.0000, 0.9999]` — the C++ equivalent of SQL's `DECIMAL(4, 4)`.
///
/// @ingroup DataTypes
template <std::size_t ThePrecision, std::size_t TheScale>
struct SqlNumeric
{
    /// Number of total digits
    static constexpr auto Precision = ThePrecision;

    /// Number of digits after the decimal point
    static constexpr auto Scale = TheScale;

    /// The SQL column type definition for this numeric type.
    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Decimal { .precision = Precision, .scale = TheScale };

    static_assert(Precision > 0, "A fixed-point number must have at least one digit.");
    // NB: This bound is 19 on every toolchain, so `SqlNumeric<19, 4>` — what ddl2cpp emits for MS
    // SQL Server's `money` — compiles everywhere. It is the same value under MSVC and clang-cl
    // because `Int128` supplies a software 128-bit carrier where the compiler has no native one;
    // see SqlMaxNumericPrecision for the derivation.
    static_assert(Precision <= SqlMaxNumericPrecision,
                  "Precision exceeds the number of decimal digits this implementation can carry. Read the column as a "
                  "string instead, or narrow the column.");
    // `DECIMAL(p, s)` requires 0 <= s <= p; `s == p` denotes a purely fractional number (e.g.
    // DECIMAL(4, 4) holds [0, 1) with four fractional digits) and is legal in every supported
    // backend. No conversion path here needs an integral digit: the value is kept as the unscaled
    // integer `value * 10^Scale`, and every accessor divides that by `10^Scale` again.
    static_assert(Scale <= Precision, "Scale counts digits after the decimal point and cannot exceed Precision.");

    /// The SQL numeric struct for ODBC binding. A default-constructed numeric is zero with this type's
    /// precision and scale. A driver may report another scale (PostgreSQL's gives the one of the server's text):
    /// the magnitude always counts in units of @c 10^-sqlValue.scale, which @ref ToUnscaledValue converts.
    SqlNumericStorage sqlValue {
        .precision = static_cast<std::uint8_t>(Precision), .scale = static_cast<std::int8_t>(Scale), .sign = 1, .val = {}
    };

    /// Cached native value for drivers without SQL_NUMERIC_STRUCT support.
    double nativeValue {};

    /// Default constructor.
    constexpr SqlNumeric() noexcept = default;
    /// Move constructor.
    constexpr SqlNumeric(SqlNumeric&&) noexcept = default;
    /// Move assignment operator.
    constexpr SqlNumeric& operator=(SqlNumeric&&) noexcept = default;
    /// Copy constructor.
    constexpr SqlNumeric(SqlNumeric const&) noexcept = default;
    /// Copy assignment operator.
    constexpr SqlNumeric& operator=(SqlNumeric const&) noexcept = default;
    constexpr ~SqlNumeric() noexcept = default;

    /// Constructs a numeric from a floating point value.
    constexpr SqlNumeric(std::floating_point auto value) noexcept
    {
        assign(value);
    }

    /// Constructs a numeric from its storage representation.
    constexpr explicit SqlNumeric(SqlNumericStorage const& value) noexcept:
        sqlValue(value)
    {
    }

    // For encoding/decoding purposes, we assume little-endian.
    static_assert(std::endian::native == std::endian::little);

    /// Assigns a value to the numeric.
    LIGHTWEIGHT_FORCE_INLINE constexpr void assign(std::floating_point auto inputValue) noexcept
    {
        nativeValue = static_cast<decltype(nativeValue)>(inputValue);

        sqlValue = {};
        sqlValue.sign = std::signbit(inputValue) ? 0 : 1;
        sqlValue.precision = static_cast<std::uint8_t>(Precision);
        sqlValue.scale = static_cast<std::int8_t>(Scale);

        auto const unscaledValue = std::roundl(static_cast<long double>(std::abs(inputValue) * std::powl(10.0L, Scale)));

        // `Int128` is 128 bits wide on every toolchain, so the unscaled value of even the widest
        // declarable precision fits, and the conversion stays in range. `sqlValue.val` is
        // little-endian and exactly this wide (asserted above).
        auto const num = static_cast<Int128>(unscaledValue);
        std::memcpy(sqlValue.val, &num, sizeof(num));
    }

    /// Assigns a floating point value to the numeric.
    LIGHTWEIGHT_FORCE_INLINE constexpr SqlNumeric& operator=(std::floating_point auto value) noexcept
    {
        assign(value);
        return *this;
    }

    /// Converts the numeric to an unscaled integer value.
    ///
    /// Along with `ToString()`, which renders from this value, it is one of the two accessors that
    /// do not divide through a floating-point type, and therefore carries every digit up to
    /// `SqlMaxNumericPrecision` on every toolchain. The floating-point accessors do not.
    ///
    /// @return `value * 10^Scale` as a signed 128-bit integer.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE Int128 ToUnscaledValue() const noexcept
    {
        if (nativeValue != 0.0)
            return static_cast<Int128>(std::roundl(nativeValue * std::powl(10.0L, Scale)));

        // `sqlValue.val` sits at offset 3 of a 1-aligned struct, so it cannot be dereferenced
        // through a 128-bit pointer without a misaligned load; copy it out instead. Both `Int128`
        // implementations are little-endian 16-byte two's complement, matching the field's layout.
        auto magnitude = Int128 {};
        std::memcpy(&magnitude, sqlValue.val, sizeof(magnitude));

        // The driver may have filled in a scale other than this type's.
        if (sqlValue.scale != static_cast<std::int8_t>(Scale))
            magnitude = detail::ScaleByPowerOfTen(magnitude, static_cast<int>(Scale) - sqlValue.scale);

        return sqlValue.sign ? magnitude : -magnitude;
    }

    /// Constructs a numeric from an integer, exactly (no floating-point step).
    /// @param integer The value.
    /// @return The numeric holding @p integer.
    [[nodiscard]] static SqlNumeric FromInteger(std::int64_t integer) noexcept
    {
        return FromUnscaledValue(detail::ScaleByPowerOfTen(static_cast<Int128>(integer), static_cast<int>(Scale)));
    }

    /// Constructs a numeric from its unscaled value, exactly.
    /// @param unscaledValue The value times `10^Scale`.
    /// @return The numeric; only its @c sqlValue is filled.
    [[nodiscard]] static SqlNumeric FromUnscaledValue(Int128 unscaledValue) noexcept
    {
        auto const negative = unscaledValue < Int128 {};
        auto const magnitude = negative ? -unscaledValue : unscaledValue;
        auto result = SqlNumeric {};
        result.sqlValue.sign = negative ? 0 : 1;
        std::memcpy(result.sqlValue.val, &magnitude, sizeof(magnitude));
        return result;
    }

    /// Converts the numeric to a floating point value.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE float ToFloat() const noexcept
    {
        return static_cast<float>(ToDouble());
    }

    /// Converts the numeric to a double precision floating point value.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE double ToDouble() const noexcept
    {
        return static_cast<double>(ToUnscaledValue()) / std::pow(10.0, static_cast<int>(Scale));
    }

    /// Converts the numeric to a long double precision floating point value.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE long double ToLongDouble() const noexcept
    {
        return static_cast<long double>(ToUnscaledValue()) / std::powl(10.0L, static_cast<int>(Scale));
    }

    /// Converts the numeric to a floating point value.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE explicit operator float() const noexcept
    {
        return ToFloat();
    }

    /// Converts the numeric to a double precision floating point value.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE explicit operator double() const noexcept
    {
        return ToDouble();
    }

    /// Converts the numeric to a long double precision floating point value.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE explicit operator long double() const noexcept
    {
        return ToLongDouble();
    }

    /// Converts the numeric to a string, exactly.
    ///
    /// Rendered from the unscaled integer rather than by formatting `ToLongDouble()`, so every digit
    /// the carrier holds survives on every toolchain. Formatting through `long double` would drop
    /// the low digits wherever that type is narrow (53 bits on MSVC and on Clang for Apple Silicon)
    /// or wherever the standard library's formatter narrows to `double` regardless.
    ///
    /// @return The value in plain decimal notation with exactly `Scale` fractional digits.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::string ToString() const
    {
        auto const unscaled = ToUnscaledValue();
        auto digits = detail::Int128ToString(unscaled);

        auto const negative = !digits.empty() && digits.front() == '-';
        if (negative)
            digits.erase(digits.begin());

        if constexpr (Scale == 0)
            return negative ? "-" + digits : digits;

        // Left-pad so there is at least one integral digit to the left of the point, which is what a
        // purely fractional type (Scale == Precision, e.g. DECIMAL(4, 4)) always needs.
        if (digits.size() <= Scale)
            digits.insert(digits.begin(), Scale + 1 - digits.size(), '0');

        digits.insert(digits.size() - Scale, 1, '.');

        return negative ? "-" + digits : digits;
    }

    /// Three-way comparison operator.
    ///
    /// Compares the unscaled integers, exactly, and so agrees with @c operator==. The result type is
    /// `std::partial_ordering` for source compatibility; the values are totally ordered.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::partial_ordering operator<=>(SqlNumeric const& other) const noexcept
    {
        return ToUnscaledValue() <=> other.ToUnscaledValue();
    }

    /// Equality comparison operator: whether both hold the same number, compared exactly also when the scales differ.
    template <std::size_t OtherPrecision, std::size_t OtherScale>
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE bool operator==(
        SqlNumeric<OtherPrecision, OtherScale> const& other) const noexcept
    {
        // 19 digits moved by at most 19 places stay within 128 bits.
        constexpr auto commonScale = static_cast<int>((std::max) (Scale, OtherScale));
        return detail::ScaleByPowerOfTen(ToUnscaledValue(), commonScale - static_cast<int>(Scale))
               == detail::ScaleByPowerOfTen(other.ToUnscaledValue(), commonScale - static_cast<int>(OtherScale));
    }
};

template <typename T>
concept SqlNumericType = requires(T t) {
    { T::Precision } -> std::convertible_to<std::size_t>;
    { T::Scale } -> std::convertible_to<std::size_t>;
} && std::same_as<T, SqlNumeric<T::Precision, T::Scale>>;

// clang-format off
template <std::size_t Precision, std::size_t Scale>
struct SqlDataBinder<SqlNumeric<Precision, Scale>>
{
    using ValueType = SqlNumeric<Precision, Scale>;

    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Decimal { .precision = Precision, .scale = Scale };

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static void RequireSuccess(Driver::Odbc::Statement& stmt, SqlResult error, std::source_location sourceLocation = std::source_location::current())
    {
        if (Succeeded(error))
            return;

        throw SqlException(Driver::Odbc::Diagnose(stmt), sourceLocation);
    }
#endif

    static constexpr bool NativeNumericSupportIsBroken(SqlServerType serverType) noexcept
    {
        // SQLite's ODBC driver does not support SQL_NUMERIC_STRUCT (it's all just floating point numbers).
        // Microsoft SQL Server's ODBC driver also has issues (keeps reporting out of bound, on Linux at least).
        return serverType == SqlServerType::SQLITE || serverType == SqlServerType::MICROSOFT_SQL;
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Whether @p value holds the representation @p serverType is bound with, so that it can be bound where it is.
    ///
    /// A value has two representations, and what filled it decides which one is set: a driver's read fills one of
    /// them, an assignment from a floating-point value both. @ref InputParameter converts a value that lacks the one
    /// needed; a native row-wise batch binds the caller's memory and cannot.
    /// @param value The value.
    /// @param serverType The server the value is bound for.
    /// @return @c true when the value needs no conversion.
    [[nodiscard]] static bool BindsInPlace(ValueType const& value, SqlServerType serverType) noexcept
    {
        // A value too large is refused by InputParameter, row by row.
        if (!FitsPrecision(value, serverType))
            return false;
        auto const magnitudeIsZero = std::ranges::all_of(value.sqlValue.val, [](std::uint8_t byte) { return byte == 0; });
        if (NativeNumericSupportIsBroken(serverType))
            return value.nativeValue != 0.0 || magnitudeIsZero;
        return value.sqlValue.scale == static_cast<std::int8_t>(Scale) && (value.nativeValue == 0.0 || !magnitudeIsZero);
    }

    /// Whether @p value has at most @c Precision digits.
    ///
    /// SQLite stores a value of any size in any column, so nothing is too large for it. PostgreSQL's driver cuts the
    /// leading digits off instead of refusing the value, and SQL Server stores NULL with `ANSI_WARNINGS OFF`.
    /// @param value The value.
    /// @param serverType The server the value is bound for.
    /// @return @c true when the value can be written.
    [[nodiscard]] static bool FitsPrecision(ValueType const& value, SqlServerType serverType) noexcept
    {
        if (serverType == SqlServerType::SQLITE)
            return true;
        if (value.nativeValue != 0.0)
            return std::fabs(std::roundl(value.nativeValue * std::powl(10.0L, Scale))) < std::powl(10.0L, Precision);
        auto const limit = detail::ScaleByPowerOfTen(Int128 { std::int64_t { 1 } }, static_cast<int>(Precision));
        auto const unscaled = value.ToUnscaledValue();
        return unscaled < limit && -limit < unscaled;
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             ValueType const& boundValue,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        if (!FitsPrecision(boundValue, cb.ServerType()))
        {
            cb.ReportInputParameterError(SqlErrorInfo {
                .nativeErrorCode = 0,
                .sqlState = "22003",
                .message = std::format("the value of parameter {} has more digits than SqlNumeric<{}, {}> holds",
                                       column,
                                       Precision,
                                       Scale) });
            return SqlResult::Error;
        }

        // A value read from another kind of server lacks the representation this one is bound with.
        auto const* source = &boundValue;
        if (!BindsInPlace(boundValue, cb.ServerType()))
        {
            auto converted = ValueType::FromUnscaledValue(boundValue.ToUnscaledValue());
            if (NativeNumericSupportIsBroken(cb.ServerType()))
                converted.nativeValue = boundValue.ToDouble();
            source = std::construct_at(
                reinterpret_cast<ValueType*>(cb.ProvideBatchStagingBuffer(sizeof(ValueType))), converted);
        }
        auto const& value = *source;

        if (NativeNumericSupportIsBroken(cb.ServerType()))
        {
            return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                    column,
                                    SQL_PARAM_INPUT,
                                    SQL_C_DOUBLE,
                                    SQL_DOUBLE,
                                    0,
                                    0,
                                    (SQLPOINTER) &value.nativeValue,
                                    sizeof(value.nativeValue),
                                    nullptr));
        }

        // Bind with the type's compile-time Precision/Scale rather than value.sqlValue.precision/scale:
        // the latter is 0 for a value built from an all-zero SQL_NUMERIC_STRUCT. On the native row-wise batch
        // path a single bind descriptor (taken from row 0) governs the whole array, so such a
        // row 0 would otherwise mis-bind every row. The template constants are correct for every value of
        // SqlNumeric<Precision, Scale> by definition (assign() always sets these same values).
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                column,
                                SQL_PARAM_INPUT,
                                SQL_C_NUMERIC,
                                SQL_NUMERIC,
                                static_cast<SQLULEN>(Precision),
                                static_cast<SQLSMALLINT>(Scale),
                                (SQLPOINTER) &value,
                                sizeof(value),
                                nullptr));
    }


    /// @throws SqlException The descriptor calls below failed. Not `noexcept` for the same reason as
    ///         GetColumn: RequireSuccess throws.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(
        Driver::Odbc::Statement& stmt, SqlColumnIndex column, ValueType* result, SqlIndicator* indicator, SqlDataBinderCallback& cb)
    {
        if (NativeNumericSupportIsBroken(cb.ServerType()))
        {
            result->sqlValue = { .precision = Precision, .scale = Scale, .sign = 0, .val = {} };
            return Driver::Odbc::ToResult(SQLBindCol(stmt.handle, column, SQL_C_DOUBLE, &result->nativeValue, sizeof(result->nativeValue), indicator));
        }

        // The driver fills only sqlValue, and the accessors prefer a non-zero nativeValue: a value the variable
        // held before (one constructed from a double, say) would otherwise be read on every row.
        result->nativeValue = 0.0;

        SQLHDESC hDesc {};
        RequireSuccess(stmt, Driver::Odbc::ToResult(SQLGetStmtAttr(stmt.handle, SQL_ATTR_APP_ROW_DESC, (SQLPOINTER) &hDesc, 0, nullptr)));
        RequireSuccess(stmt, Driver::Odbc::ToResult(SQLSetDescField(hDesc, (SQLSMALLINT) column, SQL_DESC_PRECISION, (SQLPOINTER) Precision, 0))); // NOLINT(performance-no-int-to-ptr)
        RequireSuccess(stmt, Driver::Odbc::ToResult(SQLSetDescField(hDesc, (SQLSMALLINT) column, SQL_DESC_SCALE, (SQLPOINTER) Scale, 0))); // NOLINT(performance-no-int-to-ptr)

        return Driver::Odbc::ToResult(SQLBindCol(stmt.handle, column, SQL_C_NUMERIC, &result->sqlValue, sizeof(ValueType), indicator));
    }

    /// @throws SqlException The descriptor calls below failed. This is deliberately not `noexcept`:
    ///         RequireSuccess throws, so promising otherwise would turn a reportable ODBC failure
    ///         into std::terminate.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt, SqlColumnIndex column, ValueType* result, SqlIndicator* indicator, SqlDataBinderCallback const& cb)
    {
        if (NativeNumericSupportIsBroken(cb.ServerType()))
        {
            result->sqlValue = { .precision = Precision, .scale = Scale, .sign = 0, .val = {} };
            return Driver::Odbc::ToResult(SQLGetData(stmt.handle, column, SQL_C_DOUBLE, &result->nativeValue, sizeof(result->nativeValue), indicator));
        }

        // As in OutputColumn: the driver fills only sqlValue, which a stale nativeValue would hide.
        result->nativeValue = 0.0;

        SQLHDESC hDesc {};
        RequireSuccess(stmt, Driver::Odbc::ToResult(SQLGetStmtAttr(stmt.handle, SQL_ATTR_APP_ROW_DESC, (SQLPOINTER) &hDesc, 0, nullptr)));
        RequireSuccess(stmt, Driver::Odbc::ToResult(SQLSetDescField(hDesc, (SQLSMALLINT) column, SQL_DESC_PRECISION, (SQLPOINTER) Precision, 0))); // NOLINT(performance-no-int-to-ptr)
        RequireSuccess(stmt, Driver::Odbc::ToResult(SQLSetDescField(hDesc, (SQLSMALLINT) column, SQL_DESC_SCALE, (SQLPOINTER) Scale, 0))); // NOLINT(performance-no-int-to-ptr)

        return Driver::Odbc::ToResult(SQLGetData(stmt.handle, column, SQL_C_NUMERIC, &result->sqlValue, sizeof(ValueType), indicator));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the value's @c double (@c nativeValue) on the SQLite3 driver: SQLite has no fixed-point type, so,
    /// as for the ODBC SQLite driver, the number travels as a REAL.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The value to bind.
    /// @return The result of the bind.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             ValueType const& value,
                                                             SqlDataBinderCallback& /*cb*/) noexcept
    {
        // Read from a server that fills only the other representation, nativeValue is 0 (see ToUnscaledValue()).
        return Driver::Sqlite3::BindDouble(stmt, column, value.nativeValue != 0.0 ? value.nativeValue : value.ToDouble());
    }

    /// Registers the reader of @p column, filling @p result on every fetch.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           ValueType* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as a @c double into @c nativeValue, exactly as the ODBC SQLite
    /// path does (no rounding to the scale: the value is the stored REAL). Text is read by the rule of every native
    /// number read (@c detail::Sqlite3ReadArithmetic): only text that is wholly one number, any other text and a blob
    /// as NULL.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; left untouched on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        ValueType* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& /*cb*/) noexcept
    {
        auto stored = 0.0;
        auto const read = detail::Sqlite3ReadArithmetic(stmt, column, &stored, indicator);
        if (!Succeeded(read) || (indicator && *indicator == SqlNullData))
            return read;
        result->sqlValue = { .precision = Precision, .scale = Scale, .sign = 0, .val = {} };
        result->nativeValue = stored;
        return read;
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(ValueType const& value) noexcept
    {
        return value.ToString();
    }
};

// SqlNumeric binds a fixed-width inline struct and is row-wise batchable for non-nullable columns. It
// is flagged as numeric so the std::optional batch path excludes it (its contained value is not bound
// at a uniform offset/representation across backends).
template <std::size_t ThePrecision, std::size_t TheScale>
inline constexpr bool SqlIsNativeRowBindableValue<SqlNumeric<ThePrecision, TheScale>> = true;
template <std::size_t ThePrecision, std::size_t TheScale>
inline constexpr bool SqlIsNumericValue<SqlNumeric<ThePrecision, TheScale>> = true;
// clang-format off

} // namespace Lightweight

template <Lightweight::SqlNumericType Type>
struct std::formatter<Type>: std::formatter<std::string>
{
    template <typename FormatContext>
    auto format(Type const& value, FormatContext& ctx) const
    {
        return formatter<std::string>::format(value.ToString(), ctx);
    }
};
