// SPDX-License-Identifier: Apache-2.0

#include "../../DataBinder/Core.hpp"
#include "../../DataBinder/UnicodeConverter.hpp"
#include "../../SqlLogger.hpp"
#include "../../SqliteDeclaredTypes.hpp"
#include "NativeColumnType.hpp"
#include "SqlOdbcWide.hpp"
#include "Statement.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <ranges>
#include <string>
#include <utility>

namespace Lightweight::Driver::Odbc
{

namespace
{
    /// Hands @p query to the ODBC W entry point @p wideCall, or, for a driver that does not accept wide
    /// query text, to the ANSI entry point @p ansiCall with the UTF-8 bytes unchanged.
    ///
    /// @param wideQueryText Decides the entry point, see SqlConnection::AcceptsWideQueryText().
    /// @param query The query text, UTF-8.
    /// @param wideCall Called as `wideCall(SQLWCHAR* text, SQLINTEGER length)`.
    /// @param ansiCall Called as `ansiCall(SQLCHAR* text, SQLINTEGER length)`.
    /// @return What the called entry point returned.
    template <typename WideCall, typename AnsiCall>
    SQLRETURN CallWithQueryText(bool wideQueryText,
                                std::string_view query,
                                WideCall const& wideCall,
                                AnsiCall const& ansiCall)
    {
        if (wideQueryText)
        {
            auto wQuery = ::Lightweight::detail::OdbcWideArg { query };
            return wideCall(wQuery.data(), static_cast<SQLINTEGER>(wQuery.buffer.size()));
        }
        auto narrowQuery = std::string { query };
        return ansiCall(reinterpret_cast<SQLCHAR*>(narrowQuery.data()), static_cast<SQLINTEGER>(narrowQuery.size()));
    }

    /// One row of the @c SQL_* type code to @ref SqlResultColumnType mapping.
    struct ColumnTypeMapping
    {
        /// The @c SQL_* type code @c SQLDescribeCol reports.
        SQLSMALLINT sqlType;

        /// The driver-neutral type it maps onto.
        SqlResultColumnType type;
    };

    /// The MS SQL Server driver's code for a @c time column (@c SQL_SS_TIME2 in @c msodbcsql.h).
    constexpr SQLSMALLINT SqlServerTime2 = -154;

    /// Every @c SQL_* type code @ref ColumnType distinguishes; anything else is @c Unknown.
    constexpr auto ColumnTypeMappings = std::array {
        ColumnTypeMapping { .sqlType = SQL_CHAR, .type = SqlResultColumnType::Char },
        ColumnTypeMapping { .sqlType = SQL_VARCHAR, .type = SqlResultColumnType::VarChar },
        ColumnTypeMapping { .sqlType = SQL_LONGVARCHAR, .type = SqlResultColumnType::LongVarChar },
        ColumnTypeMapping { .sqlType = SQL_WCHAR, .type = SqlResultColumnType::WChar },
        ColumnTypeMapping { .sqlType = SQL_WVARCHAR, .type = SqlResultColumnType::WVarChar },
        ColumnTypeMapping { .sqlType = SQL_WLONGVARCHAR, .type = SqlResultColumnType::WLongVarChar },
        ColumnTypeMapping { .sqlType = SQL_BIT, .type = SqlResultColumnType::Bit },
        ColumnTypeMapping { .sqlType = SQL_TINYINT, .type = SqlResultColumnType::TinyInt },
        ColumnTypeMapping { .sqlType = SQL_SMALLINT, .type = SqlResultColumnType::SmallInt },
        ColumnTypeMapping { .sqlType = SQL_INTEGER, .type = SqlResultColumnType::Integer },
        ColumnTypeMapping { .sqlType = SQL_BIGINT, .type = SqlResultColumnType::BigInt },
        ColumnTypeMapping { .sqlType = SQL_REAL, .type = SqlResultColumnType::Real },
        ColumnTypeMapping { .sqlType = SQL_FLOAT, .type = SqlResultColumnType::Float },
        ColumnTypeMapping { .sqlType = SQL_DOUBLE, .type = SqlResultColumnType::Double },
        ColumnTypeMapping { .sqlType = SQL_NUMERIC, .type = SqlResultColumnType::Numeric },
        ColumnTypeMapping { .sqlType = SQL_DECIMAL, .type = SqlResultColumnType::Decimal },
        ColumnTypeMapping { .sqlType = SQL_BINARY, .type = SqlResultColumnType::Binary },
        ColumnTypeMapping { .sqlType = SQL_VARBINARY, .type = SqlResultColumnType::VarBinary },
        ColumnTypeMapping { .sqlType = SQL_LONGVARBINARY, .type = SqlResultColumnType::LongVarBinary },
        ColumnTypeMapping { .sqlType = SQL_TYPE_DATE, .type = SqlResultColumnType::Date },
        ColumnTypeMapping { .sqlType = SQL_DATE, .type = SqlResultColumnType::Date },
        ColumnTypeMapping { .sqlType = SQL_TYPE_TIME, .type = SqlResultColumnType::Time },
        ColumnTypeMapping { .sqlType = SQL_TIME, .type = SqlResultColumnType::Time },
        ColumnTypeMapping { .sqlType = SqlServerTime2, .type = SqlResultColumnType::Time },
        ColumnTypeMapping { .sqlType = SQL_TYPE_TIMESTAMP, .type = SqlResultColumnType::Timestamp },
        ColumnTypeMapping { .sqlType = SQL_TIMESTAMP, .type = SqlResultColumnType::Timestamp },
        ColumnTypeMapping { .sqlType = SQL_GUID, .type = SqlResultColumnType::Guid },
    };

