// SPDX-License-Identifier: Apache-2.0

#pragma once

// See SqlOdbcPrelude.hpp's header comment for why this replaces a direct <Windows.h> include.
#include "Api.hpp"
#include "Async/Fwd.hpp"
#include "Driver/Dispatch.hpp"
#include "Driver/DriverSet.hpp"
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include "Driver/Odbc/SqlOdbcPrelude.hpp"
#endif
#include "SqlBindingTypes.hpp"
#include "SqlConnectInfo.hpp"
#include "SqlError.hpp"
#include "SqlLogger.hpp"
#include "SqlRetryPolicy.hpp"
#include "SqlServerType.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

/// @defgroup CoreApi Core API
/// @brief The low-level SQL API: connections, statements, result cursors and transactions.
///
/// This is the thin layer directly over ODBC. Use it when you want to write SQL yourself and
/// keep full control over binding and fetching. The higher-level @ref DataMapper and
/// @ref QueryBuilder layers are built on top of these types and interoperate with them.

namespace Lightweight
{

class SqlQueryBuilder;
class SqlMigrationQueryBuilder;
class SqlQueryFormatter;
class SqlPreparedStatementCache;
class SqlTransaction;

/// @ingroup CoreApi
/// @brief How a connection treats a string or binary value written into a column too small to hold it.
///
/// The mode is applied per connection. On Microsoft SQL Server it is realised by toggling the
/// session's @c ANSI_WARNINGS setting when the connection is established.
enum class SqlStringTruncationMode : uint8_t
{
    /// The value is silently shortened to the column width (@c SET @c ANSI_WARNINGS @c OFF on SQL
    /// Server). This matches the historical behaviour of some legacy data layers that clamp a value to
    /// the column width before sending it.
    ///
    /// @warning On SQL Server this is @c ANSI_WARNINGS @c OFF, which also turns an arithmetic overflow
    ///          into a NULL rather than an error and suppresses the NULL-in-aggregate warning, and
    ///          makes INSERT/UPDATE fail on tables carrying an indexed view, a filtered index, or an
    ///          index over a computed column. Prefer @c Error unless bug-for-bug compatibility with
    ///          such a legacy layer is required.
    Truncate,

    /// The server rejects the write with an error (@c SET @c ANSI_WARNINGS @c ON on SQL Server, which
    /// is also the server default). No data is silently lost.
    Error,
};

/// @ingroup CoreApi
/// @brief How a connection relates to its ODBC handles.
enum class SqlHandleOwnership : uint8_t
{
    /// The connection allocated its handles, connects them and frees them on Close().
    Owned,

    /// Another component allocated and connected the handle and keeps owning it; the connection only
    /// runs statements on it (see SqlConnection::Borrow).
    Borrowed,
};

/// @ingroup CoreApi
/// @brief Represents a connection to a SQL database.
class SqlConnection final
{
  public:
    /// @brief Constructs a new SQL connection to the default connection.
    ///
    /// The default connection is set via SetDefaultConnectInfo.
    /// In case the default connection is not set, or connecting fails, the constructor throws (see below), so
    /// no unconnected object is left behind.
    ///
    /// In a build without the ODBC driver (see @c Driver::RefusesUnsetDefaultConnectInfo), a default that was
    /// never set is refused before anything is opened: the constructor throws @c SqlException with SQLSTATE
    /// @c 08001 "no default connect info is set (SqlConnection::SetDefaultConnectInfo)", rather than opening the
    /// private temporary database an empty @ref SqliteConnectInfo names. With ODBC, the unset default is an
    /// empty connection string, which the driver manager refuses.
    ///
    /// @throws SqlException carrying the diagnostic of @ref LastError if the connection fails.
    LIGHTWEIGHT_API SqlConnection();

    /// @brief Constructs a new SQL connection to the given connect informaton.
    ///
    /// Takes every alternative of @ref SqlConnectInfo, so a @ref SqlConnectionString, an
    /// `std::optional<SqlConnectionString>`, a @ref SqlConnectionDataSource and a @ref SqliteConnectInfo all
    /// convert to it.
    ///
    /// @param connectInfo The connection information to use. If `std::nullopt`,
    ///                    no connection is established and the object is left
    ///                    in an unconnected state, allocated for the first enabled
    ///                    driver — use `Connect(...)` later.
    ///                    If a value is provided and the connection fails,
    ///                    `SqlException` is thrown carrying the diagnostic of
    ///                    @ref LastError.
    LIGHTWEIGHT_API explicit SqlConnection(std::optional<SqlConnectInfo> connectInfo);

    /// @brief Constructs a new SQL connection with explicit SQLite connection settings.
    ///
    /// Behaves like the single-argument constructor, except that the connection uses
    /// @p sqliteSettings instead of a snapshot of @ref DefaultSqliteSettings. The settings are applied
    /// as part of establishing the connection, so the first statement already runs under them.
    ///
    /// @param connectInfo The connection information to use, or `std::nullopt` to stay unconnected.
    /// @param sqliteSettings The SQLite settings applied on this and every later Connect(); inert on
    ///                       other backends.
    LIGHTWEIGHT_API SqlConnection(std::optional<SqlConnectInfo> connectInfo, SqliteConnectionSettings sqliteSettings);

    /// Move constructor.
    LIGHTWEIGHT_API SqlConnection(SqlConnection&& /*other*/) noexcept;
    /// Move assignment operator.
    LIGHTWEIGHT_API SqlConnection& operator=(SqlConnection&& /*other*/) noexcept;
    SqlConnection(SqlConnection const& /*other*/) = delete;
    SqlConnection& operator=(SqlConnection const& /*other*/) = delete;

    /// Destructs this SQL connection object,
    LIGHTWEIGHT_API ~SqlConnection() noexcept;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// @brief Wraps an ODBC connection handle that another component allocated, connected and keeps owning.
    ///
    /// Statements run on the borrowed connection share the owner's session, including any transaction
    /// it has open. The server type, query formatter and driver name are detected as Connect() does,
    /// but no session setting is applied: neither the string-truncation mode, nor the SQLite settings,
    /// nor the post-connected hook. StringTruncationMode() reports the mode the session already has
    /// (read from @c ANSI_WARNINGS on Microsoft SQL Server). Close() and the destructor detach from the
    /// handle without disconnecting or freeing it, and Connect() on a borrowed connection fails.
    ///
    /// @param connectedHandle A connected ODBC connection handle. It must stay valid until the returned
    ///                        connection is closed or destroyed, since both free the statement handles
    ///                        cached on it.
    /// @return A connection running on @p connectedHandle.
    /// @throws std::invalid_argument if @p connectedHandle is null.
    [[nodiscard]] LIGHTWEIGHT_API static SqlConnection Borrow(Driver::Odbc::NativeConnectionHandle connectedHandle);
#endif

    /// @brief Tells whether this connection owns its ODBC handles or borrowed them (see @c Borrow).
    /// @return @ref SqlHandleOwnership::Borrowed for a connection made by @c Borrow, else
    ///         @ref SqlHandleOwnership::Owned.
    [[nodiscard]] LIGHTWEIGHT_API SqlHandleOwnership HandleOwnership() const noexcept;

