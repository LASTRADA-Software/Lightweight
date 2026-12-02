// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "SqlBindingTypes.hpp"
#include "SqlColumnTypeDefinitions.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

namespace Lightweight
{

/// @brief What a SQLite declared type stands for: the driver-neutral type and its default size and digits.
struct SqliteDeclaredType
{
    /// The type (the declared-type table's value for a listed name).
    SqlResultColumnType type = SqlResultColumnType::Unknown;
    /// The size the declaration gives in "(n[, d])", else the listed name's default; 0 for none.
    std::size_t size = 0;
    /// The digits the declaration gives, else the listed name's default; 0 for none.
    std::uint16_t decimalDigits = 0;
};

namespace detail
{

    /// One row of the declared-type table: a type name, upper-case and without its "(size)", its type and the
    /// size and digits of a declaration that states none.
    struct SqliteDeclaredTypeRow
    {
        /// The declared type's name.
        std::string_view name;
        /// The driver-neutral type of a column declared with it.
        SqlResultColumnType type = SqlResultColumnType::Unknown;
        /// The size of a declaration without "(n)"; 0 for none.
        std::size_t size = 0;
        /// The digits of a declaration without "(n, d)"; 0 for none.
        std::uint16_t decimalDigits = 0;
    };

    /// The type of a column declared with each name the SQLite formatter emits (@c SQLiteFormatter::ColumnType): what
    /// the SQLite ODBC driver's @c SQLDescribeCol reports for that name, so that both drivers report, and read a
    /// @c SqlVariant as, the same type. The size and digits are those of a declaration that states none: what the
    /// SQLite ODBC driver's @c SQLColumns reports as @c COLUMN_SIZE where that is a sensible rule ("measured"), else
    /// a native rule. No digits are listed: that driver reports its @c NUM_PREC_RADIX (10) as @c DECIMAL_DIGITS of
    /// every column, which no rule matches.
    inline constexpr auto SqliteDeclaredTypeRows = std::array {
        // measured: the 19 digits of a 64-bit integer
        SqliteDeclaredTypeRow { .name = "BIGINT", .type = SqlResultColumnType::BigInt, .size = 19 },
        // measured: unbounded
        SqliteDeclaredTypeRow { .name = "BLOB", .type = SqlResultColumnType::Binary },
        // measured: one bit
        SqliteDeclaredTypeRow { .name = "BOOLEAN", .type = SqlResultColumnType::Bit, .size = 1 },
        // measured: no size without "(n)" (unbounded text)
        SqliteDeclaredTypeRow { .name = "CHAR", .type = SqlResultColumnType::WVarChar },
        // measured: none
        SqliteDeclaredTypeRow { .name = "DATE", .type = SqlResultColumnType::Date },
        // measured: the 3 fractional-second digits a DATETIME holds (a declared "(n)" states them as well)
        SqliteDeclaredTypeRow { .name = "DATETIME", .type = SqlResultColumnType::Timestamp, .size = 3 },
        // measured: no size without "(p[, s])"
        SqliteDeclaredTypeRow { .name = "DECIMAL", .type = SqlResultColumnType::WVarChar },
        // measured: none (SqlSchema reports the column as Guid by its name)
        SqliteDeclaredTypeRow { .name = "GUID", .type = SqlResultColumnType::WVarChar },
        // native rule: the 10 digits of a 32-bit integer (the SQLite ODBC driver reports 9)
        SqliteDeclaredTypeRow { .name = "INTEGER", .type = SqlResultColumnType::Integer, .size = 10 },
        // measured: no size without "(n)"
        SqliteDeclaredTypeRow { .name = "NCHAR", .type = SqlResultColumnType::WVarChar },
        // measured: no size without "(n)"
        SqliteDeclaredTypeRow { .name = "NVARCHAR", .type = SqlResultColumnType::WVarChar },
        // measured: the 53 binary digits of a double
        SqliteDeclaredTypeRow { .name = "REAL", .type = SqlResultColumnType::Double, .size = 53 },
        // measured: the 5 digits of a 16-bit integer
        SqliteDeclaredTypeRow { .name = "SMALLINT", .type = SqlResultColumnType::SmallInt, .size = 5 },
        // measured: unbounded
        SqliteDeclaredTypeRow { .name = "TEXT", .type = SqlResultColumnType::WLongVarChar },
        // measured: none
        SqliteDeclaredTypeRow { .name = "TIME", .type = SqlResultColumnType::Time },
        // measured: as DATETIME
        SqliteDeclaredTypeRow { .name = "TIMESTAMP", .type = SqlResultColumnType::Timestamp, .size = 3 },
        // measured: the 3 digits of an 8-bit integer
        SqliteDeclaredTypeRow { .name = "TINYINT", .type = SqlResultColumnType::TinyInt, .size = 3 },
        // measured: no size without "(n)"
        SqliteDeclaredTypeRow { .name = "VARBINARY", .type = SqlResultColumnType::VarBinary },
        // measured: no size without "(n)"
        SqliteDeclaredTypeRow { .name = "VARCHAR", .type = SqlResultColumnType::WVarChar },
    };

