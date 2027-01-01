// SPDX-License-Identifier: Apache-2.0

#pragma once

// <sql.h> below needs a few symbols resolved first — see SqlOdbcPrelude.hpp's header comment.
#include "../../Api.hpp"
#include "../../SqlBindingTypes.hpp"
#include "../../SqlConnectInfo.hpp"
#include "../../SqlError.hpp"
#include "../../SqlServerType.hpp"
#include "Catalog.hpp"
#include "Handles.hpp"
#include "SqlOdbcPrelude.hpp"
#include "Statement.hpp"

#include <expected>
#include <source_location>
#include <string>
#include <utility>

#include <sql.h>
#include <sqlext.h>

/// @file
/// The connection and transaction operations of the ODBC driver: everything SqlConnection and
/// SqlTransaction ask an ODBC connection handle to do. The first group is the connection half of the
/// @ref Lightweight::Driver::SqlDriver concept; the second group is ODBC-only (connecting through a
/// connection string or a data source, and the per-driver choice between the W and the ANSI entry points).
///
/// Every function is a thin wrapper: the same ODBC calls with the same arguments in the same order as
/// the code it was moved from. Calls whose result the caller checks hand it back as
/// @c Lightweight::SqlResult, so the caller keeps its check at the same point.

namespace Lightweight::Driver::Odbc
{

// {{{ The connection half of the SqlDriver concept

/// @brief Allocates an environment handle set to ODBC 3 and a connection handle on it, unless
/// @p connection already holds an environment handle.
///
/// The results are not reported: a handle that failed to allocate stays null, and the connect that
/// follows reports the failure. A connection whose environment handle exists but whose connection
/// handle failed to allocate is left as it is.
///
/// @param connection The connection to allocate the handles of.
LIGHTWEIGHT_API void Allocate(Connection& connection) noexcept;

/// @brief Closes the connection: disconnects it, frees its connection and environment handles and leaves
/// @p connection empty.
///
/// The handles are freed whatever the disconnect reports; a refused disconnect (e.g. the SQLite ODBC driver's
/// 25000 "unfinished statements" while statements are allocated) is reported, with the diagnostic read before
/// the connection handle is freed.
///
/// @param connection The connection; it must own its handles (not be borrowed).
/// @param diagnostic Whether the diagnostic of a refused disconnect is read: a handle never connected refuses
///                   with 08003 ("connection not open"), which is not read (@c CloseDiagnostic::Skip).
/// @return Nothing, or the diagnostic of a disconnect the driver refused, when read.
[[nodiscard]] LIGHTWEIGHT_API std::expected<void, SqlErrorInfo> Close(Connection& connection,
                                                                      CloseDiagnostic diagnostic) noexcept;

/// @brief Names the driver @p connectionString reaches without connecting: its @c DRIVER, else the driver the
/// driver manager lists for its @c DSN (@c SQLDataSources), else nothing.
/// @param connection The connection; its environment handle is asked for the data sources.
/// @param connectionString The connection string to connect from.
/// @return The driver's name or library path, or empty.
[[nodiscard]] LIGHTWEIGHT_API std::string DriverNameOf(Connection const& connection,
                                                       SqlConnectionString const& connectionString);

/// @brief Ends the session of the connection (@c SQLDisconnect), keeping its handles for the next connect.
///
/// A successful disconnect also forgets that the connection handle takes text through the ANSI entry points
/// (see RegisterTextEntry()). A refused one leaves the session, and that record, as they were.
///
/// @param connection The connection; may hold no connection handle, which is nothing to end.
/// @return The result of @c SQLDisconnect; @c SqlResult::Success without a connection handle.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Disconnect(Connection& connection) noexcept;

/// @brief Tells whether @p connection holds a connection handle (connected or not).
/// @param connection The connection.
/// @return @c true unless the connection handle is null.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE bool IsAllocated(Connection const& connection) noexcept
{
    return connection.dbc != SQL_NULL_HDBC;
}

/// @brief Tells whether the driver still considers the connection alive (@c SQL_ATTR_CONNECTION_DEAD).
/// @param connection The connection.
/// @return @c true when the attribute could be read and reports a live connection.
[[nodiscard]] LIGHTWEIGHT_API bool IsAlive(Connection const& connection) noexcept;

/// @brief Reads the first diagnostic record of the connection handle.
///
/// Unlike Diagnose(Connection const&), never falls back to the environment handle.
///
/// @param connection The connection.
/// @return The diagnostics; value-initialized fields when the driver has none to report.
[[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo LastError(Connection const& connection);

/// @brief The name of the DBMS the connection is connected to (@c SQL_DBMS_NAME).
/// @param connection The connected connection.
/// @return The name in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] LIGHTWEIGHT_API std::string ServerName(Connection const& connection);

/// @brief The version of the DBMS the connection is connected to (@c SQL_DBMS_VER).
/// @param connection The connected connection.
/// @return The version in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] LIGHTWEIGHT_API std::string ServerVersion(Connection const& connection);

/// @brief The file name of the ODBC driver the connection runs on (@c SQL_DRIVER_NAME).
/// @param connection The connected connection.
/// @return The name in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] LIGHTWEIGHT_API std::string DriverName(Connection const& connection);

/// @brief The name of the database in use (@c SQL_DATABASE_NAME).
/// @param connection The connected connection.
/// @return The name in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] LIGHTWEIGHT_API std::string DatabaseName(Connection const& connection);

/// @brief The name of the user the connection is logged in as (@c SQL_USER_NAME).
/// @param connection The connected connection.
/// @return The name in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] LIGHTWEIGHT_API std::string UserName(Connection const& connection);

/// @brief Tells whether a transaction is open, i.e. autocommit is off.
/// @param connection The connection.
/// @return @c true when the autocommit attribute was read without diagnostics and is off.
[[nodiscard]] LIGHTWEIGHT_API bool TransactionActive(Connection const& connection) noexcept;

/// @brief Tells whether the data source supports transactions (@c SQL_TXN_CAPABLE).
/// @param connection The connected connection.
/// @return @c true when the capability was read without diagnostics and is not @c SQL_TC_NONE.
[[nodiscard]] LIGHTWEIGHT_API bool TransactionsAllowed(Connection const& connection) noexcept;

/// @brief Switches autocommit mode on or off.
/// @param connection The connection.
/// @param enabled Whether every statement commits on its own.
/// @return The result of @c SQLSetConnectAttr.
[[nodiscard]] LIGHTWEIGHT_API SqlResult SetAutoCommit(Connection& connection, bool enabled) noexcept;

/// @brief Commits the open transaction.
/// @param connection The connection.
/// @return The result of @c SQLEndTran.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Commit(Connection& connection) noexcept;

/// @brief Rolls back the open transaction.
/// @param connection The connection.
/// @return The result of @c SQLEndTran.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Rollback(Connection& connection) noexcept;

/// @brief Sets the transaction isolation level of the connection.
/// @param connection The connection.
/// @param mode The isolation level; not @c SqlIsolationMode::DriverDefault, which has no ODBC value.
/// @return The result of @c SQLSetConnectAttr.
[[nodiscard]] LIGHTWEIGHT_API SqlResult SetIsolation(Connection& connection, SqlIsolationMode mode) noexcept;

/// @brief The transaction isolation level of the connection.
/// @param connection The connection.
/// @return The level @c SQL_ATTR_TXN_ISOLATION reports, or none when the driver reports no level of its own.
[[nodiscard]] LIGHTWEIGHT_API std::optional<SqlIsolationMode> Isolation(Connection const& connection) noexcept;

/// @brief Rolls back the open transaction and switches autocommit back on
/// (@c RestoreAutoCommitAfterRollback), stopping at the first step that fails.
/// @param connection The connection, with a transaction open.
/// @return Whether both steps succeeded.
[[nodiscard]] LIGHTWEIGHT_API bool RollbackOpenTransaction(Connection& connection) noexcept;

/// @brief The non-throwing, fault-seam-aware verdict on @p result of a call on @p connection (see
/// detail::CheckOdbcConnectionCall()).
/// @param connection The connection @p result came from.
/// @param result The result to check.
/// @param sourceLocation Where the check originated; forwarded to the fault source.
/// @return The verdict, plus the injected diagnostic when one was injected.
[[nodiscard]] inline detail::OdbcCallOutcome CheckResult(Connection const& connection,
                                                         SqlResult result,
                                                         std::source_location sourceLocation)
{
    return detail::CheckOdbcConnectionCall(std::to_underlying(result), connection.dbc, sourceLocation);
}

// }}}

// {{{ Optional connection operations (see Driver/Dispatch.hpp)

/// @brief Tells whether the driver can read a column bound with @c SQLBindCol again with @c SQLGetData
/// (@c SQL_GD_BOUND in @c SQL_GETDATA_EXTENSIONS).
/// @param connection The connected connection.
/// @return @c true when the driver reports @c SQL_GD_BOUND; @c false when it does not, or cannot be asked.
[[nodiscard]] LIGHTWEIGHT_API bool ReadsBoundColumnsAgain(Connection const& connection) noexcept;

/// @brief Tells how narrow strings are bound on a connection to @p serverType.
///
/// The SQLite ODBC driver's @c OEMCP option (Windows only) makes it convert @c SQL_C_CHAR with the thread's ANSI
/// code page. The driver takes the option from the connection string, then from the data source's profile; when
/// neither sets it, it is on for a data-source connect (@c SQLConnect) and off for a connection string. Every
/// other case is @c detail::NarrowTextBindingOf(serverType).
///
/// @param connection The connected connection.
/// @param serverType The connected backend.
/// @param connectInfo What the connection was connected from: a connection string, or a data source.
/// @return The binding the narrow string binders use on this connection.
[[nodiscard]] LIGHTWEIGHT_API ::Lightweight::detail::NarrowTextBinding NarrowTextBinding(Connection const& connection,
                                                                                         SqlServerType serverType,
                                                                                         SqlConnectInfo const& connectInfo);

/// @brief Tells what a failed statement does to the transaction around it.
///
/// The PostgreSQL ODBC driver rolls the whole transaction back by itself when its @c Protocol option ends in "-1", and
/// begins another one with the next statement. The option is read from the connection string, and on Windows also from
/// the profile of its data source.
///
/// @param connection The connected connection.
/// @param serverType The connected backend.
/// @param connectInfo What the connection was connected from.
/// @return The effect.
[[nodiscard]] LIGHTWEIGHT_API StatementErrorEffect EffectOfStatementError(Connection const& connection,
                                                                          SqlServerType serverType,
                                                                          SqlConnectInfo const& connectInfo);

// }}}

// {{{ ODBC-only connection operations

/// @brief Connects through a connection string (@c SQLDriverConnect) and switches autocommit on.
///
/// The session the connection handle had must have been ended first (Disconnect()). A connection string holding non-ASCII
/// text goes to the W or the ANSI entry point as RememberTextEntry() recorded for its driver; failures
/// are not reported to the logger.
///
/// @param connection The connection; its handles must be allocated.
/// @param connectionString The connection string.
/// @param location Where the connect originated; the fault seam sees it as the location of the
///                 connection checks. Deliberately without a default: the fault-seam tests match
///                 these checks by the caller's function name.
/// @return Nothing on success, else the diagnostics of the failed step (an injected one through the
///         fault seam where a test installed one).
[[nodiscard]] LIGHTWEIGHT_API std::expected<void, SqlErrorInfo> Connect(Connection& connection,
                                                                        SqlConnectionString const& connectionString,
                                                                        std::source_location location);

/// @brief Connects to an ODBC data source (@c SQLConnect) and switches autocommit on.
///
/// The session the connection handle had must have been ended first (Disconnect()). Sets the login timeout and, on
/// an explicit request, the SQL Server encryption attribute. Every failure but running out of memory is
/// reported to the logger.
///
/// @param connection The connection; its handles must be allocated.
/// @param dataSource The data source, credentials, timeout and encryption request.
/// @param location Where the connect originated; the fault seam sees it as the location of the
///                 connection checks. Deliberately without a default: the fault-seam tests match
///                 these checks by the caller's function name.
/// @return Nothing on success, else the diagnostics of the failed step (an injected one through the
///         fault seam where a test installed one).
[[nodiscard]] LIGHTWEIGHT_API std::expected<void, SqlErrorInfo> Connect(Connection& connection,
                                                                        SqlConnectionDataSource const& dataSource,
                                                                        std::source_location location);

/// @brief Tells whether the driver behind @p connection receives wide text unchanged.
///
/// Off Windows, the driver echoes, through @c SQLNativeSqlW and without a server round trip, a statement
/// holding a CJK character: a driver manager narrowing wide text for an ANSI-only driver cannot carry it.
/// The Windows driver manager converts wide text for such a driver to the ANSI code page it expects, so
/// there the wide entry points are always the right ones.
///
/// @param connection The connected connection.
/// @return @c true when the W entry points carry text intact, including when the driver cannot echo it.
[[nodiscard]] LIGHTWEIGHT_API bool AcceptsWideQueryText(Connection const& connection) noexcept;

/// @brief Switches autocommit back on after SqlConnection::RollbackOpenTransaction() rolled back.
///
/// Deliberately keeps the wide entry point (@c SQLSetConnectAttrW) this call site has always used,
/// whereas SetAutoCommit() keeps the ANSI one SqlTransaction has always used.
///
/// @param connection The connection.
/// @return The result of @c SQLSetConnectAttrW.
[[nodiscard]] LIGHTWEIGHT_API SqlResult RestoreAutoCommitAfterRollback(Connection& connection) noexcept;

/// @brief Records whether the connection's driver takes text through the W entry points, so that the
/// diagnostics of the connection, and of every statement allocated on it later, are read accordingly.
/// @param connection The connected connection.
/// @param acceptsWideQueryText What AcceptsWideQueryText() found.
LIGHTWEIGHT_API void RegisterTextEntry(Connection const& connection, bool acceptsWideQueryText) noexcept;

/// @brief Records, process-wide, whether the driver a connection string names accepts wide text, so a
/// later Connect() through it chooses its entry point before connecting. Best effort.
/// @param connectionString The connection string a connection was established with.
/// @param acceptsWideQueryText What AcceptsWideQueryText() found for that connection.
LIGHTWEIGHT_API void RememberTextEntry(SqlConnectionString const& connectionString, bool acceptsWideQueryText) noexcept;

/// @brief Records, process-wide, whether the driver behind a data source accepts wide text, so a later
/// Connect() to it chooses its entry point before connecting. Best effort.
/// @param dataSource The data source a connection was established to.
/// @param acceptsWideQueryText What AcceptsWideQueryText() found for that connection.
LIGHTWEIGHT_API void RememberTextEntry(SqlConnectionDataSource const& dataSource, bool acceptsWideQueryText) noexcept;

// }}}

static_assert(SqlDriver<Driver>);

} // namespace Lightweight::Driver::Odbc
