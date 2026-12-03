// SPDX-License-Identifier: Apache-2.0

#pragma once

// PRIVATE header of the SQLite3 driver: included only by the driver's .cpp files, never installed and never
// included by a public header. It is the one header that includes sqlite3.h.

#include "../../SqlBindingTypes.hpp"
#include "../../SqlError.hpp"
#include "Handles.hpp"
#include "Statement.hpp"

#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <sqlite3.h>

namespace Lightweight::Driver::Sqlite3
{

/// The SQLSTATE of an operation on a connection, or a statement of one, that is closed or not open yet.
inline constexpr std::string_view ConnectionNotOpenState = "08003";

/// What @c DriverName reports for a native connection, and the binder callback of the output readers too.
inline constexpr std::string_view NativeDriverName = "sqlite3-native";

/// @brief Keeps the error @p makeError builds as a last failure. Running out of memory while building it (or any
/// other exception) leaves no error rather than a stale one.
/// @param lastError The connection's or statement's last failure.
/// @param makeError Builds the @c SqlErrorInfo; may throw.
template <typename MakeError>
void KeepError(std::optional<SqlErrorInfo>& lastError, MakeError const& makeError) noexcept
{
    try
    {
        lastError = makeError();
    }
    catch (std::exception const&)
    {
        lastError.reset();
    }
}

/// @brief Where a statement stands between @c Execute and the end of its result set.
enum class StatementPhase : std::uint8_t
{
    /// Not stepped since it was prepared or reset: nothing to reset before the next step, no row at hand.
    Idle,
    /// Stepped once by @c Execute onto the first row, which the next @c Fetch hands out without stepping.
    PendingRow,
    /// A row is current (handed out by @c Fetch); the next @c Fetch steps.
    Fetching,
    /// Stepped past the last row (or failed while fetching): @c Fetch answers @c NoData until the next @c Execute.
    Done,
};

/// @brief One registered output reader: what @c Fetch runs for one result column on every row.
struct BoundColumn
{
    /// The reader; null for a column without one.
    OutputReader reader {};
    /// The target handed to @ref reader.
    void* target {};
    /// The indicator handed to @ref reader.
    SqlIndicator* indicator {};
};

/// @brief The driver-owned state of one SQLite statement: everything mutable behind a @ref Statement.
///
/// Created by the statement's @c Allocate with @c std::make_unique, released into its handle struct and
/// registered with its connection's state (@c AttachStatement); destroyed only by the statement's @c Free,
/// which finalizes @ref native, unregisters it and re-adopts it. Its connection never destroys it: closing the
/// connection (or connecting it again) finalizes @ref native and orphans the state (@ref connection becomes
/// null), so a statement or cursor destroyed after its connection still touches valid memory.
///
/// Invariant: @ref native is non-null only while @ref connection is non-null and has an open database, so a
/// non-null @ref native is all a per-row operation needs to check.
struct StatementState
{
    /// The connection the statement belongs to; null once orphaned by that connection's @c Close.
    ConnectionState* connection {};

    /// The prepared statement; null when nothing is prepared, and after the connection closed.
    ::sqlite3_stmt* native {};

    /// The previous statement in the connection's statement list; null for the first one.
    StatementState* previousOfConnection {};

    /// The next statement in the connection's statement list; null for the last one.
    StatementState* nextOfConnection {};

    /// The number of result columns of @ref native, cached at prepare and refreshed by each @c Execute (SQLite
    /// may re-prepare a statement whose schema changed). It decides whether bound text is referenced or copied.
    int columnCount {};

    /// The number of parameters of @ref native, cached at prepare. Kept as wide as SQLite reports it (a build may
    /// allow 250000); @c Prepare refuses a statement whose counts do not fit the @c std::int16_t the concept uses.
    int parameterCount {};

    /// Where the statement stands in its result set.
    StatementPhase phase {};

    /// Whether @ref native writes nothing (@c sqlite3_stmt_readonly), cached at prepare: such a statement reports
    /// no changed rows, whatever another statement of the connection wrote meanwhile.
    bool readOnly = true;

    /// Which parameters (index - 1) were bound since the bindings were last cleared; sized at prepare, so binding
    /// never allocates. @c Execute refuses (@c 07002) while any is unbound, rather than writing NULL for it.
    std::vector<bool> boundParameters {};

    /// The number of @c true entries of @ref boundParameters, so the check before every execution is one compare.
    int boundParameterCount {};

    /// The change count of the statement's last completed execution (see @c NumRowsAffected); 0 until it completed.
    std::int64_t rowsAffected {};