    /// The blanks trimmed around a declared type's name and inside its "(n, d)".
    inline constexpr auto SqliteDeclaredTypeBlanks = std::string_view { " \t\r\n" };

    /// @return @p c in upper case, when it is an ASCII letter.
    constexpr char SqliteAsciiUpper(char c) noexcept
    {
        return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
    }

    /// @return @p text without leading and trailing blanks.
    constexpr std::string_view SqliteTrimBlanks(std::string_view text) noexcept
    {
        text.remove_prefix((std::min) (text.size(), text.find_first_not_of(SqliteDeclaredTypeBlanks)));
        text.remove_suffix(text.size() - (std::min) (text.size(), text.find_last_not_of(SqliteDeclaredTypeBlanks) + 1));
        return text;
    }

    /// @return Whether @p text contains @p upperWord, compared in any case (@p upperWord is upper case).
    constexpr bool SqliteContainsWord(std::string_view text, std::string_view upperWord) noexcept
    {
        return !std::ranges::search(text, upperWord, {}, SqliteAsciiUpper).empty();
    }

    /// The size and digits a declared type states in "(n[, d])".
    struct SqliteDeclaredSize
    {
        /// The size n; none when the declaration states no well-formed "(n[, d])".
        std::optional<std::size_t> size;
        /// The digits d; none when the declaration states no d.
        std::optional<std::uint16_t> decimalDigits;
    };

    /// Reads one unsigned decimal number at the front of @p text (after blanks), removing it and the blanks after it.
    /// @return The number; none when @p text starts with no digit or the number exceeds @p limit.
    constexpr std::optional<std::size_t> SqliteTakeNumber(std::string_view& text, std::size_t limit) noexcept
    {
        text = SqliteTrimBlanks(text);
        auto const digitCount = (std::min) (text.size(), text.find_first_not_of("0123456789"));
        if (digitCount == 0)
            return std::nullopt;
        auto value = std::size_t { 0 };
        for (auto const digit: text.substr(0, digitCount))
        {
            auto const digitValue = static_cast<std::size_t>(digit - '0');
            if (value > (limit - digitValue) / 10)
                return std::nullopt;
            value = (value * 10) + digitValue;
        }
        text = SqliteTrimBlanks(text.substr(digitCount));
        return value;
    }

    /// @return The size and digits @p declaredType states in "(n[, d])"; neither for anything else.
    constexpr SqliteDeclaredSize SqliteSizeOf(std::string_view declaredType) noexcept
    {
        auto const open = declaredType.find('(');
        if (open == std::string_view::npos)
            return {};
        auto rest = declaredType.substr(open + 1);
        auto const size = SqliteTakeNumber(rest, (std::numeric_limits<std::size_t>::max)());
        if (!size)
            return {};
        auto digits = std::optional<std::uint16_t> {};
        if (rest.starts_with(','))
        {
            rest.remove_prefix(1);
            auto const number = SqliteTakeNumber(rest, (std::numeric_limits<std::uint16_t>::max)());
            if (!number)
                return {};
            digits = static_cast<std::uint16_t>(*number);
        }
        if (SqliteTrimBlanks(rest) != ")")
            return {};
        return { .size = size, .decimalDigits = digits };
    }

} // namespace detail

/// @brief The listed type of @p declaredType: its name (cut at the first '(', blanks trimmed, any case) looked up in
/// the one declared-type table, size and digits taken from the declaration when it gives them.
/// @param declaredType The declared type of a column, as written in its definition.
/// @return The listed type; std::nullopt for an unlisted name or an empty declared type — what the native driver's
/// column type and @c SqlVariant use (they fall back to the value's storage class).
[[nodiscard]] constexpr std::optional<SqliteDeclaredType> SqliteListedDeclaredType(std::string_view declaredType) noexcept
{
    auto const name = detail::SqliteTrimBlanks(declaredType.substr(0, declaredType.find('(')));
    auto const sameName = [name](detail::SqliteDeclaredTypeRow const& row) {
        return std::ranges::equal(row.name, name, {}, {}, detail::SqliteAsciiUpper);
    };
    for (auto const& row: detail::SqliteDeclaredTypeRows)
    {
        if (!sameName(row))
            continue;
        auto const declared = detail::SqliteSizeOf(declaredType);
        return SqliteDeclaredType {
            .type = row.type,
            .size = declared.size.value_or(row.size),
            .decimalDigits = declared.decimalDigits.value_or(row.decimalDigits),
        };
    }
    return std::nullopt;
}

namespace detail
{

