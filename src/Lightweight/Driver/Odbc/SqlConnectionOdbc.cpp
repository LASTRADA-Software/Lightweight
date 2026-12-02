// SPDX-License-Identifier: Apache-2.0

// The definitions of SqlConnection's ODBC-only members: borrowing an ODBC connection handle, and connecting from the
// ODBC connect-info types (a connection string, a data source) with the driver attributes the dialect adds. They are
// built only with the ODBC driver.

#include "../../SqlConnectInfo.hpp"
#include "../../SqlConnection.hpp"
#include "../../SqlConnectionData.hpp"
#include "../../SqlQueryFormatter.hpp"
#include "../../SqlServerType.hpp"
#include "../../TracyProfiler.hpp"
#include "Connection.hpp"
#include "Diagnostics.hpp"
#include "Handles.hpp"

#include <expected>
#include <format>
#include <source_location>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace Lightweight
{

namespace
{
    /// @p connectionString with @p attributes appended verbatim.
    [[nodiscard]] SqlConnectionString WithAttributes(SqlConnectionString const& connectionString,
                                                     SqlConnectionStringMap const& attributes)
    {
        auto result = connectionString;
        for (auto const& [key, value]: attributes)
        {
            if (!result.value.empty() && !result.value.ends_with(';'))
                result.value += ';';
            result.value += std::format("{}={}", key, FormatConnectionStringValue(value));
        }
        return result;
    }

    // What the string accessors return for connect info that holds no connection string.
    SqlConnectionString const& EmptyConnectionString() noexcept
    {
        static auto const empty = SqlConnectionString {};
        return empty;
    }

    // The connection string @p info holds, or an empty one.
    SqlConnectionString const& ConnectionStringOf(SqlConnectInfo const& info) noexcept
    {
        auto const* connectionString = std::get_if<SqlConnectionString>(&info);
        return connectionString ? *connectionString : EmptyConnectionString();
    }
} // namespace

SqlConnectionStringMap detail::DriverAttributesToAppend(SqlConnectionString const& connectionString,
                                                        SqlServerType serverType,
                                                        SqliteConnectionSettings const& settings)
{
    auto const* formatter = SqlQueryFormatter::Get(serverType);
    if (formatter == nullptr)
        return {};
    auto attributes = formatter->DriverConnectionAttributes(settings);
    if (attributes.empty())
        return attributes;
    auto const named = ParseConnectionString(connectionString);
    std::erase_if(attributes, [&](auto const& attribute) { return named.contains(attribute.first); });
    return attributes;
}

SqlConnection::SqlConnection(BorrowTag /*tag*/, Driver::Odbc::NativeConnectionHandle connectedHandle):
    // No environment handle: a borrowed connection never allocated one.
    m_handle { Driver::Odbc::Connection { .env = {}, .dbc = connectedHandle } },
    m_connectionId { detail::gNextConnectionId++ },
    m_handleOwnership { SqlHandleOwnership::Borrowed },
    m_data { new Data() }
{
    m_data->sqliteSettings = DefaultSqliteSettings();
    m_data->connectRetrySettings = DefaultConnectRetrySettings();
    m_data->sessionId = detail::gNextSessionId++;
    try
    {
        DetectServer();
        ReadStringTruncationMode();
    }
    catch (...)
    {
        // Throwing from the ctor body skips the destructor; the handle stays with its owner.
        delete m_data;
        m_data = nullptr;
        throw;
    }
}

SqlConnection SqlConnection::Borrow(Driver::Odbc::NativeConnectionHandle connectedHandle)
{
    if (connectedHandle == Driver::Odbc::NativeConnectionHandle {})
        throw std::invalid_argument("SqlConnection::Borrow: the connection handle must not be null");
    return SqlConnection { BorrowTag {}, connectedHandle };
}

SqlConnectionString const& SqlConnection::DefaultConnectionString()
{
    return ConnectionStringOf(DefaultConnectInfo());
}

void SqlConnection::SetDefaultConnectionString(SqlConnectionString const& connectionString)
{
    SetDefaultConnectInfo(connectionString);
}

void SqlConnection::SetDefaultDataSource(SqlConnectionDataSource const& dataSource)
{
    // Delegate rather than re-format: ToConnectionString() is the single place that knows which fields
    // (including the optional `Encrypt=` keyword) have to survive the flattening into a connection string.
    SetDefaultConnectionString(dataSource.ToConnectionString());
}

SqlConnectionString const& SqlConnection::ConnectionString() const noexcept
{
    return ConnectionStringOf(m_data->connectInfo);
}

bool SqlConnection::Connect(SqlConnectionDataSource const& info) noexcept
{
    ZoneScopedN("SqlConnection::Connect(DataSource)");
    if (m_handleOwnership == SqlHandleOwnership::Borrowed)
        return false; // The owner of the handle decides what it is connected to.
    if constexpr (!Driver::detail::CanConnectFrom<SqlConnectionDataSource>)
        return RefuseConnect(info);
    else
    {
        BindAndAllocateFor<SqlConnectionDataSource>();
        return ConnectWithRetry([this, &info] { return ConnectOnce(info); });
    }
}

std::expected<void, SqlErrorInfo> SqlConnection::ConnectOnce(SqlConnectionDataSource const& info)
{
    ZoneScopedN("SqlConnection::ConnectOnce(DataSource)");
    // A refused end of the current session leaves that session, and its settings, untouched.
    if (auto ended = EndCurrentSession(); !ended)
        return ended;
    m_data->connectInfo = info;
    m_data->driverConnectInfo = info;
    m_data->appendedDriverAttributes.reset(); // SQLConnect takes no attribute
    m_data->defaultPrefetchDepth = info.defaultPrefetchDepth;
    m_data->requestedPreparedStatementCacheCapacity = info.preparedStatementCacheCapacity;

    // The fault seam matches connection checks by location, which stays this function's.
    auto const location = std::source_location::current();
    if (auto connected = ConnectDriver(info, location); !connected)
        return connected;

    return CompleteConnect([&] { Driver::Odbc::RememberTextEntry(info, m_acceptsWideQueryText); });
}

// Connects to the given database with the given connection string.
bool SqlConnection::Connect(SqlConnectionString sqlConnectionString) noexcept
{
    ZoneScopedN("SqlConnection::Connect(ConnectionString)");
    if (m_handleOwnership == SqlHandleOwnership::Borrowed)
        return false; // The owner of the handle decides what it is connected to.
    if constexpr (!Driver::detail::CanConnectFrom<SqlConnectionString>)
        return RefuseConnect(sqlConnectionString);
    else
    {
        BindAndAllocateFor<SqlConnectionString>();
        return ConnectWithRetry([this, &sqlConnectionString] { return ConnectOnce(sqlConnectionString); });
    }
}

std::expected<void, SqlErrorInfo> SqlConnection::ConnectOnce(SqlConnectionString const& requestedConnectionString)
{
    // One zone per attempt, so retries show up individually in a capture.
    ZoneScopedN("SqlConnection::ConnectOnce(ConnectionString)");
    // A refused end of the current session leaves that session, and the connect info naming it, untouched.
    if (auto ended = EndCurrentSession(); !ended)
        return ended;

    // The connection string the driver gets: the application's, plus the attributes the dialect needs for the
    // settings the driver reads only when connecting (see SqlQueryFormatter::DriverConnectionAttributes). The
    // dialect is told by the driver's name, from the DRIVER key or the DSN's entry, so no extra connect is needed.
    try
    {
        m_data->connectInfo = requestedConnectionString;
        auto const& requested = std::get<SqlConnectionString>(m_data->connectInfo);
        // A DSN is looked up in the driver's environment, which an attempt that abandoned its connection (see
        // AbandonConnect()) freed: reallocate it first, or a retry would read no driver name.
        Driver::Allocate(m_handle);
        m_data->driverAttributeDialect = ServerTypeFromDriverName(Driver::DriverNameOf(m_handle, requested));
        auto attributes =
            detail::DriverAttributesToAppend(requested, m_data->driverAttributeDialect, m_data->sqliteSettings);
        m_data->driverConnectInfo = WithAttributes(requested, attributes);
        m_data->appendedDriverAttributes = std::move(attributes);
    }
    catch (...)
    {
        return std::unexpected(SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "HY001", .message = "out of memory" });
    }
    auto const& connectionString = std::get<SqlConnectionString>(m_data->connectInfo);

    // The fault seam matches connection checks by location, which stays this function's.
    auto const location = std::source_location::current();
    if (auto connected = ConnectDriver(std::get<SqlConnectionString>(m_data->driverConnectInfo), location); !connected)
        return connected;

    return CompleteConnect([&] { Driver::Odbc::RememberTextEntry(connectionString, m_acceptsWideQueryText); });
}

void SqlConnection::RequireSuccess(Driver::Odbc::NativeResult sqlResult, std::source_location sourceLocation) const
{
    RequireSuccess(Driver::Odbc::ToResult(sqlResult), sourceLocation);
}

} // namespace Lightweight
