// SPDX-License-Identifier: Apache-2.0

#pragma once

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include "../Driver/Odbc/BoundOutputColumn.hpp"
#endif
#include "Core.hpp"
#include "UnicodeConverter.hpp"

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "Sqlite3StringBinding.hpp"
#endif

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Lightweight
{

/// @brief Magic number, which is used to determine the optimal maximum size of a column.
///
/// Columns may be larger than this value, but this is the optimal maximum size for performance,
/// and usually also means that values are stored in the same row as the rest of the data, or not.
constexpr inline std::size_t SqlOptimalMaxColumnSize = 4000;

namespace detail
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// The rest of a value whose first transfer was truncated and whose total length the driver reported: the
    /// array grows to that length and the remainder is read in one more transfer. Part of ReadRawColumnArrayData.
    ///
    /// The @p TrailingNulTerminators term: a character value whose length equals the buffer still truncates (the
    /// driver spends the last slot on the terminator), so the continuation runs for indicator == buffer size.
    /// @param getData The data source (see ReadRawColumnArrayData).
    /// @param result The array the first transfer filled.
    /// @param indicator The first transfer's indicator, the total length in bytes; the final length on return.
    /// @param sqlResult The first transfer's result.
    /// @return The last transfer's result, or SQL_ERROR for an indicator no length can be derived from.
    template <size_t TrailingNulTerminators, typename ArrayType, typename GetData>
    SQLRETURN ReadRemainderOfKnownLength(GetData const& getData, ArrayType* result, SQLLEN* indicator, SQLRETURN sqlResult)
    {
        using CharType = ArrayType::value_type;
        auto const totalCharCount = static_cast<size_t>(*indicator) / sizeof(CharType);
        auto const charsWritten = result->size() - TrailingNulTerminators;
        result->resize(totalCharCount + TrailingNulTerminators);
        // A fixed-capacity array may not have grown as asked: the rest is offered only the room it has now. With
        // none, the remainder is left unread (the next column or row reads on as usual).
        if (result->size() <= charsWritten + TrailingNulTerminators)
        {
            result->resize(charsWritten);
            *indicator = static_cast<SQLLEN>(charsWritten * sizeof(CharType));
            return sqlResult;
        }
        auto* const bufferCont = result->data() + charsWritten;
        auto const bufferCharsAvailable = result->size() - charsWritten;
        sqlResult = getData(bufferCont, static_cast<SQLLEN>(bufferCharsAvailable * sizeof(CharType)), indicator);
        if (SQL_SUCCEEDED(sqlResult))
        {
            if (*indicator < 0)
                return SQL_ERROR;
            // What this transfer wrote: all it reported, or, cut short, the room it had but the terminator.
            auto const transferred = (std::min) (static_cast<size_t>(*indicator) / sizeof(CharType),
                                                 bufferCharsAvailable - TrailingNulTerminators);
            result->resize(charsWritten + transferred);
        }
        return sqlResult;
    }

    /// The rest of a value whose transfers are truncated without a known total (@c SQL_NO_TOTAL): the array
    /// doubles per transfer until one completes. Part of ReadRawColumnArrayData; a first transfer that was not
    /// truncated passes through unchanged.
    /// @param getData The data source (see ReadRawColumnArrayData).
    /// @param result The array the first transfer filled.
    /// @param indicator The first transfer's indicator; the final length on return.
    /// @param sqlResult The first transfer's result.
    /// @return The last transfer's result, or SQL_ERROR for an indicator no length can be derived from.
    template <size_t TrailingNulTerminators, typename ArrayType, typename GetData>
    SQLRETURN ReadRemainderOfUnknownLength(GetData const& getData, ArrayType* result, SQLLEN* indicator, SQLRETURN sqlResult)
    {
        using CharType = ArrayType::value_type;
        size_t writeIndex = 0;
        // Chars offered to the previous SQLGetData call; a truncated transfer filled all but the terminator.
        size_t lastTransferChars = result->size();
        while (sqlResult == SQL_SUCCESS_WITH_INFO && *indicator == SQL_NO_TOTAL)
        {
            writeIndex += lastTransferChars - TrailingNulTerminators;
            result->resize(result->size() * 2);
            if (result->size() <= writeIndex + TrailingNulTerminators)
            {
                // A fixed-capacity array cannot grow: keep what it holds, leave the rest unread.
                result->resize(writeIndex);
                *indicator = static_cast<SQLLEN>(writeIndex * sizeof(CharType));
                return sqlResult;
            }
            auto* const bufferStart = result->data() + writeIndex;
            lastTransferChars = result->size() - writeIndex;
            sqlResult = getData(bufferStart, static_cast<SQLLEN>(lastTransferChars * sizeof(CharType)), indicator);
        }
        // The loop exits with the final transfer's char count in the indicator; trim the over-allocated buffer to
        // the bytes actually written.
        if (writeIndex > 0 && SQL_SUCCEEDED(sqlResult) && *indicator != SQL_NULL_DATA && *indicator != SQL_NO_TOTAL)
        {
            if (*indicator < 0)
                return SQL_ERROR;
            result->resize(writeIndex
                           + (std::min) (static_cast<size_t>(*indicator) / sizeof(CharType),
                                         lastTransferChars - TrailingNulTerminators));
        }
        return sqlResult;
    }

    /// Reads raw column data of an array-like type, growing the array until the value fits.
    ///
    /// Takes the data source as a parameter so a test can make it report what no conforming driver
    /// reports, which is the only way to reach the checks on the length indicator.
    ///
    /// @param getData Called as `getData(SQLPOINTER buffer, SQLLEN bufferBytes, SQLLEN* indicator)`; must not throw.
    /// @param result The array-like type to store the data in.
    /// @param indicator The indicator to store the length of the data.
    ///
    /// @return SQLRETURN indicating the result of the operation. An indicator no length can be derived
    ///         from, or a length the array cannot hold, gives SQL_ERROR. The driver then posted no
    ///         diagnostic for it, so the error the caller raises has an empty or stale SQLSTATE.
    template <auto CType, typename ArrayType, typename GetData>
        requires requires(ArrayType& arr) {
            { arr.data() } -> std::convertible_to<typename ArrayType::value_type*>;
            { arr.size() } -> std::convertible_to<std::size_t>;
            { arr.resize(std::declval<std::size_t>()) };
        }
    SQLRETURN ReadRawColumnArrayData(GetData const& getData, ArrayType* result, SQLLEN* indicator) noexcept
    {
        using CharType = ArrayType::value_type;

        // Character C types NUL-terminate every SQLGetData transfer, consuming the last buffer
        // slot; SQL_C_BINARY transfers raw bytes WITHOUT a terminator, so every buffer slot holds
        // data. Getting this wrong for binary loses the byte at each continuation boundary.
        constexpr size_t TrailingNulTerminators = CType == SQL_C_BINARY ? 0 : 1;

        // A length the array cannot hold, such as one a driver misreports as huge, must not escape as an
        // exception: this function is noexcept, so that would terminate the process.
        try
        {
            *indicator = 0;

            // Resize the string to the size of the data
            // Get the data (take care of SQL_NULL_DATA and SQL_NO_TOTAL)
            auto sqlResult = getData(
                static_cast<SQLPOINTER>(result->data()), static_cast<SQLLEN>(result->size() * sizeof(CharType)), indicator);

            if (sqlResult == SQL_SUCCESS || sqlResult == SQL_NO_DATA)
            {
                // Data has been read successfully on first call to SQLGetData, or there is no data to read.
                if (*indicator == SQL_NULL_DATA)
                    result->clear();
                else if (*indicator < 0)
                    return SQL_ERROR; // SQL_NO_TOTAL is valid only with SQL_SUCCESS_WITH_INFO.
                else
                    result->resize(static_cast<size_t>(*indicator) / sizeof(CharType));
                return sqlResult;
            }

            if (sqlResult == SQL_SUCCESS_WITH_INFO && *indicator < 0 && *indicator != SQL_NO_TOTAL)
            {
                if (*indicator != SQL_NULL_DATA)
                    return SQL_ERROR;
                result->clear();
                return sqlResult;
            }

            if (sqlResult == SQL_SUCCESS_WITH_INFO && *indicator != SQL_NO_TOTAL
                && (static_cast<size_t>(*indicator) / sizeof(CharType)) + TrailingNulTerminators > result->size())
                return ReadRemainderOfKnownLength<TrailingNulTerminators>(getData, result, indicator, sqlResult);

            return ReadRemainderOfUnknownLength<TrailingNulTerminators>(getData, result, indicator, sqlResult);
        }
        catch (...)
        {
            return SQL_ERROR;
        }
    }

    /// Helper function to get raw column data of an array-like type.
    ///
    /// @param stmt The SQL statement handle.
    /// @param column The column number to retrieve data from.
    /// @param result The array-like type to store the data in.
    /// @param indicator The indicator to store the length of the data.
    ///
    /// @return SQLRETURN indicating the result of the operation.
    template <auto CType, typename ArrayType>
    SQLRETURN GetRawColumnArrayData(Driver::Odbc::Statement& stmt,
                                    SqlColumnIndex column,
                                    ArrayType* result,
                                    SqlIndicator* indicator) noexcept
    {
        return ReadRawColumnArrayData<CType>(
            [stmt, column](SQLPOINTER buffer, SQLLEN bufferBytes, SQLLEN* reported) noexcept {
                return SQLGetData(stmt.handle, column, CType, buffer, bufferBytes, reported);
            },
            result,
            indicator);
    }

    /// Size of the first buffer a growing SQL_C_CHAR read of @p column starts with, including the
    /// null terminator.
    ///
    /// Reading in chunks - a small buffer, grown as the driver reports truncation - is defined only
    /// for character and binary sources. For any other source the value must fit the first buffer:
    /// MS SQL Server fails a uniqueidentifier (36 characters) read into a short one with 22003
    /// "Numeric value out of range", and the failed call counts as the column's retrieval, so no
    /// retry with a larger buffer can follow (#602). Such columns start at their display width.
    ///
    /// @param stmt The statement holding the result set.
    /// @param column The 1-based column index.
    /// @return The initial buffer size, in bytes.
    inline size_t InitialCharBufferSize(Driver::Odbc::Statement& stmt, SqlColumnIndex column) noexcept
    {
        constexpr size_t DefaultSize = 15;

        SQLLEN sqlType {};
        if (!SQL_SUCCEEDED(SQLColAttribute(stmt.handle, column, SQL_DESC_CONCISE_TYPE, nullptr, 0, nullptr, &sqlType)))
            return DefaultSize;
        switch (sqlType)
        {
            case SQL_CHAR:
            case SQL_VARCHAR:
            case SQL_LONGVARCHAR:
            case SQL_WCHAR:
            case SQL_WVARCHAR:
            case SQL_WLONGVARCHAR:
            case SQL_BINARY:
            case SQL_VARBINARY:
            case SQL_LONGVARBINARY:
                return DefaultSize;
            default:
                break;
        }

        SQLLEN displaySize {};
        if (!SQL_SUCCEEDED(SQLColAttribute(stmt.handle, column, SQL_DESC_DISPLAY_SIZE, nullptr, 0, nullptr, &displaySize)))
            return DefaultSize;
        return (std::max) (DefaultSize, static_cast<size_t>((std::max) (displaySize, SQLLEN { 0 })) + 1);
    }

    template <typename Utf16StringType>
    SQLRETURN GetColumnUtf16(Driver::Odbc::Statement& stmt,
                             SqlColumnIndex column,
                             Utf16StringType* result,
                             SqlIndicator* indicator,
                             SqlDataBinderCallback const& /*cb*/) noexcept
    {
        if constexpr (requires { Utf16StringType::Capacity; })
        {
            // A fixed capacity: one read into all of it plus the terminator slot it keeps, as the narrow
            // binder does. A longer value is cut to the capacity; its rest stays unread.
            using CharType = Utf16StringType::value_type;
            using StringTraits = SqlBasicStringOperations<Utf16StringType>;
            result->resize(Utf16StringType::Capacity);
            auto const rv = SQLGetData(stmt.handle,
                                       column,
                                       SQL_C_WCHAR,
                                       result->data(),
                                       static_cast<SQLLEN>((Utf16StringType::Capacity + 1) * sizeof(CharType)),
                                       indicator);
            if (SQL_SUCCEEDED(rv) || rv == SQL_NO_DATA)
                StringTraits::PostProcessOutputColumn(result, *indicator);
            return rv;
        }
        else
        {
            if (result->size() == 0)
                result->resize(255);
            return GetRawColumnArrayData<SQL_C_WCHAR>(stmt, column, result, indicator);
        }
    }

    /// @brief Binds the UTF-16 staging buffer @p staging to @p column, e.g. after a read moved it.
    /// @param stmt The statement handle the column is bound on.
    /// @param column The 1-based column index.
    /// @param staging The staging buffer to bind; its size is the bound capacity in UTF-16 code units.
    /// @param indicator The column's length/indicator buffer.
    /// @return The @c SQLBindCol result.
    [[nodiscard]] inline SQLRETURN BindUtf16Staging(SQLHSTMT stmt,
                                                    SQLUSMALLINT column,
                                                    std::u16string& staging,
                                                    SQLLEN* indicator) noexcept
    {
        return SQLBindCol(
            stmt, column, SQL_C_WCHAR, staging.data(), static_cast<SQLLEN>(staging.size() * sizeof(char16_t)), indicator);
    }

    /// @brief Unbinds @p column (data and indicator) after its staging buffer could not be bound again, so
    /// the driver keeps no pointer to storage that has moved. @p indicator is left at @c SQL_NO_TOTAL: the
    /// next row is then read through @c SQLGetData, and the staging buffer bound again.
    /// @param stmt The statement handle the column is bound on.
    /// @param column The 1-based column index.
    /// @param indicator The column's length/indicator buffer.
    inline void UnbindUtf16Staging(SQLHSTMT stmt, SQLUSMALLINT column, SQLLEN* indicator) noexcept
    {
        (void) SQLBindCol(stmt, column, SQL_C_WCHAR, nullptr, 0, nullptr);
        *indicator = SQL_NO_TOTAL;
    }

    /// @brief Binds the staging buffer @p staging to @p column again, or unbinds the column (see
    /// UnbindUtf16Staging()) and fails with the driver's error.
    /// @param stmt The statement handle the column is bound on.
    /// @param column The 1-based column index.
    /// @param staging The staging buffer to bind.
    /// @param indicator The column's length/indicator buffer.
    /// @throws SqlException The driver's error when it refuses the bind.
    inline void RequireUtf16StagingBound(SQLHSTMT stmt, SQLUSMALLINT column, std::u16string& staging, SQLLEN* indicator)
    {
        if (SQL_SUCCEEDED(BindUtf16Staging(stmt, column, staging, indicator)))
            return;
        // The diagnostics are read before the unbind replaces them; the column is unbound on every exit.
        auto info = [&] {
            try
            {
                return Driver::Odbc::Diagnose(Driver::Odbc::Statement { .handle = stmt });
            }
            catch (...)
            {
                UnbindUtf16Staging(stmt, column, indicator);
                throw;
            }
        }();
        UnbindUtf16Staging(stmt, column, indicator);
        throw SqlException(std::move(info));
    }

    /// @brief Reads the current row's text out of a UTF-16 staging buffer bound with @c SQLBindCol.
    ///
    /// The staging buffer is bound as long as the column binding, so it is never shrunk: the row's text is
    /// returned as a view into it. Only a value longer than the buffer (known total) grows it: the whole
    /// value is read with @c SQLGetData and the column is re-bound to the grown buffer, so later rows of
    /// that length fit without another re-read. A driver that cannot read a bound column again (MS SQL
    /// Server) fails the fetch with 22001 instead (see ThrowBoundValueNotReadable()).
    ///
    /// @param stmt The statement handle the column is bound on.
    /// @param column The 1-based column index.
    /// @param staging The bound staging buffer; its size is the bound capacity in UTF-16 code units,
    ///                including the slot for the null terminator the driver writes.
    /// @param indicator The column's length/indicator buffer.
    /// @return The row's text (empty on NULL); valid until the next fetch.
    /// @throws SqlException 22001 when the value is longer than the buffer and cannot be read again. The
    ///         callers are post-process callbacks, which the fetch runs inside its exception handler.
    /// @param getData Reads a chunk of the column as @c SQL_C_WCHAR (see ReadBoundValueOfUnknownLength()).
    template <typename GetData>
    std::u16string_view ReadBoundUtf16Staging(
        SQLHSTMT stmt, SQLUSMALLINT column, std::u16string& staging, SQLLEN* indicator, GetData const& getData)
    {
        if (*indicator == SQL_NULL_DATA)
            return {};
        if (*indicator == SQL_NO_TOTAL)
        {
            // Longer than the buffer, length unknown: read it again in full. The read may have moved the
            // staging buffer when it fails half-way too, so the column is bound to it again on every exit
            // (or unbound, should that bind fail): the binding outlives this row, and the driver must never
            // write into freed storage.
            auto read = std::size_t { 0 };
            try
            {
                read = Driver::Odbc::ReadBoundValueOfUnknownLength<ContainerBufferOperations, sizeof(char16_t), 0>(
                    stmt, column, SQL_C_WCHAR, &staging, indicator, getData);
            }
            catch (...)
            {
                // The failed read is the error to report.
                if (!SQL_SUCCEEDED(BindUtf16Staging(stmt, column, staging, indicator)))
                    UnbindUtf16Staging(stmt, column, indicator);
                throw;
            }
            RequireUtf16StagingBound(stmt, column, staging, indicator);
            return { staging.data(), read };
        }

        auto const totalChars = static_cast<size_t>(*indicator) / sizeof(char16_t);
        if (totalChars < staging.size())
            return { staging.data(), totalChars };

        // Truncated with a known total: grow, re-read the whole value, and bind the grown buffer.
        auto const totalBytes = *indicator;
        staging.resize(totalChars + 1);
        auto const bufferLength = static_cast<SQLLEN>(staging.size() * sizeof(char16_t));
        auto const rv = getData(staging.data(), bufferLength, indicator);
        if (!SQL_SUCCEEDED(rv))
        {
            // The failed read is the error to report: it is taken from the handle before the bind replaces
            // the handle's diagnostics, and a bind that fails too only unbinds the column.
            try
            {
                Driver::Odbc::ThrowBoundValueNotReadable(stmt, column, totalBytes);
            }
            catch (...)
            {
                if (!SQL_SUCCEEDED(BindUtf16Staging(stmt, column, staging, indicator)))
                    UnbindUtf16Staging(stmt, column, indicator);
                throw; // the next rows fit the grown buffer
            }
        }
        RequireUtf16StagingBound(stmt, column, staging, indicator);
        return { staging.data(), totalChars };
    }

    /// @brief ReadBoundUtf16Staging() reading through @c SQLGetData.
    /// @return The row's text (empty on NULL); valid until the next fetch.
    inline std::u16string_view ReadBoundUtf16Staging(SQLHSTMT stmt,
                                                     SQLUSMALLINT column,
                                                     std::u16string& staging,
                                                     SQLLEN* indicator)
    {
        return ReadBoundUtf16Staging(
            stmt, column, staging, indicator, [&](SQLPOINTER target, SQLLEN length, SQLLEN* lengthIndicator) {
                return SQLGetData(stmt, column, SQL_C_WCHAR, target, length, lengthIndicator);
            });
    }

    template <typename StringType>
    SQLRETURN BindOutputColumnNonUtf16Unicode(Driver::Odbc::Statement& stmt,
                                              SqlColumnIndex column,
                                              StringType* result,
                                              SqlIndicator* indicator,
                                              SqlDataBinderCallback& cb) noexcept
    {
        using CharType = StringType::value_type;

        // Owned by the post-process callback, which lives exactly as long as the column binding.
        auto u16String = std::make_shared<std::u16string>();
        // At least the minimum size and a slot for the terminator the driver writes: the variable may still
        // hold a shorter previous value when it is bound again.
        u16String->resize(
            (std::max) (result->size(), cb.MinimumOutputColumnSize(column, SqlOutputColumnLength::Characters) + 1));

        cb.PlanPostProcessOutputColumn([stmt, column, result, indicator, u16String]() {
            auto const text = ReadBoundUtf16Staging(stmt.handle, column, *u16String, indicator);

            if constexpr (sizeof(typename StringType::value_type) == 1)
                *result = ToUtf8(text);
            else if constexpr (sizeof(typename StringType::value_type) == 4)
            {
                auto const u32String = ToUtf32(text);
                *result = StringType {
                    (CharType const*) u32String.data(),
                    (CharType const*) u32String.data() + u32String.size(),
                };
            }

            // The UTF-16 binder applies StringTraits::PostProcessOutputColumn (if present) so that
            // FIXED_SIZE_RIGHT_TRIMMED strings strip the trailing CHAR(N)/NCHAR(N) padding the server
            // returned. The UTF-32 / UTF-8 path constructs *result above, which preserves the padding,
            // so we have to invoke the same post-process here. The synthetic indicator is the
            // result's own byte count: PostProcessOutputColumn divides by sizeof(CharType) to get
            // the char count, and TrimRight then walks back over trailing whitespace/null.
            using StringTraits = SqlBasicStringOperations<StringType>;
            if constexpr (requires { StringTraits::PostProcessOutputColumn(result, *indicator); })
            {
                if (*indicator != SQL_NULL_DATA && *indicator != SQL_NO_TOTAL)
                {
                    auto const syntheticIndicator = static_cast<SQLLEN>(StringTraits::Size(result) * sizeof(CharType));
                    StringTraits::PostProcessOutputColumn(result, syntheticIndicator);
                }
            }
        });

        return SQLBindCol(stmt.handle,
                          column,
                          SQL_C_WCHAR,
                          static_cast<SQLPOINTER>(u16String->data()),
                          static_cast<SQLLEN>(u16String->size() * sizeof(char16_t)),
                          indicator);
    }
#endif

    /// Whether narrow text that is not ASCII is bound as UTF-16 to be stored as it is.
    ///
    /// SQL Server and PostgreSQL's driver otherwise read it in a code page: the character is replaced when that page
    /// lacks it, also for a Unicode column.
    ///
    /// On Windows, narrow text for SQL Server is in the code page of the process, and its driver converts it from there
    /// and back into it when it is read. Binding it as UTF-8 would not match the reads, nor the rows stored before.
    /// @param serverType The server.
    /// @return True for PostgreSQL, and for SQL Server except on Windows.
    [[nodiscard]] constexpr bool NeedsWideBindingUnlessAscii(SqlServerType serverType) noexcept
    {
#if defined(_WIN32)
        return serverType == SqlServerType::POSTGRESQL;
#else
        return serverType == SqlServerType::MICROSOFT_SQL || serverType == SqlServerType::POSTGRESQL;
#endif
    }

    /// How the narrow text @p text is bound: as the connection prescribes, except that SQL Server gets UTF-8 text that
    /// is not ASCII as UTF-16 (see NeedsWideBindingUnlessAscii()). Text that is not UTF-8 stays as it is, in the code page
    /// of its author. ASCII text stays narrow too, which leaves the index of a @c VARCHAR column usable.
    /// @param text The text.
    /// @param cb The binder callback.
    /// @return The binding.
    [[nodiscard]] inline NarrowTextBinding NarrowTextBindingFor(std::string_view text, SqlDataBinderCallback const& cb)
    {
        auto const binding = cb.NarrowTextBindingMode();
        if (binding == NarrowTextBinding::Narrow && NeedsWideBindingUnlessAscii(cb.ServerType()) && !IsAscii(text)
            && IsValidUtf8(text))
            return NarrowTextBinding::WideFromUtf8;
        return binding;
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// The SQL type and column size a text parameter is described with.
    struct OdbcTextParameterType
    {
        SQLSMALLINT sqlType;
        SQLULEN columnSize;
    };

    /// Describes a text parameter of @p length characters.
    ///
    /// A long text is @c VARCHAR(MAX) / @c NVARCHAR(MAX) on SQL Server, which its driver describes as an unlimited
    /// size, 0: @c SQL_LONGVARCHAR is the type @c text there, which cannot be compared with anything.
    /// @param serverType The server.
    /// @param length The length in characters.
    /// @param wide Whether the text is UTF-16.
    /// @return The type and size.
    [[nodiscard]] constexpr OdbcTextParameterType TextParameterType(SqlServerType serverType,
                                                                    std::size_t length,
                                                                    bool wide) noexcept
    {
        auto const shortType = static_cast<SQLSMALLINT>(wide ? SQL_WVARCHAR : SQL_VARCHAR);
        if (length <= SqlOptimalMaxColumnSize)
            return { .sqlType = shortType, .columnSize = NonZeroColumnSize(length) };
        if (serverType == SqlServerType::MICROSOFT_SQL)
            return { .sqlType = shortType, .columnSize = 0 };
        return { .sqlType = static_cast<SQLSMALLINT>(wide ? SQL_WLONGVARCHAR : SQL_LONGVARCHAR), .columnSize = length };
    }
#endif

    /// Converts narrow @p text to UTF-16 as @p binding prescribes (UTF-8, or the process ANSI code page).
    inline std::u16string NarrowTextToUtf16(std::string_view text, NarrowTextBinding binding)
    {
        if (binding == NarrowTextBinding::WideFromProcessCodePage)
            return ToUtf16(std::string { text });
        return ToUtf16(std::u8string_view { reinterpret_cast<char8_t const*>(text.data()), text.size() });
    }

    /// Converts UTF-16 @p text to narrow text as @p binding prescribes (UTF-8, or the process ANSI code page).
    inline std::string Utf16ToNarrowText(std::u16string_view text, NarrowTextBinding binding)
    {
        if (binding == NarrowTextBinding::WideFromProcessCodePage)
            return ToLocaleString(text);
        auto const u8String = ToUtf8(text);
        return { reinterpret_cast<char const*>(u8String.data()), u8String.size() };
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Binds narrow @p text as a @c SQL_C_WCHAR input parameter, converted to UTF-16 as @p binding prescribes.
    ///
    /// The driver then converts the text to the database encoding itself, so it never interprets
    /// the narrow bytes in an encoding of its own choosing.
    inline SqlResult BindNarrowTextAsUtf16(Driver::Odbc::Statement& stmt,
                                           SqlColumnIndex column,
                                           std::string_view text,
                                           NarrowTextBinding binding,
                                           SqlDataBinderCallback& cb) noexcept
    {
        auto u16String = std::make_shared<std::u16string>(NarrowTextToUtf16(text, binding));
        auto const charCount = u16String->size();
        auto const byteCount = charCount * sizeof(char16_t);
        auto const [sqlType, columnSize] = TextParameterType(cb.ServerType(), charCount, true);

        SQLLEN* indicator = cb.ProvideInputIndicator();
        *indicator = static_cast<SQLLEN>(byteCount);

        return detail::KeepAliveIfBound(cb,
                                        column,
                                        u16String,
                                        Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                                                column,
                                                                                SQL_PARAM_INPUT,
                                                                                SQL_C_WCHAR,
                                                                                sqlType,
                                                                                columnSize,
                                                                                0,
                                                                                (SQLPOINTER) u16String->data(),
                                                                                static_cast<SQLLEN>(byteCount),
                                                                                indicator)));
    }
#endif

} // namespace detail