    /// Maps an @c SQL_* type code onto @ref SqlResultColumnType.
    /// @param sqlType The code @c SQLDescribeCol reported.
    /// @return The mapped type, @c Unknown for a code without a row in @ref ColumnTypeMappings.
    constexpr SqlResultColumnType MapColumnType(SQLSMALLINT sqlType) noexcept
    {
        // A range-for rather than std::ranges::find: the array iterator is a pointer in libstdc++ and a class in
        // the MSVC STL, so no spelling of the found iterator's type suits both.
        for (auto const& mapping: ColumnTypeMappings)
            if (mapping.sqlType == sqlType)
                return mapping.type;
        return SqlResultColumnType::Unknown;
    }

    static_assert(MapColumnType(SQL_GUID) == SqlResultColumnType::Guid);
    static_assert(MapColumnType(SQL_DATE) == SqlResultColumnType::Date);
    static_assert(MapColumnType(SQL_UNKNOWN_TYPE) == SqlResultColumnType::Unknown);

    /// Tells whether exactly @p sqlTypes map onto @p type: each of them maps onto it and no other code does.
    template <std::size_t N>
    constexpr bool MapsExactly(SqlResultColumnType type, std::array<SQLSMALLINT, N> const& sqlTypes) noexcept
    {
        return std::ranges::all_of(sqlTypes, [type](SQLSMALLINT sqlType) { return MapColumnType(sqlType) == type; })
               && std::ranges::count(ColumnTypeMappings, type, &ColumnTypeMapping::type) == std::ssize(sqlTypes);
    }

