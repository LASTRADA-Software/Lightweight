// SPDX-License-Identifier: Apache-2.0

#include "../SqlError.hpp"
#include "BasicStringBinder.hpp"
#include "SqlGuid.hpp"
#include "StdString.hpp"
#include "StdStringView.hpp"

#if __has_include(<Windows.h>)
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <Windows.h>
#elif __has_include(<uuid/uuid.h>)
    #include <uuid/uuid.h>
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <format>
#include <memory>
#include <new>
#include <random>
#include <ranges>
#include <span>
#include <string_view>

namespace Lightweight
{

SqlGuid SqlGuid::Create() noexcept
{
    SqlGuid guid {};

#if (defined(_WIN32) || defined(_WIN64)) && defined(LIGHTWEIGHT_NATIVE_GUID)

    GUID winGuid;
    CreateGuid(&winGuid);
    guid.data[0] = winGuid.Data1 >> 24;
    guid.data[1] = winGuid.Data1 >> 16;
    guid.data[2] = winGuid.Data1 >> 8;
    guid.data[3] = winGuid.Data1;
    guid.data[4] = winGuid.Data2 >> 8;
    guid.data[5] = winGuid.Data2;
    guid.data[6] = winGuid.Data3 >> 8;
    guid.data[7] = winGuid.Data3;
    guid.data[8] = winGuid.Data4[0];
    guid.data[9] = winGuid.Data4[1];
    guid.data[10] = winGuid.Data4[2];
    guid.data[11] = winGuid.Data4[3];
    guid.data[12] = winGuid.Data4[4];
    guid.data[13] = winGuid.Data4[5];
    guid.data[14] = winGuid.Data4[6];
    guid.data[15] = winGuid.Data4[7];

#elif __has_include(<uuid/uuid.h>)

    uuid_t uuid {};
    // `uuid_generate_time_safe` is a libuuid (util-linux) extension that additionally reports whether a
    // synchronized, collision-safe source was used; macOS' `<uuid/uuid.h>` only ships `uuid_generate_time`.
    // The generated UUID is equally valid either way, and the caller does not consume the safety result.
    #if defined(__APPLE__)
    uuid_generate_time(uuid);
    #else
    uuid_generate_time_safe(uuid);
    #endif
    std::memcpy(guid.data, uuid, sizeof(uuid));

#else

    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<unsigned short> dis(0, 255);

    for (auto& byte: guid.data)
        byte = static_cast<uint8_t>(dis(gen));

    // Set the version to 4
    guid.data[6] = (guid.data[6] & 0b0000'1111) | 0b0100'0000;

    // Set the variant to 2
    guid.data[8] = (guid.data[8] & 0b0011'1111) | 0b1000'0000;

#endif
    return guid;
}

std::optional<SqlGuid> SqlGuid::TryParse(std::string_view const& text) noexcept
{
    if (!detail::IsWellFormedGuidText(text))
        return std::nullopt;
    return UnsafeParse(text);
}

namespace
{
    /// Length of a GUID's text, `XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX`.
    constexpr auto GuidTextLength = std::size_t { 36 };

    /// Writes the text `std::formatter<SqlGuid>` renders, without allocating.
    /// @param guid The GUID, in canonical byte order.
    /// @param out Receives the 36 characters; not NUL-terminated.
    void FormatGuidText(SqlGuid const& guid, std::span<char, GuidTextLength> out) noexcept
    {
        constexpr auto HexDigits = std::string_view { "0123456789ABCDEF" };
        // The bytes a hyphen follows: the text groups the 16 bytes as 4-2-2-2-6.
        constexpr auto HyphenAfterByte = std::array<std::size_t, 4> { 3, 5, 7, 9 };
        auto position = out.begin();
        for (auto const index: std::views::iota(std::size_t { 0 }, std::size(guid.data)))
        {
            *position++ = HexDigits[guid.data[index] >> 4];
            *position++ = HexDigits[guid.data[index] & 0x0F];
            if (std::ranges::contains(HyphenAfterByte, index))
                *position++ = '-';
        }
    }
} // namespace

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
SqlResult SqlDataBinder<SqlGuid>::InputParameter(Driver::Odbc::Statement& stmt,
                                                 SqlColumnIndex column,
                                                 SqlGuid const& value,
                                                 SqlDataBinderCallback& cb) noexcept
{
    switch (cb.ServerType())
    {
        case SqlServerType::SQLITE: {
            // For SQlITE, we'll implement GUIDs as text, rendered into a statement slot that the next
            // execute reuses, so binding a GUID allocates nothing per execute.
            auto* const text = reinterpret_cast<char*>(cb.ProvideBatchStagingBuffer(GuidTextLength));
            FormatGuidText(value, std::span<char, GuidTextLength> { text, GuidTextLength });
            return SqlDataBinder<std::string_view>::InputParameter(
                stmt, column, std::string_view { text, GuidTextLength }, cb);
        }
        case SqlServerType::MYSQL: // TODO
        case SqlServerType::POSTGRESQL:
        case SqlServerType::MICROSOFT_SQL:
        case SqlServerType::UNKNOWN: {
            // Bind a wire-order copy so `value` itself stays canonical; see SwapGuidWireByteOrder(). The copy
            // lives in a staging slot of the parameter, which lasts as long as the binding and which the parameter's
            // binding after next reuses (an execute with arguments reuses it in place): no allocation per bind.
            auto wireGuid = value;
            detail::SwapGuidWireByteOrder(wireGuid.data);
            auto* const staged = cb.ProvideBatchStagingBuffer(sizeof(wireGuid));
            std::memcpy(staged, &wireGuid, sizeof(wireGuid));
            return Driver::Odbc::ToResult(SQLBindParameter(stmt.handle,
                                                           column,
                                                           SQL_PARAM_INPUT,
                                                           SQL_C_GUID,
                                                           SQL_GUID,
                                                           sizeof(wireGuid),
                                                           0,
                                                           static_cast<SQLPOINTER>(staged),
                                                           0,
                                                           nullptr));
        }
    }
    std::unreachable();
}
#endif

namespace
{
    /// The message of the SQLSTATE 22018 failure for text in GUID column @p column that is not a GUID.
    std::string GuidColumnTextError(std::string_view text, SqlColumnIndex column)
    {
        constexpr auto ShownCharacters = std::size_t { 64 };
        return std::format("Column {} holds text that is not a GUID (8-4-4-4-12 hex digits): \"{}\"",
                           column,
                           text.substr(0, ShownCharacters));
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Parses the text a SQLite GUID column holds, failing with SQLSTATE 22018 (invalid character value for
    /// cast) on text that is not a GUID rather than reading it as the all-zero GUID.
    SqlGuid ParseGuidColumnText(std::string_view text, SqlColumnIndex column)
    {
        if (auto const guid = SqlGuid::TryParse(text))
            return *guid;
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "22018",
            .message = GuidColumnTextError(text, column),
        });
    }
#endif
} // namespace

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
SqlResult SqlDataBinder<SqlGuid>::OutputColumn(Driver::Odbc::Statement& stmt,
                                               SqlColumnIndex column,
                                               SqlGuid* result,
                                               SqlIndicator* indicator,
                                               SqlDataBinderCallback& cb) noexcept
{
    switch (cb.ServerType())
    {
        case SqlServerType::SQLITE: {
            // For SQlITE, we'll implement GUIDs as text
            auto text = std::make_shared<std::string>();
            auto rv = SqlDataBinder<std::string>::OutputColumn(stmt, column, text.get(), indicator, cb);
            if (Succeeded(rv))
                cb.PlanPostProcessOutputColumn([text = std::move(text), result, indicator, column] {
                    // A NULL row reads as the all-zero GUID, as for every other bound type.
                    *result = *indicator != SqlNullData ? ParseGuidColumnText(*text, column) : SqlGuid {};
                });
            return rv;
        }
        case SqlServerType::MYSQL: // TODO
        case SqlServerType::POSTGRESQL:
        case SqlServerType::MICROSOFT_SQL:
        case SqlServerType::UNKNOWN:
            // The driver fills `result->data` in wire order (see SwapGuidWireByteOrder()), and leaves it untouched
            // on a NULL row: that row reads as the all-zero GUID, and only a value the driver wrote is swapped.
            cb.PlanPostProcessOutputColumn([result, indicator] {
                if (*indicator == SqlNullData)
                    *result = SqlGuid {};
                else
                    detail::SwapGuidWireByteOrder(result->data);
            });
            return Driver::Odbc::ToResult(
                SQLBindCol(stmt.handle, column, SQL_C_GUID, (SQLPOINTER) result->data, sizeof(result->data), indicator));
    }

    std::unreachable();
}

SqlResult SqlDataBinder<SqlGuid>::GetColumn(Driver::Odbc::Statement& stmt,
                                            SqlColumnIndex column,
                                            SqlGuid* result,
                                            SqlIndicator* indicator,
                                            SqlDataBinderCallback const& cb)
{
    switch (cb.ServerType())
    {
        case SqlServerType::SQLITE: {
            // For SQlITE, we'll implement GUIDs as text
            std::string text;
            auto rv = SqlDataBinder<std::string>::GetColumn(stmt, column, &text, indicator, cb);
            if (Succeeded(rv) && *indicator != SqlNullData)
                *result = ParseGuidColumnText(text, column);
            return rv;
        }
        case SqlServerType::MYSQL: // TODO
        case SqlServerType::MICROSOFT_SQL:
        case SqlServerType::POSTGRESQL:
        case SqlServerType::UNKNOWN: {
            auto const rv = SQLGetData(stmt.handle, column, SQL_C_GUID, result->data, sizeof(result->data), indicator);
            if (SQL_SUCCEEDED(rv) && *indicator != SQL_NULL_DATA)
                // The driver wrote wire order; see SwapGuidWireByteOrder(). On NULL it wrote nothing.
                detail::SwapGuidWireByteOrder(result->data);
            return Driver::Odbc::ToResult(rv);
        }
    }
    std::unreachable();
}
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)

SqlResult SqlDataBinder<SqlGuid>::InputParameter(Driver::Sqlite3::Statement& stmt,
                                                 SqlColumnIndex column,
                                                 SqlGuid const& value,
                                                 SqlDataBinderCallback& cb) noexcept
{
    // Canonical text is 36 bytes; a statement without result columns binds text by reference as long as the binding,
    // so the bytes are rendered straight into a staging slot of the parameter, which the parameter's binding after
    // next reuses (an execute with arguments reuses it in place): no allocation per bind.
    auto* const text = reinterpret_cast<char*>(cb.ProvideBatchStagingBuffer(GuidTextLength));
    FormatGuidText(value, std::span<char, GuidTextLength> { text, GuidTextLength });
    return Driver::Sqlite3::BindText(stmt, column, std::string_view { text, GuidTextLength });
}

SqlResult SqlDataBinder<SqlGuid>::OutputColumn(Driver::Sqlite3::Statement& stmt,
                                               SqlColumnIndex column,
                                               SqlGuid* result,
                                               SqlIndicator* indicator,
                                               SqlDataBinderCallback& /*cb*/) noexcept
{
    return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
}

SqlResult SqlDataBinder<SqlGuid>::GetColumn(Driver::Sqlite3::Statement& stmt,
                                            SqlColumnIndex column,
                                            SqlGuid* result,
                                            SqlIndicator* indicator,
                                            SqlDataBinderCallback const& /*cb*/) noexcept
{
    auto text = std::string_view {};
    auto const read = Driver::Sqlite3::ReadText(stmt, column, text, indicator);
    if (!Succeeded(read) || (indicator && *indicator == SqlNullData))
        return read; // NULL leaves the GUID unchanged, as on the ODBC path
    // Text that is not a GUID fails with 22018, as the ODBC path's ParseGuidColumnText() does; a bound output
    // column fails its fetch the same way, since its per-row reader is this function.
    auto const guid = SqlGuid::TryParse(text);
    if (!guid)
    {
        try
        {
            return Driver::Sqlite3::Fail(stmt, "22018", GuidColumnTextError(text, column));
        }
        catch (std::bad_alloc const&)
        {
            // The message names the text and the column; without memory for it the state alone tells the error.
            return Driver::Sqlite3::Fail(stmt, "22018", "invalid character value for cast specification: not a GUID");
        }
    }
    *result = *guid;
    return read;
}

#endif

} // namespace Lightweight