// SqlDataBinder<> specialization for ANSI character strings
template <typename AnsiStringType>
    requires SqlBasicStringBinderConcept<AnsiStringType, char>
struct SqlDataBinder<AnsiStringType>
{
    using ValueType = AnsiStringType;
    using CharType = char;
    using StringTraits = SqlBasicStringOperations<AnsiStringType>;

    static constexpr auto ColumnType = StringTraits::ColumnType;

    /// The characters of @p value.
    [[nodiscard]] static std::string_view TextOf(AnsiStringType const& value) noexcept
    {
        return { StringTraits::Data(&value), StringTraits::Size(&value) };
    }

    /// Whether the characters of @p value can be bound where they are, in a batch over many of them: ASCII text is the
    /// same in every encoding, any other has to be converted on some servers (see detail::NarrowTextBindingFor()).
    /// @param value The text.
    /// @param serverType The server it is bound for.
    /// @return True when it needs no conversion.
    [[nodiscard]] static bool BindsInPlace(AnsiStringType const& value, SqlServerType serverType) noexcept
    {
        return !detail::NeedsWideBindingUnlessAscii(serverType) || detail::IsAscii(TextOf(value));
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             AnsiStringType const& value,
                                                             SqlDataBinderCallback& cb) noexcept
    {
        // Drivers that would reinterpret SQL_C_CHAR bytes in an encoding of their own get the text as UTF-16:
        // psqlODBC on Windows reads them as the system code page although the library treats them as UTF-8,
        // and the SQLite driver's OEMCP option reads them as the thread's ANSI code page instead of the process
        // one. The driver then converts the UTF-16 to the database encoding itself. See
        // SqlConnection::NarrowTextBindingMode.
        // SQL Server's driver would replace what the code page lacks; see detail::NarrowTextBindingFor().
        if (auto const binding = detail::NarrowTextBindingFor(TextOf(value), cb);
            binding != detail::NarrowTextBinding::Narrow)
            return detail::BindNarrowTextAsUtf16(stmt, column, TextOf(value), binding, cb);

        auto const charCount = StringTraits::Size(&value);
        auto const [sqlType, columnSize] = detail::TextParameterType(cb.ServerType(), charCount, false);

        SQLLEN* indicator = cb.ProvideInputIndicator();
        *indicator = static_cast<SQLLEN>(charCount);

        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_CHAR,
                                                       sqlType,
                                                       columnSize,
                                                       0,
                                                       (SQLPOINTER) StringTraits::Data(&value),
                                                       0,
                                                       indicator));
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                                  SqlColumnIndex column,
                                                                  AnsiStringType const* values,
                                                                  size_t rowCount,
                                                                  SqlDataBinderCallback& cb) noexcept
    {
        // One bind describes all rows, so one row that is not ASCII makes the column UTF-16.
        auto const texts = std::span { values, rowCount };
        if (auto const binding = cb.NarrowTextBindingMode(); binding == detail::NarrowTextBinding::WideFromProcessCodePage)
            return BatchInputParameterAsUtf16(stmt, column, values, rowCount, binding, cb);
        if (!std::ranges::all_of(texts, [&](auto const& value) { return BindsInPlace(value, cb.ServerType()); })
            && std::ranges::all_of(texts, [](auto const& value) { return detail::IsValidUtf8(TextOf(value)); }))
            return BatchInputParameterAsUtf16(stmt, column, values, rowCount, detail::NarrowTextBinding::WideFromUtf8, cb);

        size_t maxLen = 0;
        SQLLEN* indicators = cb.ProvideInputIndicators(rowCount);
        for (size_t i = 0; i < rowCount; ++i)
        {
            auto const len = StringTraits::Size(&values[i]);
            indicators[i] = static_cast<SQLLEN>(len);
            if (len > maxLen)
                maxLen = len;
        }

        auto const [sqlType, columnSize] = detail::TextParameterType(cb.ServerType(), maxLen, false);

        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_CHAR,
                                                       sqlType,
                                                       columnSize,
                                                       0,
                                                       (SQLPOINTER) values,
                                                       sizeof(AnsiStringType),
                                                       indicators));
    }

    /// Binds a column-wise batch of narrow strings as @c SQL_C_WCHAR, converted to UTF-16 as @p binding prescribes.
    ///
    /// The converted rows are laid out in one buffer with a fixed per-row stride, which the column-wise
    /// parameter array addresses through the bind's buffer length; the statement keeps the buffer until the batch has
    /// executed.
    static SqlResult BatchInputParameterAsUtf16(Driver::Odbc::Statement& stmt,
                                                SqlColumnIndex column,
                                                AnsiStringType const* values,
                                                size_t rowCount,
                                                detail::NarrowTextBinding binding,
                                                SqlDataBinderCallback& cb) noexcept
    {
        auto rows = std::vector<std::u16string> {};
        rows.reserve(rowCount);
        auto maxChars = size_t { 0 };
        for (auto const& value: std::span { values, rowCount })
        {
            rows.emplace_back(
                detail::NarrowTextToUtf16({ StringTraits::Data(&value), StringTraits::Size(&value) }, binding));
            maxChars = (std::max) (maxChars, rows.back().size());
        }
        auto const rowStride = maxChars + 1;

        auto buffer = std::make_shared<std::u16string>(rowCount * rowStride, u'\0');
        SQLLEN* indicators = cb.ProvideInputIndicators(rowCount);
        for (auto const rowIndex: std::views::iota(size_t { 0 }, rowCount))
        {
            auto const& row = rows[rowIndex];
            std::ranges::copy(row, buffer->begin() + static_cast<std::ptrdiff_t>(rowIndex * rowStride));
            indicators[rowIndex] = static_cast<SQLLEN>(row.size() * sizeof(char16_t));
        }

        auto const [sqlType, columnSize] = detail::TextParameterType(cb.ServerType(), maxChars, true);
        return detail::KeepAliveIfBound(
            cb,
            column,
            buffer,
            Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                    column,
                                                    SQL_PARAM_INPUT,
                                                    SQL_C_WCHAR,
                                                    sqlType,
                                                    columnSize,
                                                    0,
                                                    (SQLPOINTER) buffer->data(),
                                                    static_cast<SQLLEN>(rowStride * sizeof(char16_t)),
                                                    indicators)));
    }

    /// Binds an inline fixed-capacity string column of a native row-wise batch zero-copy.
    ///
    /// Only available for fixed-capacity string types (those exposing @c ::Capacity, e.g.
    /// @c SqlFixedString / @c SqlAnsiString), whose character buffer is stored inline in the object —
    /// so each row's characters are addressed at @c Data(elem0) + i*rowStride and bound directly,
    /// while per-row lengths are supplied through a temporary row-strided indicator buffer. Heap-backed
    /// strings (e.g. @c std::string) do not satisfy the constraint and use the soft batch path.
    ///
    /// @note This binds @c SQL_C_CHAR without a conversion to UTF-16, so the caller takes the per-row path for text
    /// that needs one (see @ref BindsInPlace).
    /// @note PRE (guaranteed by the caller): row-wise binding with @c SQL_ATTR_PARAM_BIND_TYPE ==
    /// @p rowStride and @c rowStride % alignof(SQLLEN) == 0.
    static SqlResult BatchRowWiseInputParameter(Driver::Odbc::Statement& stmt,
                                                SqlColumnIndex column,
                                                AnsiStringType const* elem0,
                                                std::size_t rowStride,
                                                std::size_t rowCount,
                                                SqlDataBinderCallback& cb) noexcept
        requires requires { AnsiStringType::Capacity; }
    {
        auto const* sourceBytes = reinterpret_cast<std::byte const*>(elem0);
        auto* const indicatorBytes = cb.ProvideBatchStagingBuffer(((rowCount - 1) * rowStride) + sizeof(SQLLEN));
        for (auto const i: std::views::iota(std::size_t { 0 }, rowCount))
        {
            auto const& str = *reinterpret_cast<AnsiStringType const*>(sourceBytes + (i * rowStride));
            *reinterpret_cast<SQLLEN*>(indicatorBytes + (i * rowStride)) = static_cast<SQLLEN>(StringTraits::Size(&str));
        }

        return BatchRowWiseBindInline(stmt, column, elem0, reinterpret_cast<SQLLEN*>(indicatorBytes), cb.ServerType());
    }

    /// Issues the row-wise @c SQLBindParameter for an inline fixed-capacity string array.
    ///
    /// @p elem0 points at row 0's string; the driver strides its character buffer by the statement's
    /// @c SQL_ATTR_PARAM_BIND_TYPE. @p indicators is a caller-prepared row-strided buffer whose per-row
    /// slot already holds the string length, or @c SQL_NULL_DATA for a NULL row. Shared by the
    /// non-optional row-wise binder and the @c std::optional row-wise binder so the bind incantation
    /// (and its @c Capacity / buffer-length arithmetic) lives in exactly one place.
    static SqlResult BatchRowWiseBindInline(Driver::Odbc::Statement& stmt,
                                            SqlColumnIndex column,
                                            AnsiStringType const* elem0,
                                            SqlIndicator* indicators,
                                            SqlServerType serverType) noexcept
        requires requires { AnsiStringType::Capacity; }
    {
        auto const [sqlType, columnSize] = detail::TextParameterType(serverType, AnsiStringType::Capacity, false);
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_CHAR,
                                                       sqlType,
                                                       columnSize,
                                                       0,
                                                       (SQLPOINTER) StringTraits::Data(elem0),
                                                       static_cast<SQLLEN>(AnsiStringType::Capacity) + 1,
                                                       indicators));
    }

    /// Binds an array of @c std::optional<fixed-capacity-string> in a native row-wise batch zero-copy.
    ///
    /// Mirrors @ref BatchRowWiseInputParameter but is NULL-aware: each row's indicator slot holds the
    /// contained string's length when the optional is engaged, or @c SQL_NULL_DATA when disengaged. The
    /// bind then targets row 0's contained character buffer and the driver strides by @p rowStride. Only
    /// the address of the contained string is taken — disengaged storage is never read (its indicator is
    /// @c SQL_NULL_DATA, so the driver ignores those bytes).
    ///
    /// This is the delegation target for @c SqlDataBinder<std::optional<T>>::BatchRowWiseInputParameter
    /// when @p T is a length-bearing inline type (i.e. a fixed-capacity string).
    ///
    /// @note PRE (guaranteed by the caller): row-wise binding with @c SQL_ATTR_PARAM_BIND_TYPE ==
    /// @p rowStride and @c rowStride % alignof(SQLLEN) == 0.
    static SqlResult BatchRowWiseInputParameterOptional(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        std::optional<AnsiStringType> const* elem0,
                                                        std::size_t rowStride,
                                                        std::size_t rowCount,
                                                        SqlDataBinderCallback& cb) noexcept
        requires requires { AnsiStringType::Capacity; }
    {
        using OptionalType = std::optional<AnsiStringType>;

        // Offset of the contained string within the optional (see detail::OptionalValueOffset).
        auto const valueOffset = detail::OptionalValueOffset<AnsiStringType>();

        auto const* sourceBytes = reinterpret_cast<std::byte const*>(elem0);
        auto* const indicatorBytes = cb.ProvideBatchStagingBuffer(((rowCount - 1) * rowStride) + sizeof(SQLLEN));
        for (auto const i: std::views::iota(std::size_t { 0 }, rowCount))
        {
            auto const& optional = *reinterpret_cast<OptionalType const*>(sourceBytes + (i * rowStride));
            *reinterpret_cast<SQLLEN*>(indicatorBytes + (i * rowStride)) =
                optional.has_value() ? static_cast<SQLLEN>(StringTraits::Size(std::addressof(*optional)))
                                     : SQLLEN { SQL_NULL_DATA };
        }

        // Bind at row 0's contained string buffer (address only; disengaged storage is never read).
        auto const* containedRow0 = reinterpret_cast<AnsiStringType const*>(sourceBytes + valueOffset);
        return BatchRowWiseBindInline(
            stmt, column, containedRow0, reinterpret_cast<SQLLEN*>(indicatorBytes), cb.ServerType());
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           AnsiStringType* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& cb) noexcept
    {
        // Read narrow strings back through UTF-16 + SQL_C_WCHAR where InputParameter writes them that way,
        // converting with the same encoding. (Self-contained rather than reusing BindOutputColumnNonUtf16Unicode,
        // which assumes a std::basic_string result and so does not cover SqlText / fixed-capacity narrow strings.)
        if (auto const binding = cb.NarrowTextBindingMode(); binding != detail::NarrowTextBinding::Narrow)
        {
            // The staging buffer is owned by the post-process callback, which lives exactly as long as
            // the column binding, so the driver writes into live memory on every fetch of the result set.
            auto u16String = std::make_shared<std::u16string>();
            u16String->resize((std::max) (static_cast<std::size_t>(StringTraits::Size(result)),
                                          cb.MinimumOutputColumnSize(column, SqlOutputColumnLength::Characters) + 1));

            cb.PlanPostProcessOutputColumn([stmt, column, result, indicator, u16String, binding]() {
                auto const narrowText = detail::Utf16ToNarrowText(
                    detail::ReadBoundUtf16Staging(stmt.handle, column, *u16String, indicator), binding);
                // Resize may clamp to a fixed-capacity string's Capacity; copy only the post-clamp
                // length so a multi-byte expansion never overruns the inline buffer.
                StringTraits::Resize(result, static_cast<SQLLEN>(narrowText.size()));
                std::memcpy(StringTraits::Data(result), narrowText.data(), StringTraits::Size(result));

                if constexpr (requires { StringTraits::PostProcessOutputColumn(result, *indicator); })
                    if (*indicator != SQL_NULL_DATA && *indicator != SQL_NO_TOTAL)
                    {
                        auto const syntheticIndicator = static_cast<SQLLEN>(StringTraits::Size(result));
                        StringTraits::PostProcessOutputColumn(result, syntheticIndicator);
                    }
            });

            return Driver::Odbc::ToResult(SQLBindCol(stmt.handle,
                                                     column,
                                                     SQL_C_WCHAR,
                                                     static_cast<SQLPOINTER>(u16String->data()),
                                                     static_cast<SQLLEN>(u16String->size() * sizeof(char16_t)),
                                                     indicator));
        }

        if constexpr (requires { AnsiStringType::Capacity; })
            StringTraits::Resize(result, AnsiStringType::Capacity);
        else if (auto const columnSize = cb.MinimumOutputColumnSize(column, SqlOutputColumnLength::Octets) + 1;
                 StringTraits::Size(result) < columnSize)
            // At least the column's byte length and the terminator the driver writes into the bound buffer:
            // the variable may still hold a shorter previous value when it is bound again.
            StringTraits::Resize(result, static_cast<SQLLEN>(columnSize));

        // Per ODBC spec, BufferLength for SQL_C_CHAR must include space for the
        // null terminator. SqlFixedString<N> backs its data with _data[N+1] for
        // exactly this reason; pass Capacity+1 to let the driver write a full
        // N-char value plus null. Dynamic strings keep the current behaviour.
        SQLLEN const bufferLength = [&]() -> SQLLEN {
            if constexpr (requires { AnsiStringType::Capacity; })
                return static_cast<SQLLEN>(AnsiStringType::Capacity) + 1;
            else
                return static_cast<SQLLEN>(StringTraits::Size(result));
        }();

        if constexpr (requires { StringTraits::PostProcessOutputColumn(result, *indicator); })
            // Fixed-capacity storage: the bound buffer never moves and the length comes from the
            // indicator alone, so nothing needs restoring between fetches.
            cb.PlanPostProcessOutputColumn(
                [indicator, result]() { StringTraits::PostProcessOutputColumn(result, *indicator); });
        else
        {
            cb.PlanPostProcessOutputColumn(
                [stmt, column, indicator, result]() mutable { PostProcessOutputColumn(stmt, column, result, indicator); });
            Driver::Odbc::PlanBoundBufferRestore<StringTraits, 1, 0>(column, SQL_C_CHAR, result, indicator, cb);
        }

        return Driver::Odbc::ToResult(
            SQLBindCol(stmt.handle, column, SQL_C_CHAR, (SQLPOINTER) StringTraits::Data(result), bufferLength, indicator));
    }

    static void PostProcessOutputColumn(Driver::Odbc::Statement& stmt,
                                        SqlColumnIndex column,
                                        AnsiStringType* result,
                                        SqlIndicator* indicator)
    {
        // Now resize the string to the actual length of the data
        // NB: If the indicator is greater than the buffer size, we have a truncation.
        if (*indicator == SQL_NO_TOTAL)
        {
            // Longer than the buffer, length unknown: read it again in full.
            auto const read = Driver::Odbc::ReadBoundValueOfUnknownLength<StringTraits, 1, 0>(
                stmt.handle, column, SQL_C_CHAR, result, indicator);
            StringTraits::Resize(result, static_cast<SQLLEN>(read));
        }
        else if (*indicator == SQL_NULL_DATA)
        {
            // We have a NULL value
            StringTraits::Resize(result, 0);
        }
        else if (*indicator < static_cast<SQLLEN>(StringTraits::Size(result)))
        {
            // The bound buffer holds Size bytes including the NUL terminator the driver appends, so a
            // value fits only when it is shorter than that; one of exactly Size bytes lost its last byte.
            StringTraits::Resize(result, *indicator);
        }
        else
        {
            // We have a truncation and the server knows how much data is left.
            // Extend the buffer and fetch the rest via SQLGetData.

            auto const totalCharsRequired = *indicator;
            StringTraits::Resize(result, totalCharsRequired + 1);
            auto const sqlResult =
                SQLGetData(stmt.handle, column, SQL_C_CHAR, StringTraits::Data(result), totalCharsRequired + 1, indicator);
            if (!SQL_SUCCEEDED(sqlResult))
                Driver::Odbc::ThrowBoundValueNotReadable(stmt.handle, column, totalCharsRequired);
            assert(*indicator == totalCharsRequired);
            StringTraits::Resize(result, totalCharsRequired);
        }
    }

    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    static SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                               SqlColumnIndex column,
                               AnsiStringType* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb) noexcept
    {
        // Fetch narrow strings via UTF-16 + SQL_C_WCHAR where InputParameter writes them that way,
        // symmetric with InputParameter / OutputColumn.
        if (auto const binding = cb.NarrowTextBindingMode(); binding != detail::NarrowTextBinding::Narrow)
        {
            auto u16String = std::u16string {};
            auto const sqlResult = detail::GetColumnUtf16(stmt, column, &u16String, indicator, cb);
            if (!SQL_SUCCEEDED(sqlResult))
                return Driver::Odbc::ToResult(sqlResult);

            auto const narrowText = detail::Utf16ToNarrowText(u16String, binding);
            // Resize may clamp to a fixed-capacity string's Capacity, so copy only what fits
            // (StringTraits::Size reflects the post-clamp length) to avoid overrunning the buffer.
            StringTraits::Resize(result, static_cast<SQLLEN>(narrowText.size()));
            std::memcpy(StringTraits::Data(result), narrowText.data(), StringTraits::Size(result));
            // Apply the type's post-processing (e.g. FIXED_SIZE_RIGHT_TRIMMED strips the CHAR(N)
            // padding the server returned), matching the narrow GetColumn path. The
            // synthetic indicator is the result's own byte count.
            if constexpr (requires { StringTraits::PostProcessOutputColumn(result, *indicator); })
                if (*indicator != SQL_NULL_DATA && *indicator != SQL_NO_TOTAL)
                    StringTraits::PostProcessOutputColumn(result, static_cast<SQLLEN>(StringTraits::Size(result)));
            return Driver::Odbc::ToResult(sqlResult);
        }

        if constexpr (requires { AnsiStringType::Capacity; })
        {
            StringTraits::Resize(result, AnsiStringType::Capacity);
            // BufferLength for SQL_C_CHAR must include space for the null terminator;
            // _data is sized N+1 to accommodate it.
            SQLRETURN const rv = SQLGetData(
                stmt.handle, column, SQL_C_CHAR, StringTraits::Data(result), AnsiStringType::Capacity + 1, indicator);
            if (rv == SQL_SUCCESS || rv == SQL_NO_DATA)
            {
                if (*indicator == SQL_NULL_DATA)
                    StringTraits::Resize(result, 0);
                else if (*indicator != SQL_NO_TOTAL)
                    StringTraits::Resize(
                        result, static_cast<SQLLEN>((std::min) (AnsiStringType::Capacity, static_cast<size_t>(*indicator))));
            }
            if constexpr (requires { StringTraits::PostProcessOutputColumn(result, *indicator); })
                StringTraits::PostProcessOutputColumn(result, *indicator);
            return Driver::Odbc::ToResult(rv);
        }
        else
        {
            StringTraits::Reserve(result, detail::InitialCharBufferSize(stmt, column));
            size_t writeIndex = 0;
            *indicator = 0;
            while (true)
            {
                auto* const bufferStart = StringTraits::Data(result) + writeIndex;
                size_t const bufferSize = StringTraits::Size(result) - writeIndex;
                SQLRETURN const rv =
                    SQLGetData(stmt.handle, column, SQL_C_CHAR, bufferStart, static_cast<SQLLEN>(bufferSize), indicator);
                switch (rv)
                {
                    case SQL_NO_DATA:
                        // The parts read so far were all there is.
                        StringTraits::Resize(result, static_cast<SQLLEN>(writeIndex));
                        *indicator = static_cast<SQLLEN>(StringTraits::Size(result));
                        return SqlResult::Success;
                    case SQL_SUCCESS:
                        // last successive call
                        if (*indicator != SQL_NULL_DATA)
                        {
                            StringTraits::Resize(result, static_cast<SQLLEN>(writeIndex) + *indicator);
                            *indicator = static_cast<SQLLEN>(StringTraits::Size(result));
                        }
                        return SqlResult::Success;
                    case SQL_SUCCESS_WITH_INFO: {
                        // more data pending
                        if (*indicator == SQL_NO_TOTAL)
                        {
                            // We have a truncation and the server does not know how much data is left.
                            // The buffer must grow by more than the terminator, or a one-byte buffer never fills.
                            writeIndex += bufferSize - 1;
                            StringTraits::Resize(result, static_cast<SQLLEN>((2 * writeIndex) + 2));
                        }
                        else if (std::cmp_greater_equal(*indicator, bufferSize - 1))
                        {
                            // We have a truncation, and the driver tells how much data was left. It may count too
                            // little: Microsoft's gives the length on the server, where a character of a code page
                            // is one byte, and not that of the UTF-8 it delivers. So a full buffer is a truncation
                            // too, and the next one holds a character more, with the terminator.
                            constexpr SQLLEN RoomForCharacter = 4;
                            auto const remaining = *indicator - static_cast<SQLLEN>(bufferSize - 1);
                            writeIndex += bufferSize - 1;
                            StringTraits::Resize(result, static_cast<SQLLEN>(writeIndex) + remaining + RoomForCharacter + 1);
                        }
                        else
                        {
                            // We have no truncation and the server knows how much data is left.
                            StringTraits::Resize(result, static_cast<SQLLEN>(writeIndex) + *indicator);
                            return SqlResult::Success;
                        }
                        break;
                    }
                    default:
                        if constexpr (requires { StringTraits::PostProcessOutputColumn(result, *indicator); })
                            StringTraits::PostProcessOutputColumn(result, *indicator);
                        return Driver::Odbc::ToResult(rv);
                }
            }
        }
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the string's bytes as UTF-8 text with their length, zero-copy (@c BindText).
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The string; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb Keeps a converted text alive as long as the parameter's binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    AnsiStringType const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::Sqlite3BindString(stmt, column, StringTraits::Data(&value), StringTraits::Size(&value), cb);
    }

    /// Registers the reader of @p column, filling @p result on every fetch (bound once, correct for every row).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the text; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  AnsiStringType* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as UTF-8 text, verbatim (see @c detail::Sqlite3ReadString).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the text; cleared on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the read.
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               AnsiStringType* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadString(stmt, column, result, indicator);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string_view Inspect(AnsiStringType const& value) noexcept
    {
        return { StringTraits::Data(&value), StringTraits::Size(&value) };
    }
};