    // SqlStatement's block-prefetch path switches on the mapped type where it once switched on these codes;
    // each enumerator it distinguishes must stand for exactly the codes it did.
    static_assert(MapsExactly(SqlResultColumnType::Bit, std::array<SQLSMALLINT, 1> { SQL_BIT }));
    static_assert(MapsExactly(SqlResultColumnType::TinyInt, std::array<SQLSMALLINT, 1> { SQL_TINYINT }));
    static_assert(MapsExactly(SqlResultColumnType::SmallInt, std::array<SQLSMALLINT, 1> { SQL_SMALLINT }));
    static_assert(MapsExactly(SqlResultColumnType::Integer, std::array<SQLSMALLINT, 1> { SQL_INTEGER }));
    static_assert(MapsExactly(SqlResultColumnType::BigInt, std::array<SQLSMALLINT, 1> { SQL_BIGINT }));
    static_assert(MapsExactly(SqlResultColumnType::Real, std::array<SQLSMALLINT, 1> { SQL_REAL }));
    static_assert(MapsExactly(SqlResultColumnType::Float, std::array<SQLSMALLINT, 1> { SQL_FLOAT }));
    static_assert(MapsExactly(SqlResultColumnType::Double, std::array<SQLSMALLINT, 1> { SQL_DOUBLE }));
    static_assert(MapsExactly(SqlResultColumnType::Char, std::array<SQLSMALLINT, 1> { SQL_CHAR }));
    static_assert(MapsExactly(SqlResultColumnType::VarChar, std::array<SQLSMALLINT, 1> { SQL_VARCHAR }));
    static_assert(MapsExactly(SqlResultColumnType::WChar, std::array<SQLSMALLINT, 1> { SQL_WCHAR }));
    static_assert(MapsExactly(SqlResultColumnType::WVarChar, std::array<SQLSMALLINT, 1> { SQL_WVARCHAR }));
    static_assert(MapsExactly(SqlResultColumnType::Date, std::array<SQLSMALLINT, 2> { SQL_TYPE_DATE, SQL_DATE }));
    static_assert(MapsExactly(SqlResultColumnType::Timestamp,
                              std::array<SQLSMALLINT, 2> { SQL_TYPE_TIMESTAMP, SQL_TIMESTAMP }));
    static_assert(MapsExactly(SqlResultColumnType::Guid, std::array<SQLSMALLINT, 1> { SQL_GUID }));

    // SqlSchema tells a legacy SQL Server large-object column by IsLongDataType(CatalogColumnType(DATA_TYPE)) where it
    // once compared the code with these three: each long type must stand for exactly its code.
    static_assert(MapsExactly(SqlResultColumnType::LongVarChar, std::array<SQLSMALLINT, 1> { SQL_LONGVARCHAR }));
    static_assert(MapsExactly(SqlResultColumnType::WLongVarChar, std::array<SQLSMALLINT, 1> { SQL_WLONGVARCHAR }));
    static_assert(MapsExactly(SqlResultColumnType::LongVarBinary, std::array<SQLSMALLINT, 1> { SQL_LONGVARBINARY }));

    /// Tells whether SqlSchema's driver-neutral reading of a catalog @c DATA_TYPE code,
    /// @c ColumnTypeDefinitionOf(CatalogColumnType(code)), gives @p code the definition @c MakeColumnTypeFromNative
    /// gives it, which SqlSchema called before.
    constexpr bool MapsAsNativeColumnType(int code) noexcept
    {
        constexpr auto size = std::size_t { 37 };
        constexpr auto digits = std::uint16_t { 5 };
        return MakeColumnTypeFromNative(code, size, digits)
               == ColumnTypeDefinitionOf(MapColumnType(static_cast<SQLSMALLINT>(code)), size, digits);
    }

    // Every ODBC type code (and the SQL Server extensions, down to SQL_SS_TIME2's -154) reads the same both ways.
    static_assert(std::ranges::all_of(std::views::iota(-256, 256), MapsAsNativeColumnType));

    /// The length of the name buffer @ref DescribeColumn hands to @c SQLDescribeColW. psqlODBC fails the call
    /// (HY001) without a name buffer; a truncated name is fine there.
    constexpr SQLSMALLINT DescribeNameBufferLength = 256;

