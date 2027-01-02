// SPDX-License-Identifier: Apache-2.0

#include "Connection.hpp"
#include "Diagnostics.hpp"
#include "State.hpp"

#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <memory>
#include <new>
#include <source_location>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <sqlite3.h>

namespace Lightweight::Driver::Sqlite3
{

namespace
{

    /// Closes a native connection; the deleter of a native connection held while it is being opened.
    struct NativeConnectionCloser
    {
        void operator()(::sqlite3* database) const noexcept
        {
            sqlite3_close_v2(database);
        }
    };

    /// A native connection owned while it is being opened, so that no path out of @c Connect leaks it.
    using NativeConnectionPtr = std::unique_ptr<::sqlite3, NativeConnectionCloser>;

    /// Each open flag of @c SqliteOpenFlags and the SQLite open flag it maps onto.
    constexpr auto OpenFlagMappings = std::array {
        std::pair { SqliteOpenFlags::ReadOnly, SQLITE_OPEN_READONLY },
        std::pair { SqliteOpenFlags::ReadWrite, SQLITE_OPEN_READWRITE },
        std::pair { SqliteOpenFlags::Create, SQLITE_OPEN_CREATE },
        std::pair { SqliteOpenFlags::Uri, SQLITE_OPEN_URI },
    };

    /// The isolation modes @c SetIsolation accepts: every enumerator of @c SqlIsolationMode.
    constexpr auto ValidIsolationModes = std::array {
        SqlIsolationMode::DriverDefault,  SqlIsolationMode::ReadUncommitted, SqlIsolationMode::ReadCommitted,
        SqlIsolationMode::RepeatableRead, SqlIsolationMode::Serializable,
    };

    /// The SQLSTATE of an invalid attribute value: an isolation mode or a set of open flags SQLite does not take.
    constexpr std::string_view InvalidAttributeValueState = "HY024";

    /// Tells whether @p flags holds every flag of @p flag.
    [[nodiscard]] constexpr bool HasFlag(SqliteOpenFlags flags, SqliteOpenFlags flag) noexcept
    {
        return (flags & flag) == flag;
    }

    /// Every flag @c SqliteOpenFlags defines.
    constexpr auto KnownOpenFlags =
        SqliteOpenFlags::ReadOnly | SqliteOpenFlags::ReadWrite | SqliteOpenFlags::Create | SqliteOpenFlags::Uri;

    /// Tells why SQLite would not take @p flags: it documents any combination other than exactly one of
    /// read-only and read-write, with create only together with read-write, as undefined behaviour.
    /// @return The reason; empty for a valid combination.
    [[nodiscard]] constexpr std::string_view InvalidOpenFlagsReason(SqliteOpenFlags flags) noexcept
    {
        if ((flags | KnownOpenFlags) != KnownOpenFlags)
            return "unknown SQLite open flags";
        auto const readOnly = HasFlag(flags, SqliteOpenFlags::ReadOnly);
        auto const readWrite = HasFlag(flags, SqliteOpenFlags::ReadWrite);
        if (readOnly == readWrite)
            return "SQLite open flags need exactly one of ReadOnly and ReadWrite";
        if (readOnly && HasFlag(flags, SqliteOpenFlags::Create))
            return "SQLite open flag Create needs ReadWrite, not ReadOnly";
        return {};
    }

    static_assert(InvalidOpenFlagsReason(SqliteOpenFlags::ReadWrite | SqliteOpenFlags::Create).empty());
    static_assert(InvalidOpenFlagsReason(SqliteOpenFlags::ReadOnly | SqliteOpenFlags::Uri).empty());
    static_assert(!InvalidOpenFlagsReason(static_cast<SqliteOpenFlags>(0)).empty());
    static_assert(!InvalidOpenFlagsReason(SqliteOpenFlags::ReadOnly | SqliteOpenFlags::ReadWrite).empty());
    static_assert(!InvalidOpenFlagsReason(SqliteOpenFlags::ReadOnly | SqliteOpenFlags::Create).empty());

    /// Tells why the driver cannot use a SQLite library whose @c sqlite3_threadsafe() is @p threadsafe: built with
    /// @c SQLITE_THREADSAFE=0, it has no mutexes at all, so two connections used on two threads (a pool, the async
    /// layer) would race inside SQLite without any error. Multi-thread (2) and serialized (1) mode are fine: the
    /// driver uses a connection and its statements on one thread at a time.
    /// @return The reason; empty for a usable library.
    [[nodiscard]] constexpr std::string_view SingleThreadedLibraryReason(int threadsafe) noexcept
    {
        if (threadsafe == 0)
            return "the SQLite library is built single-threaded (SQLITE_THREADSAFE=0); the SQLite3 driver needs a "
                   "library built with SQLITE_THREADSAFE=1 or 2";
        return {};
    }

