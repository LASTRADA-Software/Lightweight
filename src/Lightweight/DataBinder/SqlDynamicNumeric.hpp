// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../Api.hpp"
#include "../SqlColumnTypeDefinitions.hpp"
#include "../SqlError.hpp"
#include "Core.hpp"

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "../Driver/Sqlite3/Statement.hpp"
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Lightweight
{

/// The largest number of decimal digits @ref SqlDynamicNumeric carries exactly.
///
/// Bounded by the signed 64-bit integer the unscaled value is stored in. This matches
/// @ref SqlMaxNumericPrecision, the equivalent ceiling on @ref SqlNumeric, so neither type silently
/// accepts a column the other would reject.
inline constexpr std::uint8_t SqlMaxDynamicNumericPrecision = 19;

namespace detail
{
    /// Removes leading and trailing ASCII whitespace.
    [[nodiscard]] constexpr std::string_view TrimAsciiWhitespace(std::string_view text) noexcept
    {
        auto const isSpace = [](char c) noexcept {
            return c == ' ' || c == '\t' || c == '\r' || c == '\n';
        };
        while (!text.empty() && isSpace(text.front()))
            text.remove_prefix(1);
        while (!text.empty() && isSpace(text.back()))
            text.remove_suffix(1);
        return text;
    }

    /// Appends one decimal digit to @p value, reporting overflow instead of wrapping.
    ///
    /// @retval false The result would exceed `std::int64_t`; @p value is left unchanged.
    [[nodiscard]] constexpr bool TryAppendDecimalDigit(std::int64_t& value, std::int64_t digit) noexcept
    {
        if (value > (INT64_MAX - digit) / 10)
            return false;
        value = (value * 10) + digit;
        return true;
    }

    /// Powers of ten a signed 64-bit integer holds exactly: `10^0` through `10^18`.
    ///
    /// Indexed by scale, so an exact rescale multiplies once. Repeating a multiplication or division
    /// by ten instead rounds at every step and drifts: 123456789 at scale 9 comes back as
    /// 0.12345678900000004 rather than 0.123456789.
    ///
    /// @note The table deliberately stops one short of @ref SqlMaxDynamicNumericPrecision. `10^19`
    ///       exceeds `INT64_MAX`, so an entry for it could only hold a wrong value — and a saturating
    ///       generator would make it silently alias `10^18`, scaling a DECIMAL(19, 19) by ten.
    ///       @ref DoublePowersOfTen covers that last scale, where the value is representable.
    inline constexpr std::array<std::int64_t, SqlMaxDynamicNumericPrecision> PowersOfTen = [] {
        auto powers = std::array<std::int64_t, SqlMaxDynamicNumericPrecision> {};
        auto value = std::int64_t { 1 };
        for (auto& power: powers)
        {
            power = value;
            // Guards only the step past the final entry, whose result is never stored.
            if (value <= INT64_MAX / 10)
                value *= 10;
        }
        return powers;
    }();

    /// Powers of ten as exact doubles, covering every scale @ref SqlDynamicNumeric admits.
    ///
    /// A double represents `10^n` exactly for n up to 22 — the significand only has to hold `5^n` —
    /// so even the widest scale still converts in a single division.
    inline constexpr std::array<double, SqlMaxDynamicNumericPrecision + 1> DoublePowersOfTen = [] {
        auto powers = std::array<double, SqlMaxDynamicNumericPrecision + 1> {};
        auto value = 1.0;
        for (auto& power: powers)
        {
            power = value;
            value *= 10.0;
        }
        return powers;
    }();

    /// Multiplies @p value by `10^count`, reporting overflow instead of wrapping.
    ///
    /// Handles negative values, so the caller need not strip the sign first.
    ///
    /// @retval false The result would exceed `std::int64_t`; @p value is left unchanged.
    [[nodiscard]] constexpr bool TryScaleByPowerOfTen(std::int64_t& value, std::uint8_t count) noexcept
    {
        // 10^count is beyond the exact table, so it overflows int64 for every value but zero —
        // which needs no scaling at all.
        if (count >= PowersOfTen.size())
            return value == 0;

        auto const factor = PowersOfTen[count];
        // Compare against the bound that matches the sign: INT64_MIN has no positive counterpart,
        // so negating first would itself overflow.
        if (value > 0 && value > INT64_MAX / factor)
            return false;
        if (value < 0 && value < INT64_MIN / factor)
            return false;

        value *= factor;
        return true;
    }

    /// Accumulated state of @ref ParseUnscaledDecimal while it walks the literal.
    struct DecimalParseState
    {
        std::int64_t unscaled = 0;
        std::uint8_t fractionDigits = 0;
        bool sawDecimalPoint = false;
        bool sawDigit = false;
    };

    /// Folds one character of a decimal literal into @p state.
    ///
    /// @retval false The character is not valid at this position, or the value overflowed.
    [[nodiscard]] constexpr bool TryConsumeDecimalCharacter(DecimalParseState& state,
                                                            char character,
                                                            std::uint8_t targetScale) noexcept
    {
        if (character == '.')
        {
            if (state.sawDecimalPoint)
                return false;
            state.sawDecimalPoint = true;
            return true;
        }

        if (character < '0' || character > '9')
            return false;

        if (state.sawDecimalPoint)
        {
            // Digits past the target scale would change the value, so refuse rather than truncate.
            if (state.fractionDigits == targetScale)
                return false;
            ++state.fractionDigits;
        }

        state.sawDigit = true;
        return TryAppendDecimalDigit(state.unscaled, static_cast<std::int64_t>(character - '0'));
    }

    /// Counts the digits after the decimal point in a plain decimal literal.
    ///
    /// Used to recover the scale when a driver does not report one: PostgreSQL's `numeric` without a
    /// typmod, and expression columns such as `SELECT SUM(amount)`, carry no declared scale, but the
    /// literal the driver returns still states it exactly.
    ///
    /// @return Zero if there is no fractional part, or the text is not a plain decimal literal.
    [[nodiscard]] constexpr std::uint8_t FractionDigitsOf(std::string_view text) noexcept
    {
        // Trim exactly as ParseUnscaledDecimal does. A driver that pads the literal would otherwise
        // make the two disagree about the same string: this would score "12.34  " as zero fractional
        // digits, and the parse would then reject the digits it was never told to expect.
        text = TrimAsciiWhitespace(text);

        auto const decimalPoint = text.find('.');
        if (decimalPoint == std::string_view::npos)
            return 0;

        auto digits = std::size_t { 0 };
        for (char const character: text.substr(decimalPoint + 1))
        {
            if (character < '0' || character > '9')
                return 0;
            ++digits;
        }
        return static_cast<std::uint8_t>(std::min<std::size_t>(digits, SqlMaxDynamicNumericPrecision));
    }

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Extracts the precision and scale from a declared column type such as `DECIMAL(10,2)`,
    /// `NUMERIC(10, 2)` or `DECIMAL(10)`.
    ///
    /// @param declaredType The declared type as written in the schema.
    /// @return `{ precision, scale }`, each clamped to @ref SqlMaxDynamicNumericPrecision; `{ 0, 0 }` when the
    ///         type states no (parsable) digits.
    [[nodiscard]] inline std::pair<std::uint8_t, std::uint8_t> DeclaredPrecisionAndScale(
        std::string_view declaredType) noexcept
    {
        auto const open = declaredType.find('(');
        auto const close = declaredType.find(')');
        if (open == std::string_view::npos || close == std::string_view::npos || close < open)
            return { 0, 0 };
        auto const arguments = declaredType.substr(open + 1, close - open - 1);
        auto const comma = arguments.find(',');
        auto const toDigitCount = [](std::string_view text) noexcept -> std::uint8_t {
            text = TrimAsciiWhitespace(text);
            auto count = 0U;
            auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), count);
            if (error != std::errc {} || end != text.data() + text.size())
                return 0;
            return static_cast<std::uint8_t>(std::min<unsigned>(count, SqlMaxDynamicNumericPrecision));
        };
        return { toDigitCount(arguments.substr(0, comma)),
                 comma == std::string_view::npos ? std::uint8_t { 0 } : toDigitCount(arguments.substr(comma + 1)) };
    }
