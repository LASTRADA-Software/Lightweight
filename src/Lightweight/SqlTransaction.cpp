// SPDX-License-Identifier: Apache-2.0

#include "Driver/Dispatch.hpp"
#include "SqlConnection.hpp"
#include "SqlConnectionData.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlStatement.hpp"
#include "SqlTransaction.hpp"
#include "TracyProfiler.hpp"

#include <atomic>
#include <cstdio>
#include <exception>
#include <format>
#include <memory>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace Lightweight
{

namespace
{
    /// Checks the result of a transaction call through the driver's fault seam, without letting anything
    /// escape: the callers are noexcept, and an installed fault source is user code.
    Driver::CallOutcome CheckTransactionCall(SqlConnection const& connection,
                                             SqlResult result,
                                             std::source_location location) noexcept
    {
        try
        {
            return Driver::CheckResult(connection.DriverHandle(), result, location);
        }
        catch (...)
        {
            return Driver::CallOutcome { .succeeded = Succeeded(result), .injectedError = std::nullopt };
        }
    }

    /// Reads the diagnostic of the transaction call that just failed on @p connection - or takes the one a
    /// fault source injected - and reports it, without letting anything escape: building the diagnostic
    /// allocates and the installed logger is user code free to throw. Read before any other call on the
    /// connection, which would clear it - and the SQLite ODBC driver hands a record out only once.
    /// @return The diagnostic; empty only if it could not be built.
    std::optional<SqlErrorInfo> TakeTransactionError(Driver::CallOutcome const& outcome,
                                                     SqlConnection const& connection,
                                                     std::source_location location) noexcept
    {
        auto error = std::optional<SqlErrorInfo> {};
        try
        {
            error = outcome.EffectiveError([&connection] { return connection.LastError(); });
            SqlLogger::GetLogger().OnError(*error, location);
        }
        catch (...)
        {
            // The failure itself still reaches the caller through its return value; only the
            // report is lost, so leave a best-effort trace of that.
            std::fputs("SqlTransaction: reading or reporting a transaction error failed.\n", stderr);
        }
        return error;
    }

    /// @return @p what, followed by the driver's diagnostic when there is one.
    std::string FailureMessage(std::string_view what, std::optional<SqlErrorInfo> const& error)
    {
        if (!error)
            return std::string { what };
        return std::format("{}: {}", what, *error);
    }

    /// A name no other savepoint has.
    std::string NextSavepointName()
    {
        static auto counter = std::atomic<std::uint64_t> { 0 };
        return std::format("lightweight_{}", ++counter);
    }
} // namespace

SqlTransaction::SqlTransaction(SqlConnection& connection,
                               SqlTransactionMode defaultMode,
                               SqlIsolationMode isolationMode,
                               std::source_location location):
    m_connection { &connection },
    m_defaultMode { defaultMode },
    m_isolationMode { isolationMode },
    m_open { true }, // When the constructor throws, nothing ends the transaction that has not begun.
    m_location { location }
{
    auto const* const data = connection.m_data;
    if (data && !data->openTransaction.expired() && data->openTransactionSession == connection.SessionId()
        && connection.TransactionActive())
    {
        m_outermost = data->openTransaction;
        m_savepoint = NextSavepointName();
        RunSavepoint(SqlSavepointAction::Set);
        return;
    }
    connection.RequireSuccess(Begin(), m_location);
}

SqlResult SqlTransaction::Begin()
{
    m_connection->SetTransactionIsolation(m_isolationMode);
    auto const result = Driver::SetAutoCommit(m_connection->MutableDriverHandle(), false);
    if (!Succeeded(result))
        return result; // the diagnostic is on the handle
    RegisterAsOutermost();
    m_connection->WatchTransaction();
    return result;
}

void SqlTransaction::RegisterAsOutermost()
{
    m_savepoint.clear();
    m_outermost.reset();
    if (!m_connection->m_data)
        return;
    m_openToken = std::make_shared<char>();
    m_connection->m_data->openTransaction = m_openToken;
    m_connection->m_data->openTransactionSession = m_connection->SessionId();
}

void SqlTransaction::RunSavepoint(SqlSavepointAction action)
{
    // Not QueryFormatter(): a server type without a formatter (MySQL, an unrecognised one) has none.
    auto const* const formatter = SqlQueryFormatter::Get(m_connection->ServerType());
    for (auto const& statement: formatter ? formatter->SavepointStatements(action, m_savepoint)
                                          : SqlQueryFormatter::StandardSavepointStatements(action, m_savepoint))
        std::ignore = SqlStatement { *m_connection }.ExecuteDirect(statement, m_location);
}

bool SqlTransaction::EndNested(SqlSavepointAction action) noexcept
{
    auto const isRollback = action == SqlSavepointAction::Rollback;
    try
    {
        auto const isLost = m_connection->m_data && m_connection->m_data->transactionLostBy.has_value();
        if (m_outermost.expired())
            m_lastError = SqlErrorInfo { .nativeErrorCode = 0,
                                         .sqlState = "25000",
                                         .message = "the transaction this one was started in has ended" };
        else if (isLost && !isRollback)
            m_lastError = m_connection->m_data->transactionLostBy;
        else if (!isLost) // otherwise the server has rolled everything back, the savepoint included
            RunSavepoint(action);
    }
    catch (SqlException const& error)
    {
        m_lastError = error.info(); // reported to the logger where it was thrown
    }
    catch (std::exception const& error)
    {
        try
        {
            m_lastError = SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "HY000", .message = error.what() };
        }
        catch (...)
        {
            return false;
        }
    }
    if (m_lastError)
        return false;
    m_defaultMode = SqlTransactionMode::NONE;
    m_open = false;
    return true;
}

