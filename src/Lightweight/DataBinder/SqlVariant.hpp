// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../DataBinder/UnicodeConverter.hpp"
#include "../SqlLogger.hpp"
#include "Core.hpp"
#include "Primitives.hpp"
#include "SqlBinary.hpp"
#include "SqlDate.hpp"
#include "SqlDateTime.hpp"
#include "SqlDynamicBinary.hpp"
#include "SqlDynamicNumeric.hpp"
#include "SqlFixedString.hpp"
#include "SqlGuid.hpp"
#include "SqlNullValue.hpp"
#include "SqlNumeric.hpp"
#include "SqlText.hpp"
#include "SqlTime.hpp"
#include "StdString.hpp"
#include "StdStringView.hpp"

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "../Driver/Sqlite3/Statement.hpp"
#endif

#include <concepts>
#include <format>
#include <optional>
#include <print>
#include <string>
#include <utility>
#include <variant>

namespace Lightweight
{

namespace detail
{
    template <class... Ts>
    struct overloaded: Ts... // NOLINT(readability-identifier-naming)
    {
        using Ts::operator()...;
    };

    template <class... Ts>
    overloaded(Ts...) -> overloaded<Ts...>;

} // namespace detail

/// @brief Represents a value that can be any of the supported SQL data types.
///
/// Use this class with care. Always prefer native types when possible, in order to avoid any unnecessary overhead.
///
/// @ingroup DataTypes
struct SqlVariant
{
    /// @brief The inner type of the variant.
    ///
    /// This type is a variant of all the supported SQL data types.
    using InnerType = std::variant<SqlNullType,
                                   SqlGuid,
                                   bool,
                                   int8_t,
                                   short,
                                   unsigned short,
                                   int,
                                   unsigned int,
                                   long long,
                                   unsigned long long,
                                   float,
                                   double,
                                   std::string,
                                   std::string_view,
                                   std::u16string,
                                   std::u16string_view,
                                   SqlText,
                                   SqlBinary,
                                   SqlDynamicNumeric,
                                   SqlDate,
                                   SqlTime,
                                   SqlDateTime>;

    /// The variant value.
    InnerType value;

    /// @brief Whether @ref value is a `std::string` that was read from a Unicode column, and so is UTF-8.
    ///
    /// Such text is written back as UTF-16. Any other narrow text is in the encoding the connection prescribes, which on
    /// Windows is the code page of the process for SQL Server. Reading a column sets this and assigning a new value to
    /// the variant clears it; code that changes @ref value itself has to keep it right.
    bool isUtf8Text { false };

    /// @brief Default construct a new SqlVariant.
    SqlVariant() = default;
    /// @brief Copy construct a new SqlVariant from another.
    SqlVariant(SqlVariant const&) = default;
    /// @brief Move construct a new SqlVariant from another.
    SqlVariant(SqlVariant&&) noexcept = default;
    /// @brief Copy assign a new SqlVariant from another.
    SqlVariant& operator=(SqlVariant const&) = default;
    /// @brief Move assign a new SqlVariant from another.
    SqlVariant& operator=(SqlVariant&&) noexcept = default;
    /// @brief Destructor for SqlVariant.
    ~SqlVariant() = default;

    /// @brief Copy constructor of a SqlVariant from one of the supported types.
    LIGHTWEIGHT_FORCE_INLINE SqlVariant(InnerType const& other):
        value(other)
    {
    }

    /// @brief Move constructor of a SqlVariant from one of the supported types.
    LIGHTWEIGHT_FORCE_INLINE SqlVariant(InnerType&& other) noexcept:
        value(std::move(other))
    {
    }

    /// @brief The length of the text in a character array: up to the first NUL, or all of it without one.
    /// @param text The array.
    /// @return The number of characters.
    template <typename Char, std::size_t TextSize>
    [[nodiscard]] static constexpr std::size_t LengthOfArray(Char const (&text)[TextSize]) noexcept
    {
        return (std::min) (std::basic_string_view<Char> { text, TextSize }.find(Char {}), TextSize);
    }

    /// @brief Construct a new SqlVariant from a SqlFixedString.
    template <std::size_t N, typename T = char, SqlFixedStringMode Mode>
    constexpr LIGHTWEIGHT_FORCE_INLINE SqlVariant(SqlFixedString<N, T, Mode> const& other):
        value { std::string { other.data(), other.size() } }
    {
    }