#endif

    /// Parses a plain decimal literal into its unscaled integer representation at @p targetScale.
    ///
    /// Accepts an optional sign, an optional integral part and an optional fractional part
    /// (`"-12.340"`, `"+.5"`, `"7"`). Surrounding whitespace is ignored. Scientific notation is
    /// deliberately rejected: ODBC drivers do not emit it for DECIMAL/NUMERIC columns, and accepting
    /// it would mean guessing at a value the database expressed exactly.
    ///
    /// The result is the mathematical value multiplied by `10^targetScale`, so `"1.5"` at scale 4
    /// yields `15000`.
    ///
    /// @param text The decimal literal to parse.
    /// @param targetScale Number of fractional digits the returned value is scaled to.
    /// @retval std::nullopt The text is not a plain decimal literal, carries more fractional digits
    ///                      than @p targetScale, or the scaled result overflows `std::int64_t`.
    [[nodiscard]] constexpr std::optional<std::int64_t> ParseUnscaledDecimal(std::string_view text,
                                                                             std::uint8_t targetScale) noexcept
    {
        text = TrimAsciiWhitespace(text);
        if (text.empty())
            return std::nullopt;

        bool isNegative = false;
        if (text.front() == '+' || text.front() == '-')
        {
            isNegative = text.front() == '-';
            text.remove_prefix(1);
        }

        auto state = DecimalParseState {};
        for (char const character: text)
            if (!TryConsumeDecimalCharacter(state, character, targetScale))
                return std::nullopt;

        if (!state.sawDigit)
            return std::nullopt;

        if (!TryScaleByPowerOfTen(state.unscaled, static_cast<std::uint8_t>(targetScale - state.fractionDigits)))
            return std::nullopt;

        return isNegative ? -state.unscaled : state.unscaled;
    }
} // namespace detail

