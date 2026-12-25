// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string_view>

namespace Lightweight::Tools
{

/// Cuts a line to a number of terminal columns.
/// @param line The line in UTF-8, without control characters.
/// @param columns The number of columns.
/// @return The start of @p line that fits; a character that may take two columns is counted so.
[[nodiscard]] std::string_view CutToColumns(std::string_view line, int columns);

} // namespace Lightweight::Tools
