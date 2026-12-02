// SPDX-License-Identifier: Apache-2.0

#pragma once

/// @file
/// The shared code of the SQLite3 driver's text and binary binders: binding a string of any code-unit width,
/// reading a column into a string or byte container, and the post-retrieval trimming of fixed-capacity strings.
/// Empty unless the SQLite3 driver is built.

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

    #include "../Driver/Sqlite3/Statement.hpp"
    #include "Core.hpp"
    #include "UnicodeConverter.hpp"

    #include <algorithm>
    #include <concepts>
    #include <cstddef>
    #include <cstring>
    #include <memory>
    #include <optional>
    #include <span>
    #include <string>
    #include <string_view>
    #include <type_traits>
    #include <utility>

namespace Lightweight::detail
{

/// @brief The code-unit type of the string type @p StringType, as its @c SqlBasicStringOperations hands it out.
template <typename StringType>
using Sqlite3CodeUnitOf =
    std::remove_cvref_t<decltype(*SqlBasicStringOperations<StringType>::Data(std::declval<StringType*>()))>;

/// @brief The message of a binder that ran out of memory converting a value.
inline constexpr auto Sqlite3OutOfMemory = std::string_view { "out of memory converting the value" };

/// @brief Views @p size one-byte code units at @p data as UTF-8 text.
/// @param data The first code unit; may be null when @p size is 0.
/// @param size The number of code units.
/// @return The view.
template <typename CharT>
    requires(sizeof(CharT) == 1)
[[nodiscard]] inline std::string_view Sqlite3Utf8View(CharT const* data, std::size_t size) noexcept
{
    if constexpr (std::same_as<CharT, char>)
        return { data, size };
    else
        return { reinterpret_cast<char const*>(data), size };
}

/// @brief Views @p size two-byte code units at @p data as UTF-16 text.
/// @param data The first code unit; may be null when @p size is 0.
/// @param size The number of code units.
/// @return The view.
template <typename CharT>
    requires(sizeof(CharT) == 2)
[[nodiscard]] inline std::u16string_view Sqlite3Utf16View(CharT const* data, std::size_t size) noexcept
{
    if constexpr (std::same_as<CharT, char16_t>)
        return { data, size };
    else
        return { reinterpret_cast<char16_t const*>(data), size };
}

/// @brief Views @p size four-byte code units at @p data as UTF-32 text.
/// @param data The first code unit; may be null when @p size is 0.
/// @param size The number of code units.
/// @return The view.
template <typename CharT>
    requires(sizeof(CharT) == 4)
[[nodiscard]] inline std::u32string_view Sqlite3Utf32View(CharT const* data, std::size_t size) noexcept
{
    if constexpr (std::same_as<CharT, char32_t>)
        return { data, size };
    else
        return { reinterpret_cast<char32_t const*>(data), size };
}

/// @brief Tells whether @p text is well-formed UTF-16: every high surrogate is followed by a low one, and every low
/// surrogate follows a high one.
/// @param text The text.
/// @return Whether no surrogate is unpaired.
[[nodiscard]] constexpr bool Sqlite3IsWellFormedUtf16(std::u16string_view text) noexcept
{
    auto expectLow = false;
    for (auto const unit: text)
    {
        auto const isHigh = unit >= 0xD800 && unit <= 0xDBFF;
        auto const isLow = unit >= 0xDC00 && unit <= 0xDFFF;
        if (expectLow != isLow)
            return false;
        expectLow = isHigh;
    }
    return !expectLow;
}

static_assert(Sqlite3IsWellFormedUtf16(u"") && Sqlite3IsWellFormedUtf16(u"a\xD83D\xDE00z"));
static_assert(!Sqlite3IsWellFormedUtf16(u"a\xD800") && !Sqlite3IsWellFormedUtf16(u"\xDC00z"));
static_assert(!Sqlite3IsWellFormedUtf16(u"\xD800\xD800\xDC00"));

/// @brief Binds the UTF-8 text @p convert returns as text parameter @p column; the converted text lives on the heap,
/// handed to @p cb (@c SqlDataBinderCallback::KeepInputParameterAlive), so it neither moves nor dies while the
/// parameter is bound to it.
/// @param stmt The statement.
/// @param column The 1-based parameter index.
/// @param convert Returns the text as a @c std::u8string; may throw.
/// @param cb Keeps the converted text alive as long as the parameter is bound to it.
/// @return The result of the bind; @c Error @c HY001 when the conversion ran out of memory.
template <typename Convert>
[[nodiscard]] SqlResult Sqlite3BindConvertedText(Driver::Sqlite3::Statement& stmt,
                                                 SqlColumnIndex column,
                                                 Convert const& convert,
                                                 SqlDataBinderCallback& cb) noexcept
{
    try
    {
        auto utf8 = std::make_shared<std::u8string const>(convert());
        auto const text = Sqlite3Utf8View(utf8->data(), utf8->size());
        return detail::KeepAliveIfBound(cb, column, std::move(utf8), Driver::Sqlite3::BindText(stmt, column, text));
    }
    catch (...)
    {
        return Driver::Sqlite3::Fail(stmt, "HY001", Sqlite3OutOfMemory);
    }
}

/// @brief Binds @p size code units at @p data as text parameter @p column, with its explicit length (an
/// embedded NUL is data).
///
/// One-byte code units, and two-byte code units that are well-formed UTF-16, are bound zero-copy, through
/// @c BindText and @c BindText16: on a statement without result columns the driver references them for as long as
/// the binding is executed, so they must stay alive and unchanged until then (the caller's value, as for ODBC); a
/// statement with result columns copies them. Four-byte code units (UTF-32), and UTF-16 holding an unpaired
/// surrogate, are converted to UTF-8 by the library's own converter (@ref Sqlite3BindConvertedText), which makes each
/// unpaired surrogate one U+FFFD: so a text stores the same bytes whether it was bound as UTF-16 or as UTF-32, and not what
/// SQLite's own UTF-16 translation would make of an unpaired surrogate.
///
/// @param stmt The statement.
/// @param column The 1-based parameter index.
/// @param data The first code unit; may be null when @p size is 0.
/// @param size The number of code units.
/// @param cb Keeps a converted text alive as long as the parameter's binding.
/// @return The result of the bind; @c Error @c HY001 when the conversion ran out of memory.
template <typename CharT>
[[nodiscard]] SqlResult Sqlite3BindString(Driver::Sqlite3::Statement& stmt,
                                          SqlColumnIndex column,
                                          CharT const* data,
                                          std::size_t size,
                                          SqlDataBinderCallback& cb) noexcept
{
    if constexpr (sizeof(CharT) == 1)
        return Driver::Sqlite3::BindText(stmt, column, Sqlite3Utf8View(data, size));
    else if constexpr (sizeof(CharT) == 2)
    {
        auto const utf16 = Sqlite3Utf16View(data, size);
        if (Sqlite3IsWellFormedUtf16(utf16)) [[likely]]
            return Driver::Sqlite3::BindText16(stmt, column, utf16);
        return Sqlite3BindConvertedText(stmt, column, [utf16] { return ToUtf8(utf16); }, cb);
    }
    else
    {
        static_assert(sizeof(CharT) == 4, "a string binder's code unit is 1, 2 or 4 bytes wide");
        return Sqlite3BindConvertedText(stmt, column, [data, size] { return ToUtf8(Sqlite3Utf32View(data, size)); }, cb);
    }
}

/// @brief Binds @p bytes as blob parameter @p column, zero-copy (referenced as by @ref Sqlite3BindString).
/// @param stmt The statement.
/// @param column The 1-based parameter index.
/// @param bytes The bytes; empty binds an empty blob, never NULL.
/// @return The result of the bind.
template <typename ByteT>
    requires(sizeof(ByteT) == 1)
[[nodiscard]] SqlResult Sqlite3BindBytes(Driver::Sqlite3::Statement& stmt,
                                         SqlColumnIndex column,
                                         std::span<ByteT const> bytes) noexcept
{
    return Driver::Sqlite3::BindBlob(stmt, column, std::as_bytes(bytes));
}

/// @brief Whether a successful read left @p indicator at NULL (a null @p indicator means the value was not NULL,
/// as the driver's read fails on a NULL value without one).
/// @param indicator The indicator of the read.
/// @return Whether the value read was NULL.
[[nodiscard]] inline bool Sqlite3ReadNull(SqlIndicator const* indicator) noexcept
{
    return indicator != nullptr && *indicator == SqlNullData;
}

/// @brief Applies the post-retrieval rule of a fixed-capacity string (@c SqlFixedString), as the ODBC binders'
/// @c PostProcessOutputColumn does: @c FIXED_SIZE_RIGHT_TRIMMED strips trailing ASCII whitespace and NUL
/// characters, every other mode strips trailing NUL characters. Nothing for any other string type.
/// @param result The string read, already truncated to its capacity.
template <typename StringType>
void Sqlite3PostProcessFixedString(StringType* result) noexcept
{
    if constexpr (requires { StringType::PostRetrieveOperation; })
    {
        using Traits = SqlBasicStringOperations<StringType>;
        using CharType = Sqlite3CodeUnitOf<StringType>;
        using Mode = std::remove_cvref_t<decltype(StringType::PostRetrieveOperation)>;
        constexpr auto TrimWhitespace = StringType::PostRetrieveOperation == Mode::FIXED_SIZE_RIGHT_TRIMMED;
        auto const strippable = [](CharType c) noexcept {
            if constexpr (TrimWhitespace)
                return c == CharType(' ') || c == CharType('\t') || c == CharType('\n') || c == CharType('\r')
                       || c == CharType('\v') || c == CharType('\f') || c == CharType('\0');
            else
                return c == CharType('\0');
        };
        auto const* const data = Traits::Data(result);
        std::size_t size = Traits::Size(result);
        while (size > 0 && strippable(data[size - 1]))
            --size;
        Traits::Resize(result, static_cast<SqlIndicator>(size));
    }
}

/// @brief Makes room for @p count code units in a growable string before it is resized, so that an allocation
/// failure is reported instead of escaping from a @c noexcept resize (the string traits' @c Resize is @c noexcept).
/// Nothing for a fixed-capacity string, which never allocates; capacity already there is kept.
/// @param result The string.
/// @param count The number of code units it is about to hold.
/// @return Whether the room is there; @c false when the allocation failed.
template <typename StringType>
[[nodiscard]] bool Sqlite3ReserveFor(StringType* result, std::size_t count) noexcept
{
    try
    {
        if constexpr (requires { StringType::Capacity; })
            return true;
        else if constexpr (requires { result->value.reserve(count); }) // SqlText
            result->value.reserve(count);
        else if constexpr (requires { result->reserve(count); })
            result->reserve(count);
        return true;
    }
    catch (...)
    {
        return false;
    }
}

/// @brief Replaces the contents of @p result with @p count code units at @p source, of the same width.
///
/// The string is resized to @p count, which a fixed-capacity string clamps to its capacity (so the value is
/// truncated to it, as on ODBC); a growable string keeps its storage when it is large enough.
///
/// @param result The string.
/// @param source The code units; valid for the call only.
/// @param count The number of code units.
/// @return Whether it worked; @c false when the string could not grow (it is then unchanged).
template <typename StringType, typename SourceChar>
[[nodiscard]] bool Sqlite3AssignCodeUnits(StringType* result, SourceChar const* source, std::size_t count) noexcept
{
    using Traits = SqlBasicStringOperations<StringType>;
    static_assert(sizeof(Sqlite3CodeUnitOf<StringType>) == sizeof(SourceChar));
    if (!Sqlite3ReserveFor(result, count))
        return false;
    Traits::Resize(result, static_cast<SqlIndicator>(count));
    auto const copied = (std::min<std::size_t>) (Traits::Size(result), count);
    if (copied > 0)
        std::memcpy(Traits::Data(result), source, copied * sizeof(SourceChar));
    return true;
}

/// @brief Replaces the contents of the wide string @p result with the ASCII text @p ascii, one code unit per byte.
///
/// What decoding it would give, without the decoded copy: the common case of a wide read. Sized and truncated as
/// @ref Sqlite3AssignCodeUnits.
///
/// @param result The string.
/// @param ascii The text; every byte below 0x80.
/// @return Whether it worked; @c false when the string could not grow (it is then unchanged).
template <typename StringType>
[[nodiscard]] bool Sqlite3AssignWidenedAscii(StringType* result, std::string_view ascii) noexcept
{
    using Traits = SqlBasicStringOperations<StringType>;
    using CharType = Sqlite3CodeUnitOf<StringType>;
    if (!Sqlite3ReserveFor(result, ascii.size()))
        return false;
    Traits::Resize(result, static_cast<SqlIndicator>(ascii.size()));
    auto const widened = ascii.substr(0, (std::min<std::size_t>) (Traits::Size(result), ascii.size()));
    std::ranges::transform(widened, Traits::Data(result), [](char c) { return static_cast<CharType>(c); });
    return true;
}

/// @brief Converts @p value (a code point, or an ASCII character) to the code-unit type @p CharType of a string.
/// @param value The code point or character; representable in @p CharType.
/// @return The code unit.
template <typename CharType, typename Source>
[[nodiscard]] constexpr CharType Sqlite3CodeUnit(Source value) noexcept
{
    if constexpr (std::same_as<CharType, Source>)
        return value;
    else
        return static_cast<CharType>(value);
}

/// @brief Reads the blob in column @p column of the current row into the string @p result as the SQL literal
/// @c X'<hex digits>' (upper case), the text the ODBC SQLite driver hands out for a blob read as text (kept for
/// parity with it); a fixed-capacity string gets the literal cut to its capacity, as on ODBC.
/// @param stmt The statement.
/// @param column The 1-based column index.
/// @param result Receives the literal, truncated to a fixed capacity.
/// @param indicator Receives the byte length of the literal in the string's code units.
/// @return The result of the driver's read, unchanged; @c Error @c HY001 when the string could not grow.
template <typename StringType>
[[nodiscard]] SqlResult Sqlite3ReadBlobAsLiteral(Driver::Sqlite3::Statement& stmt,
                                                 SqlColumnIndex column,
                                                 StringType* result,
                                                 SqlIndicator* indicator) noexcept
{
    using Traits = SqlBasicStringOperations<StringType>;
    using CharType = Sqlite3CodeUnitOf<StringType>;
    constexpr auto HexDigits = std::string_view { "0123456789ABCDEF" };
    auto bytes = std::span<std::byte const> {};
    auto const read = Driver::Sqlite3::ReadBlob(stmt, column, bytes, indicator);
    if (!Succeeded(read))
        return read;
    auto const length = 3 + (2 * bytes.size());
    if (!Sqlite3ReserveFor(result, length))
        return Driver::Sqlite3::Fail(stmt, "HY001", Sqlite3OutOfMemory);
    Traits::Resize(result, static_cast<SqlIndicator>(length));
    auto* const target = Traits::Data(result);
    std::size_t const capacity = Traits::Size(result);
    auto written = std::size_t { 0 };
    auto const put = [&](char c) noexcept {
        if (written < capacity)
            target[written++] = Sqlite3CodeUnit<CharType>(c);
    };
    put('X');
    put('\'');
    for (auto const byte: bytes)
    {
        put(HexDigits[std::to_integer<std::size_t>(byte) >> 4U]);
        put(HexDigits[std::to_integer<std::size_t>(byte) & 0x0FU]);
    }
    put('\'');
    if (indicator != nullptr)
        *indicator = static_cast<SqlIndicator>(length * sizeof(CharType));
    return read;
}

/// @brief Replaces the contents of @p result with the UTF-8 text @p text, in the string's code units: copied verbatim
/// into a one-byte string, decoded by @c ToUtf16 / @c ToUtf32 into a wider one (pure ASCII widened directly).
/// @param result The string; sized and truncated as by @ref Sqlite3AssignCodeUnits.
/// @param text The UTF-8 text.
/// @return The number of code units of the text, or nothing when memory ran out (the string is then unchanged).
template <typename StringType>
[[nodiscard]] std::optional<std::size_t> Sqlite3AssignUtf8(StringType* result, std::string_view text) noexcept
{
    using CharType = Sqlite3CodeUnitOf<StringType>;
    if constexpr (sizeof(CharType) == 1)
    {
        if (!Sqlite3AssignCodeUnits(result, text.data(), text.size()))
            return std::nullopt;
        return text.size();
    }
    else
    {
        if (std::ranges::all_of(text, [](char c) { return static_cast<unsigned char>(c) < 0x80; }))
        {
            if (!Sqlite3AssignWidenedAscii(result, text))
                return std::nullopt;
            return text.size();
        }
        auto const utf8 = std::u8string_view { reinterpret_cast<char8_t const*>(text.data()), text.size() };
        try
        {
            auto const decoded = [&] {
                if constexpr (sizeof(CharType) == 2)
                    return ToUtf16(utf8);
                else
                    return ToUtf32(utf8);
            }();
            if (!Sqlite3AssignCodeUnits(result, decoded.data(), decoded.size()))
                return std::nullopt;
            return decoded.size();
        }
        catch (...)
        {
            return std::nullopt;
        }
    }
}

/// @brief Reads the text of column @p column of the current row into the string @p result: a one-byte string
/// receives the UTF-8 text (@c ReadText), copied verbatim with its full length (an embedded NUL is data); a two- or
/// four-byte string receives that text decoded by the library's converters (@c ToUtf16, @c ToUtf32), so every target
/// follows one policy: each ill-formed subsequence becomes one U+FFFD for its maximal subpart (E2 82 41 gives
/// U+FFFD 'A'), and a wide read equals @c ToUtf16 of the narrow one. (SQLite's own UTF-16 conversion,
/// @c sqlite3_column_text16, is not used: it turns a lone 0x80..0xBF into U+0080..U+00BF and accepts overlong forms.)
/// The indicator of a wide read is the decoded length in bytes. The driver's view is valid only until the next fetch,
/// so it is copied at once.
/// @param stmt The statement.
/// @param column The 1-based column index.
/// @param result Receives the text; untouched on NULL.
/// @param indicator Receives the byte length the driver reports, or @c SqlNullData.
/// @return The result of the driver's read, unchanged; @c Error @c HY001 when memory ran out.
template <typename StringType>
[[nodiscard]] SqlResult Sqlite3ReadTextInto(Driver::Sqlite3::Statement& stmt,
                                            SqlColumnIndex column,
                                            StringType* result,
                                            SqlIndicator* indicator) noexcept
{
    using CharType = Sqlite3CodeUnitOf<StringType>;
    auto text = std::string_view {};
    auto const read = Driver::Sqlite3::ReadText(stmt, column, text, indicator);
    if (!Succeeded(read) || Sqlite3ReadNull(indicator))
        return read;
    auto const units = Sqlite3AssignUtf8(result, text);
    if (!units)
        return Driver::Sqlite3::Fail(stmt, "HY001", Sqlite3OutOfMemory);
    if constexpr (sizeof(CharType) != 1)
    {
        if (indicator != nullptr)
            *indicator = static_cast<SqlIndicator>(*units * sizeof(CharType));
    }
    return read;
}

/// @brief Reads column @p column of the current row into the string @p result, whatever its code-unit width.
///
/// Text is read by @ref Sqlite3ReadTextInto. A number reads as SQLite's own text of it (@c 42, @c 1.5), what the
/// ODBC SQLite driver reads too; a blob reads as its SQL literal (@ref Sqlite3ReadBlobAsLiteral), as on ODBC. A
/// fixed-capacity string truncates to its capacity and applies its post-retrieval rule
/// (@ref Sqlite3PostProcessFixedString); a growable string is resized to the value and reuses its storage. NULL
/// clears the string and reports @c SqlNullData.
///
/// @param stmt The statement.
/// @param column The 1-based column index.
/// @param result Receives the text.
/// @param indicator Receives the byte length, or @c SqlNullData.
/// @return The result of the driver's read, unchanged.
template <typename StringType>
[[nodiscard]] SqlResult Sqlite3ReadString(Driver::Sqlite3::Statement& stmt,
                                          SqlColumnIndex column,
                                          StringType* result,
                                          SqlIndicator* indicator) noexcept
{
    auto const read = Driver::Sqlite3::ColumnStorageClass(stmt, column) == Driver::Sqlite3::StorageClass::Blob
                          ? Sqlite3ReadBlobAsLiteral(stmt, column, result, indicator)
                          : Sqlite3ReadTextInto(stmt, column, result, indicator);
    if (!Succeeded(read))
        return read;
    if (Sqlite3ReadNull(indicator))
        SqlBasicStringOperations<StringType>::Clear(result);
    else
        Sqlite3PostProcessFixedString(result);
    return read;
}

/// @brief Reads column @p column of the current row into the byte container @p result (@c SqlBinary,
/// @c SqlDynamicBinary), through @c ReadBlob.
///
/// The bytes are copied at once with their full length; the container is resized to them and reuses its storage
/// when large enough. A text cell reads as its UTF-8 bytes, a number as the bytes of its text. NULL clears the
/// container and reports @c SqlNullData.
///
/// @param stmt The statement.
/// @param column The 1-based column index.
/// @param result Receives the bytes.
/// @param indicator Receives the byte length, or @c SqlNullData.
/// @return The result of the driver's read, unchanged; @c Error @c HY001 when the container could not grow.
template <typename BinaryType>
[[nodiscard]] SqlResult Sqlite3ReadBytes(Driver::Sqlite3::Statement& stmt,
                                         SqlColumnIndex column,
                                         BinaryType* result,
                                         SqlIndicator* indicator) noexcept
{
    auto bytes = std::span<std::byte const> {};
    auto const read = Driver::Sqlite3::ReadBlob(stmt, column, bytes, indicator);
    if (!Succeeded(read))
        return read;
    if (Sqlite3ReadNull(indicator))
    {
        result->clear();
        return read;
    }
    try
    {
        result->resize(bytes.size());
    }
    catch (...)
    {
        return Driver::Sqlite3::Fail(stmt, "HY001", Sqlite3OutOfMemory);
    }
    if (!bytes.empty())
        std::memcpy(result->data(), bytes.data(), bytes.size());
    return read;
}

} // namespace Lightweight::detail

#endif
