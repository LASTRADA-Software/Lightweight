// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../SqlColumnTypeDefinitions.hpp"
#include "BasicStringBinder.hpp"
#include "Core.hpp"

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include "Sqlite3StringBinding.hpp"

    #include <span>
#endif

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <utility>
#include <vector>

namespace Lightweight
{

/// @brief Represents a binary data type.
///
/// This class is a thin wrapper around std::vector<uint8_t> to represent binary data types efficiently.
///
/// @ingroup DataTypes
class SqlBinary final: public std::vector<uint8_t>
{
  public:
    using std::vector<uint8_t>::vector;

    /// Three-way comparison operator. Compares the byte payload only — the private
    /// `_indicator` member is ODBC bookkeeping and must not influence equality.
    constexpr auto operator<=>(SqlBinary const& other) const noexcept
    {
        return static_cast<std::vector<uint8_t> const&>(*this) <=> static_cast<std::vector<uint8_t> const&>(other);
    }

    /// Equality operator derived from the spaceship comparison above.
    constexpr bool operator==(SqlBinary const& other) const noexcept
    {
        return static_cast<std::vector<uint8_t> const&>(*this) == static_cast<std::vector<uint8_t> const&>(other);
    }

  private:
    friend struct SqlDataBinder<SqlBinary>;

    /// The length indicator the ODBC driver reads the bound bytes' length from; a build without ODBC keeps it
    /// unused, so the type has the same layout in every build.
    [[maybe_unused]] mutable SqlIndicator _indicator = 0;
};

} // namespace Lightweight

/// Formats the bytes as SqlDynamicBinary does: printable ASCII characters as they are, others as `\xHH`.
template <>
struct std::formatter<Lightweight::SqlBinary>: std::formatter<std::string>
{
    /// @param value The bytes.
    /// @param ctx The context to write to.
    /// @return The end of what is written.
    auto format(Lightweight::SqlBinary const& value, format_context& ctx) const
    {
        auto text = std::string {};
        for (auto const byte: value)
        {
            if (byte >= 0x20 && byte <= 0x7E)
                text += static_cast<char>(byte);
            else
                text += std::format("\\x{:02X}", byte);
        }
        return std::formatter<std::string>::format(text, ctx);
    }
};

