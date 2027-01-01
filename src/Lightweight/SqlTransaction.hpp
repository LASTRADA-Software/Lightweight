// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "SqlBindingTypes.hpp"
#include "SqlConnection.hpp"
#include "SqlError.hpp"

#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <source_location>
#include <stdexcept>
#include <string>

namespace Lightweight
{

/// Represents the mode of a SQL transaction to be applied, if not done so explicitly.
enum class SqlTransactionMode : std::uint8_t
{
    NONE,
    COMMIT,
    ROLLBACK,
};

/// @ingroup CoreApi
/// Represents an exception that occurred during a SQL transaction.
///
/// @see SqlTransaction::Commit(), SqlTransaction::Rollback()
class SqlTransactionException: public std::runtime_error
{
  public:
    /// Constructs a transaction exception with the given error message.
    explicit SqlTransactionException(std::string const& message) noexcept:
        std::runtime_error(message)
    {
    }
};

/// @ingroup CoreApi
/// Represents a transaction to a SQL database.
///
/// This class is used to control the transaction manually. It disables the auto-commit mode when constructed,
/// and automatically commits the transaction when destructed if not done so.
///
/// This class is designed with RAII in mind, so that the transaction is automatically committed or rolled back
/// when the object goes out of scope.
///
/// A transaction started while another one is open on the same connection is a savepoint of it: its Commit() keeps its
/// work for the outer transaction to store, and its Rollback() discards its own work only. It runs in the isolation mode
/// of the outer one and has to end before it: once the outer one has ended, its Commit() fails.
///
/// @code
///
/// void doSomeWork(SqlTransaction& transaction)
/// {
///    auto stmt = SqlStatement { transaction.Connection() };
///    stmt.ExecuteDirect("INSERT INTO table (column) VALUES (42)"); // Do some work
/// }
///
/// void main()
/// {
///     auto connection = SqlConnection {};
///     auto transaction = SqlTransaction { connection };
///
///     doSomeWork(transaction);
///
///     transaction.Commit();
/// }
/// @endcode
class SqlTransaction
{
  public:
    SqlTransaction() = delete;
    SqlTransaction(SqlTransaction const&) = delete;
    SqlTransaction& operator=(SqlTransaction const&) = delete;

    /// Takes over the transaction of @p other, which no longer ends it: its destructor does nothing.
    LIGHTWEIGHT_API SqlTransaction(SqlTransaction&& other) noexcept;

    /// Ends this object's own transaction as its destructor would (commit or roll back, by its mode), then
    /// takes over the transaction of @p other, which no longer ends it.
    LIGHTWEIGHT_API SqlTransaction& operator=(SqlTransaction&& other) noexcept;

    /// Construct a new SqlTransaction object, and disable the auto-commit mode, so that the transaction can be
    /// controlled manually. Within another open transaction of the connection, sets a savepoint instead.
    LIGHTWEIGHT_API explicit SqlTransaction(SqlConnection& connection,
                                            SqlTransactionMode defaultMode = SqlTransactionMode::COMMIT,
                                            SqlIsolationMode isolationMode = SqlIsolationMode::DriverDefault,
                                            std::source_location location = std::source_location::current());

    /// Automatically commit the transaction if not done so
    LIGHTWEIGHT_API ~SqlTransaction() noexcept;

    /// Get the connection object associated with this transaction.
    SqlConnection& Connection() noexcept;

    /// Rollback the transaction. Throws a SqlTransactionException, naming the driver's diagnostic, if
    /// the transaction cannot be rolled back.
    LIGHTWEIGHT_API void Rollback();

    /// Try to rollback the transaction, and return true if successful, false otherwise.
    ///
    /// A failed rollback leaves the connection in manual-commit mode, because turning autocommit on would
    /// commit a transaction the driver might still hold; @c SqlConnection::TransactionActive() then
    /// reports it, and a pool discards such a connection. The exception is a driver that still believes
    /// in a transaction the database already ended on its own (SQLite after @c INSERT @c OR @c ROLLBACK),
    /// which the dialect can bring back in line (see
    /// @c SqlQueryFormatter::ResyncEndedTransactionStatement()): then autocommit is turned back on, and
    /// false is still returned.
    LIGHTWEIGHT_API bool TryRollback() noexcept;

    /// Commit the transaction. Throws a SqlTransactionException, naming the driver's diagnostic, if the
    /// transaction cannot be committed.
    LIGHTWEIGHT_API void Commit();

    /// Try to commit the transaction, and return true if successful, false otherwise.
    ///
    /// A failed commit leaves the transaction to the caller, autocommit still off: a later successful
    /// TryCommit() ends it, as does a rollback. If the caller does neither, the destructor of a
    /// @c COMMIT-mode or @c ROLLBACK-mode transaction rolls it back - it does not try the failed commit
    /// again - while a @c NONE-mode transaction leaves the connection in manual-commit mode, as that
    /// mode always does.
    LIGHTWEIGHT_API bool TryCommit() noexcept;

