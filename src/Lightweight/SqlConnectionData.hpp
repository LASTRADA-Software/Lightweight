// SPDX-License-Identifier: Apache-2.0

#pragma once

// Private to the library: SqlConnection's state and connect machinery, shared by the translation units that define
// SqlConnection's members (SqlConnection.cpp, and Driver/Odbc/SqlConnectionOdbc.cpp for the ODBC-only ones). Not
// installed.

#include "Api.hpp"
#include "Async/Backend.hpp"
#include "Driver/Dispatch.hpp"
#include "SqlConnectInfo.hpp"
#include "SqlConnection.hpp"
#include "SqlError.hpp"
#include "SqlLogger.hpp"
#include "SqlPreparedStatementCache.hpp"
#include "SqlRetryPolicy.hpp"
#include "SqlServerType.hpp"
#include "SqlStatistics.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <source_location>
#include <tuple>
#include <variant>
#include <vector>

namespace Lightweight
{

namespace detail
{
    /// Hands out SqlConnection::ConnectionId(): one counter for the library.
    inline std::atomic<uint64_t> gNextConnectionId { 1 };
    /// Hands out SqlConnection::SessionId(): one counter for the library.
    inline std::atomic<uint64_t> gNextSessionId { 1 };
    /// The hook SqlConnection::SetPostConnectedHook() installs; empty when none.
    inline std::function<void(SqlConnection&)> gPostConnectedHook {};

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// The attributes @p serverType's dialect needs for @p settings (see SqlQueryFormatter::DriverConnectionAttributes)
    /// that @p connectionString does not name itself: the application's own choice wins. None for an unknown driver.
    /// Defined with the ODBC driver (Driver/Odbc/SqlConnectionOdbc.cpp).
    [[nodiscard]] SqlConnectionStringMap DriverAttributesToAppend(SqlConnectionString const& connectionString,
                                                                  SqlServerType serverType,
                                                                  SqliteConnectionSettings const& settings);

    /// The alternative of SqlConnectInfo a connection holds before its first connect, and the default holds before
    /// the application sets one: an empty connection string.
    using UnsetConnectInfo = SqlConnectionString;
#else
    /// The alternative of SqlConnectInfo a connection holds before its first connect, and the default holds before
    /// the application sets one: the only one there is without ODBC (see Driver::RefusesUnsetDefaultConnectInfo).
    using UnsetConnectInfo = SqliteConnectInfo;
#endif