    /// Reads a column name into @p name through @p describe (a SQLDescribeCol or SQLDescribeColW call that
    /// writes into @p name and reports the name length in characters of @p name), describing the column a
    /// second time when the name did not fit.
    /// @return @p name trimmed to the reported length, or the statement's diagnostics.
    template <typename Text, typename Describe>
    std::expected<Text, SqlErrorInfo> DescribeColumnNameInto(Statement const& stmt, Text& name, Describe const& describe)
    {
        auto nameLength = SQLSMALLINT {};
        if (!SQL_SUCCEEDED(describe(nameLength)))
            return std::unexpected(Diagnose(stmt));
        // The reported length excludes the terminator; a name that did not fit is described again in full.
        if (std::cmp_greater_equal(nameLength, name.size()))
        {
            name.assign(static_cast<std::size_t>(nameLength) + 1, typename Text::value_type {});
            if (!SQL_SUCCEEDED(describe(nameLength)))
                return std::unexpected(Diagnose(stmt));
        }
        name.resize(std::min(static_cast<std::size_t>(std::max<SQLSMALLINT>(nameLength, 0)), name.size()));
        return std::move(name);
    }
} // namespace

SqlResult Allocate(Connection const& connection, Statement& stmt) noexcept
{
    SQLHSTMT hStmt = SQL_NULL_HSTMT;
    auto const result = SQLAllocHandle(SQL_HANDLE_STMT, connection.dbc, &hStmt);
    stmt.handle = hStmt;
    return ToResult(result);
}

void Free(Statement& stmt) noexcept
{
    ::Lightweight::detail::UnregisterAnsiOnlyHandle(stmt.handle);
    SQLFreeHandle(SQL_HANDLE_STMT, stmt.handle);
    stmt.handle = SQL_NULL_HSTMT;
}

void Abandon(Statement& stmt) noexcept
{
    ::Lightweight::detail::UnregisterAnsiOnlyHandle(stmt.handle);
    stmt.handle = SQL_NULL_HSTMT;
}

SqlResult Prepare(Statement& stmt, std::string_view query, bool wideQueryText)
{
    return ToResult(CallWithQueryText(
        wideQueryText,
        query,
        [&stmt](SQLWCHAR* text, SQLINTEGER length) { return SQLPrepareW(stmt.handle, text, length); },
        [&stmt](SQLCHAR* text, SQLINTEGER length) { return SQLPrepare(stmt.handle, text, length); }));
}

SqlResult ExecuteDirect(Statement& stmt, std::string_view query, bool wideQueryText)
{
    return ToResult(CallWithQueryText(
        wideQueryText,
        query,
        [&stmt](SQLWCHAR* text, SQLINTEGER length) { return SQLExecDirectW(stmt.handle, text, length); },
        [&stmt](SQLCHAR* text, SQLINTEGER length) { return SQLExecDirect(stmt.handle, text, length); }));
}

void CloseCursor(Statement& stmt) noexcept
{
    SQLCloseCursor(stmt.handle);
}

void ReportDiscardedError(Statement const& stmt) noexcept
{
    ::Lightweight::detail::ReportToLogger([&stmt](SqlLogger& logger) {
        // The driver's own errors (there is no result to go on to) are nobody's loss.
        if (auto const error = Diagnose(stmt); error.nativeErrorCode != 0)
            logger.OnError(error);
    });
}

void ReleaseCursor(Statement& stmt) noexcept
{
    SQLFreeStmt(stmt.handle, SQL_CLOSE);
}

SqlResult NumResultColumns(Statement const& stmt, std::int16_t& count) noexcept
{
    return ToResult(SQLNumResultCols(stmt.handle, &count));
}

SqlResult NumParameters(Statement const& stmt, std::int16_t& count) noexcept
{
    return ToResult(SQLNumParams(stmt.handle, &count));
}

SqlResult NumRowsAffected(Statement const& stmt, std::ptrdiff_t& count) noexcept
{
    auto numRowsAffected = SQLLEN {};
    auto const result = SQLRowCount(stmt.handle, &numRowsAffected);
    count = numRowsAffected;
    return ToResult(result);
}

std::expected<std::string, SqlErrorInfo> ColumnName(Statement const& stmt, SqlColumnIndex column)
{
    // A driver that takes text only through the ANSI entry points (see detail::RegisterAnsiOnlyHandle())
    // is asked through SQLDescribeCol, and its bytes are its UTF-8, passed on unchanged: its W entry point
    // widens each byte into a code unit of its own, as for the diagnostics read in Diagnose().
    if (::Lightweight::detail::IsAnsiOnlyHandle(stmt.handle))
    {
        auto name = std::string(static_cast<std::size_t>(DescribeNameBufferLength), '\0');
        auto const describe = [&](SQLSMALLINT& nameLength) {
            auto sqlType = SQLSMALLINT {};
            auto columnSize = SQLULEN {};
            auto decimalDigits = SQLSMALLINT {};
            auto nullable = SQLSMALLINT {};
            return SQLDescribeCol(stmt.handle,
                                  column,
                                  reinterpret_cast<SQLCHAR*>(name.data()),
                                  static_cast<SQLSMALLINT>(name.size()),
                                  &nameLength,
                                  &sqlType,
                                  &columnSize,
                                  &decimalDigits,
                                  &nullable);
        };
        return DescribeColumnNameInto(stmt, name, describe);
    }

    auto name = std::u16string(static_cast<std::size_t>(DescribeNameBufferLength), u'\0');
    auto const describe = [&](SQLSMALLINT& nameLength) {
        auto sqlType = SQLSMALLINT {};
        auto columnSize = SQLULEN {};
        auto decimalDigits = SQLSMALLINT {};
        auto nullable = SQLSMALLINT {};
        return SQLDescribeColW(stmt.handle,
                               column,
                               ::Lightweight::detail::AsSqlWChar(name.data()),
                               static_cast<SQLSMALLINT>(name.size()),
                               &nameLength,
                               &sqlType,
                               &columnSize,
                               &decimalDigits,
                               &nullable);
    };
    return DescribeColumnNameInto(stmt, name, describe).transform([](std::u16string const& wideName) {
        auto const utf8 = ToUtf8(std::u16string_view { wideName });
        return std::string { reinterpret_cast<char const*>(utf8.data()), utf8.size() };
    });
}

std::expected<SqlResultColumnType, SqlErrorInfo> ColumnType(Statement const& stmt, SqlColumnIndex column)
{
    auto description = ColumnDescription {};
    if (!Succeeded(DescribeColumn(stmt, column, description)))
        return std::unexpected(Diagnose(stmt));
    return MapColumnType(description.sqlType);
}

SqlResultColumnType ToResultColumnType(std::int16_t sqlType) noexcept
{
    return MapColumnType(sqlType);
}

SqlResult SetQueryTimeout(Statement& stmt, std::chrono::seconds timeout) noexcept
{
    return ToResult(
        SQLSetStmtAttr(stmt.handle, SQL_ATTR_QUERY_TIMEOUT, detail::OdbcIntAttr(static_cast<SQLULEN>(timeout.count())), 0));
}

SqlResult QueryTimeout(Statement const& stmt, std::chrono::seconds& timeout) noexcept
{
    auto seconds = SQLULEN {};
    auto const result = SQLGetStmtAttr(stmt.handle, SQL_ATTR_QUERY_TIMEOUT, &seconds, 0, nullptr);
    timeout = std::chrono::seconds { static_cast<std::chrono::seconds::rep>(seconds) };
    return ToResult(result);
}

void RegisterAnsiOnly(Statement const& stmt, Connection const& connection) noexcept
{
    ::Lightweight::detail::RegisterAnsiOnlyHandle(stmt.handle, connection.dbc);
}

SqlResult UnbindColumns(Statement& stmt) noexcept
{
    return ToResult(SQLFreeStmt(stmt.handle, SQL_UNBIND));
}

SqlResult ResetParameters(Statement& stmt) noexcept
{
    return ToResult(SQLFreeStmt(stmt.handle, SQL_RESET_PARAMS));
}

void ResetParameterArrays(Statement& stmt) noexcept
{
    SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAMSET_SIZE, detail::OdbcIntAttr(1), 0);
    SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_BIND_TYPE, SQL_PARAM_BIND_BY_COLUMN, 0);
    SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_BIND_OFFSET_PTR, nullptr, 0);
    SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAMS_PROCESSED_PTR, nullptr, 0);
    SQLSetStmtAttr(stmt.handle, SQL_ATTR_PARAM_STATUS_PTR, nullptr, 0);
}