    /// Retrieves the default connect information: what a default-constructed connection connects from.
    ///
    /// Thread-safe: the reference is to the calling thread's own snapshot of the default, refreshed
    /// when the application has replaced it since (see @ref SetDefaultConnectInfo), so another
    /// thread replacing the default never changes it under a reader. The same thread's next
    /// call may, so copy it if it must stay fixed across such a switch.
    ///
    /// @return The calling thread's snapshot of the current default connect information; until one is set,
    ///         an empty @ref SqlConnectionString, or an empty @ref SqliteConnectInfo in a build without the
    ///         ODBC driver.
    [[nodiscard]] LIGHTWEIGHT_API static SqlConnectInfo const& DefaultConnectInfo();

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Retrieves the default connection string.
    ///
    /// Thread-safe, with the same per-thread snapshot as @ref DefaultConnectInfo.
    ///
    /// @return The connection string the default connect information holds, or an empty one when it
    ///         holds another alternative of @ref SqlConnectInfo.
    [[nodiscard]] LIGHTWEIGHT_API static SqlConnectionString const& DefaultConnectionString();
#endif

    /// Identifies the current default connect information.
    ///
    /// Incremented by every @ref SetDefaultConnectInfo, @ref SetDefaultConnectionString and
    /// @ref SetDefaultDataSource, so anything
    /// that caches a connection made from the default - a connection pool, the migration manager's
    /// mapper - can tell that it now points at a database the application has switched away from.
    /// Compare for equality only; the counter wraps.
    ///
    /// Read it *before* reading @ref DefaultConnectInfo(), since the setters publish the new default
    /// first and the new generation second, so a connection stamped that way can only ever be
    /// considered older than it is, never newer.
    ///
    /// @return The generation of the current default connect information.
    [[nodiscard]] LIGHTWEIGHT_API static std::uint32_t DefaultConnectInfoGeneration() noexcept;

    /// The former name of @ref DefaultConnectInfoGeneration, from when the default could only be a connection string.
    ///
    /// @deprecated Use @ref DefaultConnectInfoGeneration.
    /// @return The generation of the current default connect information.
    [[nodiscard]] static std::uint32_t DefaultConnectionStringGeneration() noexcept
    {
        return DefaultConnectInfoGeneration();
    }

    /// Sets the default connect information.
    ///
    /// Thread-safe. Connections already made from the previous default are not touched; pooled ones
    /// are retired as they are next borrowed or returned (see @ref DefaultConnectInfoGeneration).
    ///
    /// @param info The connect information default-constructed connections connect from.
    LIGHTWEIGHT_API static void SetDefaultConnectInfo(SqlConnectInfo const& info);

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Sets the default connection information to a connection string; the same as
    /// @ref SetDefaultConnectInfo with that string.
    ///
    /// @param connectionString The connection information to use.
    LIGHTWEIGHT_API static void SetDefaultConnectionString(SqlConnectionString const& connectionString);

    /// Sets the default connection information as SqlConnectionDataSource.
    ///
    /// The data source is flattened into a connection string (SqlConnectionDataSource::ToConnectionString()), and that
    /// string becomes the default; @ref DefaultConnectInfo() returns it, not the data source. So a connection or a
    /// DataMapper opened from the same SqlConnectionDataSource is not opened from the default: such a mapper does not
    /// follow the default for its relation loads, which reconnect from the data source rather than go through the
    /// process-wide pool. Open it from the default (a default-constructed connection or mapper) to share the pool.
    ///
    /// @param dataSource The data source to flatten into the default connection string.
    /// @see SetDefaultConnectionString
    LIGHTWEIGHT_API static void SetDefaultDataSource(SqlConnectionDataSource const& dataSource);
#endif

    /// Sets a callback to be called after each connection being established.
    ///
    /// An exception the callback throws fails the connect: Connect() returns false, LastError() names
    /// the exception (the SqlErrorInfo of a SqlException), and the session is disconnected.
    LIGHTWEIGHT_API static void SetPostConnectedHook(std::function<void(SqlConnection&)> hook);

    /// Resets the post connected hook.
    LIGHTWEIGHT_API static void ResetPostConnectedHook();

    /// The string-truncation mode a newly established connection adopts. Defaults to
    /// @ref SqlStringTruncationMode::Truncate.
    [[nodiscard]] LIGHTWEIGHT_API static SqlStringTruncationMode DefaultStringTruncationMode() noexcept;

    /// Sets the string-truncation mode newly established connections adopt. Existing connections are
    /// unaffected; use @ref SetStringTruncationMode on those.
    LIGHTWEIGHT_API static void SetDefaultStringTruncationMode(SqlStringTruncationMode mode) noexcept;

    /// This connection's string-truncation mode. See @ref SqlStringTruncationMode.
    [[nodiscard]] SqlStringTruncationMode StringTruncationMode() const noexcept
    {
        return m_stringTruncationMode;
    }

    /// Sets this connection's string-truncation mode, applying it immediately when the connection is
    /// open (a no-op on backends other than Microsoft SQL Server).
    LIGHTWEIGHT_API void SetStringTruncationMode(SqlStringTruncationMode mode);

    /// @brief The SQLite settings a newly constructed connection adopts.
    ///
    /// Thread-safe. Defaults to a default-constructed @ref SqliteConnectionSettings (60 second busy
    /// timeout, journal mode unchanged).
    ///
    /// @return A copy of the current process-wide default.
    [[nodiscard]] LIGHTWEIGHT_API static SqliteConnectionSettings DefaultSqliteSettings();

    /// @brief Sets the SQLite settings newly constructed connections adopt.
    ///
    /// Thread-safe. This is the way to configure connections that Lightweight constructs on the
    /// application's behalf, such as those of a @c Pool or a default-constructed @c DataMapper.
    /// Connections that already exist keep their settings; use @ref SetSqliteSettings on those.
    ///
    /// @param settings The new process-wide default.
    LIGHTWEIGHT_API static void SetDefaultSqliteSettings(SqliteConnectionSettings const& settings);

    /// @brief This connection's SQLite settings.
    ///
    /// Captured from @ref DefaultSqliteSettings when the connection object is constructed (or given to
    /// the constructor), and re-applied on every Connect().
    ///
    /// @return The settings this connection applies when connected to SQLite.
    [[nodiscard]] LIGHTWEIGHT_API SqliteConnectionSettings const& SqliteSettings() const noexcept;

    /// @brief Changes this connection's SQLite settings, applying them immediately when the connection
    /// is open to a SQLite database.
    ///
    /// On other backends, or while unconnected, the settings are only stored, to be applied by the next
    /// Connect() to a SQLite database. The SQLite ODBC driver takes the busy timeout for its own waits
    /// from the connection string, which it reads only when connecting (see
    /// SqlQueryFormatter::DriverConnectionAttributes()): a changed busy timeout governs those waits from
    /// the next Connect() on, which the result says.
    ///
    /// @param settings The settings to store and apply.
    /// @return What took effect now, or the diagnostic of the @c PRAGMA statement that failed. The
    ///         settings are stored either way.
    [[nodiscard]] LIGHTWEIGHT_API std::expected<SqliteSettingsEffect, SqlErrorInfo> SetSqliteSettings(
        SqliteConnectionSettings const& settings);