/// @brief A fixed-point decimal whose precision and scale are known only at run time.
///
/// This is the dynamic counterpart to @ref SqlNumeric. Where `SqlNumeric<Precision, Scale>` fixes both
/// at compile time, a value fetched into a @ref SqlVariant learns its precision and scale from the
/// result-set metadata, so they have to travel with the value.
///
/// The number is held exactly, as the unscaled integer `value * 10^scale`, and never passes through a
/// binary floating-point type. That is the point of the type: `DECIMAL(19, 4)` — what MS SQL Server's
/// `money` maps to — carries more significant digits than a `double` can represent, so reading such a
/// column as `double` loses cents on large amounts.
///
/// @ingroup DataTypes
struct SqlDynamicNumeric
{
    /// The value, scaled by `10^scale`. `12.34` at scale 2 is stored as `1234`.
    std::int64_t unscaledValue = 0;

    /// Total number of decimal digits the source column holds.
    std::uint8_t precision = 0;

    /// Number of digits after the decimal point.
    std::uint8_t scale = 0;

    /// Compares two values by mathematical magnitude, so the same number at different scales compares
    /// equal (`1.50` at scale 2 equals `1.5` at scale 1).
    [[nodiscard]] constexpr bool operator==(SqlDynamicNumeric const& other) const noexcept
    {
        if (scale == other.scale)
            return unscaledValue == other.unscaledValue;

        // Lift the coarser-scaled value up to the finer scale, so 1.5 (scale 1) equals 1.50 (scale 2).
        auto const coarser = scale < other.scale ? *this : other;
        auto const finer = scale < other.scale ? other : *this;

        // TryScaleByPowerOfTen handles a negative value directly; negating INT64_MIN to strip the
        // sign first would itself be undefined.
        auto rescaled = coarser.unscaledValue;
        if (!detail::TryScaleByPowerOfTen(rescaled, static_cast<std::uint8_t>(finer.scale - coarser.scale)))
            return false;

        return rescaled == finer.unscaledValue;
    }

    /// Inequality, derived from @ref operator==.
    [[nodiscard]] constexpr bool operator!=(SqlDynamicNumeric const& other) const noexcept
    {
        return !(*this == other);
    }

    /// Converts to a floating-point approximation.
    ///
    /// @note Lossy for values needing more significant digits than a `double` carries; read
    ///       @ref unscaledValue together with @ref scale when exactness matters.
    [[nodiscard]] constexpr double ToDouble() const noexcept
    {
        // A scale past SqlMaxDynamicNumericPrecision describes no value this type can hold.
        if (scale == 0 || scale >= detail::DoublePowersOfTen.size())
            return static_cast<double>(unscaledValue);

        // One division, not `scale` of them: dividing by ten repeatedly rounds at every step, so
        // 123456789 at scale 9 would come back as 0.12345678900000004. The divisor comes from the
        // double table rather than the int64 one, which stops at 10^18 and so cannot express the
        // divisor for a DECIMAL(19, 19).
        return static_cast<double>(unscaledValue) / detail::DoublePowersOfTen[scale];
    }

    /// The longest literal @ref FormatTo() writes: a sign, a decimal point, and @ref scale + 1 digits
    /// for the largest scale (or the 20 digits of the largest magnitude, which is fewer).
    static constexpr std::size_t MaxLiteralLength = 1 + 1 + (std::numeric_limits<std::uint8_t>::max)() + 1;