    /// @brief Construct a new SqlVariant from a SqlDynamicBinary, holding a copy of its bytes as
    /// @ref SqlBinary. This is what lets a binary column be compared in a query builder's WHERE
    /// clause, which binds its values as SqlVariant.
    template <std::size_t N>
    LIGHTWEIGHT_FORCE_INLINE SqlVariant(SqlDynamicBinary<N> const& other):
        value { SqlBinary(other.data(), other.data() + other.size()) }
    {
    }

    /// @brief Construct a new SqlVariant from a SqlNumeric, holding its exact decimal value as @ref SqlDynamicNumeric.
    ///
    /// The few 19-digit values whose digits exceed a 64-bit integer are held as their decimal text.
    /// @param other The number.
    template <std::size_t Precision, std::size_t Scale>
    LIGHTWEIGHT_FORCE_INLINE SqlVariant(SqlNumeric<Precision, Scale> const& other):
        value { ExactNumeric(other) }
    {
    }

    /// @brief Constructor of a SqlVariant from a char array, whose text ends at the first NUL.
    template <std::size_t TextSize>
    constexpr LIGHTWEIGHT_FORCE_INLINE SqlVariant(char const (&text)[TextSize]):
        value { std::string_view { text, LengthOfArray(text) } }
    {
    }

    /// @brief Constructor of a SqlVariant from a char16_t array, whose text ends at the first NUL.
    template <std::size_t TextSize>
    constexpr LIGHTWEIGHT_FORCE_INLINE SqlVariant(char16_t const (&text)[TextSize]):
        value { std::u16string_view { text, LengthOfArray(text) } }
    {
    }

    /// @brief Construct a new SqlVariant from a single character, held as text of that one character.
    ///
    /// A character is text to the database (@c CHAR(1)); without this overload it would convert to one of the
    /// integer alternatives and be written as its code.
    /// @param character The character.
    template <typename T>
        requires(std::same_as<T, char> || std::same_as<T, char8_t>)
    LIGHTWEIGHT_FORCE_INLINE SqlVariant(T character):
        value { std::string(1, static_cast<char>(character)) }
    {
    }

    /// @brief Copy constructor of a SqlVariant from an optional of one of the supported types.
    template <typename T>
    LIGHTWEIGHT_FORCE_INLINE SqlVariant(std::optional<T> const& other):
        SqlVariant(other ? SqlVariant { *other } : SqlVariant {})
    {
    }

    /// @brief Assigns a single character, held as text of that one character (see the constructor).
    /// @param character The character.
    /// @return This variant.
    template <typename T>
        requires(std::same_as<T, char> || std::same_as<T, char8_t>)
    LIGHTWEIGHT_FORCE_INLINE SqlVariant& operator=(T character)
    {
        value = std::string(1, static_cast<char>(character));
        isUtf8Text = false;
        return *this;
    }

    /// @brief Assignment operator of a SqlVariant from one of the supported types.
    LIGHTWEIGHT_FORCE_INLINE SqlVariant& operator=(InnerType const& other)
    {
        value = other;
        isUtf8Text = false;
        return *this;
    }

    /// @brief Assignment operator of a SqlVariant from one of the supported types.
    LIGHTWEIGHT_FORCE_INLINE SqlVariant& operator=(InnerType&& other) noexcept
    {
        value = std::move(other);
        isUtf8Text = false;
        return *this;
    }

    /// @brief Construct from an string-like object that implements an SqlViewHelper<>.
    template <detail::HasSqlViewHelper StringViewLike>
    LIGHTWEIGHT_FORCE_INLINE explicit SqlVariant(StringViewLike const* newValue):
        value { detail::SqlViewHelper<std::remove_cv_t<decltype(*newValue)>>::View(*newValue) }
    {
    }

    /// @brief Assign from an string-like object that implements an SqlViewHelper<>.
    template <detail::HasSqlViewHelper StringViewLike>
    LIGHTWEIGHT_FORCE_INLINE SqlVariant& operator=(StringViewLike const* newValue) noexcept
    {
        value = std::string_view(newValue->GetString(), newValue->GetLength());
        isUtf8Text = false;
        return *this;
    }

