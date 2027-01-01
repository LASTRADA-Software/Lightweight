// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "AsciiCase.hpp"

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace Lightweight::detail
{

/// The character that ends what starts with @p open, when that is an opaque quoted text of SQLite:
/// a string literal, a double-quoted, bracketed or backquoted identifier. 0 otherwise.
[[nodiscard]] constexpr char ClosingQuote(char open) noexcept
{
    switch (open)
    {
        case '\'':
        case '"':
        case '`':
            return open;
        case '[':
            return ']';
        default:
            return 0;
    }
}

/// Advance past a quoted text (see @ref ClosingQuote), honouring doubled quotes.
///
/// Such a text can hold quotes, parentheses, commas and keywords, so scanners must treat it as opaque.
/// @param s The text being scanned.
/// @param from Index to inspect.
/// @return Index just past the closing quote, `s.size()` if it is unterminated, or @p from if no quoted
/// text starts there.
[[nodiscard]] constexpr std::size_t SkipQuoted(std::string_view s, std::size_t from) noexcept
{
    if (from >= s.size())
        return from;
    auto const close = ClosingQuote(s[from]);
    if (close == 0)
        return from;
    auto scan = from + 1;
    while (scan < s.size())
    {
        if (s[scan] != close)
        {
            ++scan;
            continue;
        }
        // SQLite ends a bracketed name at the first `]`; every other quote is escaped by doubling it.
        if (close != ']' && scan + 1 < s.size() && s[scan + 1] == close)
        {
            scan += 2;
            continue;
        }
        return scan + 1;
    }
    return s.size();
}

/// Advance past a comment, `-- ...` up to the end of its line or a block comment.
/// @param s The text being scanned.
/// @param from Index to inspect.
/// @return Index just past the comment, or @p from if none starts there.
[[nodiscard]] constexpr std::size_t SkipComment(std::string_view s, std::size_t from) noexcept
{
    auto const rest = s.substr(std::min(from, s.size()));
    auto const isLine = rest.starts_with("--");
    if (!isLine && !rest.starts_with("/*"))
        return from;
    auto const terminator = isLine ? std::string_view { "\n" } : std::string_view { "*/" };
    auto const end = rest.find(terminator, 2);
    return end == std::string_view::npos ? s.size() : from + end + terminator.size();
}

/// Advance past a quoted text or a comment.
/// @param s The text being scanned.
/// @param from Index to inspect.
/// @return Index just past it, or @p from if none starts there.
[[nodiscard]] constexpr std::size_t SkipOpaque(std::string_view s, std::size_t from) noexcept
{
    auto const next = SkipQuoted(s, from);
    return next != from ? next : SkipComment(s, from);
}

/// Whether a SQL text has a keyword, outside of quotes and comments and not as a part of a longer word.
/// @param text The SQL text.
/// @param keyword The keyword.
/// @return Whether it has.
[[nodiscard]] constexpr bool ContainsKeyword(std::string_view text, std::string_view keyword) noexcept
{
    auto const isWordCharacter = [](char c) {
        return c == '_' || c == '$' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
               || static_cast<unsigned char>(c) >= 0x80;
    };
    auto position = std::size_t { 0 };
    while (position < text.size())
    {
        if (auto const next = SkipOpaque(text, position); next != position)
        {
            position = next;
            continue;
        }
        auto const rest = text.substr(position);
        auto const length = static_cast<std::size_t>(std::ranges::find_if_not(rest, isWordCharacter) - rest.begin());
        if (EqualsIgnoreAsciiCase(rest.substr(0, length), keyword))
            return true;
        position += (std::max) (length, std::size_t { 1 });
    }
    return false;
}

} // namespace Lightweight::detail
