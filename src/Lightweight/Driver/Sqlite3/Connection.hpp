// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../../Api.hpp"
#include "../../SqlBindingTypes.hpp"
#include "../../SqlConnectInfo.hpp"
#include "../../SqlError.hpp"
#include "../Concept.hpp"
#include "Handles.hpp"

#include <expected>
#include <source_location>
#include <string>

/// @file
/// The connection and transaction operations of the SQLite3 driver: the connection half of the
/// @ref Lightweight::Driver::SqlDriver concept, plus connecting from a @ref Lightweight::SqliteConnectInfo.
///
/// A @ref Lightweight::Driver::Sqlite3::Connection is one pointer to a driver-owned @c ConnectionState
/// (private @c State.hpp). Every failure of a connection-level call is kept in that state, as the diagnostics
/// @ref Lightweight::Driver::Sqlite3::LastError reports.

namespace Lightweight::Driver::Sqlite3
{

// {{{ The connection half of the SqlDriver concept

/// @brief Creates the connection's state, holding no database yet, unless @p connection already has one.
///
/// Running out of memory is not reported: the state stays null, and the connect that follows reports it.
///
/// @param connection The connection to allocate the state of.
LIGHTWEIGHT_API void Allocate(Connection& connection) noexcept;

/// @brief Closes the connection and leaves @p connection empty; safe on an empty one.
///
/// Finalizes the native statement of every statement still allocated on the connection and orphans their
/// states (they stay valid until their statement frees them), closes the database and destroys the state.
///
/// @param connection The connection.
/// @param diagnostic Unused: there is no refusal to read a diagnostic of.
/// @return Nothing: closing a SQLite database is never refused (@c sqlite3_close_v2 defers what it cannot do yet).
[[nodiscard]] LIGHTWEIGHT_API std::expected<void, SqlErrorInfo> Close(Connection& connection,
                                                                      CloseDiagnostic diagnostic) noexcept;

/// @brief Ends the session of the connection, keeping its state for the next connect: finalizes the native
/// statement of every statement still allocated on it, orphaning their states (they then fail with @c 08003), and
/// closes the database.
/// @param connection The connection; one that is not open has nothing to end.
/// @return @c SqlResult::Success.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Disconnect(Connection& connection) noexcept;

/// @brief Tells whether @p connection has its state (connected or not).
/// @param connection The connection.
/// @return @c true unless the state is null.
[[nodiscard]] inline bool IsAllocated(Connection const& connection) noexcept
{
    return connection.state != nullptr;
}

/// @brief Tells whether a database is open; a native connection never dies on its own.
/// @param connection The connection.
/// @return @c true between a successful @c Connect and @c Close.
[[nodiscard]] LIGHTWEIGHT_API bool IsAlive(Connection const& connection) noexcept;

/// @brief The last failure of a connection-level call.
///
/// Kept in the connection's state, so a failed open reports its error after the native connection it
/// came from is closed.
///
/// @param connection The connection.
/// @return The diagnostics; value-initialized fields when nothing failed since the last successful connect.
[[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo LastError(Connection const& connection);

/// @brief The name of the DBMS.
/// @param connection The connection.
/// @return @c "SQLite", the name @c ServerTypeFromServerName recognizes as SQLite.
[[nodiscard]] LIGHTWEIGHT_API std::string ServerName(Connection const& connection);

/// @brief The version of the DBMS: the SQLite library the driver is linked against.
/// @param connection The connection.
/// @return @c LibraryVersion.
[[nodiscard]] LIGHTWEIGHT_API std::string ServerVersion(Connection const& connection);

/// @brief The name of the driver the connection runs on, as @c SqlConnection::DriverName() reports it (for ODBC,
/// the driver library the driver manager loaded). Not @c Driver::Name ("SQLite3"), the kind of driver that error
/// messages name.
/// @param connection The connection.
/// @return @c "sqlite3-native".
[[nodiscard]] LIGHTWEIGHT_API std::string DriverName(Connection const& connection);

/// @brief The database the connection was opened on.
/// @param connection The connection.
/// @return @c SqliteConnectInfo::database of the last successful @c Connect; empty before one.
[[nodiscard]] LIGHTWEIGHT_API std::string DatabaseName(Connection const& connection);

/// @brief The user the connection is logged in as; SQLite has no users.
/// @param connection The connection.
/// @return An empty string.
[[nodiscard]] LIGHTWEIGHT_API std::string UserName(Connection const& connection);

/// @brief Tells whether a transaction is open (@c sqlite3_get_autocommit is 0).
///
/// On ODBC the same question reads "is autocommit off"; @c SqlTransaction hides the difference.
///
/// @param connection The connection.
/// @return @c true when a database is open and a transaction is open on it.
[[nodiscard]] LIGHTWEIGHT_API bool TransactionActive(Connection const& connection) noexcept;

/// @brief Tells whether the data source supports transactions; SQLite always does.
/// @param connection The connection.
/// @return @c true.
[[nodiscard]] LIGHTWEIGHT_API bool TransactionsAllowed(Connection const& connection) noexcept;

/// @brief Switches autocommit mode on or off: off begins a transaction (@c BEGIN, or adopts one that is open
/// already), on commits it as @c Commit does.
/// @param connection The connected connection.
/// @param enabled Whether every statement commits on its own.
/// @return @c Success, or @c Error with the failure kept for @c LastError (@c 25000 as for @c Commit).
[[nodiscard]] LIGHTWEIGHT_API SqlResult SetAutoCommit(Connection& connection, bool enabled) noexcept;

/// @brief Commits the transaction @c SetAutoCommit began (@c COMMIT); nothing to do when none was begun.
///
/// SQLite rolls a transaction back by itself when a statement in it fails with a conflict resolution of
/// @c ROLLBACK (@c ON @c CONFLICT @c ROLLBACK, @c RAISE(ROLLBACK, ...) in a trigger) or with a full disk or an I/O
/// error; the statements run after that run in autocommit mode, each committed on its own. A transaction that was
/// begun but is not open any more is therefore not committed silently: @c Error with SQLSTATE @c 25000
/// ("invalid transaction state", which the retry classifiers take as permanent, as they take the SQLite ODBC driver's
/// failure of that commit). Only a successful @c COMMIT ends the
/// begun transaction: after any failed commit (this one, a busy database, a deferred foreign key) it stays begun, so a
/// retried commit fails again instead of reporting success; @c Rollback ends it.
///
/// @param connection The connection.
/// @return @c Success, or @c Error with the failure kept for @c LastError; @c 08003 when the connection is not
///         open.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Commit(Connection& connection) noexcept;

/// @brief Rolls back the open transaction (@c ROLLBACK); nothing to do when none is open, also when SQLite already
/// rolled back the transaction @c SetAutoCommit began (see @c Commit). Ends the begun transaction either way.
/// @param connection The connection.
/// @return @c Success, or @c Error with the failure kept for @c LastError; @c 08003 when the connection is not
///         open.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Rollback(Connection& connection) noexcept;

/// @brief Sets the transaction isolation level: SQLite transactions are serializable, which satisfies every
/// standard level, so a valid one is accepted and nothing is issued.
/// @param connection The connection.
/// @param mode The isolation level.
/// @return @c Success for a @c SqlIsolationMode enumerator; @c Error with SQLSTATE @c HY024 (kept for
///         @c LastError) for any other value.
[[nodiscard]] LIGHTWEIGHT_API SqlResult SetIsolation(Connection& connection, SqlIsolationMode mode) noexcept;

/// @brief The transaction isolation level: none, as there is no setting to restore (see @c SetIsolation).
/// @param connection The connection.
/// @return Always none.
[[nodiscard]] LIGHTWEIGHT_API std::optional<SqlIsolationMode> Isolation(Connection const& connection) noexcept;

/// @brief Rolls back the open transaction (@c ROLLBACK), if one is open.
/// @param connection The connection.
/// @return Whether the connection is in autocommit mode afterwards; @c false when no database is open.
[[nodiscard]] LIGHTWEIGHT_API bool RollbackOpenTransaction(Connection& connection) noexcept;

/// @brief The non-throwing verdict on @p result of a call on @p connection; this driver has no fault seam, so
/// nothing is ever injected.
/// @param connection The connection @p result came from (unused).
/// @param result The result to check.
/// @param location Where the check originated (unused).
/// @return @c { Succeeded(result), std::nullopt }.
[[nodiscard]] inline ::Lightweight::Driver::CallOutcome CheckResult([[maybe_unused]] Connection const& connection,
                                                                    SqlResult result,
                                                                    [[maybe_unused]] std::source_location location) noexcept
{
    return ::Lightweight::Driver::CallOutcome { .succeeded = Succeeded(result), .injectedError = std::nullopt };
}

/// @brief Fails: this driver has no catalog functions, so no search pattern of theirs to escape (the dialect's
/// @c SqlCatalogQueries::searchPatternEscape states the escape of the SQL catalog, see
/// @c SqlQueryFormatter::CatalogQueries()).
/// @param connection The connection (unused).
/// @return @c NotSupportedByDriver(SqlDriverId::Sqlite3, "catalog access") (SQLSTATE @c IM001).
[[nodiscard]] LIGHTWEIGHT_API std::expected<std::string, SqlErrorInfo> SearchPatternEscape(Connection const& connection);

// }}}

// {{{ Connecting

/// @brief Opens the database @p info names (@c sqlite3_open_v2), with extended result codes on.
///
/// Closes a database the connection still has open first (as @c Close does, keeping the state: its
/// statements are orphaned), and allocates the state if @p connection has none. Statements allocated while the
/// connection was not open stay registered and become usable. The open flags map one to one onto SQLite's;
/// a combination SQLite does not define (no access flag, both @c ReadOnly and @c ReadWrite, @c Create with
/// @c ReadOnly, an unknown flag) is rejected with SQLSTATE @c HY024 before anything is opened, and so is any connect
/// with @c HY000 when the SQLite library is built single-threaded (@c SQLITE_THREADSAFE=0). The SQLite
/// settings of @p info (busy timeout, journal mode) are not applied here — @c SqlConnection applies them
/// through the query formatter once connected, as it does on the ODBC path.
///
/// @param connection The connection.
/// @param info The database and how to open it.
/// @param location Where the connect originated (unused by this driver; the ODBC driver's fault seam needs it).
/// @return Nothing on success; else the diagnostics of the failed open, which are also kept in the state so
///         @c LastError reports them after the failed native connection is closed.
[[nodiscard]] LIGHTWEIGHT_API std::expected<void, SqlErrorInfo> Connect(Connection& connection,
                                                                        SqliteConnectInfo const& info,
                                                                        std::source_location location);

// }}}

static_assert(::Lightweight::Driver::SqlDriverConnectionOperations<Driver>);

} // namespace Lightweight::Driver::Sqlite3