    /// The diagnostic of the last failed commit, rollback or autocommit switch; empty after a success.
    /// It is read right after the failing call, so it stays available after the driver discarded it.
    [[nodiscard]] std::optional<SqlErrorInfo> const& LastError() const noexcept
    {
        return m_lastError;
    }

    /// Whether this is a savepoint of another transaction, started while that one was open on the connection.
    [[nodiscard]] bool IsNested() const noexcept
    {
        return !m_savepoint.empty();
    }

  private:
    /// Turns autocommit off and registers this as the outermost transaction of the connection.
    /// @return The driver's result.
    SqlResult Begin();

    /// Registers this as the outermost transaction of the connection.
    void RegisterAsOutermost();

    /// Runs the statements for the savepoint of this nested transaction.
    /// @param action What to do with it.
    void RunSavepoint(SqlSavepointAction action);

    /// Ends this nested transaction.
    /// @param action Whether to release the savepoint or to roll back to it.
    /// @return Whether that succeeded; LastError() tells why it did not.
    bool EndNested(SqlSavepointAction action) noexcept;

    /// Makes the destructor roll back after a commit that failed.
    /// @return False.
    LIGHTWEIGHT_API bool FailCommit() noexcept;

    /// Starts the transaction this object took over anew, after the one it replaces, which it was started within, ended.
    void Restart() noexcept;

    /// Ends the transaction as the default mode says: commits (rolling back if that fails), rolls back,
    /// or, in @c NONE mode, leaves it open.
    void End() noexcept;

    /// Checks @p result of a transaction call through the driver's fault seam, recording the diagnostic of a
    /// failure unless an earlier one of the same commit or rollback is recorded already.
    /// @param result The driver's result.
    /// @param location The call site, for the fault seam.
    /// @return Whether the call succeeded.
    bool Check(SqlResult result, std::source_location location) noexcept;

    /// Turns autocommit back on, recording the driver's diagnostic if that fails.
    /// @return Whether autocommit is on again.
    bool RestoreAutoCommit() noexcept;

    /// After a failed rollback: opens a transaction on the database for the driver to end, if the
    /// dialect knows how (see @c SqlQueryFormatter::ResyncEndedTransactionStatement()), and ends it.
    /// @return Whether the driver and the database agree again that no transaction is open.
    bool ResyncEndedTransaction() noexcept;

  private:
    SqlConnection* m_connection {};
    SqlTransactionMode m_defaultMode {};
    SqlIsolationMode m_isolationMode { SqlIsolationMode::DriverDefault };
    /// Whether this object started a transaction that it has not ended yet.
    bool m_open = false;
    std::source_location m_location {};
    /// The diagnostic of the last failed commit or rollback (see LastError()).
    std::optional<SqlErrorInfo> m_lastError {};
    /// Lives as long as this is the open outermost transaction of the connection.
    std::shared_ptr<void> m_openToken {};
    /// The outermost transaction a nested one belongs to.
    std::weak_ptr<void> m_outermost {};
    /// The savepoint of a nested transaction; empty for an outermost one.
    std::string m_savepoint {};
};

inline SqlConnection& SqlTransaction::Connection() noexcept
{
    return *m_connection;
}

} // namespace Lightweight

template <>
struct std::formatter<Lightweight::SqlTransactionMode>: std::formatter<std::string_view>
{
    using SqlTransactionMode = Lightweight::SqlTransactionMode;
    auto format(SqlTransactionMode value, format_context& ctx) const -> format_context::iterator
    {
        using namespace std::string_view_literals;
        string_view name;
        switch (value)
        {
            case SqlTransactionMode::COMMIT:
                name = "Commit";
                break;
            case SqlTransactionMode::ROLLBACK:
                name = "Rollback";
                break;
            case SqlTransactionMode::NONE:
                name = "None";
                break;
        }
        return std::formatter<string_view>::format(name, ctx);
    }
};

template <>
struct std::formatter<Lightweight::SqlIsolationMode>: std::formatter<std::string_view>
{
    using SqlIsolationMode = Lightweight::SqlIsolationMode;
    auto format(SqlIsolationMode value, format_context& ctx) const -> format_context::iterator
    {
        using namespace std::string_view_literals;
        string_view name;
        switch (value)
        {
            case SqlIsolationMode::DriverDefault:
                name = "DriverDefault";
                break;
            case SqlIsolationMode::ReadUncommitted:
                name = "ReadUncommitted";
                break;
            case SqlIsolationMode::ReadCommitted:
                name = "ReadCommitted";
                break;
            case SqlIsolationMode::RepeatableRead:
                name = "RepeatableRead";
                break;
            case SqlIsolationMode::Serializable:
                name = "Serializable";
                break;
        }
        return std::formatter<string_view>::format(name, ctx);
    }
};
