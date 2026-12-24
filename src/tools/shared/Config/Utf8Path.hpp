// SPDX-License-Identifier: Apache-2.0
//
// Conversion between file system paths and the UTF-8 text the tools use everywhere else
// (tools-internal, not public API).

#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace Lightweight::Config
{

/// Reads UTF-8 text, such as a folder named in dbtool.yml or on the command line, as a path. A path made
/// from a plain `std::string` would be read in the ANSI code page on Windows.
/// @param text The path in UTF-8.
/// @return The path.
[[nodiscard]] inline std::filesystem::path PathFromUtf8(std::string_view text)
{
    return std::filesystem::path { std::u8string { text.begin(), text.end() } };
}

/// The UTF-8 spelling of a path, as dbtool.yml and messages carry it.
/// @param path The path.
/// @return Its text in UTF-8.
[[nodiscard]] inline std::string Utf8FromPath(std::filesystem::path const& path)
{
    auto const text = path.u8string();
    return std::string { text.begin(), text.end() };
}

} // namespace Lightweight::Config
