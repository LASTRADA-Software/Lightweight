// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "BasicStringBinder.hpp"
#include "Core.hpp"
#include "UnicodeConverter.hpp"

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "Sqlite3StringBinding.hpp"

    #include <algorithm>
    #include <cstddef>
#endif

#include <concepts>

namespace Lightweight
{

template <std::size_t N>
struct SqlDataBinder<char[N]>
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             char const* value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        // Converts with the process code page where the driver would use the thread one (see
        // SqlConnection::NarrowTextBindingMode). PostgreSQL keeps this narrow bind.
        // SQL Server gets text that is not ASCII as UTF-16; see detail::NarrowTextBindingFor().
        if (auto const binding = detail::NarrowTextBindingFor(std::string_view { value }, cb);
            binding == detail::NarrowTextBinding::WideFromProcessCodePage
            || (binding == detail::NarrowTextBinding::WideFromUtf8 && cb.ServerType() == SqlServerType::MICROSOFT_SQL))
            return detail::BindNarrowTextAsUtf16(stmt, column, std::string_view { value }, binding, cb);

        auto const [sqlType, columnSize] = detail::TextParameterType(cb.ServerType(), N - 1, false);
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_CHAR,
                                                       sqlType,
                                                       columnSize,
                                                       0,
                                                       (SQLPOINTER) value,
                                                       0,
                                                       nullptr));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the character array as UTF-8 text, zero-copy (@c BindText).
    ///
    /// The text is the array up to its first NUL character (at most @c N code units), what the ODBC overload
    /// binds (it binds the array as NUL-terminated), so a string literal binds without its terminator.
    ///
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The array; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb The binder callback (nothing is converted).
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    char const* value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        auto const length = static_cast<std::size_t>(std::find(value, value + N, char {}) - value);
        return detail::Sqlite3BindString(stmt, column, value, length, cb);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string_view Inspect(char const* value) noexcept
    {
        return { value, N * sizeof(char) };
    }
};

template <typename T, std::size_t N>
    requires(std::same_as<T, char16_t> || (std::same_as<T, wchar_t> && sizeof(wchar_t) == 2))
struct SqlDataBinder<T[N]>
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             T const* value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        auto const [sqlType, columnSize] = detail::TextParameterType(cb.ServerType(), N - 1, true);
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_WCHAR,
                                                       sqlType,
                                                       columnSize,
                                                       0,
                                                       (SQLPOINTER) value,
                                                       0,
                                                       nullptr));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the character array as UTF-16 text, zero-copy (@c BindText16) when it is well-formed UTF-16; text with an
    /// unpaired surrogate is converted to UTF-8 as UTF-32 is.
    ///
    /// The text is the array up to its first NUL character (at most @c N code units), what the ODBC overload
    /// binds (it binds the array as NUL-terminated), so a string literal binds without its terminator.
    ///
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The array; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb Keeps the UTF-8 text converted from text with an unpaired surrogate alive as long as the parameter's
    ///           binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    T const* value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        auto const length = static_cast<std::size_t>(std::find(value, value + N, T {}) - value);
        return detail::Sqlite3BindString(stmt, column, value, length, cb);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(T const* value) noexcept
    {
        auto u8String = ToUtf8(std::basic_string_view<T> { value, N });
        return std::string((char const*) u8String.data(), u8String.size());
    }
};

} // namespace Lightweight
