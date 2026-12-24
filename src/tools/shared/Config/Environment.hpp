// SPDX-License-Identifier: Apache-2.0
//
// Portable environment access for the tools (tools-internal, not public API).

#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace Lightweight::Config
{

/// Reads an environment variable, telling an unset one from an empty one where the platform does.
/// @param name Name of the variable.
/// @return Its value in UTF-8 (converted from UTF-16 on Windows), or nothing when it is unset.
[[nodiscard]] std::optional<std::string> FindEnvironmentValue(std::string const& name);

/// Reads an environment variable.
/// @param name Name of the variable.
/// @return Its value in UTF-8 (converted from UTF-16 on Windows); empty when it is unset or empty.
[[nodiscard]] std::string EnvironmentValue(char const* name);

/// The home directory of the user on POSIX: `HOME`, or the entry of the user database when `HOME` is not
/// set, as in some system services.
/// @return The directory; empty when neither names one, and on Windows.
[[nodiscard]] std::filesystem::path HomeDirectory();

} // namespace Lightweight::Config
