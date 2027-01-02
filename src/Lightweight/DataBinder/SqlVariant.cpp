// SPDX-License-Identifier: Apache-2.0

#include "BasicStringBinder.hpp"
#include "SqlBinary.hpp"
#include "SqlVariant.hpp"

#include <array>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace Lightweight
{

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
namespace
{
    /// Whether @p sqlType is read as text or bytes already, so a NULL from it is a real NULL.
    constexpr bool IsCharacterOrBinaryType(SQLSMALLINT sqlType) noexcept
    {
        switch (sqlType)
        {
            case SQL_CHAR:
            case SQL_VARCHAR:
            case SQL_LONGVARCHAR:
            case SQL_WCHAR:
            case SQL_WVARCHAR:
            case SQL_WLONGVARCHAR:
            case SQL_BINARY:
            case SQL_VARBINARY:
            case SQL_LONGVARBINARY:
                return true;
            default:
                return false;
        }
    }
} // namespace

namespace
{
    /// Reads an integer column as 64 bits into the alternative @p Narrow, or `long long` when the value is wider:
    /// SQLite stores any integer in any column, and its driver cuts a wider one to a narrower C type.
    template <typename Narrow>
    SqlResult ReadIntegerOfAnyWidth(Driver::Odbc::Statement& stmt,
                                    SqlColumnIndex column,
                                    SqlVariant::InnerType& variant,
                                    SqlIndicator* indicator,
                                    SqlDataBinderCallback const& cb)
    {
        auto wide = 0LL;
        auto const returnCode = SqlDataBinder<long long>::GetColumn(stmt, column, &wide, indicator, cb);
        if (std::in_range<Narrow>(wide))
            variant = static_cast<Narrow>(wide);
        else
            variant = wide;
        return returnCode;
    }

    /// Whether @p text, which is known to be UTF-8, has to be bound as UTF-16 to keep its characters: SQL Server's
    /// driver and a connection that converts narrow text would take it to be in a code page. ASCII is the same in all.
    bool NeedsWideBindingAsUtf8(std::string_view text, SqlDataBinderCallback const& cb) noexcept
    {
        return (cb.ServerType() == SqlServerType::MICROSOFT_SQL
                || cb.NarrowTextBindingMode() != detail::NarrowTextBinding::Narrow)
               && !detail::IsAscii(text) && detail::IsValidUtf8(text);
    }
} // namespace

SqlResult SqlDataBinder<SqlVariant>::InputParameter(Driver::Odbc::Statement& stmt,
                                                    SqlColumnIndex column,
                                                    SqlVariant const& variantValue,
                                                    SqlDataBinderCallback& cb) noexcept
{
    if (auto const* text = std::get_if<std::string>(&variantValue.value);
        text != nullptr && variantValue.isUtf8Text && NeedsWideBindingAsUtf8(*text, cb))
        return detail::BindNarrowTextAsUtf16(stmt, column, *text, detail::NarrowTextBinding::WideFromUtf8, cb);

    return std::visit(detail::overloaded { [&]<typename T>(T const& value) {
                          return SqlDataBinder<T>::InputParameter(stmt, column, value, cb);
                      } },
                      variantValue.value);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
SqlResult SqlDataBinder<SqlVariant>::GetColumn(Driver::Odbc::Statement& stmt,
                                               SqlColumnIndex column,
                                               SqlVariant* result,
                                               SqlIndicator* indicator,
                                               SqlDataBinderCallback const& cb)
{
    // The column's concise SQL type (see Driver::Odbc::DescribeResultColumnSqlType), which a statement asks the
    // driver for once per result set and column; another callback leaves it to this read.
    SQLSMALLINT columnType {};
    SqlResult returnCode = SqlResult::Success;
    if (auto const described = cb.DescribeResultColumnType(column))
        columnType = *described;
    else if (returnCode =
                 Driver::Odbc::ToResult(Driver::Odbc::DescribeResultColumnSqlType(stmt.handle, column, &columnType));
             !Succeeded(returnCode))
        return returnCode;

    auto& variant = result->value;
    result->isUtf8Text = false;

    switch (columnType)
    {
        case SQL_BIT:
            returnCode = SqlDataBinder<bool>::GetColumn(stmt, column, &variant.emplace<bool>(), indicator, cb);
            break;
        case SQL_TINYINT:
            // SQL Server's TINYINT is unsigned 0..255, but SQL_C_STINYINT tops out at 127, so a value
            // above it makes the driver report 22003 ("numeric value out of range") and fail the whole
            // row. Read into a signed short, which holds the entire unsigned-tinyint range -- the same
            // widening the SMALLINT case below applies for the mirror-image reason.
            if (cb.ServerType() == SqlServerType::SQLITE)
                returnCode = ReadIntegerOfAnyWidth<short>(stmt, column, variant, indicator, cb);
            else
                returnCode = SqlDataBinder<short>::GetColumn(stmt, column, &variant.emplace<short>(), indicator, cb);
            break;
        case SQL_SMALLINT:
            // SQL_SMALLINT is a signed 16-bit integer. Fetching into `unsigned short` makes the
            // MSSQL ODBC driver report "Numeric value out of range" the first time a negative
            // value is fetched. Use `short` so the full signed range round-trips.
            if (cb.ServerType() == SqlServerType::SQLITE)
                returnCode = ReadIntegerOfAnyWidth<short>(stmt, column, variant, indicator, cb);
            else
                returnCode = SqlDataBinder<short>::GetColumn(stmt, column, &variant.emplace<short>(), indicator, cb);
            break;
        case SQL_INTEGER:
            // A value that fits stays an int, as it always was.
            returnCode = ReadIntegerOfAnyWidth<int>(stmt, column, variant, indicator, cb);
            break;
        case SQL_BIGINT:
        // The SQLite ODBC driver reports `SQL_DESC_CONCISE_TYPE = SQL_C_SBIGINT (-25)` for
        // BIGINT columns instead of `SQL_BIGINT (-5)` — the C type leaks into the SQL type
        // slot. Treat it as the equivalent SQL type so SqlVariant round-trips BIGINT on SQLite.
        case SQL_C_SBIGINT:
            returnCode = SqlDataBinder<long long>::GetColumn(stmt, column, &variant.emplace<long long>(), indicator, cb);
            break;
        // Mirror the SQLite quirk for unsigned BIGINT — `SQL_C_UBIGINT (-27)` appearing as
        // a column type means the driver has tagged the value as unsigned 64-bit.
        case SQL_C_UBIGINT:
            returnCode = SqlDataBinder<unsigned long long>::GetColumn(
                stmt, column, &variant.emplace<unsigned long long>(), indicator, cb);
            break;
        case SQL_REAL:
            returnCode = SqlDataBinder<float>::GetColumn(stmt, column, &variant.emplace<float>(), indicator, cb);
            break;
        case SQL_FLOAT:
        case SQL_DOUBLE:
            returnCode = SqlDataBinder<double>::GetColumn(stmt, column, &variant.emplace<double>(), indicator, cb);
            break;
        case SQL_CHAR:        // fixed-length string
        case SQL_VARCHAR:     // variable-length string
        case SQL_LONGVARCHAR: // long string
            returnCode = SqlDataBinder<std::string>::GetColumn(stmt, column, &variant.emplace<std::string>(), indicator, cb);

            if (cb.ServerType() == SqlServerType::SQLITE && Succeeded(returnCode))
            {
                // The SQLite driver returns SQL_VARCHAR for GUID columns.
                // So we need to have some heuristic to detect GUIDs in the string and convert them.
                if (auto maybeGuid = SqlGuid::TryParse(std::get<std::string>(variant)); maybeGuid)
                {
                    variant = maybeGuid.value();
                }
            }
            break;
        case SQL_WCHAR:        // fixed-length Unicode (UTF-16) string
        case SQL_WVARCHAR:     // variable-length Unicode (UTF-16) string
        case SQL_WLONGVARCHAR: // long Unicode (UTF-16) string
        {
            std::u16string u16str;
            returnCode = SqlDataBinder<std::u16string>::GetColumn(stmt, column, &u16str, indicator, cb);

            if (Succeeded(returnCode))
            {
                // Convert UTF-16 to UTF-8 for consistent storage
                auto u8str = ToUtf8(std::u16string_view(u16str));
                std::string utf8str(reinterpret_cast<char const*>(u8str.data()), u8str.size());

                // Try to parse as GUID first (SQLite may return GUID columns as Unicode strings)
                if (cb.ServerType() == SqlServerType::SQLITE)
                {
                    if (auto maybeGuid = SqlGuid::TryParse(utf8str); maybeGuid)
                    {
                        variant = maybeGuid.value();
                        break;
                    }
                }

                // Store as std::string for easier handling
                variant = std::move(utf8str);
                result->isUtf8Text = true;
            }
            break;
        }
        case SQL_BINARY:        // fixed-length binary
        case SQL_VARBINARY:     // variable-length binary
        case SQL_LONGVARBINARY: // long binary
        {
            // Fetch via SQL_C_BINARY so drivers (MSSQL in particular) don't auto-convert the
            // byte payload to a hex ASCII string. The previous `SqlDataBinder<std::string>`
            // call asked for SQL_C_CHAR and got back "01AB23…" — double the byte count and
            // not the original bytes.
            //
            // The result stays a SqlBinary rather than collapsing into std::string: the alternative
            // is what InputParameter dispatches on, so a value read from a binary column and written
            // straight back must remain distinguishable from text to bind as SQL_C_BINARY again.
            returnCode = SqlDataBinder<SqlBinary>::GetColumn(stmt, column, &variant.emplace<SqlBinary>(), indicator, cb);
            if (Succeeded(returnCode) && cb.ServerType() == SqlServerType::SQLITE)
            {
                // The SQLite driver may return GUID columns as binary data.
                // Try to parse as GUID if the bytes look like one.
                //
                // Parse from a copy: assigning the GUID destroys the SqlBinary alternative, so a
                // view into it must not still be live at that point.
                auto const& binary = std::get<SqlBinary>(variant);
                auto const bytes = std::string(reinterpret_cast<char const*>(binary.data()), binary.size());
                if (auto maybeGuid = SqlGuid::TryParse(bytes); maybeGuid)
                    variant = maybeGuid.value();
            }
            break;
        }
        case SQL_DATE:
            // Oracle ODBC driver returns SQL_DATE for DATE columns
            returnCode = SqlDataBinder<SqlDateTime>::GetColumn(stmt, column, &variant.emplace<SqlDateTime>(), indicator, cb);
            break;
        case SQL_TYPE_DATE:
            returnCode = SqlDataBinder<SqlDate>::GetColumn(stmt, column, &variant.emplace<SqlDate>(), indicator, cb);
            break;
        case SQL_TIME:
            SqlLogger::GetLogger().OnWarning(
                std::format("SQL_TIME is from ODBC 2. SQL_TYPE_TIME should have been received instead."));
            [[fallthrough]];
        case SQL_TYPE_TIME:
        case SQL_SS_TIME2:
            returnCode = SqlDataBinder<SqlTime>::GetColumn(stmt, column, &variant.emplace<SqlTime>(), indicator, cb);
            break;
        case SQL_TYPE_TIMESTAMP:
            returnCode = SqlDataBinder<SqlDateTime>::GetColumn(stmt, column, &variant.emplace<SqlDateTime>(), indicator, cb);
            break;
        case SQL_TYPE_NULL:
            variant = SqlNullValue;
            returnCode = SqlResult::Success;
            break;
        case SQL_DECIMAL:
        case SQL_NUMERIC: {
            // Read exactly, as a decimal literal. This arm used to go through SQL_C_NUMERIC into a
            // double via a hard-coded SqlNumeric<15, N> ladder, which lost digits beyond a double's
            // range and — on SQL Server, whose driver ignores an unpublished descriptor scale —
            // truncated the fraction outright (99.50 arrived as 99). SqlDynamicNumeric keeps the
            // unscaled integer instead, so DECIMAL(19, 4) money columns survive the round trip.
            //
            // The column is retrieved once and both interpretations derive from that one literal:
            // re-reading it for the fallback below returns SQL_NO_DATA on a conforming driver,
            // because the value has already been delivered in full.
            using DecimalBinder = SqlDataBinder<SqlDynamicNumeric>;
            std::array<char, 128> buffer {};
            auto const literal = DecimalBinder::ReadLiteral(stmt, column, indicator, buffer);
            returnCode = Driver::Odbc::ToResult(literal.returnCode);
            if (literal.text.empty())
            {
                // Every other arm emplaces before reading, so a variant reused across a fetch loop is
                // never left holding the previous row's value. This arm reads first, so it has to say
                // so explicitly — and it cannot defer to the indicator check below, which a caller
                // passing no indicator never reaches.
                if (literal.isNull)
                    variant = SqlNullValue;
                else
                {
                    // A synthesized failure the driver knows nothing about, so it posted no
                    // diagnostic: log the reason rather than let an empty SQLSTATE stand for it.
                    variant.emplace<SqlDynamicNumeric>();
                    if (returnCode == SqlResult::Error)
                        SqlLogger::GetLogger().OnError(SqlError::INVALID_ARGUMENT);
                }
                break;
            }

            if (auto const exact = DecimalBinder::FromColumnLiteral(stmt, column, literal.text))
            {
                variant = *exact;
                break;
            }

            // The value needs more digits than the exact carrier holds — DECIMAL(38, 0) is legal
            // ODBC but exceeds a 64-bit unscaled integer. Such a column was readable (approximately)
            // before this arm became exact, so degrade to the previous behaviour rather than making
            // it unreadable.
            //
            // std::from_chars is stricter than the exact parser: it accepts no leading '+', and the
            // literal is already trimmed by ReadLiteral. Skipping the sign here keeps the two in
            // agreement, so this fallback cannot reject a literal the exact path would have taken.
            auto const signless = literal.text.starts_with('+') ? literal.text.substr(1) : literal.text;
            auto approximate = 0.0;
            auto const* const first = signless.data();
            auto const* const last = first + signless.size();
            if (std::from_chars(first, last, approximate).ec == std::errc {})
            {
                variant = approximate;
                break;
            }

            // Neither representation worked. Record why: this arm returns SQL_ERROR without the
            // driver having posted a diagnostic, so the exception the caller ultimately sees would
            // otherwise carry an empty — or stale — SQLSTATE from the handle.
            SqlLogger::GetLogger().OnError(SqlError::INVALID_ARGUMENT);
            returnCode = SqlResult::Error;
            break;
        }
        case SQL_GUID:
            returnCode = SqlDataBinder<SqlGuid>::GetColumn(stmt, column, &variant.emplace<SqlGuid>(), indicator, cb);
            break;
        default: {
            // A type without an alternative of its own (SQL Server's datetimeoffset, xml, sql_variant, hierarchyid and
            // geography, for example): every driver converts any type to text. If this one does not, it says why.
            auto text = std::u16string {};
            returnCode = SqlDataBinder<std::u16string>::GetColumn(stmt, column, &text, indicator, cb);
            if (Succeeded(returnCode))
            {
                auto const utf8 = ToUtf8(std::u16string_view { text });
                variant = std::string { reinterpret_cast<char const*>(utf8.data()), utf8.size() };
                result->isUtf8Text = true;
            }
            else
                SqlLogger::GetLogger().OnWarning(
                    std::format("column {} has the SQL type {}, which cannot be read as text", column, columnType));
            break;
        }
    }
    if (indicator && *indicator == SQL_NULL_DATA)
    {
        variant = SqlNullValue;
        result->isUtf8Text = false;
        // A typed read's NULL may hide a value of another type where column types are declarations only
        // (SQLite: text in an INTEGER or DATE column): read the cell again as text, which a real NULL stays.
        if (Succeeded(returnCode) && detail::ReportsUnconvertibleCellsAsNull(cb.ServerType())
            && !IsCharacterOrBinaryType(columnType))
        {
            auto text = std::string {};
            returnCode = SqlDataBinder<std::string>::GetColumn(stmt, column, &text, indicator, cb);
            if (Succeeded(returnCode) && *indicator != SqlNullData)
                variant = std::move(text);
        }
    }
    return returnCode;
}
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

namespace
{

    /// Reads column @p column into alternative @p A of @p variant through @p A's binder. The value is read into a
    /// temporary and assigned only when the read succeeded, so a failed read leaves the variant as it was, also
    /// when it held @p A already.
    template <typename A>
    SqlResult Sqlite3ReadAlternative(Driver::Sqlite3::Statement& stmt,
                                     SqlColumnIndex column,
                                     SqlVariant::InnerType& variant,
                                     SqlIndicator* indicator,
                                     SqlDataBinderCallback const& cb)
    {
        auto value = A {};
        auto const returnCode = SqlDataBinder<A>::GetColumn(stmt, column, &value, indicator, cb);
        if (Succeeded(returnCode))
            variant = std::move(value);
        return returnCode;
    }

    /// Reads column @p column, a text cell of a date, time or timestamp column, as alternative @p A when the text
    /// spells one, else as the @c std::string it is: a variant follows the stored value (the typed binder of @p A
    /// refuses such text with 22007). The text is read and parsed once.
    template <typename A>
    SqlResult Sqlite3ReadTemporalOrText(Driver::Sqlite3::Statement& stmt,
                                        SqlColumnIndex column,
                                        SqlVariant::InnerType& variant,
                                        SqlIndicator* indicator)
    {
        auto text = std::string_view {};
        auto const returnCode = Driver::Sqlite3::ReadText(stmt, column, text, indicator);
        if (!Succeeded(returnCode))
            return returnCode;
        if (auto value = A {}; SqlDataBinder<A>::Sqlite3FromText(text, value))
            variant = value;
        else
            variant = std::string { text };
        return returnCode;
    }

    /// Reads column @p column as text, kept as @c SqlGuid when it parses as one (the ODBC overload's SQLite rule).
    SqlResult Sqlite3ReadTextOrGuid(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    SqlVariant::InnerType& variant,
                                    SqlIndicator* indicator,
                                    SqlDataBinderCallback const& cb)
    {
        auto const returnCode = Sqlite3ReadAlternative<std::string>(stmt, column, variant, indicator, cb);
        if (!Succeeded(returnCode))
            return returnCode;
        if (auto const guid = SqlGuid::TryParse(std::get<std::string>(variant)); guid.has_value())
            variant = *guid;
        return returnCode;
    }

    /// Reads column @p column, whose value is NULL, as @c SqlNullValue; the read reports the NULL through
    /// @p indicator, or the column's failure (no current row, out of range).
    SqlResult Sqlite3ReadNull(Driver::Sqlite3::Statement& stmt,
                              SqlColumnIndex column,
                              SqlVariant& variant,
                              SqlIndicator* indicator) noexcept
    {
        auto ignored = std::int64_t {};
        auto const returnCode = Driver::Sqlite3::ReadInt64(stmt, column, ignored, indicator);
        if (Succeeded(returnCode))
            variant = SqlNullValue; // a failed read leaves the caller's variant as it was
        return returnCode;
    }

    /// A set of storage classes, one bit per @c Driver::Sqlite3::StorageClass.
    using Sqlite3StorageClasses = std::uint8_t;

    /// @return The set holding just @p storageClass.
    constexpr Sqlite3StorageClasses Sqlite3StorageBit(Driver::Sqlite3::StorageClass storageClass) noexcept
    {
        return static_cast<Sqlite3StorageClasses>(1U << std::to_underlying(storageClass));
    }

    /// The storage classes the arm of @p type reads without changing the value: the integer arms need an integer,
    /// the floating-point arms a number, the text arms text or a number (its text is what ODBC reads too, and a
    /// DECIMAL column stores numbers), the date, time and GUID arms text, the binary arms a blob.
    constexpr Sqlite3StorageClasses Sqlite3StorageClassesFitting(SqlResultColumnType type) noexcept
    {
        using enum Driver::Sqlite3::StorageClass;
        constexpr auto integer = Sqlite3StorageBit(Integer);
        constexpr auto number = static_cast<Sqlite3StorageClasses>(integer | Sqlite3StorageBit(Float));
        constexpr auto text = Sqlite3StorageBit(Text);
        switch (type)
        {
            case SqlResultColumnType::Bit:
            case SqlResultColumnType::TinyInt:
            case SqlResultColumnType::SmallInt:
            case SqlResultColumnType::Integer:
            case SqlResultColumnType::BigInt:
                return integer;
            case SqlResultColumnType::Real:
            case SqlResultColumnType::Float:
            case SqlResultColumnType::Double:
                return number;
            case SqlResultColumnType::Char:
            case SqlResultColumnType::VarChar:
            case SqlResultColumnType::LongVarChar:
            case SqlResultColumnType::WChar:
            case SqlResultColumnType::WVarChar:
            case SqlResultColumnType::WLongVarChar:
            case SqlResultColumnType::Numeric:
            case SqlResultColumnType::Decimal:
                return static_cast<Sqlite3StorageClasses>(number | text);
            case SqlResultColumnType::Date:
            case SqlResultColumnType::Time:
            case SqlResultColumnType::Timestamp:
            case SqlResultColumnType::Guid:
                return text;
            case SqlResultColumnType::Binary:
            case SqlResultColumnType::VarBinary:
            case SqlResultColumnType::LongVarBinary:
                return Sqlite3StorageBit(Blob);
            case SqlResultColumnType::Unknown:
                break;
        }
        return 0;
    }

    /// Whether the integer @p value is out of range of the alternative the arm of @p type reads into (TinyInt and
    /// SmallInt read a short, Integer an int); never for any other type.
    constexpr bool Sqlite3ExceedsIntegerArm(SqlResultColumnType type, std::int64_t value) noexcept
    {
        switch (type)
        {
            case SqlResultColumnType::TinyInt:
            case SqlResultColumnType::SmallInt:
                return !std::in_range<short>(value);
            case SqlResultColumnType::Integer:
                return !std::in_range<int>(value);
            default:
                return false;
        }
    }

    /// The type whose arm reads column @p column: @p declared when the storage class @p storageClass of the value
    /// fits it, else the type of the storage class, so that a value contradicting the declared type is never
    /// silently changed; an integer too wide for a narrow integer arm reads as @c BigInt.
    SqlResultColumnType Sqlite3EffectiveType(Driver::Sqlite3::Statement& stmt,
                                             SqlColumnIndex column,
                                             SqlResultColumnType declared,
                                             Driver::Sqlite3::StorageClass storageClass) noexcept
    {
        if ((Sqlite3StorageClassesFitting(declared) & Sqlite3StorageBit(storageClass)) == 0)
            return Driver::Sqlite3::TypeOfStorageClass(storageClass);
        if (storageClass != Driver::Sqlite3::StorageClass::Integer)
            return declared;
        auto value = std::int64_t {};
        if (!Succeeded(Driver::Sqlite3::ReadInt64(stmt, column, value, nullptr)))
            return declared; // the read of the arm reports the failure
        return Sqlite3ExceedsIntegerArm(declared, value) ? SqlResultColumnType::BigInt : declared;
    }

    /// Reads column @p column into the alternative the ODBC overload picks for a column of type @p type.
    SqlResult Sqlite3ReadByType(SqlResultColumnType type,
                                Driver::Sqlite3::Statement& stmt,
                                SqlColumnIndex column,
                                SqlVariant::InnerType& variant,
                                SqlIndicator* indicator,
                                SqlDataBinderCallback const& cb)
    {
        using enum SqlResultColumnType;
        switch (type)
        {
            case Bit:
                return Sqlite3ReadAlternative<bool>(stmt, column, variant, indicator, cb);
            case TinyInt: // widened as on ODBC, where TINYINT is unsigned on SQL Server
            case SmallInt:
                return Sqlite3ReadAlternative<short>(stmt, column, variant, indicator, cb);
            case Integer:
                return Sqlite3ReadAlternative<int>(stmt, column, variant, indicator, cb);
            case BigInt:
                return Sqlite3ReadAlternative<long long>(stmt, column, variant, indicator, cb);
            case Real:
                return Sqlite3ReadAlternative<float>(stmt, column, variant, indicator, cb);
            case Float:
            case Double:
                return Sqlite3ReadAlternative<double>(stmt, column, variant, indicator, cb);
            case Char:
            case VarChar:
            case LongVarChar:
            case WChar:
            case WVarChar:
            case WLongVarChar:
                return Sqlite3ReadTextOrGuid(stmt, column, variant, indicator, cb);
            case Binary:
            case VarBinary:
            case LongVarBinary:
                return Sqlite3ReadAlternative<SqlBinary>(stmt, column, variant, indicator, cb);
            case Numeric:
            case Decimal:
                return Sqlite3ReadAlternative<SqlDynamicNumeric>(stmt, column, variant, indicator, cb);
            case Date: // a date, time or timestamp column reaches here only with a text value
                return Sqlite3ReadTemporalOrText<SqlDate>(stmt, column, variant, indicator);
            case Time:
                return Sqlite3ReadTemporalOrText<SqlTime>(stmt, column, variant, indicator);
            case Timestamp:
                return Sqlite3ReadTemporalOrText<SqlDateTime>(stmt, column, variant, indicator);
            case Guid:
                return Sqlite3ReadAlternative<SqlGuid>(stmt, column, variant, indicator, cb);
            case Unknown:
                break;
        }
        return Driver::Sqlite3::Fail(stmt, "HYC00", "the column's type has no SqlVariant alternative");
    }

} // namespace

SqlResult SqlDataBinder<SqlVariant>::InputParameter(Driver::Sqlite3::Statement& stmt,
                                                    SqlColumnIndex column,
                                                    SqlVariant const& variantValue,
                                                    SqlDataBinderCallback& cb) noexcept
{
    return std::visit(detail::overloaded { [&]<typename T>(T const& value) {
                          return SqlDataBinder<T>::InputParameter(stmt, column, value, cb);
                      } },
                      variantValue.value);
}

SqlResult SqlDataBinder<SqlVariant>::OutputColumn(Driver::Sqlite3::Statement& stmt,
                                                  SqlColumnIndex column,
                                                  SqlVariant* result,
                                                  SqlIndicator* indicator,
                                                  SqlDataBinderCallback& /*cb*/) noexcept
{
    if (!result)
        return Driver::Sqlite3::Fail(stmt, "HY009", "invalid use of null pointer");
    return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
}

SqlResult SqlDataBinder<SqlVariant>::GetColumn(Driver::Sqlite3::Statement& stmt,
                                               SqlColumnIndex column,
                                               SqlVariant* result,
                                               SqlIndicator* indicator,
                                               SqlDataBinderCallback const& cb)
{
    // A NULL cell is SqlNullValue whatever the column's type. No row at hand, a column out of range or a closed
    // connection also answer Null here: the read then reports that failure.
    auto const storageClass = Driver::Sqlite3::ColumnStorageClass(stmt, column);
    if (storageClass == Driver::Sqlite3::StorageClass::Null)
        return Sqlite3ReadNull(stmt, column, *result, indicator);
    auto const declared = Driver::Sqlite3::ColumnType(stmt, column);
    if (!declared.has_value())
        return SqlResult::Error; // the failure is captured for Diagnose
    auto const type = Sqlite3EffectiveType(stmt, column, *declared, storageClass);
    auto const returnCode = Sqlite3ReadByType(type, stmt, column, result->value, indicator, cb);
    if (Succeeded(returnCode))
        result->isUtf8Text = false; // a failed read leaves the caller's variant as it was
    return returnCode;
}

#endif

std::string SqlVariant::ToString() const
{
    using namespace std::string_literals;

    // clang-format off
    return std::visit(detail::overloaded {
        [&](SqlNullType) { return "NULL"s; },
        [&](SqlGuid guid) { return std::format("{}", guid); },
        [&](bool v) { return v ? "true"s : "false"s; },
        [&](int8_t v) { return std::to_string(v); },
        [&](short v) { return std::to_string(v); },
        [&](unsigned short v) { return std::to_string(v); },
        [&](int v) { return std::to_string(v); },
        [&](unsigned int v) { return std::to_string(v); },
        [&](long long v) { return std::to_string(v); },
        [&](unsigned long long v) { return std::to_string(v); },
        [&](float v) { return std::format("{}", v); },
        [&](double v) { return std::format("{}", v); },
        [&](std::string_view v) { return std::string(v); },
        [&](std::u16string_view v) {
            auto u8String = ToUtf8(v);
            auto stdString = std::string_view((char const*) u8String.data(), u8String.size());
            return std::format("{}", stdString);
        },
        [&](std::u16string const& v) {
            auto u8String = ToUtf8(std::u16string_view(v));
            auto stdString = std::string_view((char const*) u8String.data(), u8String.size());
            return std::format("{}", stdString);
        },
        [&](std::string const& v) { return v; },
        [&](SqlText const& v) { return v.value; },
        // Renders the bytes rather than a summary: operator== compares variants of different alternatives by
        // their ToString(), so a size-only form would lose the comparison of a BLOB with a text.
        // This is byte-for-byte what a binary column produced before it gained its own alternative.
        [&](SqlBinary const& v) { return std::string(reinterpret_cast<char const*>(v.data()), v.size()); },
        [&](SqlDynamicNumeric const& v) { return v.ToString(); },
        [&](SqlDate const& v) { return std::format("{}", v); },
        [&](SqlTime const& v) { return std::format("{}", v); },
        [&](SqlDateTime const& v) { return std::format("{}", v); }
        //[&](auto) { return "UNKNOWN"s; }
    }, value);
    // clang-format on
}

} // namespace Lightweight