    /// The type an unlisted declared type stands for by SQLite's affinity rules (see @c SqliteCatalogDeclaredType).
    /// @param declaredType The declared type of a column, not in the declared-type table.
    /// @param hasSize Whether the declaration states a well-formed "(n[, d])".
    /// @return The type.
    [[nodiscard]] constexpr SqlResultColumnType SqliteAffinityType(std::string_view declaredType, bool hasSize) noexcept
    {
        auto const contains = [declaredType](std::string_view word) {
            return SqliteContainsWord(declaredType, word);
        };
        if (contains("INT"))
            return SqlResultColumnType::BigInt;
        if (contains("CHAR") || contains("CLOB") || contains("TEXT"))
            return hasSize ? SqlResultColumnType::WVarChar : SqlResultColumnType::WLongVarChar;
        if (contains("BLOB"))
            return SqlResultColumnType::LongVarBinary;
        if (contains("REAL") || contains("FLOA") || contains("DOUB"))
            return SqlResultColumnType::Double;
        if (SqliteTrimBlanks(declaredType).empty())
            return SqlResultColumnType::WLongVarChar;
        return hasSize ? SqlResultColumnType::Decimal : SqlResultColumnType::Double;
    }

    /// @param type A driver-neutral type.
    /// @return The size of a declaration without "(n)" of the first listed name of @p type (BIGINT's 19 for BigInt,
    ///         REAL's 53 for Double); 0 when no name of that type is listed.
    [[nodiscard]] constexpr std::size_t SqliteListedDefaultSize(SqlResultColumnType type) noexcept
    {
        for (auto const& row: SqliteDeclaredTypeRows)
            if (row.type == type)
                return row.size;
        return 0;
    }

} // namespace detail

/// @brief The listed type of @p declaredType, else the fallback by SQLite's affinity rules (sqlite.org/datatype3.html
/// §3.1, in this order): a name containing "INT" → BigInt; "CHAR", "CLOB" or "TEXT" → WVarChar with the declared
/// size, WLongVarChar without one; "BLOB" → LongVarBinary; "REAL", "FLOA" or "DOUB" → Double; an empty declared type →
/// WLongVarChar (unbounded text: the content most untyped columns hold; a native rule); anything else (NUMERIC
/// affinity) → Decimal with the declared (p[, s]), Double without one. A fallback type has the size and digits the
/// declaration states, else the default size the table lists for that type (BigInt 19, Double 53) and no digits.
/// Never fails — what the catalog uses.
/// @param declaredType The declared type of a column, as written in its definition.
/// @return The type, size and digits the declared type stands for.
[[nodiscard]] constexpr SqliteDeclaredType SqliteCatalogDeclaredType(std::string_view declaredType) noexcept
{
    if (auto const listed = SqliteListedDeclaredType(declaredType))
        return *listed;
    auto const declared = detail::SqliteSizeOf(declaredType);
    auto const type = detail::SqliteAffinityType(declaredType, declared.size.has_value());
    return {
        .type = type,
        .size = declared.size.value_or(detail::SqliteListedDefaultSize(type)),
        .decimalDigits = declared.decimalDigits.value_or(0),
    };
}

/// @brief The column type definition of a driver-neutral type, as @c MakeColumnTypeFromNative maps the ODBC type the
/// enumerator stands for (WVarChar → NVarchar{size}, LongVarBinary → VarBinary{size}, Double → Real{53}, ...).
/// @param type The driver-neutral type.
/// @param size The column size: the length of a character or binary type, the precision of an exact numeric one.
/// @param decimalDigits The scale of an exact numeric type, the precision of a @c Float.
/// @return The definition; std::nullopt for Unknown.
[[nodiscard]] constexpr std::optional<SqlColumnTypeDefinition> ColumnTypeDefinitionOf(SqlResultColumnType type,
                                                                                      std::size_t size,
                                                                                      std::uint16_t decimalDigits) noexcept
{
    using namespace SqlColumnTypeDefinitions;
    switch (type)
    {
        case SqlResultColumnType::Unknown:
            return std::nullopt;
        case SqlResultColumnType::Char:
            return Char { size };
        case SqlResultColumnType::VarChar:
        case SqlResultColumnType::LongVarChar:
            return Varchar { .size = size };
        case SqlResultColumnType::WChar:
            return NChar { size };
        case SqlResultColumnType::WVarChar:
        case SqlResultColumnType::WLongVarChar:
            return NVarchar { .size = size };
        case SqlResultColumnType::Bit:
            return Bool {};
        case SqlResultColumnType::TinyInt:
            return Tinyint {};
        case SqlResultColumnType::SmallInt:
            return Smallint {};
        case SqlResultColumnType::Integer:
            return Integer {};
        case SqlResultColumnType::BigInt:
            return Bigint {};
        case SqlResultColumnType::Real:
            return Real { .precision = 24 };
        case SqlResultColumnType::Float:
            return Real { .precision = decimalDigits };
        case SqlResultColumnType::Double:
            return Real { .precision = 53 };
        case SqlResultColumnType::Numeric:
        case SqlResultColumnType::Decimal:
            return Decimal { .precision = size, .scale = decimalDigits };
        case SqlResultColumnType::Binary:
            return Binary { size };
        case SqlResultColumnType::VarBinary:
        case SqlResultColumnType::LongVarBinary:
            return VarBinary { .size = size };
        case SqlResultColumnType::Date:
            return Date {};
        case SqlResultColumnType::Time:
            return Time {};
        case SqlResultColumnType::Timestamp:
            return DateTime {};
        case SqlResultColumnType::Guid:
            return Guid {};
    }
    return std::nullopt;
}

} // namespace Lightweight