void ResetRowArrayAttributes(Statement& stmt) noexcept
{
    SQLSetStmtAttr(stmt.handle, SQL_ATTR_ROW_ARRAY_SIZE, detail::OdbcIntAttr(1), 0);
    SQLSetStmtAttr(stmt.handle, SQL_ATTR_ROW_BIND_TYPE, detail::OdbcIntAttr(SQL_BIND_BY_COLUMN), 0);
    SQLSetStmtAttr(stmt.handle, SQL_ATTR_ROW_STATUS_PTR, nullptr, 0);
    SQLSetStmtAttr(stmt.handle, SQL_ATTR_ROWS_FETCHED_PTR, nullptr, 0);
}

SqlResult DescribeColumn(Statement const& stmt, SqlColumnIndex column, ColumnDescription& description) noexcept
{
    auto sqlType = SQLSMALLINT {};
    auto columnSize = SQLULEN {};
    auto decimalDigits = SQLSMALLINT {};
    auto nullable = SQLSMALLINT {};
    auto nameLength = SQLSMALLINT {};
    auto nameBuffer = std::array<SQLWCHAR, DescribeNameBufferLength> {};
    auto const result = SQLDescribeColW(stmt.handle,
                                        column,
                                        nameBuffer.data(),
                                        static_cast<SQLSMALLINT>(nameBuffer.size()),
                                        &nameLength,
                                        &sqlType,
                                        &columnSize,
                                        &decimalDigits,
                                        &nullable);
    description = ColumnDescription { .sqlType = sqlType, .columnSize = static_cast<std::size_t>(columnSize) };
    return ToResult(result);
}