// SqlDataBinder<> specialization for UTF-16 strings
template <typename Utf16StringType>
    requires(SqlBasicStringBinderConcept<Utf16StringType, char16_t>
             || (SqlBasicStringBinderConcept<Utf16StringType, unsigned short>)
             || (SqlBasicStringBinderConcept<Utf16StringType, wchar_t> && sizeof(wchar_t) == 2))
struct SqlDataBinder<Utf16StringType>
{
    using ValueType = Utf16StringType;
    using CharType = std::remove_cvref_t<decltype(std::declval<Utf16StringType>()[0])>;
    using StringTraits = SqlBasicStringOperations<Utf16StringType>;

    static constexpr auto ColumnType = StringTraits::ColumnType;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static constexpr auto CType = SQL_C_WCHAR;

    static SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                    SqlColumnIndex column,
                                    Utf16StringType const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        // Bind UTF-16 input directly via SQL_C_WCHAR for every backend; the driver
        // converts to the server's encoding, including correct handling of UTF-16
        // surrogate pairs for supplementary-plane code points (emoji, CJK extension B+).
        using CharType = StringTraits::CharType;
        auto const* data = StringTraits::Data(&value);
        auto const sizeInBytes = StringTraits::Size(&value) * sizeof(CharType);
        auto const charCount = StringTraits::Size(&value);
        auto const [sqlType, columnSize] = detail::TextParameterType(cb.ServerType(), charCount, true);