void SqlTransaction::Restart() noexcept
{
    try
    {
        if (IsNested() && !m_outermost.expired())
            RunSavepoint(SqlSavepointAction::Set);
        else
            std::ignore = Check(Begin(), m_location);
    }
    catch (std::exception const& error)
    {
        detail::ReportToLogger([&](SqlLogger& logger) {
            logger.OnWarning(std::format("Starting a transaction anew failed: {}", error.what()));
        });
    }
}

SqlTransaction::SqlTransaction(SqlTransaction&& other) noexcept:
    m_connection { other.m_connection },
    m_defaultMode { std::exchange(other.m_defaultMode, SqlTransactionMode::NONE) },
    m_isolationMode { other.m_isolationMode },
    m_open { std::exchange(other.m_open, false) },
    m_location { other.m_location },
    m_lastError { std::move(other.m_lastError) },
    m_openToken { std::move(other.m_openToken) },
    m_outermost { std::move(other.m_outermost) },
    m_savepoint { std::exchange(other.m_savepoint, {}) }
{
}

SqlTransaction& SqlTransaction::operator=(SqlTransaction&& other) noexcept
{
    if (this == &other)
        return *this;
    auto const endsOne = m_open && m_defaultMode != SqlTransactionMode::NONE;
    End();
    m_openToken.reset();
    auto const sameConnection = m_connection == other.m_connection;
    m_connection = other.m_connection;
    m_defaultMode = std::exchange(other.m_defaultMode, SqlTransactionMode::NONE);
    m_isolationMode = other.m_isolationMode;
    m_open = std::exchange(other.m_open, false);
    m_location = other.m_location;
    m_lastError = std::move(other.m_lastError);
    m_openToken = std::move(other.m_openToken);
    m_outermost = std::move(other.m_outermost);
    m_savepoint = std::exchange(other.m_savepoint, {});

    // `tx = SqlTransaction { connection }` starts the new transaction before the old one ends, as a savepoint of it, and
    // ending the old one ended that as well: the new one starts again. An old one in NONE mode stays open, and the new
    // one takes it over.
    if (sameConnection && m_open && (endsOne || (IsNested() && m_outermost.expired())))
        Restart();
    return *this;
}

SqlTransaction::~SqlTransaction() noexcept
{
    End();
}

void SqlTransaction::End() noexcept
{
    // It ended with the transaction it belongs to, whose connection may be gone as well.
    if (IsNested() && m_outermost.expired())
        return;
    switch (m_defaultMode)
    {
        case SqlTransactionMode::NONE:
            break;
        case SqlTransactionMode::COMMIT:
            // A commit that fails leaves the transaction open and autocommit off, which would hand
            // the next user of the connection - e.g. the next borrower from a pool - a transaction it
            // never started. Rolling back ends it either way.
            if (!TryCommit())
                TryRollback();
            break;
        case SqlTransactionMode::ROLLBACK:
            TryRollback();
            break;
    }
}

