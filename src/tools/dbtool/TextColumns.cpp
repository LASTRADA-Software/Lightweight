// SPDX-License-Identifier: Apache-2.0

#include "TextColumns.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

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

    [[nodiscard]] int ColumnsOf(std::uint32_t character)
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
    auto position = std::size_t { 0 };
    while (position < line.size())
    {
        auto const lead = static_cast<unsigned char>(line[position]);
        // The leading ones of a first byte count the bytes; a byte that is none stands for itself.
        auto const leadingOnes = static_cast<std::size_t>(std::countl_one(lead));
        auto const isSequence = leadingOnes >= 2 && leadingOnes <= 4 && line.size() - position >= leadingOnes;
        auto const length = isSequence ? leadingOnes : std::size_t { 1 };
        auto character = std::uint32_t { lead };
        if (isSequence)
        {
            character = lead & (0x7FU >> leadingOnes);
            for (auto const next: line.substr(position + 1, length - 1))
                character = (character << 6U) | (static_cast<unsigned char>(next) & 0x3FU);
        }
        columns -= ColumnsOf(character);
        if (columns < 0)
            break;
        position += length;
    }
    return line.substr(0, position);
}

} // namespace Lightweight::Tools