    /// @brief The connect-retry settings a newly constructed connection adopts.
    ///
    /// Thread-safe. Defaults to no retries (@c maxRetries of zero), so a failed connect fails at once
    /// unless the application opts in.
    ///
    /// @return A copy of the current process-wide default.
    [[nodiscard]] LIGHTWEIGHT_API static SqlRetrySettings DefaultConnectRetrySettings();

    /// @brief Sets the connect-retry settings newly constructed connections adopt.
    ///
    /// Thread-safe. This is the way to make the connections that Lightweight opens on the application's
    /// behalf (a @c Pool, a default-constructed @c DataMapper, migrations, backups) ride out a database
    /// that is briefly unreachable. Connections that already exist keep their settings; use
    /// @ref SetConnectRetrySettings on those.
    ///
    /// @param settings The new process-wide default.
    LIGHTWEIGHT_API static void SetDefaultConnectRetrySettings(SqlRetrySettings const& settings);

    /// @brief This connection's connect-retry settings.
    ///
    /// Captured from @ref DefaultConnectRetrySettings when the connection object is constructed, and
    /// applied by every Connect().
    ///
    /// @return The backoff configuration Connect() retries with.
    [[nodiscard]] LIGHTWEIGHT_API SqlRetrySettings const& ConnectRetrySettings() const noexcept;

    /// @brief Changes how this connection's Connect() retries a connect that failed transiently.
    ///
    /// Connect() retries only failures that the dialect-agnostic classifier (@ref GenericRetryOps)
    /// deems transient — a connection that could not be established or was dropped (SQLSTATE class
    /// @c 08), a timeout (@c HYT00 / @c HYT01) — and fails at once on anything else, such as rejected
    /// credentials. Each retry is reported through @ref SqlLogger::OnWarning.
    ///
    /// @param settings The backoff configuration; a @c maxRetries of zero disables retrying.
    /// @param sleeper How to wait between attempts; @c nullptr selects @ref ThreadSleeper(). It must
    ///                outlive the connection. Injected so tests need not wait out real delays.
    LIGHTWEIGHT_API void SetConnectRetrySettings(SqlRetrySettings const& settings,
                                                 SqlRetrySleeper* sleeper = nullptr) noexcept;

    /// @brief Retrieves the connection ID.
    ///
    /// This is a unique identifier for the connection, which is useful for debugging purposes.
    /// Note, this ID will not change if the connection is moved nor when it is reused via the connection pool.
    [[nodiscard]] uint64_t ConnectionId() const noexcept
    {
        return m_connectionId;
    }

    /// @brief Identifies the connected session: a value unique within the process, assigned by every
    /// successful connect and reset to 0 when the connection is closed, re-connected or moved from.
    ///
    /// A statement handle belongs to the session it was allocated in and dies with it, so this tells a
    /// statement whether the handle it holds is still alive on this connection. A Connect() that binds the
    /// connection to another driver ends the session too, so a statement of the previous driver is never run on,
    /// or pooled for, the new one.
    ///
    /// @return The current session's identifier, or 0 while not connected.
    [[nodiscard]] LIGHTWEIGHT_API uint64_t SessionId() const noexcept;

    /// Closes the connection, freeing the underlying ODBC handles.
    ///
    /// A borrowed connection (see @c Borrow) only detaches from its handle, leaving it connected.
    ///
    /// The statements and cursors of the connection end with its session: executing one, or fetching
    /// from a cursor, fails with SQLSTATE 08003 afterwards. Reading a column of a cursor's current row
    /// after the connection was closed is not allowed.
    ///
    /// This does not return the connection to any pool: `SqlConnection` owns its handles outright.
    /// Connection pooling is provided separately by `Lightweight::Pool` in
    /// `DataMapper/Pool.hpp`, which recycles pooled `DataMapper` instances.
    LIGHTWEIGHT_API void Close() noexcept;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Connects to the given database with the given username and password.
    ///
    /// This method can be called on a connection that has been closed via Close().
    /// If the ODBC handles have been freed, they will be automatically reallocated.
    /// Called on a connected connection, it ends the current session first (statements of that session
    /// get a fresh handle on their next use). A driver may refuse that while statements are allocated
    /// (the SQLite ODBC driver does); then it fails with that refusal and the current session goes on.
    /// The ended session is reported closed to the SqlLogger before the new one is reported opened; it
    /// stays ended when the new connect fails, leaving the connection without a session.
    /// A transient failure is retried as @ref SetConnectRetrySettings configures.
    /// It always fails on a borrowed connection (see @c Borrow).
    ///
    /// @retval true if the connection was successful.
    /// @retval false if the connection failed. Use LastError() to retrieve the error information.
    LIGHTWEIGHT_API bool Connect(SqlConnectionDataSource const& info) noexcept;

    /// Connects to the given database with the given connection string.
    ///
    /// This method can be called on a connection that has been closed via Close().
    /// If the ODBC handles have been freed, they will be automatically reallocated.
    /// Called on a connected connection, it ends the current session first (statements of that session
    /// get a fresh handle on their next use). A driver may refuse that while statements are allocated
    /// (the SQLite ODBC driver does); then it fails with that refusal and the current session goes on.
    /// The ended session is reported closed to the SqlLogger before the new one is reported opened; it
    /// stays ended when the new connect fails, leaving the connection without a session.
    /// A transient failure is retried as @ref SetConnectRetrySettings configures.
    /// It always fails on a borrowed connection (see @c Borrow).
    ///
    /// @retval true if the connection was successful.
    /// @retval false if the connection failed. Use LastError() to retrieve the error information.
    LIGHTWEIGHT_API bool Connect(SqlConnectionString sqlConnectionString) noexcept;
#endif

    /// Connects to a SQLite database through the enabled driver that connects from a
    /// @ref SqliteConnectInfo.
    ///
    /// Exists in every build. While no enabled driver connects from it, the connect fails with SQLSTATE
    /// @c IM001 ("connecting from a SqliteConnectInfo is not supported by the ODBC driver") before touching
    /// anything: an open connection stays open, with the same @ref ConnectInfo, settings and cached
    /// statements, and LastError() reports the error (see there for how long). Otherwise, when
    /// @ref SqliteConnectInfo::settings is set it replaces this connection's SQLite settings (see
    /// @ref SqliteSettings) first.
    /// A transient failure is retried as @ref SetConnectRetrySettings configures.
    /// It always fails on a borrowed connection (see @c Borrow).
    ///
    /// @param info The database, open flags and optional settings.
    /// @retval true if the connection was successful.
    /// @retval false if the connection failed. Use LastError() to retrieve the error information.
    LIGHTWEIGHT_API bool Connect(SqliteConnectInfo const& info) noexcept;

    /// Connects from any alternative of @ref SqlConnectInfo, through the matching overload above.
    ///
    /// @param info What to connect from.
    /// @retval true if the connection was successful.
    /// @retval false if the connection failed. Use LastError() to retrieve the error information.
    LIGHTWEIGHT_API bool Connect(SqlConnectInfo const& info) noexcept;