    static_assert(!SingleThreadedLibraryReason(0).empty());
    static_assert(SingleThreadedLibraryReason(1).empty());
    static_assert(SingleThreadedLibraryReason(2).empty());

    /// The name to hand @c sqlite3_open_v2 for @p info: its database, as a @c file: URI only with
    /// @c SqliteOpenFlags::Uri. A SQLite built with @c SQLITE_USE_URI (or configured with
    /// @c SQLITE_CONFIG_URI) reads every name starting with @c file: as a URI, flag or not; prefixed with
    /// @c ./ such a name stays the plain, relative file name the connect info means.
    [[nodiscard]] std::string NameToOpen(SqliteConnectInfo const& info)
    {
        if (!HasFlag(info.flags, SqliteOpenFlags::Uri) && info.database.starts_with("file:"))
            return "./" + info.database;
        return info.database;
    }

    /// The SQLite open flags of @p flags, with extended result codes on; @p flags must be valid
    /// (see @ref InvalidOpenFlagsReason).
    [[nodiscard]] int NativeOpenFlags(SqliteOpenFlags flags) noexcept
    {
        auto native = SQLITE_OPEN_EXRESCODE;
        for (auto const& [flag, nativeFlag]: OpenFlagMappings)
            if (HasFlag(flags, flag))
                native |= nativeFlag;
        return native;
    }

    /// Keeps the error of the last failed call on the open database as the connection's last failure.
    void KeepDatabaseError(ConnectionState& state) noexcept
    {
        KeepError(state.lastError, [&] { return ErrorInfoOf(state.database); });
    }

    /// Runs a transaction-control statement on the open database.
    /// @return @c Success, or @c Error with the failure kept.
    [[nodiscard]] SqlResult ExecuteControl(ConnectionState& state, char const* sql) noexcept
    {
        if (sqlite3_exec(state.database, sql, nullptr, nullptr, nullptr) == SQLITE_OK)
            return SqlResult::Success;
        KeepDatabaseError(state);
        return SqlResult::Error;
    }

    /// Tells whether a database is open on @p state and a transaction is open on it.
    [[nodiscard]] bool HasOpenTransaction(ConnectionState const& state) noexcept
    {
        return state.database && sqlite3_get_autocommit(state.database) == 0;
    }

    /// Tells whether a database is open on @p connection; when not (closed, or allocated and never connected), the
    /// failure is kept as the connection's last error with SQLSTATE @c 08003, as the ODBC driver reports it.
    [[nodiscard]] bool RequireOpenDatabase(Connection& connection) noexcept
    {
        if (!connection.state)
            return false;
        if (connection.state->database)
            return true;
        KeepError(connection.state->lastError, [] {
            return SqlErrorInfo { .nativeErrorCode = 0,
                                  .sqlState = std::string { ConnectionNotOpenState },
                                  .message = "the connection is not open" };
        });
        return false;
    }

    /// The SQLSTATE of a commit whose begun transaction is no longer open (SQLite rolled it back by itself): 25000, "invalid
    /// transaction state", which the retry classifiers take as permanent, as they take the commit the SQLite ODBC driver
    /// fails in that case (HY000 "cannot commit - no transaction is active"). Not class 40 ("transaction rollback",
    /// transient): a retry policy would then redo the transaction natively and give up through ODBC.
    constexpr std::string_view TransactionRolledBackState = "25000";

    /// The message of a commit whose begun transaction is no longer open: SQLite rolled it back by itself, or a
    /// COMMIT or ROLLBACK statement run directly ended it.
    constexpr std::string_view TransactionRolledBackMessage =
        "the transaction is no longer open, so there is nothing to commit: the database rolled it back after a failure "
        "inside it (ON CONFLICT ROLLBACK, RAISE(ROLLBACK, ...), a full disk or an I/O error), or a COMMIT or ROLLBACK "
        "statement ended it; roll it back to end it";