    /// @brief The alternative that holds a @ref SqlNumeric exactly.
    /// @param number The number.
    /// @return A @ref SqlDynamicNumeric, or the decimal text when its digits exceed 64 bits.
    template <std::size_t Precision, std::size_t Scale>
    [[nodiscard]] static InnerType ExactNumeric(SqlNumeric<Precision, Scale> const& number)
    {
        auto const unscaled = number.ToUnscaledValue();
        auto const narrowed = static_cast<std::int64_t>(unscaled);
        if (static_cast<Int128>(narrowed) != unscaled)
            return number.ToString();
        return SqlDynamicNumeric { .unscaledValue = narrowed,
                                   .precision = static_cast<std::uint8_t>(Precision),
                                   .scale = static_cast<std::uint8_t>(Scale) };
    }

    /// @brief Check if the value is NULL.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE bool IsNull() const noexcept
    {
        return std::holds_alternative<SqlNullType>(value);
    }

    /// @brief Check if the value is of the specified type.
    template <typename T>
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE bool Is() const noexcept
    {
        return std::holds_alternative<T>(value);
    }

    /// @brief Retrieve the value as the specified type.
    ///
    /// @note A DECIMAL/NUMERIC column fills the @ref SqlDynamicNumeric alternative and a binary
    ///       column fills @ref SqlBinary. Asking for a floating-point or `std::string` @p T converts
    ///       from those and therefore yields a value rather than a reference. Use
    ///       @ref TryGetNumeric when the exact decimal matters.
    /// @throws std::bad_variant_access The variant holds neither @p T nor one of the alternatives
    ///         converted above. Use the `TryGet*` accessors to probe instead.
    template <typename T>
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE decltype(auto) Get()
    {
        if constexpr (IsSpecializationOf<std::optional, T>)
        {
            if (IsNull())
                return T { std::nullopt };
            else
                return T { std::get<typename T::value_type>(value) };
        }
        else if constexpr (std::is_floating_point_v<T>)
        {
            if (auto const* numeric = std::get_if<SqlDynamicNumeric>(&value))
                return static_cast<T>(numeric->ToDouble());
            return static_cast<T>(std::get<T>(value));
        }
        else if constexpr (std::is_same_v<T, std::string>)
        {
            if (auto const* binary = std::get_if<SqlBinary>(&value))
                return std::string(reinterpret_cast<char const*>(binary->data()), binary->size());
            if (auto const* numeric = std::get_if<SqlDynamicNumeric>(&value))
                return numeric->ToString();
            return std::string(std::get<std::string>(value));
        }
        else
            return std::get<T>(value);
    }

    /// @brief Retrieve the value as the specified type, or return the default value if the value is NULL.
    ///
    /// @note A DECIMAL/NUMERIC column fills the @ref SqlDynamicNumeric alternative and a binary column
    ///       fills @ref SqlBinary. Both are converted here when a floating-point or string @p T is
    ///       asked for, so callers written against the arithmetic/string alternatives keep working.
    ///       Reach for @ref TryGetNumeric when the exact decimal matters.
    template <typename T>
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE T ValueOr(T&& defaultValue) const noexcept
    {
        if constexpr (std::is_integral_v<T>)
            return TryGetIntegral<T>().value_or(std::forward<T>(defaultValue));

        if (IsNull())
            return std::forward<T>(defaultValue);

        if constexpr (std::is_floating_point_v<T>)
        {
            if (auto const* numeric = std::get_if<SqlDynamicNumeric>(&value))
                return static_cast<T>(numeric->ToDouble());
        }
        else if constexpr (std::is_same_v<std::remove_cvref_t<T>, std::string>)
        {
            if (auto const* binary = std::get_if<SqlBinary>(&value))
                return T(reinterpret_cast<char const*>(binary->data()), binary->size());
            if (auto const* numeric = std::get_if<SqlDynamicNumeric>(&value))
                return T(numeric->ToString());
        }

        // Asking for an alternative the variant does not hold would throw through this noexcept
        // function and abort. Returning the caller's default keeps the contract the signature
        // advertises: a value, or the fallback.
        if (auto const* held = std::get_if<std::remove_cvref_t<T>>(&value))
            return *held;

        return std::forward<T>(defaultValue);
    }