        SQLLEN* indicator = cb.ProvideInputIndicator();
        *indicator = static_cast<SQLLEN>(sizeInBytes);

        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       CType,
                                                       sqlType,
                                                       columnSize,
                                                       0,
                                                       (SQLPOINTER) data,
                                                       static_cast<SQLLEN>(sizeInBytes),
                                                       indicator));
    }

    static SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                  SqlColumnIndex column,
                                  Utf16StringType* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& cb) noexcept
    {
        if constexpr (requires { Utf16StringType::Capacity; })
            StringTraits::Resize(result, Utf16StringType::Capacity);
        else if (auto const columnSize = cb.MinimumOutputColumnSize(column, SqlOutputColumnLength::Characters);
                 StringTraits::Size(result) < columnSize)
            // At least the column's length: the variable may still hold a shorter previous value.
            StringTraits::Resize(result, static_cast<SQLLEN>(columnSize));

        if constexpr (requires { StringTraits::PostProcessOutputColumn(result, *indicator); })
        {
            // Fixed-capacity storage: nothing to restore between fetches (see the narrow binder).
            cb.PlanPostProcessOutputColumn(
                [indicator, result]() { StringTraits::PostProcessOutputColumn(result, *indicator); });
        }
        else
        {
            Driver::Odbc::PlanBoundBufferRestore<StringTraits, sizeof(CharType), 1>(column, CType, result, indicator, cb);
            cb.PlanPostProcessOutputColumn([stmt, column, indicator, result]() {
                // Now resize the string to the actual length of the data
                // NB: If the indicator is greater than the buffer size, we have a truncation.
                if (*indicator == SQL_NULL_DATA)
                    StringTraits::Resize(result, 0);
                else if (*indicator == SQL_NO_TOTAL)
                {
                    // Longer than the buffer, length unknown: read it again in full.
                    auto const read = Driver::Odbc::ReadBoundValueOfUnknownLength<StringTraits, sizeof(CharType), 1>(
                        stmt.handle, column, CType, result, indicator);
                    StringTraits::Resize(result, static_cast<SQLLEN>(read));
                }
                else if (*indicator <= static_cast<SQLLEN>(result->size() * sizeof(char16_t)))
                    result->resize(static_cast<size_t>(*indicator) / sizeof(char16_t));
                else
                {
                    auto const totalCharsRequired = static_cast<size_t>(*indicator) / sizeof(char16_t);
                    auto const totalBytes = *indicator;
                    *indicator += sizeof(char16_t); // Add space to hold the null terminator
                    result->resize(totalCharsRequired);
                    auto const sqlResult =
                        SQLGetData(stmt.handle, column, SQL_C_WCHAR, result->data(), *indicator, indicator);
                    if (!SQL_SUCCEEDED(sqlResult))
                        Driver::Odbc::ThrowBoundValueNotReadable(stmt.handle, column, totalBytes);
                    assert(std::cmp_equal(*indicator, totalCharsRequired * sizeof(char16_t)));
                }
            });
        }
        return Driver::Odbc::ToResult(SQLBindCol(stmt.handle,
                                                 column,
                                                 CType,
                                                 (SQLPOINTER) StringTraits::Data(result),
                                                 (SQLLEN) ((StringTraits::Size(result) + 1) * sizeof(CharType)),
                                                 indicator));
    }

    static SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                               SqlColumnIndex column,
                               Utf16StringType* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb) noexcept
    {
        return Driver::Odbc::ToResult(detail::GetColumnUtf16(stmt, column, result, indicator, cb));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the string as UTF-16 text with its length, zero-copy (@c BindText16) when it is well-formed UTF-16; text with
    /// an unpaired surrogate is converted to UTF-8 as UTF-32 is.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The string; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb Keeps a converted text alive as long as the parameter's binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    Utf16StringType const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::Sqlite3BindString(stmt, column, StringTraits::Data(&value), StringTraits::Size(&value), cb);
    }

    /// Registers the reader of @p column, filling @p result on every fetch (bound once, correct for every row).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the text; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  Utf16StringType* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as UTF-16 text, verbatim (see @c detail::Sqlite3ReadString).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the text; cleared on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the read.
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               Utf16StringType* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadString(stmt, column, result, indicator);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(Utf16StringType const& value) noexcept
    {
        auto u8String = ToUtf8(detail::SqlViewHelper<Utf16StringType>::View(value));
        return std::string(reinterpret_cast<char const*>(u8String.data()), u8String.size());
    }
};

