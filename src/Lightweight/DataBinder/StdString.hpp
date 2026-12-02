// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../SqlColumnTypeDefinitions.hpp"
#include "Core.hpp"

#include <cstdlib>
#include <string>

namespace Lightweight
{

// Specialized traits for std::basic_string<> as output string parameter
template <typename CharT>
struct SqlBasicStringOperations<std::basic_string<CharT>>
{
    using CharType = CharT;
    using StringType = std::basic_string<CharT>;

    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Varchar { .size = 255 };

    static LIGHTWEIGHT_FORCE_INLINE CharType const* Data(StringType const* str) noexcept
    {
        return str->data();
    }

    static LIGHTWEIGHT_FORCE_INLINE CharType* Data(StringType* str) noexcept
    {
        return str->data();
    }

    static LIGHTWEIGHT_FORCE_INLINE std::size_t Size(StringType const* str) noexcept
    {
        return str->size();
    }

    static LIGHTWEIGHT_FORCE_INLINE void Clear(StringType* str) noexcept
    {
        str->clear();
    }

    static LIGHTWEIGHT_FORCE_INLINE void Reserve(StringType* str, size_t capacity) noexcept
    {
        // std::basic_string<> tries to defer the allocation as long as possible.
        // So we first tell StringType how much to reserve and then resize it to the *actually* reserved
        // size.
        str->reserve(capacity);
        str->resize(str->capacity());
    }

    static LIGHTWEIGHT_FORCE_INLINE void Resize(StringType* str, SqlIndicator indicator) noexcept
    {
        if (indicator >= 0)
            str->resize(static_cast<size_t>(indicator));
    }

    /// Resizes @p str to @p size characters without initializing the ones it gains: for a buffer the
    /// driver is about to overwrite.
    static LIGHTWEIGHT_FORCE_INLINE void ResizeForOverwrite(StringType* str, std::size_t size)
    {
        str->resize_and_overwrite(size, [](CharType* /*data*/, std::size_t length) noexcept { return length; });
    }
};

} // namespace Lightweight