    /// The connection's total change count (@c sqlite3_total_changes64) when @c Execute started; a completed
    /// statement that did not move it changed no rows, whatever @c sqlite3_changes64 still reports.
    std::int64_t totalChangesAtExecute {};

    /// The registered output readers, indexed by column - 1; grown by @c RegisterOutputReader only.
    std::vector<BoundColumn> boundColumns {};

    /// The statement's last failure, captured when the failing call returned. Disengaged until something
    /// failed since the last prepare.
    std::optional<SqlErrorInfo> lastError {};

    /// The statements of an @c ExecuteDirect text not run yet: the text after the statement whose result set is
    /// current. A copy owned here (the caller's text dies when @c ExecuteDirect returns), run by @c MoreResults,
    /// @c DiscardResults, @c Prepare and @c ExecuteDirect; empty when nothing is pending. Orphaning the statement
    /// (@c DetachStatement) drops it unrun. Only one @c sqlite3_stmt of the text exists at any time, in
    /// @ref native.
    std::string pendingTail {};
};

/// @brief The driver-owned state of one SQLite connection: everything mutable behind a @ref Connection.
///
/// Created by @c Allocate(Connection&) with @c std::make_unique and released into the handle struct, so the
/// handle is its only owner; @c Close(Connection&) re-adopts it into a @c std::unique_ptr and destroys it. A
/// connection and its statements are used by one thread at a time, their destruction included (the public
/// contract, stated on @c Driver::Sqlite3::Connection), so the state carries no lock.
struct ConnectionState
{
    /// The open database; null before a successful @c Connect and after a failed one.
    ::sqlite3* database {};

    /// Whether @c SetAutoCommit(false) began (or adopted) a transaction that no @c Commit, @c Rollback or
    /// @c SetAutoCommit(true) has ended yet. SQLite rolls a transaction back by itself on some failures
    /// (@c ON @c CONFLICT @c ROLLBACK, @c RAISE(ROLLBACK, ...), a full disk); this flag is how @c Commit tells
    /// that case (fails with @c 25000) from a commit with no transaction begun (succeeds).
    bool transactionBegun = false;

    /// The database the connection was opened on (@c SqliteConnectInfo::database), as @c DatabaseName reports it.
    std::string databaseName {};

    /// The last failure of a connection-level call, kept so that @c LastError reports it even when the native
    /// connection it came from is gone (a failed open closes it). Disengaged until something failed.
    std::optional<SqlErrorInfo> lastError {};

    /// The first of the statements allocated on this connection and not yet freed; an intrusive list through
    /// @ref StatementState::nextOfConnection, so attaching and detaching are O(1) and never allocate.
    StatementState* firstStatement {};
};

/// @brief Removes @p statement from its connection's statement list and orphans it, dropping its pending tail
/// (@ref StatementState::pendingTail) unrun; nothing if it has no connection. Does not touch
/// @ref StatementState::native.
/// @param statement The statement.
inline void DetachStatement(StatementState& statement) noexcept
{
    if (!statement.connection)
        return;
    statement.pendingTail.clear();
    if (statement.previousOfConnection)
        statement.previousOfConnection->nextOfConnection = statement.nextOfConnection;
    else
        statement.connection->firstStatement = statement.nextOfConnection;
    if (statement.nextOfConnection)
        statement.nextOfConnection->previousOfConnection = statement.previousOfConnection;
    statement.connection = nullptr;
    statement.previousOfConnection = nullptr;
    statement.nextOfConnection = nullptr;
}

/// @brief Registers @p statement with @p connection, so that closing the connection finalizes and orphans it.
/// A statement still attached to a connection (this one or another) is detached from it first.
/// @param connection The connection the statement is allocated on.
/// @param statement The statement.
inline void AttachStatement(ConnectionState& connection, StatementState& statement) noexcept
{
    DetachStatement(statement);
    statement.connection = &connection;
    statement.previousOfConnection = nullptr;
    statement.nextOfConnection = connection.firstStatement;
    if (connection.firstStatement)
        connection.firstStatement->previousOfConnection = &statement;
    connection.firstStatement = &statement;
}

/// @brief The diagnostics of the last failed call on @p database: its extended result code and SQLite's message.
/// @param database The native connection; null reports @c SQLITE_NOMEM, as SQLite does for a missing handle.
/// @return The diagnostics, the SQLSTATE taken from @c SqlStateFromResultCode.
[[nodiscard]] SqlErrorInfo ErrorInfoOf(::sqlite3* database);

} // namespace Lightweight::Driver::Sqlite3