    // clang-format off
    /// @brief Retrieve the bool from the variant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<bool> TryGetBool() const noexcept { return TryGetIntegral<bool>(); }
    /// @brief Retrieve the int8_t from the variant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<int8_t> TryGetInt8() const noexcept { return TryGetIntegral<int8_t>(); }
    /// @brief Retrieve the unsigned short from the variant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<short> TryGetShort() const noexcept { return TryGetIntegral<short>(); }
    /// @brief Retrieve the unsigned short from the variant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<unsigned short> TryGetUShort() const noexcept { return TryGetIntegral<unsigned short>(); }
    /// @brief Retrieve the int from the variant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<int> TryGetInt() const noexcept { return TryGetIntegral<int>(); }
    /// @brief Retrieve the unsigned int from the variant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<unsigned int> TryGetUInt() const noexcept { return TryGetIntegral<unsigned int>(); }
    /// @brief Retrieve the long long from the variant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<long long> TryGetLongLong() const noexcept { return TryGetIntegral<long long>(); }
    /// @brief Retrieve the unsigned long long from the variant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<unsigned long long> TryGetULongLong() const noexcept { return TryGetIntegral<unsigned long long>(); }
    // clang-format on

  private:
    /// @brief Converts the integer @p source, or gives `std::nullopt` when @p ResultType cannot hold it.
    template <typename ResultType, typename SourceType>
    [[nodiscard]] static constexpr std::optional<ResultType> FittingIntegral(SourceType source) noexcept
    {
        if constexpr (std::same_as<ResultType, bool>)
            return source != SourceType {};
        else if constexpr (std::same_as<SourceType, bool>)
            return static_cast<ResultType>(source);
        else
        {
            if (!std::in_range<ResultType>(source))
                return std::nullopt;
            return static_cast<ResultType>(source);
        }
    }

    /// @brief template that is used to get integral types.
    ///
    /// Returns `std::nullopt` when the variant is NULL, when it holds a non-integral alternative — the
    /// function is `noexcept`, so it must not propagate `bad_variant_access` — and when the value does not
    /// fit into @p ResultType. As a `bool`, every value but zero is `true`.
    template <typename ResultType>
    [[nodiscard]] std::optional<ResultType> TryGetIntegral() const noexcept
    {
        if (IsNull())
            return std::nullopt;

        // clang-format off
        return std::visit(detail::overloaded {
            []<typename T>(T v) -> std::optional<ResultType> requires(std::is_integral_v<T>) { return FittingIntegral<ResultType>(v); },
            // A DECIMAL(p, 0) column carries no fractional part, so it still reads as an integer —
            // which is how this accessor behaved before such columns gained their own alternative.
            [](SqlDynamicNumeric const& v) -> std::optional<ResultType> {
                if (v.scale != 0)
                    return std::nullopt;
                return FittingIntegral<ResultType>(v.unscaledValue);
            },
            [](auto) -> std::optional<ResultType> { return std::nullopt; } // NOLINT(performance-unnecessary-value-param)
        }, value);
        // clang-format on
    }

  public:
    /// @brief Retrieves a string view from the variant, or `std::nullopt` if the variant is NULL
    /// or holds a non-string alternative. The function is `noexcept`, so it must not propagate
    /// `bad_variant_access`.
    [[nodiscard]] std::optional<std::string_view> TryGetStringView() const noexcept
    {
        if (IsNull())
            return std::nullopt;

        using Result = std::optional<std::string_view>;
        // clang-format off
        return std::visit(detail::overloaded {
            [](std::string_view v) -> Result { return v; },
            [](std::string const& v) -> Result { return std::string_view(v.data(), v.size()); },
            [](SqlText const& v) -> Result { return std::string_view(v.value.data(), v.value.size()); },
            // A binary column used to land on std::string and so was reachable here; keep it so.
            // The view is over the variant's own storage, exactly as for the string alternatives.
            [](SqlBinary const& v) -> Result { return std::string_view(reinterpret_cast<char const*>(v.data()), v.size()); },
            [](auto const&) -> Result { return std::nullopt; }
        }, value);
        // clang-format on
    }

    /// @brief Retrieves a UTF-16 string view from the variant, or `std::nullopt` if the variant
    /// is NULL or holds a non-string alternative. The function is `noexcept`, so it must not
    /// propagate `bad_variant_access`.
    [[nodiscard]] std::optional<std::u16string_view> TryGetUtf16StringView() const noexcept
    {
        if (IsNull())
            return std::nullopt;

        using Result = std::optional<std::u16string_view>;
        // clang-format off
        return std::visit(detail::overloaded {
            [](std::u16string_view v) -> Result { return v; },
            [](std::u16string const& v) -> Result { return std::u16string_view(v.data(), v.size()); },
            [](auto const&) -> Result { return std::nullopt; }
        }, value);
        // clang-format on
    }