    // Keeps in @p connectError that completing a connect failed with an exception other than SqlException
    // (described by @p what), which leaves no diagnostic on the handle; empty when even that runs out of memory.
    inline void KeepCompletionFailure(std::optional<SqlErrorInfo>& connectError, char const* what) noexcept
    {
        try
        {
            connectError = SqlErrorInfo { .nativeErrorCode = 0,
                                          .sqlState = "HY000",
                                          .message = std::format("completing the connect failed: {}", what) };
        }
        catch (...)
        {
            // Building the error ran out of memory; the connect fails all the same.
            connectError.reset();
        }
    }
} // namespace detail

struct SqlConnection::Data
{
    std::chrono::steady_clock::time_point lastUsed; // Last time the connection was used (mostly interesting for
                                                    // idle connections in the connection pool).
    // What the last Connect() connected, or tried to connect, from.
    SqlConnectInfo connectInfo { detail::UnsetConnectInfo {} };
    // A connect failure the handle holds no diagnostic of - no enabled driver connects from the connect info, or
    // completing the connect threw. LastError() reports it until the next connect attempt, the next connection-level
    // driver call made through MutableDriverHandle(), or a failing RequireSuccess() check.
    std::optional<SqlErrorInfo> connectError;
    // Whether the session was reported opened (SqlLogger::OnConnectionOpened and the statistics) and not yet
    // released: set where CompleteConnect() announces it, cleared when the native handle is closed. Only
    // rebinding the handle to another driver reads it, to tell a session owed a "closed" report from a handle
    // that never connected.
    bool openReported = false;
    std::unique_ptr<Async::IAsyncBackend> asyncBackend;      // Async execution backend (null until EnableAsync()).
    std::size_t defaultPrefetchDepth = PrefetchDepthDefault; // Rows requested per SQLFetchScroll on the
                                                             // transparent per-row prefetch path (<= 1 disables).
    std::size_t requestedPreparedStatementCacheCapacity =
        PreparedStatementCacheCapacityDefault; // Capacity the user asked for; only handed to the cache
                                               // below once the connected backend is known to support
                                               // prepared-handle reuse.
    SqlPreparedStatementCache preparedStatementCache {
        PreparedStatementCacheCapacityDefault
    }; // Pool of already-prepared statement handles (inactive while its capacity is zero).
    // What SetStringTruncationMode() chose for this connection, applied again on every Connect(); none for the default.
    std::optional<SqlStringTruncationMode> chosenStringTruncationMode;
    // The isolation level the connection had before a transaction chose its own (see SetTransactionIsolation()).
    std::optional<SqlIsolationMode> isolationToRestore;
    // Whether a statement was executed since the last SqlTransaction began, i.e. whether that one has work to lose.
    bool transactionHasWork = false;
    // The error with which the server ended the current SqlTransaction by itself; none while it exists.
    std::optional<SqlErrorInfo> transactionLostBy;
    // The outermost SqlTransaction that is open, which keeps the other end alive, and the session it was started in:
    // one started within it is a savepoint of it.
    std::weak_ptr<void> openTransaction;
    uint64_t openTransactionSession = 0;
    // What a failed statement does to the transaction around it, which an option of the driver can decide.
    Driver::StatementErrorEffect statementErrorEffect = Driver::StatementErrorEffect::AskServer;
    // The first statement that failed in the current SqlTransaction, where the server has to be asked at the commit
    // whether the transaction survived it.
    std::optional<SqlErrorInfo> failedInTransaction;
    SqliteConnectionSettings sqliteSettings; // Applied on every Connect() to a SQLite database.
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    // The dialect that chose the driver attributes of the last connect by connection string, and the attributes it
    // appended; none after a data-source connect and on a borrowed handle, whose connects pass no attribute.
    SqlServerType driverAttributeDialect = SqlServerType::UNKNOWN;
    std::optional<SqlConnectionStringMap> appendedDriverAttributes;
#endif
    // What the driver got at the last connect: connectInfo, a connection string with the attributes the dialect adds
    // for the settings the driver reads only when connecting (see SqlQueryFormatter::DriverConnectionAttributes).
    // What the driver does with narrow text is decided from this one, since it is the one the driver read.
    SqlConnectInfo driverConnectInfo { detail::UnsetConnectInfo {} };
    SqlRetrySettings connectRetrySettings;          // How Connect() retries a transient failure.
    SqlRetrySleeper* connectRetrySleeper = nullptr; // Waits between connect attempts; null = ThreadSleeper().
    uint64_t sessionId = 0; // Identifies the current connected session (0 while not connected), see SessionId().
    std::optional<SqlErrorInfo> lastConnectError; // Why the last Connect() failed, kept for LastError()
    // Statement handles of the current session held by SqlStatement objects (pooled ones belong to the
    // cache): Close() frees them before disconnecting. One entry per live statement, not per row; only a
    // driver whose statements die with their connection records them (see TrackStatementHandle()).
    std::vector<Driver::StatementHandle> statementHandles;

    /// Forgets the driver attributes the last connect appended: the next connect passes none (a data-source connect,
    /// the native SQLite3 driver). Without ODBC no connect appends any.
    LIGHTWEIGHT_FORCE_INLINE void ForgetAppendedDriverAttributes() noexcept
    {
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
        appendedDriverAttributes.reset();
#endif
    }