    /// Commits the transaction @c SetAutoCommit(false) began: @c Commit and @c SetAutoCommit(true).
    ///
    /// The transaction is open: @c COMMIT. It was begun but is not open any more: SQLite rolled it back by itself, so
    /// this fails with @ref TransactionRolledBackState instead of reporting a commit. None was begun: nothing to do.
    /// Only a successful @c COMMIT ends the begun transaction: after any failed commit it stays begun, so that a
    /// commit retried after the failure fails again rather than report success, until a rollback ends it.
    /// @return @c Success, or @c Error with the failure kept; @c 08003 on a connection that is not open.
    [[nodiscard]] SqlResult CommitTransaction(Connection& connection) noexcept
    {
        if (!RequireOpenDatabase(connection))
            return SqlResult::Error;
        auto& state = *connection.state;
        state.lastError.reset();
        if (HasOpenTransaction(state))
        {
            auto const result = ExecuteControl(state, "COMMIT");
            if (Succeeded(result))
                state.transactionBegun = false;
            return result;
        }
        if (!state.transactionBegun)
            return SqlResult::Success;
        KeepError(state.lastError, [] {
            return SqlErrorInfo {
                .nativeErrorCode = 0,
                .sqlState = std::string { TransactionRolledBackState },
                .message = std::string { TransactionRolledBackMessage },
            };
        });
        return SqlResult::Error;
    }

    /// Rolls the open transaction back; one that SQLite already rolled back (or none at all) is nothing to do.
    /// @return @c Success, or @c Error with the failure kept; @c 08003 on a connection that is not open.
    [[nodiscard]] SqlResult RollbackTransaction(Connection& connection) noexcept
    {
        if (!RequireOpenDatabase(connection))
            return SqlResult::Error;
        auto& state = *connection.state;
        state.lastError.reset();
        state.transactionBegun = false;
        if (!HasOpenTransaction(state))
            return SqlResult::Success;
        return ExecuteControl(state, "ROLLBACK");
    }

    /// Finalizes and orphans every statement of the connection, then closes its database; keeps the state.
    ///
    /// Statements first: each registered statement's native statement is finalized and its state orphaned,
    /// so a statement freed later touches nothing of this connection. What SQLite still lists then belongs to
    /// somebody else, such as the full-text module, which finalizes its own statements while the database closes:
    /// they are left alone. @c sqlite3_close_v2 waits for a statement that stays, it does not fail on it.
    void CloseDatabase(ConnectionState& state) noexcept
    {
        while (auto* statement = state.firstStatement)
        {
            sqlite3_finalize(statement->native);
            statement->native = nullptr;
            DetachStatement(*statement);
        }

        if (!state.database)
            return;

        sqlite3_close_v2(std::exchange(state.database, nullptr));
        state.databaseName.clear();
        state.transactionBegun = false;
    }

} // namespace

// {{{ The connection half of the SqlDriver concept

void Allocate(Connection& connection) noexcept
{
    if (connection.state)
        return;

    try
    {
        // The unique_ptr owns the new state until release() hands it to the handle, which cannot throw.
        connection.state = std::make_unique<ConnectionState>().release();
    }
    catch (std::bad_alloc const&)
    {
        connection.state = nullptr; // Reported by the connect that follows.
    }
}

std::expected<void, SqlErrorInfo> Close(Connection& connection, CloseDiagnostic /*diagnostic*/) noexcept
{
    // Re-adopted, so the state is destroyed however this function is left.
    auto const state = std::unique_ptr<ConnectionState> { std::exchange(connection.state, nullptr) };
    if (state)
        CloseDatabase(*state);
    return {};
}

SqlResult Disconnect(Connection& connection) noexcept
{
    // A connection that is not open has no session to end: the statements allocated on it before its first
    // connect stay usable once it connects (see Connect).
    if (IsAlive(connection))
        CloseDatabase(*connection.state);
    return SqlResult::Success;
}

bool IsAlive(Connection const& connection) noexcept
{
    return connection.state && connection.state->database;
}

SqlErrorInfo LastError(Connection const& connection)
{
    if (connection.state && connection.state->lastError.has_value())
        return *connection.state->lastError;
    return SqlErrorInfo {};
}

std::string ServerName(Connection const& /*connection*/)
{
    return "SQLite";
}

std::string ServerVersion(Connection const& /*connection*/)
{
    return std::string { LibraryVersion() };
}

std::string DriverName(Connection const& /*connection*/)
{
    return std::string { NativeDriverName };
}

std::string DatabaseName(Connection const& connection)
{
    return connection.state ? connection.state->databaseName : std::string {};
}

std::string UserName(Connection const& /*connection*/)
{
    return {};
}

bool TransactionActive(Connection const& connection) noexcept
{
    return connection.state && HasOpenTransaction(*connection.state);
}

bool TransactionsAllowed(Connection const& /*connection*/) noexcept
{
    return true;
}

SqlResult SetAutoCommit(Connection& connection, bool enabled) noexcept
{
    if (enabled)
        return CommitTransaction(connection);
    if (!RequireOpenDatabase(connection))
        return SqlResult::Error;

    // A transaction begun outside (an ExecuteDirect("BEGIN")) is adopted: committing it is ours from now on.
    auto& state = *connection.state;
    state.lastError.reset();
    auto const result = HasOpenTransaction(state) ? SqlResult::Success : ExecuteControl(state, "BEGIN");
    if (Succeeded(result))
        state.transactionBegun = true;
    return result;
}

SqlResult Commit(Connection& connection) noexcept
{
    return CommitTransaction(connection);
}

SqlResult Rollback(Connection& connection) noexcept
{
    return RollbackTransaction(connection);
}

SqlResult SetIsolation(Connection& connection, SqlIsolationMode mode) noexcept
{
    if (connection.state)
        connection.state->lastError.reset();
    if (std::ranges::contains(ValidIsolationModes, mode))
        return SqlResult::Success;

    if (connection.state)
        KeepError(connection.state->lastError, [mode] {
            return SqlErrorInfo {
                .nativeErrorCode = 0,
                .sqlState = std::string { InvalidAttributeValueState },
                .message = std::format("{} is not a transaction isolation mode", std::to_underlying(mode)),
            };
        });
    return SqlResult::Error;
}

std::optional<SqlIsolationMode> Isolation(Connection const& /*connection*/) noexcept
{
    return std::nullopt;
}

bool RollbackOpenTransaction(Connection& connection) noexcept
{
    if (!connection.state || !connection.state->database)
        return false;
    auto& state = *connection.state;
    state.lastError.reset();
    state.transactionBegun = false;
    if (HasOpenTransaction(state))
        std::ignore = ExecuteControl(state, "ROLLBACK");
    return sqlite3_get_autocommit(state.database) != 0;
}

// }}}

// {{{ Connecting

std::expected<void, SqlErrorInfo> Connect(Connection& connection,
                                          SqliteConnectInfo const& info,
                                          std::source_location /*location*/)
{
    Allocate(connection);
    if (!connection.state)
        return std::unexpected { MakeErrorInfo(SQLITE_NOMEM, sqlite3_errstr(SQLITE_NOMEM)) };

    auto& state = *connection.state;
    // An open database is closed first, orphaning its statements. A connection that is not open keeps its
    // statements: those allocated before the first connect become usable once it succeeds.
    if (state.database)
        CloseDatabase(state);
    state.lastError.reset();
    state.transactionBegun = false;

    if (auto const reason = SingleThreadedLibraryReason(sqlite3_threadsafe()); !reason.empty())
    {
        state.lastError = SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "HY000", .message = std::string { reason } };
        return std::unexpected { *state.lastError };
    }