bool SqlTransaction::TryRollback() noexcept
{
    ZoneScopedN("SqlTransaction::TryRollback");
    m_lastError.reset();

    // The caller wants the work discarded: should this rollback fail, the destructor must not commit it.
    if (m_defaultMode == SqlTransactionMode::COMMIT)
        m_defaultMode = SqlTransactionMode::ROLLBACK;

    if (IsNested())
        return EndNested(SqlSavepointAction::Rollback);

    auto const rolledBack = Check(Driver::Rollback(m_connection->MutableDriverHandle()), std::source_location::current());

    // A failed rollback usually means that the database already ended the transaction on its own
    // (SQLite, after an INSERT OR ROLLBACK hit its constraint), while the driver still believes it
    // open and refuses to end it. Unless the driver is brought back in line, autocommit stays off:
    // turning it on would commit whatever transaction the driver might still hold. The connection then
    // stays in manual-commit mode - TransactionActive() tells, and a pool discards such a connection.
    if (!rolledBack && !ResyncEndedTransaction())
        return false;

    if (!RestoreAutoCommit())
        return false;

    m_defaultMode = SqlTransactionMode::NONE;
    m_open = false;
    m_openToken.reset();
    return rolledBack;
}

// The transaction stays with the caller, to retry the commit or roll back. Should it do neither, the destructor rolls
// back instead of trying the failed commit again.
bool SqlTransaction::FailCommit() noexcept
{
    if (m_defaultMode == SqlTransactionMode::COMMIT)
        m_defaultMode = SqlTransactionMode::ROLLBACK;
    return false;
}

// Commit the transaction
bool SqlTransaction::TryCommit() noexcept
{
    ZoneScopedN("SqlTransaction::TryCommit");
    m_lastError.reset();

    if (IsNested())
        return EndNested(SqlSavepointAction::Release) || FailCommit();

    // The server will answer the commit by rolling back, which the driver does not report.
    if (m_connection->TransactionAborted())
    {
        m_lastError = m_connection->m_data->failedInTransaction;
        return FailCommit();
    }

    // The server ended the transaction by itself, with everything done in it; what ran afterwards ran in another one.
    // Committing that one would report work as stored that is gone.
    if (m_connection->m_data && m_connection->m_data->transactionLostBy)
    {
        m_lastError = m_connection->m_data->transactionLostBy;
        return FailCommit();
    }

    if (!Check(Driver::Commit(m_connection->MutableDriverHandle()), std::source_location::current()))
        return FailCommit();

    if (!RestoreAutoCommit())
        return false;

    m_defaultMode = SqlTransactionMode::NONE;
    m_open = false;
    m_openToken.reset();
    return true;
}

bool SqlTransaction::Check(SqlResult result, std::source_location location) noexcept
{
    auto const outcome = CheckTransactionCall(*m_connection, result, location);
    if (outcome)
        return true;

    // The first failure of a commit or rollback is the one worth naming.
    auto error = TakeTransactionError(outcome, *m_connection, m_location);
    if (!m_lastError)
        m_lastError = std::move(error);
    return false;
}

bool SqlTransaction::RestoreAutoCommit() noexcept
{
    if (!Check(Driver::SetAutoCommit(m_connection->MutableDriverHandle(), true), std::source_location::current()))
        return false;
    m_connection->RestoreIsolation();
    m_connection->WatchTransaction();
    return true;
}

bool SqlTransaction::ResyncEndedTransaction() noexcept
{
    try
    {
        // Not QueryFormatter(): a server type without a formatter (MySQL, an unrecognised one) has none.
        auto const statement = SqlQueryFormatter::ResyncEndedTransactionStatementFor(m_connection->ServerType());
        if (statement.empty())
            return false;
        auto stmt = SqlStatement { *m_connection };
        (void) stmt.ExecuteDirect(statement);
    }
    catch (...)
    {
        // The database refused to open a transaction - so one may well still be open - or the
        // connection is gone: either way the driver cannot be brought back in line.
        return false;
    }
    return Succeeded(Driver::Rollback(m_connection->MutableDriverHandle()));
}

void SqlTransaction::Rollback()
{
    if (!TryRollback())
        throw SqlTransactionException(FailureMessage("Failed to rollback the transaction", m_lastError));
}

void SqlTransaction::Commit()
{
    if (!TryCommit())
        throw SqlTransactionException(FailureMessage("Failed to commit the transaction", m_lastError));
}

} // namespace Lightweight