namespace Lightweight
{

template <>
struct SqlDataBinder<SqlBinary>
{
    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Binary { 255 };

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    static LIGHTWEIGHT_FORCE_INLINE SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                                             SqlColumnIndex column,
                                                             SqlBinary const& value,
                                                             SqlDataBinderCallback& /*cb*/) noexcept
    {
        value._indicator = static_cast<SQLLEN>(value.size());
        // An empty payload binds a 1-byte sentinel buffer and `ColumnSize == 1`; the
        // indicator still carries the real byte count (0), so the server stores an
        // empty BLOB. Required because psqlODBC rejects a null `ParameterValuePtr`
        // (HY000) and the MSSQL ODBC driver rejects `ColumnSize == 0` (HY104).
        static constexpr std::uint8_t emptySentinel = 0;
        bool const isEmpty = value.empty();
        auto const* dataPtr = isEmpty ? &emptySentinel : value.data();
        SQLULEN const columnSize = isEmpty ? SQLULEN { 1 } : static_cast<SQLULEN>(value.size());
        // A long binary parameter is sent to MS SQL Server as `image`, which cannot be compared, so
        // a SqlBinary in a WHERE clause failed with "varbinary and image are incompatible" (#618).
        // Mirrors SqlDynamicBinary: plain VARBINARY up to 8000 bytes, SQL Server's varbinary limit.
        constexpr std::size_t MaxVarBinaryBytes = 8000;
        auto const sqlType = static_cast<SQLSMALLINT>(value.size() > MaxVarBinaryBytes ? SQL_LONGVARBINARY : SQL_VARBINARY);
        return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                       column,
                                                       SQL_PARAM_INPUT,
                                                       SQL_C_BINARY,
                                                       sqlType,
                                                       columnSize,
                                                       0,
                                                       (SQLPOINTER) dataPtr,
                                                       0,
                                                       &value._indicator));
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult OutputColumn(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           SqlBinary* result,
                                                           SqlIndicator* indicator,
                                                           SqlDataBinderCallback& cb) noexcept
    {
        // At least the column's declared length: the variable may still hold a shorter previous value.
        if (auto const columnSize = cb.MinimumOutputColumnSize(column, SqlOutputColumnLength::Octets);
            result->size() < columnSize)
            result->resize(columnSize);

        cb.PlanPostProcessOutputColumn([stmt, column, result, indicator]() {
            if (*indicator == SQL_NULL_DATA)
                // The data is NULL.
                result->clear();
            else if (*indicator == SQL_NO_TOTAL)
                // Longer than the buffer, length unknown: read it again in full.
                result->resize(Driver::Odbc::ReadBoundValueOfUnknownLength<detail::ContainerBufferOperations, 1, 0>(
                    stmt.handle, column, SQL_C_BINARY, result, indicator));
            else if (std::cmp_less_equal(*indicator, static_cast<SQLLEN>(result->size())))
                result->resize(static_cast<size_t>(*indicator));
            else
            {
                // We have a truncation and the server knows how much data is left.
                // Extend the buffer and fetch the rest via SQLGetData.

                auto const totalCharsRequired = *indicator;
                result->resize(static_cast<size_t>(totalCharsRequired) + 1);
                auto const sqlResult = SQLGetData(
                    stmt.handle, column, SQL_C_BINARY, (SQLPOINTER) result->data(), totalCharsRequired + 1, indicator);
                if (!SQL_SUCCEEDED(sqlResult))
                    Driver::Odbc::ThrowBoundValueNotReadable(stmt.handle, column, totalCharsRequired);
                assert(*indicator == totalCharsRequired);
                result->resize(static_cast<size_t>(totalCharsRequired));
            }
        });

        // Bound straight into the container, which the post-process shrinks to each row's length:
        // restore it before every further fetch of the result set.
        Driver::Odbc::PlanBoundBufferRestore<detail::ContainerBufferOperations, 1, 0>(
            column, SQL_C_BINARY, result, indicator, cb);

        // Bound with the buffer's own size: a buffer the caller sized differently than an empty one gets
        // would otherwise be overrun (smaller) or only partly filled (larger).
        return Driver::Odbc::ToResult(SQLBindCol(
            stmt.handle, column, SQL_C_BINARY, (SQLPOINTER) result->data(), static_cast<SQLLEN>(result->size()), indicator));
    }

    static LIGHTWEIGHT_FORCE_INLINE SqlResult GetColumn(Driver::Odbc::Statement& stmt,
                                                        SqlColumnIndex column,
                                                        SqlBinary* result,
                                                        SqlIndicator* indicator,
                                                        SqlDataBinderCallback const& /*cb*/) noexcept
    {
        if (result->empty())
            result->resize(255);

        return Driver::Odbc::ToResult(detail::GetRawColumnArrayData<SQL_C_BINARY>(stmt, column, result, indicator));
    }
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    /// Binds the bytes as a blob with their length, zero-copy (@c BindBlob); empty binds an empty blob.
    /// @param stmt The statement.
    /// @param column The 1-based parameter index.
    /// @param value The bytes; they must stay alive and unchanged as long as the binding is executed.
    /// @return The result of the bind.
    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    SqlBinary const& value,
                                    SqlDataBinderCallback& /*cb*/) noexcept
    {
        return detail::Sqlite3BindBytes(stmt, column, std::span { value.data(), value.size() });
    }

    /// Registers the reader of @p column, filling @p result on every fetch (bound once, correct for every row).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the bytes; it must outlive the fetches.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the registration.
    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  SqlBinary* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    /// Reads column @p column of the current row as bytes (see @c detail::Sqlite3ReadBytes).
    /// @param stmt The statement.
    /// @param column The 1-based column index.
    /// @param result Receives the bytes; cleared on NULL.
    /// @param indicator Receives the byte length, or @c SqlNullData.
    /// @return The result of the read.
    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               SqlBinary* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        return detail::Sqlite3ReadBytes(stmt, column, result, indicator);
    }
#endif

    static LIGHTWEIGHT_FORCE_INLINE std::string Inspect(SqlBinary const& value)
    {
        return std::format("SqlBinary(size={})", value.size());
    }
};

} // namespace Lightweight