    /// Retrieves the last error information with respect to this SQL connection handle.
    ///
    /// After a failed Connect(), this is why it failed, also with a driver that reports a diagnostic
    /// only once (Connect() itself has read it by then).
    ///
    /// After a Connect() that no enabled driver could perform (SQLSTATE @c IM001), or whose completion threw
    /// a SqlException after the driver had connected (the connection is then closed again), that error:
    /// the driver's handle holds no diagnostic of it. It is reported until it is superseded like a
    /// diagnostic on the handle would be: by the next connect attempt, by the next connection-level driver
    /// call (such as a transaction's), or by a failing RequireSuccess() check.
    [[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo LastError() const;

    /// Retrieves the name of the database in use.
    [[nodiscard]] LIGHTWEIGHT_API std::string DatabaseName() const;

    /// Retrieves the name of the user.
    [[nodiscard]] LIGHTWEIGHT_API std::string UserName() const;

    /// Retrieves the name of the server.
    [[nodiscard]] LIGHTWEIGHT_API std::string ServerName() const;

    /// Retrieves the reported server version.
    [[nodiscard]] LIGHTWEIGHT_API std::string ServerVersion() const;

    /// Retrieves the type of the server.
    [[nodiscard]] SqlServerType ServerType() const noexcept;

    /// Retrieves the name of the driver used for this connection.
    [[nodiscard]] std::string const& DriverName() const noexcept;

    /// Tells whether text reaches the driver intact through the ODBC wide (W) entry points.
    ///
    /// Off Windows, a driver that implements only the ANSI entry points (such as the SQLite ODBC
    /// driver some Linux distributions ship) receives wide text from the driver manager narrowed one
    /// UTF-16 code unit to one byte, which corrupts every non-ASCII character. For such a driver the
    /// library hands over query text, catalog-function arguments and connection text as UTF-8
    /// through the ANSI entry points, and reads its diagnostics through them. Always true on Windows,
    /// whose driver manager converts wide text to the code page an ANSI driver expects.
    [[nodiscard]] bool AcceptsWideQueryText() const noexcept;

    /// @brief How the narrow (@c char) string binders exchange text with this connection's driver.
    ///
    /// PostgreSQL binds narrow strings wide as UTF-8 (see @c detail::NarrowTextBindingOf). The SQLite ODBC
    /// driver on Windows converts @c SQL_C_CHAR between UTF-8 and the thread's ANSI code page when its @c OEMCP
    /// option is on. That code page differs from the process one whenever the user's format locale differs from the
    /// system locale, so such a connection binds narrow strings wide and converts them with the process ANSI code
    /// page, the encoding narrow strings carry on Windows.
    ///
    /// The option is decided as the driver decides it: the connection string's @c OEMCP key (case-insensitive),
    /// else the @c OEMCP of the data source's profile (user DSN, then system DSN), else the driver default, which is
    /// on for a data-source connect (@ref Connect(SqlConnectionDataSource const&)) and off for a connection string.
    /// A value is true when it starts with Y, T or a non-zero digit. A borrowed connection handle carries neither,
    /// so it keeps the narrow binding. A connection through the native SQLite3 driver always has the narrow binding:
    /// SQLite takes and returns narrow text as the UTF-8 bytes they are, with no code page in between.
    ///
    /// @return The binding the narrow string binders use on this connection.
    [[nodiscard]] detail::NarrowTextBinding NarrowTextBindingMode() const noexcept;

    /// Whether the driver can read a bound output column again, so that a bound value longer than its buffer
    /// can be read in full. Through ODBC this is @c SQL_GD_BOUND in @c SQL_GETDATA_EXTENSIONS: the SQLite and
    /// PostgreSQL drivers can; MS SQL Server's cannot, so there a bound value longer than its buffer cannot be
    /// read in full. Asked once per connect. The native SQLite3 driver reads every bound column afresh for each
    /// row, so it is always true there.
    [[nodiscard]] bool ReadsBoundColumnsAgain() const noexcept;

    /// Whether the driver converts an @c int8_t and a @c uint32_t over their full range in place (see
    /// SqlQueryFormatter::ConvertsNarrowIntegerCTypes). Decided once per connect, so the binders of those
    /// types ask a flag rather than the formatter.
    [[nodiscard]] bool ConvertsNarrowIntegerCTypes() const noexcept;

    /// Whether the driver reports a cell its column type cannot convert as NULL (see
    /// SqlQueryFormatter::ReportsUnconvertibleCellsAsNull); @c false for a backend without a formatter. Decided
    /// once per connect.
    [[nodiscard]] bool ReportsUnconvertibleCellsAsNull() const noexcept;

    /// Whether the driver may report a boolean true as -1 (see SqlQueryFormatter::BooleanTrueMayBeMinusOne);
    /// @c false for a backend without a formatter. Decided once per connect.
    [[nodiscard]] bool BooleanTrueMayBeMinusOne() const noexcept;

    /// Retrieves a query formatter suitable for the SQL server being connected.
    [[nodiscard]] SqlQueryFormatter const& QueryFormatter() const noexcept;

    /// @brief Whether this backend must rebuild a table to apply an `ALTER TABLE` schema change it
    /// cannot express in place (foreign-key add/drop, or column type/nullability change).
    ///
    /// The migration executor consults this to decide whether a `-- LIGHTWEIGHT_SQLITE_GUARD:` sentinel
    /// must be turned into a table rebuild (`true` for SQLite) or executed directly. Exposed on the
    /// connection so capability decisions go through the backend, delegating the dialect knowledge to
    /// the query formatter.
    [[nodiscard]] LIGHTWEIGHT_API bool RequiresTableRebuildForSchemaChange() const noexcept;

    /// @brief Whether this connection's driver supports native parameter-array binding
    /// (`SQL_ATTR_PARAMSET_SIZE` > 1 on ODBC) for batched row-wise execution.
    ///
    /// The batched `SqlStatement::ExecuteBatch(rows, accessors...)` consults this to decide whether it
    /// may submit the whole batch in a single row-wise `SQLExecute`, or must fall back to a single
    /// prepare followed by consecutive per-row executes. This is a driver/backend capability — not a
    /// SQL-dialect concern — so it belongs to the connection, which knows both the server type and the
    /// driver name (either of which a future carve-out can branch on).
    ///
    /// @return `true` if the driver executes parameter arrays (@ref Driver::SupportsParameterArrays) and the
    ///         backend is one known to honour them.
    [[nodiscard]] bool SupportsNativeRowBatch() const noexcept;

    /// @brief Whether this connection's driver supports native row-array fetching
    /// (`SQL_ATTR_ROW_ARRAY_SIZE` > 1 with `SQLFetchScroll` on ODBC) for block result retrieval.
    ///
    /// The fast retrieval path in @c SqlStatement::FetchAllRowWise consults this to decide whether
    /// it may bind the result columns row-wise over a record block and materialize whole row blocks per
    /// `SQLFetchScroll` round-trip, or must fall back to the per-row `SQLFetch` path. Like
    /// @ref SupportsNativeRowBatch this is a driver/backend capability — not a SQL-dialect concern — so
    /// it lives on the connection. Kept distinct from the parameter-array flag so a backend that honours
    /// one but not the other can be carved out independently.
    ///
    /// @return `true` if the driver fetches row arrays (@ref Driver::SupportsRowArrayFetch) and the backend
    ///         is one known to honour them.
    [[nodiscard]] bool SupportsNativeRowArrayFetch() const noexcept;

    /// @brief Server-type overload of @ref SupportsNativeRowArrayFetch, for callers that hold only the
    /// server type (e.g. the DataMapper result reader) and not the connection. Keeps the single source of
    /// truth for this capability on the connection rather than scattering a `switch (serverType)` into
    /// business logic.
    /// @param serverType The backend server type to test.
    /// @return `true` if that backend honours row-array fetching.
    [[nodiscard]] static bool SupportsNativeRowArrayFetch(SqlServerType serverType) noexcept;

    /// @brief Driver-and-server-type overload of @ref SupportsNativeRowArrayFetch.
    /// @param driver The driver the connection runs on.
    /// @param serverType The backend server type.
    /// @return `true` if @p driver fetches row arrays and @p serverType is a backend known to honour them.
    [[nodiscard]] static bool SupportsNativeRowArrayFetch(SqlDriverId driver, SqlServerType serverType) noexcept;

    /// @brief Whether @p serverType's driver round-trips narrow (@c SQL_C_CHAR) character data
    /// byte-exact, so a fixed-capacity char string may be array-bound narrow on the row-wise fetch path.
    ///
    /// PostgreSQL's psqlODBC transcodes @c SQL_C_CHAR through the client codepage (cp1252 on Windows),
    /// mangling non-ASCII bytes — its single-row binder therefore reads narrow strings via @c SQL_C_WCHAR.
    /// That wide round-trip needs an external per-cell buffer + conversion, which cannot be expressed as an
    /// in-place row-wise array bind, so a record carrying a fixed-capacity string falls back to the per-row
    /// path on PostgreSQL. MS SQL Server and SQLite read @c SQL_C_CHAR verbatim and stay on the fast path,
    /// unless the connection converts narrow text (see @ref NarrowTextBindingMode).
    ///
    /// @param serverType The backend server type to test.
    /// @return `true` if narrow character data round-trips byte-exact on that backend.
    [[nodiscard]] static bool RoundTripsNarrowTextByteExact(SqlServerType serverType) noexcept;

    /// @brief Whether narrow character data round-trips byte-exact on @p driver connected to @p serverType.
    ///
    /// The codepage transcoding @ref RoundTripsNarrowTextByteExact(SqlServerType) describes is a driver trait
    /// (@ref Driver::TranscodesNarrowText); a driver without it exchanges text as UTF-8 and answers `true`.
    /// @param driver The driver the connection runs on.
    /// @param serverType The backend server type.
    /// @return `true` if narrow character data round-trips byte-exact.
    [[nodiscard]] static bool RoundTripsNarrowTextByteExact(SqlDriverId driver, SqlServerType serverType) noexcept;

    /// @brief Whether narrow character data round-trips byte-exact on this connection.
    /// @return @ref RoundTripsNarrowTextByteExact(SqlDriverId, SqlServerType) for this connection's driver
    ///         and server type.
    [[nodiscard]] bool RoundTripsNarrowTextByteExact() const noexcept;

    /// @brief The default block-prefetch depth applied to statements created on this connection.
    ///
    /// Classic per-row fetch loops (`while (cursor.FetchRow()) ...`, @c SqlRowIterator,
    /// @c SqlVariantRowCursor) transparently request this many rows per @c SQLFetchScroll round-trip
    /// instead of issuing one @c SQLFetch per row. A value <= 1 disables prefetch. Effective only when
    /// @ref SupportsNativeRowArrayFetch is true; otherwise statements fall back to per-row fetching.
    ///
    /// @return The configured default prefetch depth (defaults to @c PrefetchDepthDefault).
    [[nodiscard]] LIGHTWEIGHT_API std::size_t DefaultPrefetchDepth() const noexcept;

    /// @brief Sets the default block-prefetch depth for statements created on this connection.
    ///
    /// @param depth Rows to request per @c SQLFetchScroll round-trip on the transparent prefetch path;
    ///              a value <= 1 disables prefetch (restoring one @c SQLFetch per row).
    LIGHTWEIGHT_API void SetDefaultPrefetchDepth(std::size_t depth) noexcept;

    /// @brief Whether this connection's backend supports reusing an already-prepared statement handle
    /// for a later execution of the same SQL text.
    ///
    /// Gates the prepared-statement cache: a backend not known to keep a prepared statement
    /// re-executable across an intervening cursor close never pools handles, no matter what capacity
    /// was configured. Like @ref SupportsNativeRowBatch this is a driver/backend capability rather than
    /// a SQL-dialect concern, so it lives on the connection instead of a `switch` in the caller.
    ///
    /// @return `true` if prepared handles may be pooled and re-executed on this backend.
    [[nodiscard]] bool SupportsPreparedStatementReuse() const noexcept;

    /// @brief Server-type overload of @ref SupportsPreparedStatementReuse, for callers that hold only
    ///        the server type rather than a live connection.
    ///
    /// @param serverType The backend to answer for.
    /// @return `true` if prepared handles may be pooled and re-executed on @p serverType.
    [[nodiscard]] static bool SupportsPreparedStatementReuse(SqlServerType serverType) noexcept;

    /// @brief The capacity of this connection's prepared-statement cache.
    ///
    /// @return The number of already-prepared statement handles kept for reuse; `0` when the cache is
    ///         disabled (the default).
    [[nodiscard]] LIGHTWEIGHT_API std::size_t PreparedStatementCacheCapacity() const noexcept;

    /// @brief Enables (or resizes) this connection's prepared-statement cache.
    ///
    /// With a non-zero capacity, `SqlStatement::Prepare()` on this connection first looks for an idle
    /// handle already prepared for the same SQL text and reuses it, skipping the driver's `SQLPrepare`
    /// round-trip. Handles return to the cache when the statement is re-prepared or destroyed, and are
    /// evicted least-recently-used first once the bound is exceeded. Every layer built on
    /// `SqlStatement` — `DataMapper`, the query builders — benefits without call-site changes; a single
    /// statement can opt out via `SqlStatement::SetPreparedStatementCaching`.
    ///
    /// A capacity request on a backend without @ref SupportsPreparedStatementReuse is kept but stays
    /// inactive, so the same setup code is safe to run against any DBMS.
    ///
    /// @warning A pooled handle carries the query plan the driver derived when it was prepared. Call
    ///          @ref ClearPreparedStatementCache after DDL that a cached query touches; Lightweight's
    ///          own migration executor and `SqlStatement::MigrateDirect` already do so.
    ///
    /// @param capacity Maximum number of idle prepared handles to keep; `0` disables and clears the
    ///                 cache. @c PreparedStatementCacheCapacitySuggested is a reasonable starting point.
    LIGHTWEIGHT_API void SetPreparedStatementCacheCapacity(std::size_t capacity) noexcept;

    /// Frees every pooled prepared statement handle, e.g. after DDL invalidated the cached query plans.
    LIGHTWEIGHT_API void ClearPreparedStatementCache() noexcept;

    /// @brief Retrieves this connection's prepared-statement cache.
    ///
    /// Non-const because acquiring and releasing pooled handles mutates the cache. Mostly of interest
    /// for its @c SqlPreparedStatementCache::Stats counters.
    [[nodiscard]] LIGHTWEIGHT_API SqlPreparedStatementCache& PreparedStatementCache() noexcept;

    /// Creates a new query builder for the given table, compatible with the current connection.
    ///
    /// @param table The table to query.
    ///              If not provided, the query will be a generic query builder.
    [[nodiscard]] LIGHTWEIGHT_API SqlQueryBuilder Query(std::string_view const& table = {}) const;

    /// Creates a new query builder for the given table with an alias, compatible with the current connection.
    ///
    /// @param table The table to query.
    /// @param tableAlias The alias to use for the table.
    [[nodiscard]] LIGHTWEIGHT_API SqlQueryBuilder QueryAs(std::string_view const& table,
                                                          std::string_view const& tableAlias) const;

    /// Creates a new migration query builder, compatible the current connection.
    [[nodiscard]] LIGHTWEIGHT_API SqlMigrationQueryBuilder Migration() const;

    /// Tests if a transaction is active.
    [[nodiscard]] LIGHTWEIGHT_API bool TransactionActive() const noexcept;

    /// Rolls back a transaction left open on this connection and restores autocommit mode.
    ///
    /// Which transactions it sees depends on the driver. Through ODBC a transaction is recognized by
    /// autocommit being off - as @ref SqlTransaction and any caller switching autocommit off leave it;
    /// one opened by executing a raw @c BEGIN statement while autocommit is on is not visible to ODBC
    /// and is not ended here. The native SQLite3 driver asks the database itself whether a transaction
    /// is open, so it also sees, and rolls back, one opened by a raw @c BEGIN.
    ///
    /// The connection pool calls this on every connection returned to it.
    ///
    /// @return @c true when the connection is in autocommit mode afterwards (including when no
    ///         transaction was open); @c false when the rollback or the mode switch failed.
    [[nodiscard]] LIGHTWEIGHT_API bool RollbackOpenTransaction() noexcept;

    /// Tests if transactions are allowed.
    [[nodiscard]] LIGHTWEIGHT_API bool TransactionsAllowed() const noexcept;

    /// Tests if the connection is still active.
    [[nodiscard]] LIGHTWEIGHT_API bool IsAlive() const noexcept;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Retrieves the connection string this connection last connected from.
    /// @return The connection string @ref ConnectInfo holds, or an empty one when it holds another
    ///         alternative of @ref SqlConnectInfo.
    [[nodiscard]] LIGHTWEIGHT_API SqlConnectionString const& ConnectionString() const noexcept;
#endif

    /// Retrieves what this connection last connected, or tried to connect, from.
    /// @return The connect information of the last Connect(); before the first, an empty
    ///         @ref SqlConnectionString, or an empty @ref SqliteConnectInfo in a build without the ODBC driver.
    [[nodiscard]] LIGHTWEIGHT_API SqlConnectInfo const& ConnectInfo() const noexcept;

    /// @return The tagged driver handle of the connection; empty when the connection holds none.
    [[nodiscard]] Driver::ConnectionHandle const& DriverHandle() const noexcept
    {
        return m_handle;
    }

    /// @return The id of the driver the connection was last bound to; valid on a closed or moved-from
    ///         connection too.
    [[nodiscard]] SqlDriverId DriverId() const noexcept
    {
        return m_handle.DriverId();
    }

    /// Retrieves the last time the connection was used.
    [[nodiscard]] LIGHTWEIGHT_API std::chrono::steady_clock::time_point LastUsed() const noexcept;

    /// Sets the last time the connection was used.
    LIGHTWEIGHT_API void SetLastUsed(std::chrono::steady_clock::time_point lastUsed) noexcept;

    /// @brief Checks the result of an operation on this connection, and throws if it is not successful.
    ///
    /// On failure the connection's diagnostics (see @ref LastError) are reported to the logger and thrown
    /// as @c SqlException.
    ///
    /// @param result The result to check.
    /// @param sourceLocation Where the check originated; reported to the logger.
    LIGHTWEIGHT_API void RequireSuccess(SqlResult result,
                                        std::source_location sourceLocation = std::source_location::current()) const;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// @brief Checks the result of an ODBC call on this connection, and throws if it is not successful.
    /// @param sqlResult The ODBC return code to check.
    /// @param sourceLocation Where the check originated; reported to the logger.
    LIGHTWEIGHT_API void RequireSuccess(Driver::Odbc::NativeResult sqlResult,
                                        std::source_location sourceLocation = std::source_location::current()) const;
#endif

    /// Enables coroutine-based asynchronous methods on this connection.
    ///
    /// Wires the connection to an injected execution context: blocking database work is offloaded
    /// to @p dbWorkers, serialized per connection so the connection, its statements and their
    /// destruction are used by one thread at a time - the rule every driver relies on - and the
    /// awaiting coroutine is resumed via @p resume (typically the application's run loop). The
    /// portable thread-offload backend is used for every driver.
    ///
    /// The rule holds as long as the connection is touched only through its async methods, or
    /// synchronously while none of them is in flight: each async method runs its whole synchronous
    /// body as one closure on the connection's strand, and the connection passes between threads
    /// only at the points where an operation was awaited (a pool hands it on in the same way).
    ///
    /// Both executors must outlive this connection and every coroutine driven through it.
    /// Must not be called while asynchronous operations are in flight on this connection (it
    /// replaces the backend); the connection pool calls @ref DisableAsync on return so each
    /// re-acquire is a fresh enable rather than a live replacement.
    ///
    /// @param dbWorkers The worker-thread pool used to run blocking database calls.
    /// @param resume The scheduler used to resume coroutines after a blocking step completes.
    LIGHTWEIGHT_API void EnableAsync(Async::IExecutor& dbWorkers, Async::IResumeScheduler& resume);

    /// Enables the asynchronous API on this connection using an explicitly provided backend.
    ///
    /// This is the dependency-injection seam behind the convenience overload above: callers and
    /// tests can supply any @ref Async::IAsyncBackend implementation (a fake/inline backend for
    /// tests, or a future native event backend) instead of the default thread-offload backend.
    /// The same in-flight / lifetime constraints as the convenience overload apply.
    ///
    /// @param backend The async execution backend to install (consumed); must not be null.
    LIGHTWEIGHT_API void EnableAsync(std::unique_ptr<Async::IAsyncBackend> backend);

    /// Tears down the asynchronous backend, returning the connection to a non-async state.
    ///
    /// Called by the connection pool when a mapper is returned, so a recycled connection never
    /// carries a stale backend that references executors which may have been destroyed. Safe to
    /// call when async was never enabled.
    ///
    /// @warning Must not be called while async work is in flight on this connection: it destroys the
    /// backend (and the strand/executors an outstanding offloaded step still references), which would
    /// race the worker still using the connection. Await every async operation on this connection
    /// to completion before disabling (or before returning the owning pooled @c DataMapper).
    LIGHTWEIGHT_API void DisableAsync() noexcept;

    /// @return true if @ref EnableAsync has been called on this connection (and not yet disabled).
    [[nodiscard]] LIGHTWEIGHT_API bool IsAsyncEnabled() const noexcept;

    /// Retrieves the connection's asynchronous execution backend.
    ///
    /// Non-const because using the backend schedules and serializes real database work (via its strand and
    /// resume scheduler), which is an observable mutation of the connection's execution state.
    ///
    /// @pre @ref IsAsyncEnabled returns true.
    /// @throws std::logic_error if async has not been enabled (programmer error, fail-fast).
    /// @return The async backend used by this connection's async methods.
    [[nodiscard]] LIGHTWEIGHT_API Async::IAsyncBackend& AsyncBackend();

  private:
    friend class SqlTransaction;
    friend class SqlStatement;

    /// Sets the isolation level of the transaction about to start, keeping the connection's own level for
    /// RestoreIsolation(). Does nothing for @c SqlIsolationMode::DriverDefault; a refusal is not reported.
    /// @param mode The isolation level.
    void SetTransactionIsolation(SqlIsolationMode mode) noexcept;

    /// Sets back the isolation level the connection had before SetTransactionIsolation(), if that changed it.
    void RestoreIsolation() noexcept;

    /// Begins to watch a transaction: whether statements ran in it and whether the server ended it by itself.
    void WatchTransaction() noexcept;

    /// Takes note of a statement that was executed: from here on, a transaction has work to lose.
    LIGHTWEIGHT_API void NoteExecutedStatement() noexcept;

    /// Takes note of a statement that failed, and asks the server whether the transaction it ran in still exists,
    /// where the server ends a transaction by itself (see SqlQueryFormatter::LostTransactionQuery).
    /// @param error The failure.
    LIGHTWEIGHT_API void NoteFailedStatement(SqlErrorInfo const& error) noexcept;

    /// Asks the server, if a statement failed in the current transaction, whether the transaction can still be committed
    /// (see SqlQueryFormatter::AbortedTransactionProbe).
    /// @return True when the server would answer a commit by rolling back.
    [[nodiscard]] bool TransactionAborted() noexcept;

    /// @return The tagged driver handle, for driver operations that take the driver struct by
    ///         non-const reference (used by SqlTransaction). Such an operation leaves its own diagnostics
    ///         on the handle, so a kept connect error (see LastError()) is dropped here.
    [[nodiscard]] Driver::ConnectionHandle& MutableDriverHandle() noexcept;

    /// @brief Records a statement handle a @c SqlStatement allocated on this connection (or took from the
    /// prepared-statement cache), so @ref Close() can free it before disconnecting. Only a driver whose
    /// statements die with their connection (@c Driver::StatementsDieWithConnection) needs that; the handle of
    /// any other driver is not recorded, as closing the connection ends such a statement itself.
    /// @param statement The statement handle; the connection keeps an alias of it (see @c Driver::Alias).
    void TrackStatementHandle(Driver::StatementHandle const& statement);

    /// @brief Forgets a statement handle recorded by @ref TrackStatementHandle: it was freed, or parked in
    /// the prepared-statement cache, which frees its own handles.
    /// @param statement The statement handle.
    void UntrackStatementHandle(Driver::StatementHandle const& statement) noexcept;

    /// @brief Frees the prepared-statement cache's handles and the ones @ref TrackStatementHandle recorded.
    void FreeStatementHandles() noexcept;

    /// Selects the private constructor that borrows a handle, keeping it out of overload resolution
    /// for the public constructors.
    struct BorrowTag
    {
    };

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// Constructs a connection on a borrowed, already connected handle. Used by Borrow().
    SqlConnection(BorrowTag /*tag*/, Driver::Odbc::NativeConnectionHandle connectedHandle);
#endif

    /// Detects the server type, query formatter, driver name and text entry point of the connected handle.
    void DetectServer();

    /// @return Whether the driver handle holds a native connection (connected or not).
    [[nodiscard]] bool HasNativeHandle() const noexcept;

    /// Detects the server type and applies the connect-time session settings.
    /// @return The error, if a requested session setting could not be applied (it is also logged).
    [[nodiscard]] std::expected<void, SqlErrorInfo> PostConnect();

    /// @brief Ends the current session (if any) before a connect: clears the prepared-statement cache,
    /// disconnects, and reports the session closed if it was reported opened. Fails, leaving the session as
    /// it was and reporting nothing, when the driver refuses to disconnect.
    [[nodiscard]] std::expected<void, SqlErrorInfo> EndCurrentSession() noexcept;

    /// Binds the driver handle to the driver that connects from @p Info and allocates it: the start of
    /// every Connect() overload.
    template <typename Info>
    void BindAndAllocateFor() noexcept;

    /// Fails a Connect() from @p info that no enabled driver performs, before touching anything: the
    /// connection, open or not, stays as it is, and LastError() reports the error.
    /// @return Always false.
    template <typename Info>
    [[nodiscard]] bool RefuseConnect(Info const& info) noexcept;

    /// Starts one connect attempt: drops the error a previous attempt kept and connects the driver handle.
    template <typename Info>
    [[nodiscard]] std::expected<void, SqlErrorInfo> ConnectDriver(Info const& info, std::source_location location);

    /// The rest of a connect attempt once the driver connected: PostConnect(), @p rememberTextEntry,
    /// the "opened" report and the post-connected hook. If one of them throws, the native connection is
    /// closed again (reported closed only if it was reported opened) and a thrown SqlException's error is
    /// kept for LastError() and returned; any other exception is rethrown after closing.
    template <typename RememberTextEntry>
    [[nodiscard]] std::expected<void, SqlErrorInfo> CompleteConnect(RememberTextEntry const& rememberTextEntry);

    /// Closes the native connection a failed connect attempt left open.
    /// @param announced Whether the connection was reported opened (logger and statistics), and so is to
    ///                  be reported closed; otherwise it is closed silently.
    void AbandonConnect(bool announced) noexcept;

    /// Frees the statement handles (cached and tracked) and the driver connection, leaving the handle empty and
    /// the session ended.
    /// @param diagnostic Whether the driver's diagnostic of a refused end of the session is read: @c Skip for a
    ///                   connection never reported opened, which is closed silently.
    /// @return The driver's diagnostic when it refused to end the session and it was read (the handles are freed
    ///         regardless).
    std::expected<void, SqlErrorInfo> CloseNativeHandle(Driver::CloseDiagnostic diagnostic) noexcept;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// One attempt of Connect(SqlConnectionDataSource const&). May throw; ConnectWithRetry() catches it.
    [[nodiscard]] std::expected<void, SqlErrorInfo> ConnectOnce(SqlConnectionDataSource const& info);

    /// One attempt of Connect(SqlConnectionString). The connection string becomes the stored one once the
    /// current session ended, so a refused attempt leaves ConnectionString() naming the session that goes on.
    /// May throw; ConnectWithRetry() catches it.
    [[nodiscard]] std::expected<void, SqlErrorInfo> ConnectOnce(SqlConnectionString const& connectionString);
#endif

    /// One attempt of Connect(SqliteConnectInfo const&). May throw; ConnectWithRetry() catches it.
    [[nodiscard]] std::expected<void, SqlErrorInfo> ConnectOnce(SqliteConnectInfo const& info);

    /// Runs @p attempt, retrying a transient failure as the connect-retry settings say.
    /// @return True once an attempt succeeded; false when the policy gave up.
    template <typename Attempt>
    [[nodiscard]] bool ConnectWithRetry(Attempt const& attempt) noexcept;

    /// Issues the statements the query formatter derives from this connection's SQLite settings; none
    /// unless connected to SQLite.
    /// @return Nothing on success, or the diagnostic of the statement that failed.
    [[nodiscard]] std::expected<void, SqlErrorInfo> ApplySqliteSettings();

    /// Re-evaluates the backend capability gate on the requested prepared-statement cache capacity.
    void ApplyPreparedStatementCacheCapacity() noexcept;

    /// Issues the SET statement that realises m_stringTruncationMode. A no-op unless connected to
    /// Microsoft SQL Server. Throws if the SET statement fails, like the other connect-time settings.
    void ApplyStringTruncationMode();

    /// Adopts the string-truncation mode the session already has, without changing it. Reads the
    /// @c ANSI_WARNINGS state on Microsoft SQL Server; keeps the current mode on every other backend.
    void ReadStringTruncationMode();

    // Private data members
    // Note: move/move assignment operators implemented manually
    // if adding new data members, make sure to update them accordingly.
    Driver::ConnectionHandle m_handle {};
    uint64_t m_connectionId;
    SqlServerType m_serverType = SqlServerType::UNKNOWN;
    SqlQueryFormatter const* m_queryFormatter {};
    std::string m_driverName;
    bool m_acceptsWideQueryText = true;
    detail::NarrowTextBinding m_narrowTextBinding = detail::NarrowTextBinding::Narrow;
    bool m_readsBoundColumnsAgain = true;
    bool m_convertsNarrowIntegerCTypes = true;
    bool m_reportsUnconvertibleCellsAsNull = false;
    bool m_booleanTrueMayBeMinusOne = false;
    SqlStringTruncationMode m_stringTruncationMode = SqlStringTruncationMode::Truncate;
    SqlHandleOwnership m_handleOwnership = SqlHandleOwnership::Owned;

    struct Data;
    Data* m_data {};
};

inline SqlServerType SqlConnection::ServerType() const noexcept
{
    return m_serverType;
}

inline std::string const& SqlConnection::DriverName() const noexcept
{
    return m_driverName;
}

inline bool SqlConnection::AcceptsWideQueryText() const noexcept
{
    return m_acceptsWideQueryText;
}

inline detail::NarrowTextBinding SqlConnection::NarrowTextBindingMode() const noexcept
{
    return m_narrowTextBinding;
}

inline bool SqlConnection::ReadsBoundColumnsAgain() const noexcept
{
    return m_readsBoundColumnsAgain;
}

inline bool SqlConnection::ConvertsNarrowIntegerCTypes() const noexcept
{
    return m_convertsNarrowIntegerCTypes;
}

inline bool SqlConnection::ReportsUnconvertibleCellsAsNull() const noexcept
{
    return m_reportsUnconvertibleCellsAsNull;
}

inline bool SqlConnection::BooleanTrueMayBeMinusOne() const noexcept
{
    return m_booleanTrueMayBeMinusOne;
}

inline SqlQueryFormatter const& SqlConnection::QueryFormatter() const noexcept
{
    return *m_queryFormatter;
}

inline bool SqlConnection::SupportsNativeRowBatch() const noexcept
{
    if (!Driver::SupportsParameterArrays(DriverId()))
        return false;
    // Native ODBC parameter-array binding (SQL_ATTR_PARAMSET_SIZE > 1) is a per-driver capability.
    // Every backend Lightweight supports and tests against honours it; an unverified backend takes the
    // always-correct per-row path rather than risk a driver that silently ignores the parameter array.
    switch (ServerType())
    {
        case SqlServerType::MICROSOFT_SQL:
        case SqlServerType::POSTGRESQL:
        case SqlServerType::SQLITE:
            return true;
        case SqlServerType::MYSQL:
        case SqlServerType::UNKNOWN:
            return false;
    }
    return false;
}

inline bool SqlConnection::SupportsPreparedStatementReuse(SqlServerType serverType) noexcept
{
    // Re-executing a prepared statement after its cursor was closed is core ODBC, but pooling handles
    // across call sites is only claimed for the backends Lightweight tests against. An unverified
    // backend keeps the always-correct prepare-per-statement path.
    switch (serverType)
    {
        case SqlServerType::MICROSOFT_SQL:
        case SqlServerType::POSTGRESQL:
        case SqlServerType::SQLITE:
            return true;
        case SqlServerType::MYSQL:
        case SqlServerType::UNKNOWN:
            return false;
    }
    return false;
}

inline bool SqlConnection::SupportsPreparedStatementReuse() const noexcept
{
    return SupportsPreparedStatementReuse(ServerType());
}

inline bool SqlConnection::SupportsNativeRowArrayFetch(SqlServerType serverType) noexcept
{
    // Native ODBC row-array fetching (SQL_ATTR_ROW_ARRAY_SIZE > 1 + SQLFetchScroll) is a per-driver
    // capability. Every backend Lightweight supports and tests against honours it; an unverified backend
    // takes the always-correct per-row SQLFetch path rather than risk a driver that mis-handles the array.
    switch (serverType)
    {
        case SqlServerType::MICROSOFT_SQL:
        case SqlServerType::POSTGRESQL:
        case SqlServerType::SQLITE:
            return true;
        case SqlServerType::MYSQL:
        case SqlServerType::UNKNOWN:
            return false;
    }
    return false;
}

inline bool SqlConnection::SupportsNativeRowArrayFetch(SqlDriverId driver, SqlServerType serverType) noexcept
{
    return Driver::SupportsRowArrayFetch(driver) && SupportsNativeRowArrayFetch(serverType);
}

inline bool SqlConnection::SupportsNativeRowArrayFetch() const noexcept
{
    return SupportsNativeRowArrayFetch(DriverId(), ServerType());
}

inline bool SqlConnection::RoundTripsNarrowTextByteExact(SqlServerType serverType) noexcept
{
    switch (serverType)
    {
        case SqlServerType::MICROSOFT_SQL:
        case SqlServerType::SQLITE:
            return true;
        case SqlServerType::POSTGRESQL: // psqlODBC transcodes SQL_C_CHAR through the client codepage
        case SqlServerType::MYSQL:
        case SqlServerType::UNKNOWN:
            return false;
    }
    return false;
}

inline bool SqlConnection::RoundTripsNarrowTextByteExact(SqlDriverId driver, SqlServerType serverType) noexcept
{
    return !Driver::TranscodesNarrowText(driver) || RoundTripsNarrowTextByteExact(serverType);
}

inline bool SqlConnection::RoundTripsNarrowTextByteExact() const noexcept
{
    return RoundTripsNarrowTextByteExact(DriverId(), ServerType());
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
inline LIGHTWEIGHT_FORCE_INLINE Driver::Odbc::NativeConnectionHandle Driver::Odbc::NativeHandle(
    SqlConnection const& connection) noexcept
{
    // The body is in Driver::Odbc scope, where `Driver` names the Odbc::Driver struct, hence the unqualified names.
    return Visit(connection.DriverHandle(), [](auto const& held) -> NativeConnectionHandle {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(held)>, Connection>)
            return held.dbc;
        else
            return NativeConnectionHandle {};
    });
}
#endif

} // namespace Lightweight
