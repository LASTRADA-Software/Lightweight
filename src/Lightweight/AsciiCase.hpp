// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <string>
#include <string_view>

namespace Lightweight::detail
{

/// Converts an ASCII letter to lower case and leaves every other character as it is.
///
/// Unlike @c std::tolower this does not follow the C locale. SQL keywords and connection string keys are
/// ASCII, and under a Turkish locale @c std::tolower and @c std::toupper leave the letters I and i alone.
/// @param c The character.
/// @return The converted character.
[[nodiscard]] constexpr char ToAsciiLower(char c) noexcept
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

/// Converts an ASCII letter to upper case and leaves every other character as it is, see @ref ToAsciiLower(char).
/// @param c The character.
/// @return The converted character.
[[nodiscard]] constexpr char ToAsciiUpper(char c) noexcept
{
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

/// Converts the ASCII letters of a text to lower case, see @ref ToAsciiLower(char).
/// @param text The text.
/// @return The converted text.
[[nodiscard]] inline std::string ToAsciiLower(std::string_view text)
{
    auto result = std::string { text };
    std::ranges::transform(result, result.begin(), [](char c) { return ToAsciiLower(c); });
    return result;
}

/// Converts the ASCII letters of a text to upper case, see @ref ToAsciiUpper(char).
/// @param text The text.
/// @return The converted text.
[[nodiscard]] inline std::string ToAsciiUpper(std::string_view text)
{
    auto result = std::string { text };
    std::ranges::transform(result, result.begin(), [](char c) { return ToAsciiUpper(c); });
    return result;
}

/// Compares two texts, taking no notice of the case of ASCII letters.
/// @param a The first text.
/// @param b The second text.
/// @return Whether they are equal.
[[nodiscard]] constexpr bool EqualsIgnoreAsciiCase(std::string_view a, std::string_view b) noexcept
{
    return std::ranges::equal(a, b, [](char x, char y) { return ToAsciiLower(x) == ToAsciiLower(y); });
}

} // namespace Lightweight::detail