    /// What changing the SQLite settings of the open connection to @p settings made effective, as to the driver
    /// attributes the connect appends (see SqlConnection::SetSqliteSettings): BusyTimeoutAtNextConnect when the next
    /// connect of the same kind would append other ones than the last one did, else Applied. Always Applied without
    /// ODBC, and after a connect that appended none. Forced inline: SetSqliteSettings() reads the members as before.
    /// @param settings The SQLite settings now in effect.
    /// @return The effect.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE SqliteSettingsEffect
    DriverAttributesEffect([[maybe_unused]] SqliteConnectionSettings const& settings) const
    {
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
        if (!appendedDriverAttributes)
            return SqliteSettingsEffect::Applied;
        auto const& connectionString = std::get<SqlConnectionString>(connectInfo);
        auto const next = detail::DriverAttributesToAppend(connectionString, driverAttributeDialect, settings);
        if (next != *appendedDriverAttributes)
            return SqliteSettingsEffect::BusyTimeoutAtNextConnect;
#endif
        return SqliteSettingsEffect::Applied;
    }
};

template <typename Info>
void SqlConnection::BindAndAllocateFor() noexcept
{
    m_data->connectError.reset();
    // A connection of another driver is closed as the application closes it (logger, statistics, statement
    // cache) before the handle is rebound; BindDriverFor then finds the handle empty. A handle that never
    // connected - the one a connection without connect info allocates for the first enabled driver - was never
    // reported opened, so it is released without a "closed" report.
    if (Driver::RebindsDriverFor<Info>(m_handle))
    {
        if (m_data->openReported)
            Close();
        else
            std::ignore = CloseNativeHandle(Driver::CloseDiagnostic::Skip); // never reported opened: closed silently
    }
    // Statement handles are children of the connection. Otherwise a no-op here: the first attempt clears the
    // cache itself (EndCurrentSession()), before any driver call.
    m_data->preparedStatementCache.Clear();
    Driver::BindDriverFor<Info>(m_handle);
    // A no-op when the handle is already allocated; reallocates it after Close().
    Driver::Allocate(m_handle);
}

template <typename Info>
bool SqlConnection::RefuseConnect(Info const& info) noexcept
{
    try
    {
        // No enabled driver connects from Info, so this only builds the error; the handle is not touched.
        if (auto refused = Driver::Connect(m_handle, info, std::source_location::current()); !refused)
            m_data->connectError = std::move(refused.error());
    }
    catch (...)
    {
        // Building the error ran out of memory; the connect fails all the same.
        m_data->connectError.reset();
    }
    return false;
}

template <typename Info>
std::expected<void, SqlErrorInfo> SqlConnection::ConnectDriver(Info const& info, std::source_location location)
{
    m_data->connectError.reset();
    // A no-op unless an earlier attempt abandoned its connection (see AbandonConnect()) and a retry follows.
    Driver::Allocate(m_handle);
    return Driver::Connect(m_handle, info, location);
}

template <typename RememberTextEntry>
std::expected<void, SqlErrorInfo> SqlConnection::CompleteConnect(RememberTextEntry const& rememberTextEntry)
{
    auto announced = false;
    try
    {
        if (auto posted = PostConnect(); !posted)
        {
            // A session setting the application asked for could not be applied (a SQLite journal mode on a
            // locked database): the attempt fails, so the session it opened must not stay open either.
            AbandonConnect(announced);
            m_data->connectError = posted.error();
            return posted;
        }
        rememberTextEntry();
        SqlLogger::GetLogger().OnConnectionOpened(*this);
        // Not covered by the suite for the DSN overload: its success tail needs a *registered* ODBC data
        // source that actually connects - neither CI nor a developer checkout has one, so every test
        // connects through the SqlConnectionString overload instead.
        LIGHTWEIGHT_STATS_CONNECTION_OPENED();
        announced = true;
        m_data->openReported = true;

        if (detail::gPostConnectedHook)
            detail::gPostConnectedHook(*this);

        return {};
    }
    catch (SqlException const& ex)
    {
        // The session is up but not usable as the application configured it: do not leave it open.
        AbandonConnect(announced);
        m_data->connectError = ex.info();
        return std::unexpected(ex.info());
    }
    catch (std::exception const& ex)
    {
        AbandonConnect(announced);
        detail::KeepCompletionFailure(m_data->connectError, ex.what());
        throw;
    }
    catch (...)
    {
        AbandonConnect(announced);
        detail::KeepCompletionFailure(m_data->connectError, "an exception of unknown type");
        throw;
    }
}

template <typename Attempt>
bool SqlConnection::ConnectWithRetry(Attempt const& attempt) noexcept
{
    try
    {
        // The server type is only known once connected, so the dialect-agnostic classifier decides
        // which failures are transient: an unreachable or dropped server (class 08), a timeout.
        auto const policy = SqlRetryPolicy { m_data->connectRetrySettings, nullptr, m_data->connectRetrySleeper };
        auto state = SqlRetryState {};
        while (true)
        {
            // This attempt's failure, if any, is reported on its own: LastError() falls back to the
            // recorded one when the driver keeps no diagnostic.
            m_data->lastConnectError.reset();
            auto const outcome = attempt();
            if (outcome)
            {
                m_data->lastConnectError.reset();
                return true;
            }
            m_data->lastConnectError = outcome.error();

            auto const decision = policy.Decide(outcome.error(), state);
            if (!decision)
                return false;

            state.retriesSoFar += 1;
            state.delaySoFar += decision.delay;
            SqlLogger::GetLogger().OnWarning(std::format("Connecting failed ({}); retrying in {} ms ({}/{}).",
                                                         outcome.error(),
                                                         decision.delay.count(),
                                                         state.retriesSoFar,
                                                         policy.Settings().maxRetries));
            (m_data->connectRetrySleeper ? *m_data->connectRetrySleeper : ThreadSleeper()).Sleep(decision.delay);
        }
    }
    catch (...)
    {
        // Logging or sleeping threw (e.g. std::bad_alloc); Connect() is noexcept, so report failure.
        return false;
    }
}

} // namespace Lightweight
