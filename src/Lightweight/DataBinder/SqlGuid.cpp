// SPDX-License-Identifier: Apache-2.0

#include "../SqlError.hpp"
#include "BasicStringBinder.hpp"
#include "SqlGuid.hpp"
#include "StdString.hpp"

#if __has_include(<Windows.h>)
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <Windows.h>
#elif __has_include(<uuid/uuid.h>)
    #include <cstring>

    #include <uuid/uuid.h>
#endif

#include <format>
#include <memory>
#include <random>
#include <ranges>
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

SQLRETURN SqlDataBinder<SqlGuid>::InputParameter(SQLHSTMT stmt,
                                                 SQLUSMALLINT column,
                                                 SqlGuid const& value,
                                                 SqlDataBinderCallback& cb) noexcept
{
    switch (cb.ServerType())
    {
        case SqlServerType::SQLITE: {
            // For SQlITE, we'll implement GUIDs as text
            auto text = std::make_shared<std::string>(to_string(value));
            auto rv = SqlDataBinder<std::string>::InputParameter(stmt, column, *text, cb);
            if (SQL_SUCCEEDED(rv))
                cb.KeepInputParameterAlive(column, std::move(text));
            return rv;
        }
        case SqlServerType::MYSQL: // TODO
        case SqlServerType::POSTGRESQL:
        case SqlServerType::MICROSOFT_SQL:
        case SqlServerType::UNKNOWN: {
            // Bind a wire-order copy so `value` itself stays canonical; see SwapGuidWireByteOrder().
            auto wireGuid = std::make_shared<SqlGuid>(value);
            detail::SwapGuidWireByteOrder(wireGuid->data);
            auto const rv = SQLBindParameter(stmt,
                                             column,
                                             SQL_PARAM_INPUT,
                                             SQL_C_GUID,
                                             SQL_GUID,
                                             sizeof(*wireGuid),
                                             0,
                                             (SQLPOINTER) wireGuid.get(),
                                             0,
                                             nullptr);
            if (SQL_SUCCEEDED(rv))
                cb.KeepInputParameterAlive(column, std::move(wireGuid));
            return rv;
        }
    }
    std::unreachable();
}

namespace
{
    /// Parses the text a SQLite GUID column holds, failing with SQLSTATE 22018 (invalid character value for
    /// cast) on text that is not a GUID rather than reading it as the all-zero GUID.
    SqlGuid ParseGuidColumnText(std::string_view text, SQLUSMALLINT column)
    {
        if (auto const guid = SqlGuid::TryParse(text))
            return *guid;
        constexpr auto ShownCharacters = std::size_t { 64 };
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "22018",
            .message = std::format("Column {} holds text that is not a GUID (8-4-4-4-12 hex digits): \"{}\"",
                                   column,
                                   text.substr(0, ShownCharacters)),
        });
    }
} // namespace

SQLRETURN SqlDataBinder<SqlGuid>::OutputColumn(
    SQLHSTMT stmt, SQLUSMALLINT column, SqlGuid* result, SQLLEN* indicator, SqlDataBinderCallback& cb) noexcept
{
    switch (cb.ServerType())
    {
        case SqlServerType::SQLITE: {
            // For SQlITE, we'll implement GUIDs as text
            auto text = std::make_shared<std::string>();
            auto rv = SqlDataBinder<std::string>::OutputColumn(stmt, column, text.get(), indicator, cb);
            if (SQL_SUCCEEDED(rv))
                cb.PlanPostProcessOutputColumn([text = std::move(text), result, indicator, column] {
                    // A NULL row reads as the all-zero GUID, as for every other bound type.
                    *result = *indicator != SQL_NULL_DATA ? ParseGuidColumnText(*text, column) : SqlGuid {};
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
                if (*indicator == SQL_NULL_DATA)
                    *result = SqlGuid {};
                else
                    detail::SwapGuidWireByteOrder(result->data);
            });
            return SQLBindCol(stmt, column, SQL_C_GUID, (SQLPOINTER) result->data, sizeof(result->data), indicator);
    }

    std::unreachable();
}

SQLRETURN SqlDataBinder<SqlGuid>::GetColumn(
    SQLHSTMT stmt, SQLUSMALLINT column, SqlGuid* result, SQLLEN* indicator, SqlDataBinderCallback const& cb)
{
    switch (cb.ServerType())
    {
        case SqlServerType::SQLITE: {
            // For SQlITE, we'll implement GUIDs as text
            std::string text;
            auto rv = SqlDataBinder<std::string>::GetColumn(stmt, column, &text, indicator, cb);
            if (SQL_SUCCEEDED(rv) && *indicator != SQL_NULL_DATA)
                *result = ParseGuidColumnText(text, column);
            return rv;
        }
        case SqlServerType::MYSQL: // TODO
        case SqlServerType::MICROSOFT_SQL:
        case SqlServerType::POSTGRESQL:
        case SqlServerType::UNKNOWN: {
            auto const rv = SQLGetData(stmt, column, SQL_C_GUID, result->data, sizeof(result->data), indicator);
            if (SQL_SUCCEEDED(rv) && *indicator != SQL_NULL_DATA)
                // The driver wrote wire order; see SwapGuidWireByteOrder(). On NULL it wrote nothing.
                detail::SwapGuidWireByteOrder(result->data);
            return rv;
        }
    }
    std::unreachable();
}

} // namespace Lightweight