    /// Writes the exact decimal representation, including the trailing zeros implied by @ref scale,
    /// without allocating.
    /// @param out Receives the literal; it is not NUL-terminated.
    /// @return The number of characters written.
    [[nodiscard]] std::size_t FormatTo(std::span<char, MaxLiteralLength> out) const noexcept
    {
        auto const negative = unscaledValue < 0;
        // Negate in the unsigned domain so INT64_MIN does not overflow.
        auto const magnitude =
            negative ? 0ULL - static_cast<std::uint64_t>(unscaledValue) : static_cast<std::uint64_t>(unscaledValue);

        auto digitBuffer = std::array<char, std::numeric_limits<std::uint64_t>::digits10 + 1> {};
        char* const digitsEnd = std::to_chars(digitBuffer.data(), digitBuffer.data() + digitBuffer.size(), magnitude).ptr;
        auto const digits = std::string_view { digitBuffer.data(), digitsEnd };

        auto length = std::size_t { 0 };
        auto const append = [&](std::string_view text) {
            std::ranges::copy(text, out.begin() + static_cast<std::ptrdiff_t>(length));
            length += text.size();
        };
        if (negative)
            append("-");
        if (scale == 0)
            append(digits);
        else if (digits.size() <= scale)
        {
            // Every digit is fractional: "0." and the zeros between the point and the first digit.
            append("0.");
            std::ranges::fill_n(
                out.begin() + static_cast<std::ptrdiff_t>(length), static_cast<std::ptrdiff_t>(scale - digits.size()), '0');
            length += scale - digits.size();
            append(digits);
        }
        else
        {
            append(digits.substr(0, digits.size() - scale));
            append(".");
            append(digits.substr(digits.size() - scale));
        }
        return length;
    }

    /// Renders the exact decimal representation, including the trailing zeros implied by @ref scale.
    [[nodiscard]] std::string ToString() const
    {
        auto buffer = std::array<char, MaxLiteralLength> {};
        return std::string { buffer.data(), FormatTo(buffer) };
    }

    /// Parses an exact decimal literal, scaling it to @p scale.
    ///
    /// @param text The decimal literal, as an ODBC driver renders a DECIMAL/NUMERIC column.
    /// @param precision Total digit count to record on the result.
    /// @param scale Fractional digit count to scale the value to.
    /// @retval std::nullopt @p text is not a plain decimal literal, or does not fit the scale.
    [[nodiscard]] static constexpr std::optional<SqlDynamicNumeric> FromString(std::string_view text,
                                                                               std::uint8_t precision,
                                                                               std::uint8_t scale) noexcept
    {
        auto const unscaled = detail::ParseUnscaledDecimal(text, scale);
        if (!unscaled)
            return std::nullopt;
        return SqlDynamicNumeric { .unscaledValue = *unscaled, .precision = precision, .scale = scale };
    }
};

/// Binds @ref SqlDynamicNumeric as an exact decimal literal.
///
/// Text is deliberately the wire format in both directions. `SQL_C_NUMERIC` needs the application to
/// publish precision and scale on the descriptor before each call and is honoured inconsistently —
/// the SQL Server driver returns scale-0 values without it and the SQLite driver has no native
/// support at all, which is why `SqlDataBinder<SqlNumeric<P, S>>` routes both backends around it.
/// Every supported driver converts between a decimal column and its literal exactly, with no binary
/// floating-point step, so this path keeps all digits on all backends.
template <>
struct SqlDataBinder<SqlDynamicNumeric>
{
    /// Widest decimal ODBC admits, so no supported backend can overflow the bind buffer.
    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Decimal { .precision = 38, .scale = 0 };

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Binds the value as an input parameter, rendered as an exact decimal literal.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             SqlDynamicNumeric const& value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        // Stage the literal on the statement rather than in the value: the buffer has to last as long as
        // the binding, and carrying it inside the type would put ~130 bytes of ODBC scratch into every
        // SqlVariant — and so into every row of every prefetch block. Rendered straight into a staging slot of
        // the parameter, which its binding after next reuses (an execute with arguments reuses it in place):
        // no allocation per bind.
        auto* const buffer = reinterpret_cast<char*>(cb.ProvideBatchStagingBuffer(SqlDynamicNumeric::MaxLiteralLength + 1));
        auto const literalLength = value.FormatTo(
            std::span<char, SqlDynamicNumeric::MaxLiteralLength> { buffer, SqlDynamicNumeric::MaxLiteralLength });
        buffer[literalLength] = '\0';