// SqlDataBinder<> specialization for UTF-32 strings
template <typename Utf32StringType>
    requires(SqlBasicStringBinderConcept<Utf32StringType, char32_t>
             || (SqlBasicStringBinderConcept<Utf32StringType, uint32_t>)
             || (SqlBasicStringBinderConcept<Utf32StringType, wchar_t> && sizeof(wchar_t) == 4))
struct SqlDataBinder<Utf32StringType>
{
    using ValueType = Utf32StringType;
    using CharType = Utf32StringType::value_type;
    using StringTraits = SqlBasicStringOperations<Utf32StringType>;

    static constexpr auto ColumnType = StringTraits::ColumnType;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                    SqlColumnIndex column,
                                    Utf32StringType const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        // Always go via UTF-16 + SQL_C_WCHAR; the driver handles encoding conversion
        // for the target server.
        auto u16String = std::make_shared<std::u16string>(ToUtf16(detail::SqlViewHelper<Utf32StringType>::View(value)));
        auto const* data = u16String->data();
        auto const charCount = u16String->size();
        auto const sizeInBytes = u16String->size() * sizeof(char16_t);
        auto const CType = SQLSMALLINT { SQL_C_WCHAR };
        auto const [sqlType, columnSize] = detail::TextParameterType(cb.ServerType(), charCount, true);

