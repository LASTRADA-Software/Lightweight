// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "DataBinder/UnicodeConverter.hpp"
#include "SqlBindingTypes.hpp"

#include <optional>
#include <string>
#include <string_view>

/// @file
/// Driver-neutral helpers for reading catalog and metadata text as UTF-8, and for handing UTF-8 text to a driver
/// call that takes UTF-16.

namespace Lightweight::detail
{

/// @brief Converts UTF-8 text into UTF-16.
///
/// Use this rather than `ToUtf16(std::string const&)` from `UnicodeConverter.hpp`: that overload treats its input
/// as the platform narrow encoding (CP_ACP on Windows), which silently corrupts UTF-8 bytes >= 0x80.
/// @param utf8 The text, UTF-8.
/// @return The text, UTF-16.
inline std::u16string Utf8ToUtf16(std::string_view utf8)
{
    return ToUtf16(std::u8string_view { reinterpret_cast<char8_t const*>(utf8.data()), utf8.size() });
}

/// @brief Reads the text column @p column of @p cursor as UTF-8.
///
/// Catalog and metadata text is fetched as UTF-16 and converted, because a narrow read hands back
/// whatever the driver chooses for narrow text: the Microsoft SQL Server ODBC driver on Windows, for one,
/// returns a non-ASCII identifier in the client code page rather than UTF-8.
/// @param cursor A result cursor (or statement) positioned on a row.
/// @param column The 1-based column.
/// @return The text, or nothing for NULL.
template <typename Cursor>
std::optional<std::string> GetNullableTextColumn(Cursor const& cursor, SqlColumnIndex column)
{
    auto const text = cursor.template GetNullableColumn<std::u16string>(column);
    if (!text)
        return std::nullopt;
    auto const utf8 = ToUtf8(std::u16string_view { *text });
    return std::string { reinterpret_cast<char const*>(utf8.data()), utf8.size() };
}

/// @brief Reads the text column @p column of @p cursor as UTF-8, a NULL as the empty string.
/// @param cursor A result cursor (or statement) positioned on a row.
/// @param column The 1-based column.
/// @return The text; empty for NULL.
template <typename Cursor>
std::string GetTextColumn(Cursor const& cursor, SqlColumnIndex column)
{
    return GetNullableTextColumn(cursor, column).value_or(std::string {});
}

} // namespace Lightweight::detail