        auto* const indicator = cb.ProvideInputIndicator();
        *indicator = static_cast<SQLLEN>(literalLength);

        auto const columnSize = static_cast<SQLULEN>(value.precision != 0 ? value.precision : SqlMaxDynamicNumericPrecision);
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_CHAR,
                                                       SQL_NUMERIC,
                                                       columnSize,
                                                       static_cast<SQLSMALLINT>(value.scale),
                                                       (SQLPOINTER) buffer,
                                                       static_cast<SQLLEN>(literalLength + 1),
                                                       indicator));
    }

    /// A decimal column's text, as delivered by a single SQLGetData call.
    struct Literal
    {
        /// What SQLGetData reported, or SQL_ERROR when the text did not fit the caller's buffer.
        SQLRETURN returnCode = SQL_SUCCESS;
        /// The literal, or empty when the column is NULL, the read failed, or the text was truncated.
        std::string_view text;
        /// Whether the column was NULL. Reported here rather than left to the caller's @c indicator,
        /// which @c ReadLiteral accepts as null — a caller passing none could not otherwise tell a
        /// NULL apart from a failed read.
        bool isNull = false;
    };

    /// Reads the column's decimal literal into @p buffer, issuing exactly one SQLGetData.
    ///
    /// ODBC allows a second SQLGetData on the same column only while a character or binary value is
    /// still being delivered in parts. Once it has arrived in full, a conforming driver answers
    /// SQL_NO_DATA — SQL Server's does. So a caller that wants the value exactly and, failing that,
    /// approximately must derive both from this one read rather than retrieving the column twice.
    ///
    /// @param stmt The ODBC statement handle to read from.
    /// @param column The 1-based index of the column to read.
    /// @param indicator Where to report the length; may be null, in which case the length is still
    ///                  needed internally and is discarded afterwards.
    /// @param buffer Storage for the text; @c Literal::text points into it, so it must outlive the
    ///               returned value. 128 bytes is always enough: ODBC caps DECIMAL precision at 38,
    ///               leaving room for the sign, decimal point, terminator and driver padding.
    [[nodiscard]] static LIGHTWEIGHT_FORCE_INLINE Literal ReadLiteral(Driver::Odbc::Statement& stmt,
                                                                      SqlColumnIndex column,
                                                                      SqlIndicator* indicator,
                                                                      std::span<char> buffer) noexcept
    {
        // SQLGetData needs somewhere to report the length even when the caller does not want it, and
        // the truncation check below is not optional — it is what stops a clipped literal parsing
        // into a plausible-looking wrong number.
        SQLLEN discardedIndicator = 0;
        auto* const lengthIndicator = indicator ? indicator : &discardedIndicator;

        auto const returnCode =
            SQLGetData(stmt.handle, column, SQL_C_CHAR, buffer.data(), static_cast<SQLLEN>(buffer.size()), lengthIndicator);
        return InterpretLiteral(returnCode, *lengthIndicator, buffer);
    }

    /// Tells what the driver delivered into @p buffer as a column's decimal text.
    /// @param returnCode What the read returned.
    /// @param length The length indicator the driver reported.
    /// @param buffer The storage the driver wrote to; @c Literal::text points into it.
    /// @return The literal.
    [[nodiscard]] static LIGHTWEIGHT_FORCE_INLINE Literal InterpretLiteral(SQLRETURN returnCode,
                                                                           SqlIndicator length,
                                                                           std::span<char> buffer) noexcept
    {
        if (!SQL_SUCCEEDED(returnCode))
            return { .returnCode = returnCode, .text = {}, .isNull = false };
        if (length == SQL_NULL_DATA)
            return { .returnCode = returnCode, .text = {}, .isNull = true };

        // The indicator reports the bytes *available*, not the bytes written: on truncation it
        // exceeds the buffer (alongside SQL_SUCCESS_WITH_INFO, which SQL_SUCCEEDED accepts), and it
        // is SQL_NO_TOTAL when the driver cannot say. Neither is a usable length, so measure the
        // NUL-terminated text the driver actually wrote, and refuse a value that did not fit rather
        // than parsing a truncated literal into a plausible-looking wrong number.
        auto const truncated = length == SQL_NO_TOTAL || (length >= 0 && static_cast<std::size_t>(length) >= buffer.size());
        if (truncated)
            return { .returnCode = SQL_ERROR, .text = {}, .isNull = false };

        // Trim here, once, so every consumer sees the same literal. Drivers pad; the exact parser
        // trims and the double fallback's std::from_chars does not, so an untrimmed view would make
        // the two disagree about the very same bytes.
        auto const terminator = std::ranges::find(buffer, '\0');
        auto const raw = std::string_view(buffer.data(), static_cast<std::size_t>(terminator - buffer.begin()));
        return { .returnCode = returnCode, .text = detail::TrimAsciiWhitespace(raw), .isNull = false };
    }