std::size_t DeclaredBoundColumnSize(Statement const& stmt, SqlColumnIndex column, SqlOutputColumnLength length) noexcept
{
    using ::Lightweight::detail::DefaultBoundColumnSize;
    auto const field =
        static_cast<SQLUSMALLINT>(length == SqlOutputColumnLength::Octets ? SQL_DESC_OCTET_LENGTH : SQL_DESC_LENGTH);
    SQLLEN declared {};
    if (!SQL_SUCCEEDED(SQLColAttribute(stmt.handle, column, field, nullptr, 0, nullptr, &declared)) || declared <= 0
        || std::cmp_greater(declared, ::Lightweight::detail::MaxDeclaredBoundColumnSize))
        return DefaultBoundColumnSize;
    return (std::max) (DefaultBoundColumnSize, static_cast<std::size_t>(declared));
}

std::vector<std::int16_t> DescribeParameterTypes(Statement const& stmt, std::size_t count)
{
    auto types = std::vector<std::int16_t>(count, UnknownParameterType);
    for (auto const index: std::views::iota(std::size_t { 0 }, count))
    {
        auto const column = static_cast<SQLUSMALLINT>(index + 1);
        if (!SQL_SUCCEEDED(SQLDescribeParam(stmt.handle, column, &types[index], nullptr, nullptr, nullptr)))
            types[index] = UnknownParameterType;
    }
    return types;
}

std::int16_t BoundParameterCount(Statement const& stmt) noexcept
{
    auto boundParameterCount = SQLSMALLINT { -1 };
    SQLHDESC parameterDescriptor {};
    if (SQL_SUCCEEDED(
            SQLGetStmtAttr(stmt.handle, SQL_ATTR_APP_PARAM_DESC, static_cast<SQLPOINTER>(&parameterDescriptor), 0, nullptr)))
        if (!SQL_SUCCEEDED(SQLGetDescField(parameterDescriptor, 0, SQL_DESC_COUNT, &boundParameterCount, 0, nullptr)))
            boundParameterCount = -1;
    return boundParameterCount;
}

} // namespace Lightweight::Driver::Odbc
