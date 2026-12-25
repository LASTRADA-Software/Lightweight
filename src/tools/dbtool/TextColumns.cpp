// SPDX-License-Identifier: Apache-2.0

#include "TextColumns.hpp"

#include <Lightweight/DataBinder/UnicodeConverter.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Lightweight::Tools
{

namespace
{
    /// Characters from a first to a last one that take this many columns.
    struct CharacterWidth
    {
        std::uint32_t first;
        std::uint32_t last;
        int columns;
    };

    /// What takes no column or may take two; every other character takes one.
    constexpr auto CharacterWidths = std::to_array<CharacterWidth>({
        { .first = 0x0300, .last = 0x036F, .columns = 0 },   // combining marks
        { .first = 0x1100, .last = 0x115F, .columns = 2 },   // Hangul initial consonants
        { .first = 0x200B, .last = 0x200F, .columns = 0 },   // zero-width characters
        { .first = 0x2300, .last = 0x23FF, .columns = 2 },   // technical symbols, among them the hourglass
        { .first = 0x2600, .last = 0x27BF, .columns = 2 },   // symbols and dingbats
        { .first = 0x2E80, .last = 0xA4CF, .columns = 2 },   // CJK
        { .first = 0xAC00, .last = 0xD7A3, .columns = 2 },   // Hangul syllables
        { .first = 0xF900, .last = 0xFAFF, .columns = 2 },   // CJK compatibility
        { .first = 0xFE00, .last = 0xFE0F, .columns = 0 },   // variation selectors
        { .first = 0xFE30, .last = 0xFE6F, .columns = 2 },   // CJK compatibility forms
        { .first = 0xFF00, .last = 0xFF60, .columns = 2 },   // full-width forms
        { .first = 0x1F000, .last = 0x1FAFF, .columns = 2 }, // emoji
        { .first = 0x20000, .last = 0x3FFFD, .columns = 2 }, // CJK extensions
    });

    [[nodiscard]] int ColumnsOf(char32_t character)
    {
        // The iterator of a std::array is a pointer in some standard libraries only.
        auto const widths = std::span { CharacterWidths };
        auto const range = std::ranges::find_if(widths, [character](CharacterWidth const& candidate) {
            return candidate.first <= character && character <= candidate.last;
        });
        return range != widths.end() ? range->columns : 1;
    }
} // namespace

std::string_view CutToColumns(std::string_view line, int columns)
{
    auto rest = std::u8string_view { reinterpret_cast<char8_t const*>(line.data()), line.size() };
    while (!rest.empty())
    {
        auto const [character, length] = Lightweight::detail::Utf32Converter::Decode(rest);
        columns -= ColumnsOf(character);
        if (columns < 0)
            break;
        rest.remove_prefix(length);
    }
    return line.substr(0, line.size() - rest.size());
}

} // namespace Lightweight::Tools