#endif

    /// The precision and scale a result column declares, as SqlDynamicNumeric digit counts.
    struct DeclaredDigits
    {
        std::uint8_t precision; //!< The declared precision, clamped to SqlMaxDynamicNumericPrecision.
        std::uint8_t scale;     //!< The declared scale, clamped to SqlMaxDynamicNumericPrecision.
    };

    /// The declared digits of a result column on a driver whose statement has no @c ColumnDigits overload: none,
    /// so a caller asks whether one exists (a requires-expression) for every enabled driver alike.
    /// @tparam Statement The driver's statement handle struct.
    /// @return Never: deleted, so the requires-expression is false for @p Statement.
    template <typename Statement>
    static DeclaredDigits ColumnDigits(Statement const&, SqlColumnIndex) noexcept = delete;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Asks the driver for the precision and scale result column @p column declares (two @c SQLColAttribute calls).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @return The declared digits; 0 for what the driver does not report.
    [[nodiscard]] static LIGHTWEIGHT_FORCE_INLINE DeclaredDigits ColumnDigits(Driver::Odbc::Statement const& stmt,
                                                                              SqlColumnIndex column) noexcept
    {
        SQLLEN declaredPrecision = 0;
        SQLLEN declaredScale = 0;
        (void) SQLColAttributeW(
            stmt.handle, column, SQL_DESC_PRECISION, nullptr, SQLSMALLINT { 0 }, nullptr, &declaredPrecision);
        (void) SQLColAttributeW(stmt.handle, column, SQL_DESC_SCALE, nullptr, SQLSMALLINT { 0 }, nullptr, &declaredScale);

        // Clamp before narrowing: a driver may report a scale or precision wider than this type
        // admits, and a bare cast to uint8_t would wrap it into a small, plausible-looking value.
        auto const toDigitCount = [](SQLLEN reported) noexcept {
            return static_cast<std::uint8_t>(std::clamp<SQLLEN>(reported, 0, SqlMaxDynamicNumericPrecision));
        };
        return { .precision = toDigitCount(declaredPrecision), .scale = toDigitCount(declaredScale) };
    }
