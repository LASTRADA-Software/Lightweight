// SPDX-License-Identifier: Apache-2.0

#include "Async/ThreadOffloadBackend.hpp"
#include "Driver/Dispatch.hpp"
#include "SqlConnection.hpp"
#include "SqlConnectionData.hpp"
#include "SqlPreparedStatementCache.hpp"
#include "SqlQuery.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlStatement.hpp"
#include "SqlStatistics.hpp"
#include "TracyProfiler.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <exception>
#include <format>
#include <mutex>
#include <optional>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

namespace Lightweight
{

using namespace std::chrono_literals;
using namespace std::string_view_literals;

static std::atomic<SqlStringTruncationMode> gDefaultStringTruncationMode { SqlStringTruncationMode::Truncate };
static std::mutex gDefaultSqliteSettingsMutex {};
static SqliteConnectionSettings gDefaultSqliteSettings {};
static std::mutex gDefaultConnectRetrySettingsMutex {};
static SqlRetrySettings gDefaultConnectRetrySettings { .maxRetries = 0 };
// Whether the application has set the default connect info. Kept only where Driver::RefusesUnsetDefaultConnectInfo
// holds, for the default constructor to refuse a default that was never set; unused (and not emitted) elsewhere.
[[maybe_unused]] static std::atomic<bool> gDefaultConnectInfoSet { false };

// =====================================================================================================================

namespace
{
    // What the default constructor connects from: the default connect info. Throws the 08001 refusal, before
    // anything is allocated, for a default that was never set where Driver::RefusesUnsetDefaultConnectInfo holds.
    std::optional<SqlConnectInfo> DefaultConnectInfoToConnect()
    {
        if constexpr (Driver::RefusesUnsetDefaultConnectInfo)
        {
            if (!gDefaultConnectInfoSet.load(std::memory_order_acquire))
                throw SqlException(SqlErrorInfo {
                    .nativeErrorCode = 0,
                    .sqlState = "08001",
                    .message = "no default connect info is set (SqlConnection::SetDefaultConnectInfo)",
                });
        }
        return std::optional { SqlConnection::DefaultConnectInfo() };
    }
} // namespace

SqlConnection::SqlConnection():
    SqlConnection(DefaultConnectInfoToConnect())
{
}

SqlConnection::SqlConnection(std::optional<SqlConnectInfo> connectInfo):
    SqlConnection(std::move(connectInfo), DefaultSqliteSettings())
{
}

SqlConnection::SqlConnection(std::optional<SqlConnectInfo> connectInfo, SqliteConnectionSettings sqliteSettings):
    m_connectionId { detail::gNextConnectionId++ },
    m_data { new Data() }
{
    m_data->sqliteSettings = sqliteSettings;
    m_data->connectRetrySettings = DefaultConnectRetrySettings();

    // Without connect info the handle stays bound to the first enabled driver; Connect() binds it to the
    // driver that connects from the info, and allocates it, itself.
    if (!connectInfo.has_value())
    {
        Driver::Allocate(m_handle);
        return;
    }

    // Capture the DBC-handle diagnostic *before* any subsequent ODBC call on
    // this connection — otherwise the next statement handle allocation from the
    // enclosing DataMapper's SqlStatement member would clobber it, and the
    // caller would see an empty `(0) -` error instead of the real driver
    // message (auth failed, DSN not found, …).
    if (!Connect(*connectInfo))
    {
        // Throwing from the ctor body skips the destructor, so manually
        // release the env/DBC handles and the heap-allocated `Data` block
        // we just allocated above. Snapshot the driver diagnostic first,
        // since `Close()` frees the handle it lives on.
        auto error = LastError();
        Close();
        delete m_data;
        m_data = nullptr;
        throw SqlException(std::move(error));
    }
}

SqlHandleOwnership SqlConnection::HandleOwnership() const noexcept
{
    return m_handleOwnership;
}

SqlConnection::SqlConnection(SqlConnection&& other) noexcept:
    m_handle { std::move(other.m_handle) },
    m_connectionId { other.m_connectionId },
    m_serverType { other.m_serverType },
    m_queryFormatter { other.m_queryFormatter },
    m_driverName { std::move(other.m_driverName) },
    m_acceptsWideQueryText { other.m_acceptsWideQueryText },
    m_narrowTextBinding { other.m_narrowTextBinding },
    m_readsBoundColumnsAgain { other.m_readsBoundColumnsAgain },
    m_convertsNarrowIntegerCTypes { other.m_convertsNarrowIntegerCTypes },
    m_reportsUnconvertibleCellsAsNull { other.m_reportsUnconvertibleCellsAsNull },
    m_booleanTrueMayBeMinusOne { other.m_booleanTrueMayBeMinusOne },
    m_stringTruncationMode { other.m_stringTruncationMode },
    m_handleOwnership { other.m_handleOwnership },
    m_data { other.m_data }
{
    other.m_handleOwnership = SqlHandleOwnership::Owned;
    other.m_data = nullptr;
}

SqlConnection& SqlConnection::operator=(SqlConnection&& other) noexcept
{
    if (this == &other)
        return *this;

    Close();
    delete m_data;

    m_handle = std::move(other.m_handle);
    m_connectionId = other.m_connectionId;
    m_serverType = other.m_serverType;
    m_queryFormatter = other.m_queryFormatter;
    m_driverName = std::move(other.m_driverName);
    m_acceptsWideQueryText = other.m_acceptsWideQueryText;
    m_narrowTextBinding = other.m_narrowTextBinding;
    m_readsBoundColumnsAgain = other.m_readsBoundColumnsAgain;
    m_convertsNarrowIntegerCTypes = other.m_convertsNarrowIntegerCTypes;
    m_reportsUnconvertibleCellsAsNull = other.m_reportsUnconvertibleCellsAsNull;
    m_booleanTrueMayBeMinusOne = other.m_booleanTrueMayBeMinusOne;
    m_stringTruncationMode = other.m_stringTruncationMode;
    m_handleOwnership = other.m_handleOwnership;
    m_data = other.m_data;

    other.m_handleOwnership = SqlHandleOwnership::Owned;
    other.m_data = nullptr;

    return *this;
}

SqlConnection::~SqlConnection() noexcept
{
    Close();
    delete m_data;
}

namespace
{
    // The default connect info, guarded because it is read by every default-constructed
    // SqlConnection - pool workers included - while the application may replace it from another thread.
    struct DefaultConnection
    {
        std::mutex mutex;
        SqlConnectInfo value { detail::UnsetConnectInfo {} };
        std::atomic<std::uint32_t> generation { 0 };
    };