    if (auto const reason = InvalidOpenFlagsReason(info.flags); !reason.empty())
    {
        state.lastError = SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = std::string { InvalidAttributeValueState },
            .message = std::string { reason },
        };
        return std::unexpected { *state.lastError };
    }

    ::sqlite3* opened {};
    auto const result = sqlite3_open_v2(NameToOpen(info).c_str(), &opened, NativeOpenFlags(info.flags), nullptr);
    auto database = NativeConnectionPtr { opened };
    if (result != SQLITE_OK)
    {
        // SQLite hands back a connection even for a failed open (except out of memory); it carries the message.
        auto error = database ? ErrorInfoOf(database.get()) : MakeErrorInfo(result, sqlite3_errstr(result));
        state.lastError = error;
        return std::unexpected { std::move(error) };
    }

    sqlite3_extended_result_codes(database.get(), 1);
    // A name in double quotes that is no column is an error, as on the other databases, and not a text: with it, a
    // misspelled column would make a condition true for every row. Definitions stay as they are: the schema of an
    // existing database may hold such a text.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) -- SQLite declares sqlite3_db_config() that way only
    sqlite3_db_config(database.get(), SQLITE_DBCONFIG_DQS_DML, 0, nullptr);
    state.databaseName = info.database;
    state.database = database.release();
    return {};
}

// }}}

std::expected<std::string, SqlErrorInfo> SearchPatternEscape(Connection const& /*connection*/)
{
    return std::unexpected { NotSupportedByDriver(Driver::Id, "catalog access") };
}

::sqlite3* NativeHandle(Connection const& connection) noexcept
{
    return connection.state ? connection.state->database : nullptr;
}

} // namespace Lightweight::Driver::Sqlite3