#endif

    /// Converts a decimal literal into an exact value, using a column's declared precision and scale.
    /// @param literal The trimmed decimal literal.
    /// @param declared The column's declared digits (see ColumnDigits()).
    /// @retval std::nullopt The value needs more digits than the unscaled 64-bit carrier holds; see
    ///                      @c SqlMaxDynamicNumericPrecision.
    [[nodiscard]] static LIGHTWEIGHT_FORCE_INLINE std::optional<SqlDynamicNumeric> FromLiteral(
        std::string_view literal, DeclaredDigits declared) noexcept
    {
        // Not every column has a declared scale — PostgreSQL's unconstrained `numeric` and any
        // expression column report none — but the literal always states it. Take whichever is
        // larger so the fractional digits present in the text are never discarded.
        auto const scale = std::max(declared.scale, detail::FractionDigitsOf(literal));
        return SqlDynamicNumeric::FromString(literal, declared.precision, scale);
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Converts a decimal literal into an exact value, using the column's declared precision and scale, which it
    /// asks the driver for (see ColumnDigits()).
    ///
    /// @retval std::nullopt The value needs more digits than the unscaled 64-bit carrier holds; see
    ///                      @c SqlMaxDynamicNumericPrecision.
    [[nodiscard]] static LIGHTWEIGHT_FORCE_INLINE std::optional<SqlDynamicNumeric> FromColumnLiteral(
        Driver::Odbc::Statement const& stmt, SqlColumnIndex column, std::string_view literal) noexcept
    {
        return FromLiteral(literal, ColumnDigits(stmt, column));
    }

    /// Retrieves the column as an exact decimal without throwing, for callers that can degrade.
    ///
    /// @retval SQL_ERROR The driver truncated the literal, or the value needs more digits than the
    ///                   unscaled 64-bit carrier holds (see @c SqlMaxDynamicNumericPrecision).
    ///                   No ODBC diagnostic is posted for this — the driver did not fail, the value
    ///                   simply does not fit — so read the return code rather than the statement's
    ///                   last error. @ref GetColumn turns it into a described exception;
    ///                   @ref SqlVariant reuses @ref ReadLiteral and falls back to `double` instead.
    static LIGHTWEIGHT_FORCE_INLINE SQLRETURN TryGetColumn(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           SqlDynamicNumeric* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback const& /*cb*/) noexcept
    {
        std::array<char, 128> buffer {};
        auto const literal = ReadLiteral(stmt, column, indicator, buffer);
        if (literal.text.empty())
        {
            // Leave a defined value behind on NULL or a failed read, so a result reused across a
            // fetch loop cannot report the previous row's number.
            *result = SqlDynamicNumeric {};
            return literal.returnCode;
        }

        auto const parsed = FromColumnLiteral(stmt, column, literal.text);
        if (!parsed)
            return SQL_ERROR;

        *result = *parsed;
        return literal.returnCode;
    }

    /// Retrieves the column as an exact decimal, preserving every digit the column declares.
    ///
    /// @throws SqlException When the value cannot be represented exactly. The driver posts no
    ///         diagnostic in that case — it did not fail — so this synthesizes one rather than
    ///         letting the caller surface an empty, or worse a stale, error from the handle.
    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        SqlDynamicNumeric* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& cb)
    {
        auto const returnCode = TryGetColumn(stmt, column, result, indicator, cb);
        if (returnCode != SQL_ERROR)
            return Driver::Odbc::ToResult(returnCode);

        ThrowUnrepresentable(column);
    }

    /// Binds @p result as the output column @p column, filled in on every fetch.
    ///
    /// The driver writes the decimal text into a staging buffer, which a post-process callback parses into
    /// @p result. A NULL resets @p result to zero. A value that cannot be represented exactly fails the fetch
    /// as it fails @ref GetColumn.
    ///
    /// @param stmt The ODBC statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the length, or @c SQL_NULL_DATA.
    /// @param cb Holds the staging buffer and runs the conversion after each fetch.
    /// @return The result of @c SQLBindCol.
    static SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                  SqlColumnIndex column,
                                  SqlDynamicNumeric* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& cb) noexcept
    {
        struct Staging
        {
            std::array<char, 128> text {};
            // Asked of the driver at the first row and kept: the binding never outlives the prepared query.
            std::optional<DeclaredDigits> declared {};
        };
        auto staging = std::make_shared<Staging>();
        auto const bound = SQLBindCol(
            stmt.handle, column, SQL_C_CHAR, staging->text.data(), static_cast<SQLLEN>(staging->text.size()), indicator);
        cb.PlanPostProcessOutputColumn([staging = std::move(staging), stmt, column, result, indicator] {
            auto const literal = InterpretLiteral(SQL_SUCCESS, *indicator, staging->text);
            if (literal.text.empty() && SQL_SUCCEEDED(literal.returnCode)) // NULL, or empty text in a SQLite cell
            {
                *result = SqlDynamicNumeric {};
                return;
            }
            if (!staging->declared)
                staging->declared = ColumnDigits(stmt, column);
            auto const parsed = SQL_SUCCEEDED(literal.returnCode) ? FromLiteral(literal.text, *staging->declared)
                                                                  : std::optional<SqlDynamicNumeric> {};
            if (!parsed)
                ThrowUnrepresentable(column);
            *result = *parsed;
        });
        return Driver::Odbc::ToResult(bound);
    }

    /// Reports a value of result column @p column that cannot be represented exactly.
    /// @param column The 1-based column index.
    /// @throws SqlException Always, with SQLSTATE 22003.
    [[noreturn]] static void ThrowUnrepresentable(SqlColumnIndex column)
    {
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "22003", // numeric value out of range
            .message = std::format("Column {} holds a decimal that SqlDynamicNumeric cannot represent exactly: "
                                   "it carries more than {} significant digits, or the driver truncated the "
                                   "literal. Read the column as double or std::string to accept an "
                                   "approximation.",
                                   column,
                                   SqlMaxDynamicNumericPrecision),
        });
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the value's exact decimal literal as text on the SQLite3 driver (what the ODBC SQLite driver is
    /// handed too; SQLite's NUMERIC affinity then decides how the cell is stored).
    ///
    /// A statement without result columns binds text by reference as long as the binding, so the literal is
    /// rendered straight into a staging slot of the parameter, which the parameter's binding after next reuses (an
    /// execute with arguments reuses it in place): no allocation per bind.
    ///
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The value to bind.
    /// @param cb Provides the staging storage.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    SqlDynamicNumeric const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        auto* const buffer = reinterpret_cast<char*>(cb.ProvideBatchStagingBuffer(SqlDynamicNumeric::MaxLiteralLength));
        auto const length = value.FormatTo(
            std::span<char, SqlDynamicNumeric::MaxLiteralLength> { buffer, SqlDynamicNumeric::MaxLiteralLength });
        return Driver::Sqlite3::BindText(stmt, column, std::string_view { buffer, length });
    }

    /// Registers the reader of @p column, filling @p result on every fetch.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  SqlDynamicNumeric* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as an exact decimal.
    ///
    /// A cell SQLite stored as text is parsed as it is; a cell it stored as an INTEGER or a REAL (a DECIMAL
    /// column has NUMERIC affinity) is rendered as decimal text with 15 significant digits first (what the ODBC SQLite
    /// driver does, so float noise such as the 17th digit of 0.1 + 0.2 never reaches the value; a REAL needing an exponent,
    /// 1e20 or 1e-5, is refused with @c 22003 on both paths, never mis-scaled). Precision and scale are taken from the
    /// column's declared type (@c DECIMAL(p,s)) as the ODBC path does, the scale widened to the fractional digits of the
    /// literal.
    ///
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; reset to zero on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return @c Success, or @c Error (@c 22003 when the value does not fit @c SqlDynamicNumeric exactly).
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               SqlDynamicNumeric* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        constexpr auto Unrepresentable = std::string_view { "the stored value is not a decimal that SqlDynamicNumeric "
                                                            "can represent exactly" };
        // The significant digits of a REAL the ODBC SQLite driver renders (printf "%.15g").
        constexpr auto RealSignificantDigits = 15;
        // Wide enough for any 15-digit rendering of a double, whatever its form.
        auto rendered = std::array<char, 400> {};
        auto literal = std::string_view {};
        auto read = SqlResult::Success;
        switch (Driver::Sqlite3::ColumnStorageClass(stmt, column))
        {
            case Driver::Sqlite3::StorageClass::Integer: {
                auto integer = std::int64_t {};
                read = Driver::Sqlite3::ReadInt64(stmt, column, integer, indicator);
                if (Succeeded(read))
                    literal = { rendered.data(),
                                std::to_chars(rendered.data(), rendered.data() + rendered.size(), integer).ptr };
                break;
            }
            case Driver::Sqlite3::StorageClass::Float: {
                auto real = 0.0;
                read = Driver::Sqlite3::ReadDouble(stmt, column, real, indicator);
                if (Succeeded(read))
                    literal = { rendered.data(),
                                std::to_chars(rendered.data(),
                                              rendered.data() + rendered.size(),
                                              real,
                                              std::chars_format::general,
                                              RealSignificantDigits)
                                    .ptr };
                break;
            }
            default:
                read = Driver::Sqlite3::ReadText(stmt, column, literal, indicator);
                break;
        }
        if (!Succeeded(read))
            return read;
        if (indicator && *indicator == SqlNullData)
        {
            *result = SqlDynamicNumeric {};
            return read;
        }

        literal = detail::TrimAsciiWhitespace(literal);
        auto const declaredDigits = detail::DeclaredPrecisionAndScale(Driver::Sqlite3::ColumnDeclaredType(stmt, column));
        auto const scale = std::max(declaredDigits.second, detail::FractionDigitsOf(literal));
        auto const parsed = SqlDynamicNumeric::FromString(literal, declaredDigits.first, scale);
        if (!parsed)
            return Driver::Sqlite3::Fail(stmt, "22003", Unrepresentable);
        *result = *parsed;
        return read;
    }
#endif

    /// Renders the value for SQL trace logs.
    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(SqlDynamicNumeric const& value)
    {
        return value.ToString();
    }
};

} // namespace Lightweight

template <>
struct std::formatter<Lightweight::SqlDynamicNumeric>: std::formatter<std::string>
{
    LIGHTWEIGHT_FORCE_INLINE auto format(Lightweight::SqlDynamicNumeric const& value, format_context& ctx) const
        -> format_context::iterator
    {
        return std::formatter<std::string>::format(value.ToString(), ctx);
    }
};