    DefaultConnection& TheDefaultConnection()
    {
        static auto instance = DefaultConnection {};
        return instance;
    }
} // namespace

SqlConnectInfo const& SqlConnection::DefaultConnectInfo()
{
    // Per-thread snapshot, so a reader never sees the default change under it while another thread
    // replaces it, and the reference-returning signature stays safe. Refreshed by generation:
    // reading the generation before copying can only leave the snapshot looking older than it is,
    // which merely refreshes it once more on the next call. A fresh snapshot - generation 0, the unset
    // connect info - already matches the default before it was ever set.
    struct Snapshot
    {
        std::uint32_t generation {};
        SqlConnectInfo value { detail::UnsetConnectInfo {} };
    };
    thread_local auto snapshot = Snapshot {};

    if (auto const generation = DefaultConnectInfoGeneration(); snapshot.generation != generation)
    {
        auto& defaultConnection = TheDefaultConnection();
        auto const lock = std::scoped_lock { defaultConnection.mutex };
        snapshot.value = defaultConnection.value;
        snapshot.generation = generation;
    }
    return snapshot.value;
}

std::uint32_t SqlConnection::DefaultConnectInfoGeneration() noexcept
{
    return TheDefaultConnection().generation.load(std::memory_order_acquire);
}

void SqlConnection::SetDefaultConnectInfo(SqlConnectInfo const& info)
{
    auto& defaultConnection = TheDefaultConnection();
    {
        auto const lock = std::scoped_lock { defaultConnection.mutex };
        defaultConnection.value = info;
    }
    // Published after the value, so a reader that sees the new generation also sees the new value.
    defaultConnection.generation.fetch_add(1, std::memory_order_release);
    if constexpr (Driver::RefusesUnsetDefaultConnectInfo)
        gDefaultConnectInfoSet.store(true, std::memory_order_release);
}

SqlConnectInfo const& SqlConnection::ConnectInfo() const noexcept
{
    return m_data->connectInfo;
}

void SqlConnection::SetLastUsed(std::chrono::steady_clock::time_point lastUsed) noexcept
{
    m_data->lastUsed = lastUsed;
}

std::chrono::steady_clock::time_point SqlConnection::LastUsed() const noexcept
{
    return m_data->lastUsed;
}

std::size_t SqlConnection::DefaultPrefetchDepth() const noexcept
{
    return m_data->defaultPrefetchDepth;
}

void SqlConnection::SetDefaultPrefetchDepth(std::size_t depth) noexcept
{
    m_data->defaultPrefetchDepth = depth;
}

std::size_t SqlConnection::PreparedStatementCacheCapacity() const noexcept
{
    return m_data->preparedStatementCache.Capacity();
}

void SqlConnection::SetPreparedStatementCacheCapacity(std::size_t capacity) noexcept
{
    m_data->requestedPreparedStatementCacheCapacity = capacity;
    ApplyPreparedStatementCacheCapacity();
}

void SqlConnection::ApplyPreparedStatementCacheCapacity() noexcept
{
    // A backend whose driver is not known to keep prepared handles re-executable never pools them, so
    // the request is honoured as "inactive" rather than silently risking a stale handle.
    m_data->preparedStatementCache.SetCapacity(
        SupportsPreparedStatementReuse() ? m_data->requestedPreparedStatementCacheCapacity : 0);
}

void SqlConnection::ClearPreparedStatementCache() noexcept
{
    m_data->preparedStatementCache.Clear();
}

SqlPreparedStatementCache& SqlConnection::PreparedStatementCache() noexcept
{
    return m_data->preparedStatementCache;
}

void SqlConnection::EnableAsync(Async::IExecutor& dbWorkers, Async::IResumeScheduler& resume)
{
    // TODO(async): once the native event backend lands, select it here via a per-connection
    // capability probe (SQLGetInfo) and fall back to the thread-offload backend.
    EnableAsync(std::make_unique<Async::ThreadOffloadBackend>(dbWorkers, resume));
}

void SqlConnection::EnableAsync(std::unique_ptr<Async::IAsyncBackend> backend)
{
    m_data->asyncBackend = std::move(backend);
}

bool SqlConnection::IsAsyncEnabled() const noexcept
{
    return m_data->asyncBackend != nullptr;
}

Async::IAsyncBackend& SqlConnection::AsyncBackend()
{
    if (!m_data->asyncBackend)
        throw std::logic_error {
            "SqlConnection::AsyncBackend(): asynchronous API used before EnableAsync() was called on this connection."
        };
    return *m_data->asyncBackend;
}

void SqlConnection::DisableAsync() noexcept
{
    m_data->asyncBackend.reset();
}

void SqlConnection::SetPostConnectedHook(std::function<void(SqlConnection&)> hook)
{
    detail::gPostConnectedHook = std::move(hook);
}

void SqlConnection::ResetPostConnectedHook()
{
    detail::gPostConnectedHook = {};
}

SqlStringTruncationMode SqlConnection::DefaultStringTruncationMode() noexcept
{
    return gDefaultStringTruncationMode.load(std::memory_order_relaxed);
}

void SqlConnection::SetDefaultStringTruncationMode(SqlStringTruncationMode mode) noexcept
{
    gDefaultStringTruncationMode.store(mode, std::memory_order_relaxed);
}

void SqlConnection::SetStringTruncationMode(SqlStringTruncationMode mode)
{
    m_stringTruncationMode = mode;
    m_data->chosenStringTruncationMode = mode;
    ApplyStringTruncationMode();
}

void SqlConnection::ApplyStringTruncationMode()
{
    // Only Microsoft SQL Server distinguishes the two through a session setting; on every other
    // backend the mode is carried but has no statement to apply.
    if (m_serverType != SqlServerType::MICROSOFT_SQL)
        return;

    SqlStatement stmt(*this);
    std::ignore = stmt.ExecuteDirect(m_stringTruncationMode == SqlStringTruncationMode::Truncate ? "SET ANSI_WARNINGS OFF"
                                                                                                 : "SET ANSI_WARNINGS ON");
}

void SqlConnection::ReadStringTruncationMode()
{
    // Only Microsoft SQL Server keeps the mode in the session; elsewhere the default stays as it is.
    if (m_serverType != SqlServerType::MICROSOFT_SQL)
        return;

    constexpr auto AnsiWarningsOption = 8; // The ANSI_WARNINGS bit of @@OPTIONS.
    SqlStatement stmt(*this);
    auto const ansiWarnings = stmt.ExecuteDirectScalar<int>(std::format("SELECT @@OPTIONS & {}", AnsiWarningsOption));
    m_stringTruncationMode =
        ansiWarnings.value_or(0) != 0 ? SqlStringTruncationMode::Error : SqlStringTruncationMode::Truncate;
}

SqliteConnectionSettings SqlConnection::DefaultSqliteSettings()
{
    auto const lock = std::scoped_lock { gDefaultSqliteSettingsMutex };
    return gDefaultSqliteSettings;
}

void SqlConnection::SetDefaultSqliteSettings(SqliteConnectionSettings const& settings)
{
    auto const lock = std::scoped_lock { gDefaultSqliteSettingsMutex };
    gDefaultSqliteSettings = settings;
}

SqlRetrySettings SqlConnection::DefaultConnectRetrySettings()
{
    auto const lock = std::scoped_lock { gDefaultConnectRetrySettingsMutex };
    return gDefaultConnectRetrySettings;
}

void SqlConnection::SetDefaultConnectRetrySettings(SqlRetrySettings const& settings)
{
    auto const lock = std::scoped_lock { gDefaultConnectRetrySettingsMutex };
    gDefaultConnectRetrySettings = settings;
}

SqlRetrySettings const& SqlConnection::ConnectRetrySettings() const noexcept
{
    return m_data->connectRetrySettings;
}

void SqlConnection::SetConnectRetrySettings(SqlRetrySettings const& settings, SqlRetrySleeper* sleeper) noexcept
{
    m_data->connectRetrySettings = settings;
    m_data->connectRetrySleeper = sleeper;
}

SqliteConnectionSettings const& SqlConnection::SqliteSettings() const noexcept
{
    return m_data->sqliteSettings;
}

std::expected<SqliteSettingsEffect, SqlErrorInfo> SqlConnection::SetSqliteSettings(SqliteConnectionSettings const& settings)
{
    m_data->sqliteSettings = settings;
    if (!HasNativeHandle() || !m_queryFormatter)
        return SqliteSettingsEffect::Applied;
    if (auto applied = ApplySqliteSettings(); !applied)
        return std::unexpected(std::move(applied.error()));

    // What the driver reads only when connecting stays as it was connected with: say so when the next connect of the
    // same kind would pass other attributes. A connect that passes none (data source, borrowed handle, the native
    // SQLite3 driver, whose busy timeout the PRAGMA above sets at once) never will.
    return m_data->DriverAttributesEffect(settings);
}

std::expected<void, SqlErrorInfo> SqlConnection::ApplySqliteSettings()
{
    // The formatter decides which statements, if any, realise the settings on this backend; only the
    // SQLite dialect emits any, so this is inert everywhere else. MySQL has no formatter at all.
    if (!m_queryFormatter)
        return {};

    auto const statements = m_queryFormatter->SqliteSettingsStatements(m_data->sqliteSettings);
    if (statements.empty())
        return {};

    try
    {
        auto stmt = SqlStatement { *this };
        for (auto const& sql: statements)
            std::ignore = stmt.ExecuteDirect(sql);
    }
    catch (SqlException const& ex)
    {
        return std::unexpected(ex.info());
    }
    return {};
}

void SqlConnection::AbandonConnect(bool announced) noexcept
{
    if (announced)
        Close();
    else
        std::ignore = CloseNativeHandle(Driver::CloseDiagnostic::Skip); // never reported opened: closed silently
}

bool SqlConnection::Connect(SqlConnectInfo const& info) noexcept
{
    try
    {
        return std::visit([this](auto const& alternative) { return Connect(alternative); }, info);
    }
    catch (...)
    {
        // Copying the connection string for Connect(SqlConnectionString) threw (std::bad_alloc).
        return false;
    }
}

bool SqlConnection::Connect(SqliteConnectInfo const& info) noexcept
{
    ZoneScopedN("SqlConnection::Connect(Sqlite)");
    if (m_handleOwnership == SqlHandleOwnership::Borrowed)
        return false; // The owner of the handle decides what it is connected to.
    if constexpr (!Driver::detail::CanConnectFrom<SqliteConnectInfo>)
        return RefuseConnect(info);
    else
    {
        BindAndAllocateFor<SqliteConnectInfo>();
        return ConnectWithRetry([this, &info] { return ConnectOnce(info); });
    }
}

std::expected<void, SqlErrorInfo> SqlConnection::ConnectOnce(SqliteConnectInfo const& info)
{
    ZoneScopedN("SqlConnection::ConnectOnce(Sqlite)");
    // A refused end of the current session leaves that session, and its settings, untouched.
    if (auto ended = EndCurrentSession(); !ended)
        return ended;
    m_data->connectInfo = info;
    m_data->driverConnectInfo = info;
    m_data->ForgetAppendedDriverAttributes(); // the native driver takes its busy timeout at once (PRAGMA)
    if (info.settings.has_value())
        m_data->sqliteSettings = *info.settings;

    // The fault seam matches connection checks by location, which stays this function's.
    auto const location = std::source_location::current();
    if (auto connected = ConnectDriver(info, location); !connected)
        return connected;

    // No connection-string-keyed text-entry choice to remember: that is ODBC's.
    return CompleteConnect([] {});
}

void SqlConnection::DetectServer()
{
    // Keeps the previous type when the name is unrecognized.
    if (auto const type = ServerTypeFromServerName(ServerName()); type != SqlServerType::UNKNOWN)
        m_serverType = type;

    m_queryFormatter = SqlQueryFormatter::Get(m_serverType);

    // Get the driver name from the connection handle.
    m_driverName = Driver::DriverName(m_handle);

    // Decided before the first statement is issued, so every statement takes the right entry point.
    m_acceptsWideQueryText = Driver::AcceptsWideQueryText(m_handle);
    m_narrowTextBinding = Driver::NarrowTextBinding(m_handle, m_serverType, m_data->driverConnectInfo);
    m_data->statementErrorEffect = Driver::EffectOfStatementError(m_handle, m_serverType, m_data->driverConnectInfo);
    m_convertsNarrowIntegerCTypes = detail::ConvertsNarrowIntegerCTypes(m_serverType);
    m_reportsUnconvertibleCellsAsNull = detail::ReportsUnconvertibleCellsAsNull(m_serverType);
    m_booleanTrueMayBeMinusOne = detail::BooleanTrueMayBeMinusOne(m_serverType);

    // Whether a bound value longer than its buffer can be read in full (see ReadsBoundColumnsAgain()).
    m_readsBoundColumnsAgain = Driver::ReadsBoundColumnsAgain(m_handle);

    // The server type is only known now, so this is the earliest point at which the backend capability
    // gate on the prepared-statement cache can be evaluated.
    ApplyPreparedStatementCacheCapacity();
}

std::expected<void, SqlErrorInfo> SqlConnection::EndCurrentSession() noexcept
{
    // Handles prepared against the current session die with the disconnect below; freeing the pooled
    // ones first also matters to a driver that refuses to disconnect while statements are allocated.
    m_data->preparedStatementCache.Clear();

    if (!HasNativeHandle())
        return {};

    auto const wasConnected = m_data->sessionId != 0;
    auto const result = Driver::Disconnect(m_handle);
    if (wasConnected && !Succeeded(result))
    {
        // The session goes on: e.g. the SQLite ODBC driver refuses to disconnect ("25000 unfinished
        // statements") while statements are still allocated on the connection. Report that, rather
        // than the "connection name in use" the connect attempt on the still-connected handle would.
        return std::unexpected(LastError());
    }

    m_data->sessionId = 0;
    m_data->statementHandles.clear(); // the driver freed them with the disconnect

    // The session a reconnect replaces is reported closed, as Close() would report it: once, and only
    // if it was reported opened. Reported after the disconnect, since a refused one ends no session.
    if (std::exchange(m_data->openReported, false))
    {
        detail::ReportToLogger([this](SqlLogger& logger) { logger.OnConnectionClosed(*this); });
        LIGHTWEIGHT_STATS_CONNECTION_CLOSED();
    }
    return {};
}

void SqlConnection::FreeStatementHandles() noexcept
{
    if (!m_data)
        return;
    m_data->preparedStatementCache.Clear();
    for (auto& statement: m_data->statementHandles)
        Driver::Free(statement);
    m_data->statementHandles.clear();
}

void SqlConnection::TrackStatementHandle(Driver::StatementHandle const& statement)
{
    // A driver whose statements outlive the connection closing (the native SQLite3 driver) ends them itself
    // when it closes: there is nothing to free first, and freeing an alias would free the statement's state.
    if (m_data && Driver::StatementsDieWithConnection(statement.DriverId()))
        m_data->statementHandles.push_back(Driver::Alias(statement));
}

void SqlConnection::UntrackStatementHandle(Driver::StatementHandle const& statement) noexcept
{
    if (!m_data)
        return;
    auto& handles = m_data->statementHandles;
    auto const isStatement = [&statement](Driver::StatementHandle const& tracked) {
        return Driver::SameStatement(tracked, statement);
    };
    if (auto const it = std::ranges::find_if(handles, isStatement); it != handles.end())
    {
        *it = std::move(handles.back());
        handles.pop_back();
    }
}

std::expected<void, SqlErrorInfo> SqlConnection::PostConnect()
{
    // A new session: statement handles allocated in an earlier one died with its disconnect.
    m_data->sessionId = detail::gNextSessionId++;
    m_data->isolationToRestore.reset();

    DetectServer();

    Driver::RegisterTextEntry(m_handle, m_acceptsWideQueryText);

    // The server type is likewise required before the truncation mode can be applied, since it decides
    // whether there is a session setting to issue at all.
    // A mode chosen for this connection survives a reconnect.
    m_stringTruncationMode = m_data->chosenStringTruncationMode.value_or(DefaultStringTruncationMode());
    ApplyStringTruncationMode();

    // SQLite's busy timeout and journal mode (see SqliteConnectionSettings). A requested journal mode
    // that cannot be applied fails the connect rather than leaving the connection in a mode the
    // application did not ask for.
    if (auto applied = ApplySqliteSettings(); !applied)
    {
        SqlLogger::GetLogger().OnError(applied.error());
        return applied;
    }
    return {};
}

SqlErrorInfo SqlConnection::LastError() const
{
    if (m_data && m_data->connectError.has_value())
        return *m_data->connectError;
    // Some drivers (the SQLite ODBC driver) hand out a diagnostic record only once, and a failed
    // Connect() has already read its own: fall back to what Connect() recorded.
    auto info = Driver::LastError(m_handle);
    if (info.sqlState == SqlErrorInfo {}.sqlState && m_data && m_data->lastConnectError)
        return *m_data->lastConnectError;
    return info;
}

uint64_t SqlConnection::SessionId() const noexcept
{
    return m_data ? m_data->sessionId : 0;
}

void SqlConnection::Close() noexcept
{
    if (!HasNativeHandle())
        return;

    // Only a connection reported opened is reported closed: a handle whose first Connect() failed never was.
    auto const wasOpened = m_data && m_data->openReported;
    if (m_data)
    {
        m_data->sessionId = 0;
        m_data->openReported = false;
    }

    if (m_handleOwnership == SqlHandleOwnership::Borrowed)
    {
        // Statement handles are children of the DBC handle, which outlives this connection: free ours.
        FreeStatementHandles();
        m_handle.Reset();
        return;
    }

    // A handle that never connected answers 08003 ("connection not open"): nothing to read or report.
    if (auto closed = CloseNativeHandle(wasOpened ? Driver::CloseDiagnostic::Read : Driver::CloseDiagnostic::Skip); !closed)
        detail::ReportToLogger([&closed](SqlLogger& logger) { logger.OnError(closed.error()); });

    // Reported once the session has ended, as a reconnect reports the session it replaces (it cannot report
    // earlier: a refused disconnect ends no session). The connection object is still whole for the logger: its
    // identity and connect info are those of the ended session.
    if (wasOpened)
    {
        detail::ReportToLogger([this](SqlLogger& logger) { logger.OnConnectionClosed(*this); });
        LIGHTWEIGHT_STATS_CONNECTION_CLOSED();
    }
}

std::expected<void, SqlErrorInfo> SqlConnection::CloseNativeHandle(Driver::CloseDiagnostic diagnostic) noexcept
{
    // Statement handles are children of the DBC handle: free them before it goes away. The pooled ones,
    // and the ones live SqlStatement objects still hold: ODBC lets SQLDisconnect free those, but the
    // SQLite ODBC driver refuses to disconnect while any is allocated (25000 "unfinished statements",
    // its database stays open). The statements see the session ended (SessionId() changed) and forget
    // their handle without freeing it again.
    FreeStatementHandles();

    auto closed = Driver::Close(m_handle, diagnostic);

    m_handle.Reset();
    if (m_data)
    {
        m_data->openReported = false;
        m_data->sessionId = 0;
    }
    return closed;
}

Driver::ConnectionHandle& SqlConnection::MutableDriverHandle() noexcept
{
    if (m_data)
        m_data->connectError.reset();
    return m_handle;
}

std::string SqlConnection::DatabaseName() const
{
    return Driver::DatabaseName(m_handle);
}

std::string SqlConnection::UserName() const
{
    return Driver::UserName(m_handle);
}

std::string SqlConnection::ServerName() const
{
    return Driver::ServerName(m_handle);
}

std::string SqlConnection::ServerVersion() const
{
    return Driver::ServerVersion(m_handle);
}

bool SqlConnection::RequiresTableRebuildForSchemaChange() const noexcept
{
    return QueryFormatter().RequiresTableRebuildForSchemaChange();
}

bool SqlConnection::TransactionActive() const noexcept
{
    return Driver::TransactionActive(m_handle);
}

bool SqlConnection::RollbackOpenTransaction() noexcept
{
    if (!HasNativeHandle() || !TransactionActive())
        return true;

    if (!Driver::RollbackOpenTransaction(MutableDriverHandle()))
        return false;
    RestoreIsolation();
    return true;
}

void SqlConnection::SetTransactionIsolation(SqlIsolationMode mode) noexcept
{
    if (mode == SqlIsolationMode::DriverDefault)
        return;

    auto const previous = Driver::Isolation(m_handle);
    // A driver rejecting the isolation level is not reported here, as it never was.
    if (Succeeded(Driver::SetIsolation(MutableDriverHandle(), mode)) && m_data && !m_data->isolationToRestore)
        m_data->isolationToRestore = previous;
}

void SqlConnection::RestoreIsolation() noexcept
{
    if (!m_data)
        return;
    if (auto const isolation = std::exchange(m_data->isolationToRestore, std::nullopt))
        std::ignore = Driver::SetIsolation(MutableDriverHandle(), *isolation);
}

void SqlConnection::WatchTransaction() noexcept
{
    if (!m_data)
        return;
    m_data->transactionHasWork = false;
    m_data->transactionLostBy.reset();
    m_data->failedInTransaction.reset();
}

void SqlConnection::NoteExecutedStatement() noexcept
{
    if (m_data)
        m_data->transactionHasWork = true;
}

void SqlConnection::NoteFailedStatement(SqlErrorInfo const& error) noexcept
{
    if (!m_data || m_data->transactionLostBy)
        return;
    // Not QueryFormatter(): a server type without a formatter (MySQL, an unrecognised one) has none.
    auto const* const formatter = SqlQueryFormatter::Get(m_serverType);
    if (formatter && !formatter->AbortedTransactionProbe().empty() && !m_data->failedInTransaction && TransactionActive())
        m_data->failedInTransaction = error;
    if (!m_data->transactionHasWork)
        return;
    // The driver rolled the transaction back by itself, and the next statement begins another one. An error of class HY
    // is the driver's own, which the server never saw.
    if (m_data->statementErrorEffect == Driver::StatementErrorEffect::RollsBackTransaction
        && !error.sqlState.starts_with("HY") && TransactionActive())
    {
        m_data->transactionLostBy = error;
        return;
    }
    auto const query = formatter ? formatter->LostTransactionQuery(error) : std::string_view {};
    if (query.empty() || !TransactionActive())
        return;

    try
    {
        // Not while asking: a failure of this query is no reason to ask again.
        m_data->transactionHasWork = false;
        if (SqlStatement { *this }.ExecuteDirectScalar<int>(query).value_or(0) != 0)
            m_data->transactionLostBy = error;
    }
    catch (std::exception const& failure)
    {
        // Another open result set keeps the connection busy, or the connection is gone.
        detail::ReportToLogger([&](SqlLogger& logger) {
            logger.OnWarning(
                std::format("Whether the transaction survived an error could not be determined: {}", failure.what()));
        });
    }
    m_data->transactionHasWork = true;
}

bool SqlConnection::TransactionAborted() noexcept
{
    if (!m_data || !m_data->failedInTransaction)
        return false;
    auto const* const formatter = SqlQueryFormatter::Get(m_serverType);
    if (!formatter)
        return false;
    auto const error = std::exchange(m_data->failedInTransaction, std::nullopt); // not noted again by the probe
    try
    {
        auto probe = SqlStatement { *this };
        std::ignore = probe.ExecuteDirectScalar<int>(formatter->AbortedTransactionProbe());
        return false;
    }
    catch (SqlException const& failure)
    {
        // Anything else says nothing about the transaction, and the commit reports it.
        if (!formatter->IsAbortedTransactionError(failure.info()))
            return false;
    }
    catch (...)
    {
        return false;
    }
    m_data->failedInTransaction = error;
    return true;
}

bool SqlConnection::TransactionsAllowed() const noexcept
{
    return Driver::TransactionsAllowed(m_handle);
}

bool SqlConnection::IsAlive() const noexcept
{
    return Driver::IsAlive(m_handle);
}

bool SqlConnection::HasNativeHandle() const noexcept
{
    return Driver::IsAllocated(m_handle);
}

void SqlConnection::RequireSuccess(SqlResult result, std::source_location sourceLocation) const
{
    if (Succeeded(result))
        return;

    // This failure is the driver's, and its diagnostics replace a kept connect error.
    if (m_data)
        m_data->connectError.reset();
    auto const errorInfo = LastError();
    SqlLogger::GetLogger().OnError(errorInfo, sourceLocation);
    throw SqlException(errorInfo);
}

SqlQueryBuilder SqlConnection::Query(std::string_view const& table) const
{
    return SqlQueryBuilder(QueryFormatter(), std::string(table));
}

SqlQueryBuilder SqlConnection::QueryAs(std::string_view const& table, std::string_view const& tableAlias) const
{
    return SqlQueryBuilder(QueryFormatter(), std::string(table), std::string(tableAlias));
}

SqlMigrationQueryBuilder SqlConnection::Migration() const
{
    return SqlMigrationQueryBuilder(QueryFormatter());
}

} // namespace Lightweight