    /// @brief function to get SqlDate from SqlVariant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<SqlDate> TryGetDate() const
    {
        if (IsNull())
            return std::nullopt;

        if (auto const* date = std::get_if<SqlDate>(&value))
            return *date;

        if (auto const* datetime = std::get_if<SqlDateTime>(&value))
        {
            return SqlDate { std::chrono::year(datetime->sqlValue.year),
                             std::chrono::month(datetime->sqlValue.month),
                             std::chrono::day(datetime->sqlValue.day) };
        }

        throw std::bad_variant_access();
    }

    /// @brief Equality comparison operator.
    ///
    /// NULL equals only NULL. Values of the same alternative are compared directly, others by their text
    /// (see @ref ToString), so that `1` read from one column equals `1` read from a wider one.
    [[nodiscard]] bool operator==(SqlVariant const& other) const noexcept
    {
        if (IsNull() || other.IsNull())
            return IsNull() && other.IsNull();
        if (value.index() == other.value.index())
            return value == other.value;
        return ToString() == other.ToString();
    }

    /// @brief Inequality comparison operator.
    [[nodiscard]] bool operator!=(SqlVariant const& other) const noexcept
    {
        return !(*this == other);
    }

    /// @brief function to get SqlTime from SqlVariant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<SqlTime> TryGetTime() const
    {
        if (IsNull())
            return std::nullopt;

        if (auto const* time = std::get_if<SqlTime>(&value))
            return *time;

        if (auto const* datetime = std::get_if<SqlDateTime>(&value))
            return datetime->Time();

        throw std::bad_variant_access();
    }

    /// @brief function to get SqlDateTime from SqlVariant or std::nullopt
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<SqlDateTime> TryGetDateTime() const
    {
        if (IsNull())
            return std::nullopt;

        if (auto const* dateTime = std::get_if<SqlDateTime>(&value))
            return *dateTime;

        throw std::bad_variant_access();
    }

    /// @brief Retrieve the GUID from the variant or std::nullopt if the value is NULL.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<SqlGuid> TryGetGuid() const
    {
        if (IsNull())
            return std::nullopt;

        if (auto const* guid = std::get_if<SqlGuid>(&value))
            return *guid;

        throw std::bad_variant_access();
    }

    /// @brief Retrieve the exact fixed-point decimal from the variant, or std::nullopt if NULL.
    ///
    /// DECIMAL and NUMERIC columns land on this alternative, keeping every digit the column declares.
    /// Use @ref SqlDynamicNumeric::ToDouble only where an approximation is acceptable.
    ///
    /// @throws std::bad_variant_access The value is neither NULL nor a fixed-point decimal.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<SqlDynamicNumeric> TryGetNumeric() const
    {
        if (IsNull())
            return std::nullopt;

        if (auto const* numeric = std::get_if<SqlDynamicNumeric>(&value))
            return *numeric;

        throw std::bad_variant_access();
    }

    /// @brief Retrieve the binary payload from the variant, or std::nullopt if the value is NULL.
    ///
    /// BINARY, VARBINARY and LONGVARBINARY columns land on this alternative, which keeps the bytes
    /// distinguishable from text so they bind back as `SQL_C_BINARY`.
    ///
    /// @throws std::bad_variant_access The value is neither NULL nor binary.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<SqlBinary> TryGetBinary() const
    {
        if (IsNull())
            return std::nullopt;

        if (auto const* binary = std::get_if<SqlBinary>(&value))
            return *binary;

        throw std::bad_variant_access();
    }

    /// @brief Create string representation of the variant. Can be used for debug purposes
    ///
    /// Dates and times are written as their own formatters write them (`2024-01-02`, `03:04:05.000006`,
    /// `2024-01-02T03:04:05.006`), NULL as `NULL`.
    [[nodiscard]] LIGHTWEIGHT_API std::string ToString() const;
};

/// @brief Represents a row of data from the database using SqlVariant as the column data type.
using SqlVariantRow = std::vector<SqlVariant>;

template <>
struct LIGHTWEIGHT_API SqlDataBinder<SqlVariant>
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                    SqlColumnIndex column,
                                    SqlVariant const& variantValue,
                                    SqlDataBinderCallback& cb) noexcept;