        SQLLEN* indicator = cb.ProvideInputIndicator();
        *indicator = static_cast<SQLLEN>(sizeInBytes);

        return detail::KeepAliveIfBound(cb,
                                        column,
                                        u16String,
                                        Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                                                column,
                                                                                SQL_PARAM_INPUT,
                                                                                CType,
                                                                                sqlType,
                                                                                columnSize,
                                                                                0,
                                                                                (SQLPOINTER) data,
                                                                                static_cast<SQLLEN>(sizeInBytes),
                                                                                indicator)));
    }

    static SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                  SqlColumnIndex column,
                                  Utf32StringType* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& cb) noexcept
    {
        return Driver::Odbc::ToResult(
            detail::BindOutputColumnNonUtf16Unicode<Utf32StringType>(stmt, column, result, indicator, cb));
    }

    static SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                               SqlColumnIndex column,
                               Utf32StringType* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb) noexcept
    {
        auto u16String = std::u16string {};
        auto const sqlResult = detail::GetColumnUtf16(stmt, column, &u16String, indicator, cb);
        if (!SQL_SUCCEEDED(sqlResult))
            return Driver::Odbc::ToResult(sqlResult);

        auto const u32String = ToUtf32(u16String);
        // A fixed-capacity target may hold fewer: copy only what Resize() gave room for.
        StringTraits::Resize(result, static_cast<SQLLEN>(u32String.size()));
        std::copy_n((CharType const*) u32String.data(), StringTraits::Size(result), StringTraits::Data(result));
        // As in the bound path: SqlTrimmedWideFixedString strips the padding the server returned.
        if constexpr (requires { StringTraits::PostProcessOutputColumn(result, *indicator); })
            if (*indicator != SQL_NULL_DATA)
                StringTraits::PostProcessOutputColumn(result,
                                                      static_cast<SQLLEN>(StringTraits::Size(result) * sizeof(CharType)));

        return Driver::Odbc::ToResult(sqlResult);
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the string converted to UTF-8 text; the statement keeps the converted text as long as the binding.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The string; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb Keeps a converted text alive as long as the parameter's binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    Utf32StringType const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::Sqlite3BindString(stmt, column, StringTraits::Data(&value), StringTraits::Size(&value), cb);
    }

    /// Registers the reader of @p column, filling @p result on every fetch (bound once, correct for every row).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the text; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  Utf32StringType* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as text, decoded from UTF-8 into code points (see @c
    /// detail::Sqlite3ReadString).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the text; cleared on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the read.
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               Utf32StringType* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadString(stmt, column, result, indicator);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(Utf32StringType const& value) noexcept
    {
        auto u8String = ToUtf8(detail::SqlViewHelper<Utf32StringType>::View(value));
        return std::string(reinterpret_cast<char const*>(u8String.data()), u8String.size());
    }
};

