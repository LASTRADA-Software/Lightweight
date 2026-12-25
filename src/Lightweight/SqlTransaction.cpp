// SPDX-License-Identifier: Apache-2.0

#include "Driver/Dispatch.hpp"
#include "SqlConnection.hpp"
#include "SqlConnectionData.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlStatement.hpp"
#include "SqlTransaction.hpp"
#include "TracyProfiler.hpp"

#include <cstdio>
#include <format>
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
    connection.SetTransactionIsolation(isolationMode);
    connection.RequireSuccess(Driver::SetAutoCommit(connection.MutableDriverHandle(), false), m_location);
    connection.WatchTransaction();
}

SqlTransaction::SqlTransaction(SqlTransaction&& other) noexcept:
    m_connection { other.m_connection },
    m_defaultMode { std::exchange(other.m_defaultMode, SqlTransactionMode::NONE) },
    m_isolationMode { other.m_isolationMode },
    m_open { std::exchange(other.m_open, false) },
    m_location { other.m_location },
    m_lastError { std::move(other.m_lastError) }
{
}

SqlTransaction& SqlTransaction::operator=(SqlTransaction&& other) noexcept
{
    if (this == &other)
        return *this;
    auto const endsOne = m_open && m_defaultMode != SqlTransactionMode::NONE;
    End();
    auto const sameConnection = m_connection == other.m_connection;
    m_connection = other.m_connection;
    m_defaultMode = std::exchange(other.m_defaultMode, SqlTransactionMode::NONE);
    m_isolationMode = other.m_isolationMode;
    m_open = std::exchange(other.m_open, false);
    m_location = other.m_location;
    m_lastError = std::move(other.m_lastError);

    // `tx = SqlTransaction { connection }` starts the new transaction before the old one ends, and ending that one
    // turned autocommit back on for both: the new one starts again.
    if (endsOne && sameConnection && m_open)
    {
        m_connection->SetTransactionIsolation(m_isolationMode);
        std::ignore = Check(Driver::SetAutoCommit(m_connection->MutableDriverHandle(), false), m_location);
    }
    return *this;
}

SqlTransaction::~SqlTransaction() noexcept
{
    End();
}

void SqlTransaction::End() noexcept
{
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
    return rolledBack;
}

// Commit the transaction
bool SqlTransaction::TryCommit() noexcept
{
    ZoneScopedN("SqlTransaction::TryCommit");
    m_lastError.reset();

    // The server ended the transaction by itself, with everything done in it; what ran afterwards ran in another one.
    // Committing that one would report work as stored that is gone.
    if (m_connection->m_data && m_connection->m_data->transactionLostBy)
    {
        m_lastError = m_connection->m_data->transactionLostBy;
        if (m_defaultMode == SqlTransactionMode::COMMIT)
            m_defaultMode = SqlTransactionMode::ROLLBACK;
        return false;
    }

    if (!Check(Driver::Commit(m_connection->MutableDriverHandle()), std::source_location::current()))
    {
        // The transaction stays with the caller, to retry the commit or roll back. Should it do
        // neither, the destructor rolls back instead of trying the failed commit again.
        if (m_defaultMode == SqlTransactionMode::COMMIT)
            m_defaultMode = SqlTransactionMode::ROLLBACK;
        return false;
    }

    if (!RestoreAutoCommit())
        return false;

    m_defaultMode = SqlTransactionMode::NONE;
    m_open = false;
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
