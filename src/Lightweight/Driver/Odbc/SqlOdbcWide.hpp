// SPDX-License-Identifier: Apache-2.0

#pragma once

// <sql.h> below needs a few symbols resolved first — see SqlOdbcPrelude.hpp's header comment.
#include "../../DataBinder/UnicodeConverter.hpp"
#include "../../SqlColumnText.hpp"
#include "SqlOdbcPrelude.hpp"

#include <concepts>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <sql.h>

namespace Lightweight::detail
{

// ODBC W variants assume `SQLWCHAR` is layout-compatible with `char16_t` (true on
// Windows where it's `wchar_t`, and on Linux unixODBC where it's `unsigned short` —
// both 16-bit). Anything else and the reinterpret_casts below would silently corrupt.
static_assert(sizeof(SQLWCHAR) == sizeof(char16_t), "ODBC W variants require a 16-bit code unit; SQLWCHAR shape mismatch");

/// @brief Converts a UTF-8 string view into a `std::u16string` for ODBC W variants: @ref Utf8ToUtf16, which
/// `SqlColumnText.hpp` holds for every driver, under the name the ODBC driver's own code uses.
/// @param utf8 The text, UTF-8.
/// @return The text, UTF-16.
inline std::u16string OdbcUtf8ToUtf16(std::string_view utf8)
{
    return Utf8ToUtf16(utf8);
}

/// @brief Reinterprets a `char16_t*` buffer as the `SQLWCHAR*` ODBC W variants want.
/// Note: ODBC W input-string parameters are non-const (a legacy API quirk; the
/// driver does not mutate them), so callers must hold their `std::u16string` non-const.
inline SQLWCHAR* AsSqlWChar(char16_t* p) noexcept
{
    return reinterpret_cast<SQLWCHAR*>(p);
}

/// @brief Holds a UTF-16 buffer mapped from a UTF-8 input plus the (pointer, length)
/// pair the ODBC W introspection / connect / prepare calls expect. Empty input
/// produces a null pointer / zero length, mirroring the ODBC idiom of "pass nullptr
/// when the caller does not want to filter on this field". The buffer's lifetime
/// equals the `OdbcWideArg`'s, satisfying SQL_NTS for the duration of one call.
struct OdbcWideArg
{
    std::u16string buffer;

    explicit OdbcWideArg(std::string_view utf8):
        buffer(utf8.empty() ? std::u16string {} : OdbcUtf8ToUtf16(utf8))
    {
    }

    explicit OdbcWideArg(std::u16string utf16) noexcept:
        buffer(std::move(utf16))
    {
    }

    [[nodiscard]] SQLWCHAR* data() noexcept
    {
        return buffer.empty() ? nullptr : AsSqlWChar(buffer.data());
    }

    [[nodiscard]] SQLSMALLINT length() const noexcept
    {
        return static_cast<SQLSMALLINT>(buffer.size());
    }
};

/// @brief Holds a UTF-8 string as the (pointer, length) pair an ODBC ANSI entry point expects, for a
/// driver that takes text only through those (see SqlConnection::AcceptsWideQueryText()). The bytes are
/// passed on unchanged; empty input produces a null pointer / zero length, as with @ref OdbcWideArg.
struct OdbcNarrowArg
{
    std::string buffer;

    explicit OdbcNarrowArg(std::string_view utf8):
        buffer(utf8)
    {
    }

    [[nodiscard]] SQLCHAR* data() noexcept
    {
        return buffer.empty() ? nullptr : reinterpret_cast<SQLCHAR*>(buffer.data());
    }

    [[nodiscard]] SQLSMALLINT length() const noexcept
    {
        return static_cast<SQLSMALLINT>(buffer.size());
    }
};

// GetNullableTextColumn() and GetTextColumn(), which ODBC code here reads catalog text with, are in
// SqlColumnText.hpp (included above): they serve every driver.

/// @brief Records that @p handle belongs to the connection @p connection, whose driver takes text only
/// through the ODBC ANSI entry points, so that Driver::Odbc::Diagnose() reads the handle's diagnostics
/// through those as well. Best effort: a handle that cannot be recorded is read wide.
/// @param handle A connection handle, or a statement handle allocated on @p connection.
/// @param connection The connection handle; @p handle itself for a connection.
void RegisterAnsiOnlyHandle(SQLHANDLE handle, SQLHDBC connection) noexcept;

/// @brief Forgets @p handle, and for a connection also every handle recorded under it, before the
/// handle is freed.
void UnregisterAnsiOnlyHandle(SQLHANDLE handle) noexcept;

/// @brief Tells whether @p handle was recorded by RegisterAnsiOnlyHandle().
[[nodiscard]] bool IsAnsiOnlyHandle(SQLHANDLE handle) noexcept;

/// @brief Calls @p call with one argument per string of @p texts: an @ref OdbcWideArg each when @p wide,
/// else an @ref OdbcNarrowArg each, so one call site serves both the W and the ANSI entry point.
/// @return What @p call returned.
template <typename Call, typename... Texts>
decltype(auto) CallWithOdbcText(bool wide, Call const& call, Texts const&... texts)
{
    if (wide)
    {
        auto args = std::tuple { OdbcWideArg { std::string_view { texts } }... };
        return std::apply(call, args);
    }
    auto args = std::tuple { OdbcNarrowArg { std::string_view { texts } }... };
    return std::apply(call, args);
}

/// @brief Selects @p wideFunction for an @ref OdbcWideArg argument and @p ansiFunction for an
/// @ref OdbcNarrowArg one, to pair with @ref CallWithOdbcText.
template <typename Arg, typename WideFunction, typename AnsiFunction>
[[nodiscard]] constexpr auto OdbcEntryPoint(WideFunction* wideFunction, AnsiFunction* ansiFunction) noexcept
{
    if constexpr (std::same_as<std::remove_cvref_t<Arg>, OdbcWideArg>)
        return wideFunction;
    else
        return ansiFunction;
}

} // namespace Lightweight::detail