// SqlDataBinder<> specialization for UTF-8 strings
template <typename Utf8StringType>
    requires SqlBasicStringBinderConcept<Utf8StringType, char8_t>
struct SqlDataBinder<Utf8StringType>
{
    using ValueType = Utf8StringType;
    using CharType = char8_t;
    using StringTraits = SqlBasicStringOperations<Utf8StringType>;

    static constexpr auto ColumnType = StringTraits::ColumnType;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                    SqlColumnIndex column,
                                    Utf8StringType const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        // Always go via UTF-16 + SQL_C_WCHAR; the driver handles encoding conversion
        // for the target server.
        auto u16String = std::make_shared<std::u16string>(ToUtf16(detail::SqlViewHelper<Utf8StringType>::View(value)));

        auto const CType = SQL_C_WCHAR;
        auto const charCount = u16String->size();
        auto const byteCount = u16String->size() * sizeof(char16_t);
        auto const [sqlType, columnSize] = detail::TextParameterType(cb.ServerType(), charCount, true);

        SQLLEN* indicator = cb.ProvideInputIndicator();
        *indicator = static_cast<SQLLEN>(byteCount);

        return detail::KeepAliveIfBound(cb,
                                        column,
                                        u16String,
                                        Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                                                column,
                                                                                SQL_PARAM_INPUT,
                                                                                CType,
                                                                                sqlType,
                                                                                columnSize,
                                                                                0,
                                                                                (SQLPOINTER) u16String->data(),
                                                                                static_cast<SQLLEN>(byteCount),
                                                                                indicator)));
    }

    static SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                  SqlColumnIndex column,
                                  Utf8StringType* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& cb) noexcept
    {
        return Driver::Odbc::ToResult(
            detail::BindOutputColumnNonUtf16Unicode<Utf8StringType>(stmt, column, result, indicator, cb));
    }

    static SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                               SqlColumnIndex column,
                               Utf8StringType* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb) noexcept
    {
        auto u16String = std::u16string {};
        u16String.resize(result->size());
        auto const sqlReturn = detail::GetColumnUtf16(stmt, column, &u16String, indicator, cb);
        if (SQL_SUCCEEDED(sqlReturn))
            *result = ToUtf8(u16String);
        return Driver::Odbc::ToResult(sqlReturn);
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the string's bytes as UTF-8 text with their length, zero-copy (@c BindText).
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The string; it must stay alive and unchanged as long as the binding is executed.
    /// @param cb Keeps a converted text alive as long as the parameter's binding.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    Utf8StringType const& value,
                                    SqlDataBinderCallback& cb) noexcept
    {
        return detail::Sqlite3BindString(stmt, column, StringTraits::Data(&value), StringTraits::Size(&value), cb);
    }

    /// Registers the reader of @p column, filling @p result on every fetch (bound once, correct for every row).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the text; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  Utf8StringType* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as UTF-8 text, verbatim (see @c detail::Sqlite3ReadString).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the text; cleared on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the read.
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               Utf8StringType* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadString(stmt, column, result, indicator);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(Utf8StringType const& value) noexcept
    {
        // Pass data as-is
        return std::string(reinterpret_cast<char const*>(value.data()), value.size());
    }
};

} // namespace Lightweight
