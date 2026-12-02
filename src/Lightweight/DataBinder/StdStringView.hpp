// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "BasicStringBinder.hpp"
#include "Core.hpp"
#include "UnicodeConverter.hpp"

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "Sqlite3StringBinding.hpp"
#endif

#include <concepts>
#include <memory>
#include <string_view>

namespace Lightweight
{

namespace detail
{
    /// @brief Returns @p text's data, or an empty string's when the view has none (ODBC rejects a null value pointer).
    template <typename CharT>
    [[nodiscard]] constexpr CharT const* NonNullTextData(std::basic_string_view<CharT> text) noexcept
    {
        static constexpr CharT emptyText {};
        return text.data() != nullptr ? text.data() : &emptyText;
    }
} // namespace detail

template <>
struct SqlDataBinder<std::basic_string_view<char>>
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static constexpr SQLSMALLINT CType = SQL_C_CHAR;
    static constexpr SQLSMALLINT SqlType = SQL_VARCHAR;

    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             std::basic_string_view<char> value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        // Converts with the process code page where the driver would use the thread one (see
        // SqlConnection::NarrowTextBindingMode). PostgreSQL keeps this narrow bind.
        if (auto const binding = cb.NarrowTextBindingMode(); binding == detail::NarrowTextBinding::WideFromProcessCodePage)
            return detail::BindNarrowTextAsUtf16(stmt, column, value, binding, cb);

        SQLLEN* indicator = cb.ProvideInputIndicator();
        *indicator = static_cast<SQLLEN>(value.size());
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       CType,
                                                       SqlType,
                                                       detail::NonZeroColumnSize(value.size()),
                                                       0,
                                                       (SQLPOINTER) detail::NonNullTextData(value),
                                                       0,
                                                       indicator));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the text as UTF-8 with its length, zero-copy (@c BindText).
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The text; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb Keeps a converted text alive as long as the parameter's binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    std::basic_string_view<char> value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::Sqlite3BindString(stmt, column, value.data(), value.size(), cb);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string_view Inspect(std::basic_string_view<char> value) noexcept
    {
        return { value.data(), value.size() };
    }
};

template <typename Char16Type>
    requires std::same_as<Char16Type, char16_t> || (std::same_as<Char16Type, wchar_t> && sizeof(wchar_t) == 2)
struct SqlDataBinder<std::basic_string_view<Char16Type>>
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static constexpr SQLSMALLINT CType = SQL_C_WCHAR;
    static constexpr SQLSMALLINT SqlType = SQL_WVARCHAR;

    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             std::basic_string_view<Char16Type> value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        auto const sizeInBytes = static_cast<SQLLEN>(value.size() * sizeof(Char16Type));
        SQLLEN* indicator = cb.ProvideInputIndicator();
        *indicator = sizeInBytes;
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       CType,
                                                       SqlType,
                                                       detail::NonZeroColumnSize(value.size()),
                                                       0,
                                                       (SQLPOINTER) detail::NonNullTextData(value),
                                                       sizeInBytes,
                                                       indicator));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the text as UTF-16 with its length, zero-copy (@c BindText16) when it is well-formed UTF-16; text with an
    /// unpaired surrogate is converted to UTF-8 as UTF-32 is.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The text; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb Keeps a converted text alive as long as the parameter's binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    std::basic_string_view<Char16Type> value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::Sqlite3BindString(stmt, column, value.data(), value.size(), cb);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(std::basic_string_view<Char16Type> value) noexcept
    {
        auto u8String = ToUtf8(value);
        return std::string((char const*) u8String.data(), u8String.size());
    }
};

template <typename Char32Type>
    requires std::same_as<Char32Type, char32_t> || (std::same_as<Char32Type, wchar_t> && sizeof(wchar_t) == 4)
struct SqlDataBinder<std::basic_string_view<Char32Type>>
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static constexpr SQLSMALLINT CType = SQL_C_WCHAR;
    static constexpr SQLSMALLINT SqlType = SQL_WVARCHAR;

    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             std::basic_string_view<Char32Type> value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        auto u16String = std::make_shared<std::u16string>(ToUtf16(value));
        auto const* data = u16String->data();
        auto const sizeInBytes = u16String->size() * sizeof(Char32Type);
        return detail::KeepAliveIfBound(cb,
                                        column,
                                        u16String,
                                        Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                                                column,
                                                                                SQL_PARAM_INPUT,
                                                                                CType,
                                                                                SqlType,
                                                                                detail::NonZeroColumnSize(sizeInBytes),
                                                                                0,
                                                                                (SQLPOINTER) data,
                                                                                0,
                                                                                nullptr)));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the text converted to UTF-8; the statement keeps the converted text as long as the binding.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The text; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb Keeps a converted text alive as long as the parameter's binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    std::basic_string_view<Char32Type> value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::Sqlite3BindString(stmt, column, value.data(), value.size(), cb);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(std::basic_string_view<Char32Type> value) noexcept
    {
        auto u8String = ToUtf8(value);
        return std::string((char const*) u8String.data(), u8String.size());
    }
};

template <>
struct SqlDataBinder<std::u8string_view>
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static constexpr SQLSMALLINT CType = SQL_C_WCHAR;
    static constexpr SQLSMALLINT SqlType = SQL_WVARCHAR;

    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             std::u8string_view value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        auto u16String = std::make_shared<std::u16string>(ToUtf16(value));
        auto const* data = u16String->data();
        auto const sizeInBytes = u16String->size() * sizeof(char8_t);
        return detail::KeepAliveIfBound(cb,
                                        column,
                                        u16String,
                                        Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                                                column,
                                                                                SQL_PARAM_INPUT,
                                                                                CType,
                                                                                SqlType,
                                                                                detail::NonZeroColumnSize(sizeInBytes),
                                                                                0,
                                                                                (SQLPOINTER) data,
                                                                                0,
                                                                                nullptr)));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the text's bytes as UTF-8 with their length, zero-copy (@c BindText).
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The text; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb Keeps a converted text alive as long as the parameter's binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    std::u8string_view value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::Sqlite3BindString(stmt, column, value.data(), value.size(), cb);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(std::basic_string_view<char8_t> value) noexcept
    {
        return std::string { (char const*) value.data(), value.size() };
    }
};

} // namespace Lightweight