#endif

    /// The year of the variant's date or timestamp if it cannot be written (see detail::IsWritableYear()).
    /// @param variantValue The value to write.
    /// @return Its year if the value is refused, otherwise @c std::nullopt (also for any other alternative).
    [[nodiscard]] static constexpr std::optional<std::int16_t> UnwritableYear(SqlVariant const& variantValue) noexcept
    {
        return std::visit(
            []<typename T>(T const& value) -> std::optional<std::int16_t> {
                if constexpr (SqlBinderChecksYear<T>)
                    return SqlDataBinder<T>::UnwritableYear(value);
                else
                    return std::nullopt;
            },
            variantValue.value);
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Reads the column into the alternative its SQL type maps to.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value, or @c SqlNullValue for NULL.
    /// @param indicator The column's length/indicator.
    /// @param cb The binder callback.
    /// @return The driver's result, or @c Error for a type it cannot represent.
    /// @throws SqlException What the alternative's binder throws: a column the driver reports as @c SQL_GUID
    ///         is read through @c SqlDataBinder<SqlGuid>::GetColumn, which fails with 22018 for text that is not
    ///         a GUID. The SQLite driver reports a GUID column as text (@c SQL_VARCHAR) instead: it reads as a
    ///         @c SqlGuid where the text is one, and as that text (@c std::string) otherwise, without failing.
    /// @note On SQLite a cell may hold a value that is not of its column's type (text in an INTEGER column).
    ///       The driver reports such a cell as NULL when it is read as the column's type, so this read
    ///       reads it again as text. A block-prefetched result set cannot read a cell again: a raw
    ///       @c GetColumn<SqlVariant>() on a SQLite result set that was already block-prefetched reads
    ///       such a cell as NULL. @c SqlVariantRowCursor (and @c DataMapper::Query<SqlVariantRow>(), which reads
    ///       through it) and @c ExecuteDirectScalar<SqlVariant>() keep their
    ///       result set on the per-row path and read it as text; so does a connection with
    ///       @c SetDefaultPrefetchDepth(1). This is a known limit, see docs/data-binder.md.
    static SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                               SqlColumnIndex column,
                               SqlVariant* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb);
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the held alternative through its own binder. Text and bytes are bound by reference to the variant's
    /// own storage: @p variantValue must stay alive and unchanged as long as the binding is executed.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param variantValue The value.
    /// @param cb Handed on to the alternative's binder.
    /// @return What the alternative's binder returns.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    SqlVariant const& variantValue,
                                    SqlDataBinderCallback& cb) noexcept;

    /// Registers the reader of @p column on the variant itself, filling @p result on every fetch (see
    /// @ref GetColumn). No post-process callback is involved, so a bound-once variant is correct on every row.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @param cb Unused.
    /// @return The result of the registration; @c Error with @c HY009 when @p result is null.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  SqlVariant* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& cb) noexcept;

    /// Reads column @p column of the current row into the alternative the ODBC overload picks for the column's
    /// type (@c Driver::Sqlite3::ColumnType: the declared type, else the storage class of the value), through
    /// that alternative's binder. A value whose storage class contradicts the declared type (text or a real in an
    /// INTEGER column, a blob in a VARCHAR one) reads by its storage class instead, and an integer too wide for a
    /// TINYINT, SMALLINT or INTEGER column as @c long @c long, so no value is silently changed. A NULL value reads
    /// as @c SqlNullValue whatever the type, text that parses as a GUID as @c SqlGuid, and text in a date, time or
    /// timestamp column that is not one as the @c std::string it is. A failed read leaves @p result unchanged.
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the value.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @param cb Handed on to the alternative's binder.
    /// @return What the alternative's binder returns; @c Error when the column's type cannot be determined.
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               SqlVariant* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb);
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(SqlVariant const& value) noexcept
    {
        return value.ToString();
    }
};

} // namespace Lightweight

template <>
struct std::formatter<Lightweight::SqlVariant>: formatter<string>
{
    auto format(Lightweight::SqlVariant const& value, format_context& ctx) const -> format_context::iterator
    {
        return std::formatter<string>::format(value.ToString(), ctx);
    }
};
