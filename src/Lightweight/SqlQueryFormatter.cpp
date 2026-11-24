// SPDX-License-Identifier: Apache-2.0

#include "QueryFormatter/PostgreSqlFormatter.hpp"
#include "QueryFormatter/SQLiteFormatter.hpp"
#include "QueryFormatter/SqlServerFormatter.hpp"
#include "SqlAdvisoryLock.hpp"
#include "SqlConnection.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlStatement.hpp"

#include <reflection-cpp/reflection.hpp>

using namespace std::string_view_literals;

namespace Lightweight
{

std::string SqlQueryFormatter::QuoteIdentifier(std::string_view name)
{
    return std::format(R"("{}")", DoubleQuoteCharacter(name, '"'));
}

std::string SqlQueryFormatter::IndexName(std::string_view schema, std::string_view table, std::string_view column)
{
    if (schema.empty())
        return std::format("{}_{}_index", table, column);
    return std::format("{}_{}_{}_index", schema, table, column);
}

std::string SqlQueryFormatter::QuoteBracketIdentifier(std::string_view name)
{
    return std::format("[{}]", DoubleQuoteCharacter(name, ']'));
}

namespace
{
    /// The length of the quoted identifier that starts @p text - `"..."` with inner double quotes doubled, or
    /// `[...]` as @p brackets reads it - or 0 when none does or it is not closed.
    /// @param text The text.
    /// @param brackets How the dialect reads a bracketed name.
    /// @return The number of characters of the quoted identifier, its quotes included.
    [[nodiscard]] std::size_t QuotedIdentifierLength(std::string_view text, BracketIdentifiers brackets) noexcept
    {
        auto const bracketed = text.starts_with('[') && brackets != BracketIdentifiers::None;
        if (!text.starts_with('"') && !bracketed)
            return 0;
        auto const close = bracketed ? ']' : '"';
        auto const doubling = !bracketed || brackets == BracketIdentifiers::DoubledClosingBracket;
        // Up to the closing character that is not doubled (where doubling escapes it).
        auto position = std::size_t { 1 };
        while (position < text.size())
        {
            if (text[position] != close)
                ++position;
            else if (doubling && position + 1 < text.size() && text[position + 1] == close)
                position += 2;
            else
                return position + 1;
        }
        return 0;
    }

    /// Reads @p text as one or more quoted identifiers joined by dots (see QuotedIdentifierLength()), and
    /// nothing else.
    ///
    /// The chain comes back as written, except that on a dialect that ends `[...]` at the first `]` (SQLite)
    /// each bracketed part is written as the same name in double quotes: the database reads both alike, but
    /// the SQLite ODBC driver's own scan of the statement does not read `[...]` as quoted, and rewrote a
    /// `{...}` it found in a bracketed name.
    /// @param text The text.
    /// @param brackets How the dialect reads a bracketed name.
    /// @return The chain as it goes into a statement, or none when @p text is no such chain.
    [[nodiscard]] std::optional<std::string> QuotedIdentifierChain(std::string_view text, BracketIdentifiers brackets)
    {
        auto chain = std::string {};
        while (true)
        {
            auto const length = QuotedIdentifierLength(text, brackets);
            if (length == 0)
                return std::nullopt;
            auto const part = text.substr(0, length);
            if (part.starts_with('[') && brackets == BracketIdentifiers::UpToFirstClosingBracket)
                chain += SqlQueryFormatter::QuoteIdentifier(part.substr(1, part.size() - 2));
            else
                chain += part;
            text.remove_prefix(length);
            if (text.empty())
                return chain;
            if (text.front() != '.' || text.size() == 1)
                return std::nullopt;
            chain += '.';
            text.remove_prefix(1);
        }
    }
} // namespace

std::string SqlQueryFormatter::FormatTableReference(std::string_view table, BracketIdentifiers brackets)
{
    if (auto chain = QuotedIdentifierChain(table, brackets))
        return std::move(*chain);
    return QuoteIdentifier(table);
}

std::string SqlQueryFormatter::FormatTableName(std::string_view schema, std::string_view table)
{
    if (schema.empty())
        return QuoteIdentifier(table);
    return std::format("{}.{}", QuoteIdentifier(schema), QuoteIdentifier(table));
}

std::string SqlQueryFormatter::DoubleQuoteCharacter(std::string_view text, char quote)
{
    std::string result;
    result.reserve(text.size());
    for (char const character: text)
    {
        result.push_back(character);
        if (character == quote)
            result.push_back(quote);
    }
    return result;
}

SqlQueryFormatter const& SqlQueryFormatter::Sqlite()
{
    static SQLiteQueryFormatter const formatter {};
    return formatter;
}

SqlQueryFormatter const& SqlQueryFormatter::SqlServer()
{
    static SqlServerQueryFormatter const formatter {};
    return formatter;
}

SqlQueryFormatter const& SqlQueryFormatter::PostgrSQL()
{
    static PostgreSqlFormatter const formatter {};
    return formatter;
}

bool detail::ConvertsNarrowIntegerCTypes(SqlServerType serverType) noexcept
{
    auto const* formatter = SqlQueryFormatter::Get(serverType);
    return formatter == nullptr || formatter->ConvertsNarrowIntegerCTypes();
}

bool detail::BooleanTrueMayBeMinusOne(SqlServerType serverType) noexcept
{
    auto const* formatter = SqlQueryFormatter::Get(serverType);
    return formatter != nullptr && formatter->BooleanTrueMayBeMinusOne();
}

bool detail::ReportsUnconvertibleCellsAsNull(SqlServerType serverType) noexcept
{
    auto const* formatter = SqlQueryFormatter::Get(serverType);
    return formatter != nullptr && formatter->ReportsUnconvertibleCellsAsNull();
}

SqlQueryFormatter const* SqlQueryFormatter::Get(SqlServerType serverType) noexcept
{
    static std::array<SqlQueryFormatter const*, 5> const formatters = {
        nullptr, &SqlQueryFormatter::SqlServer(), &SqlQueryFormatter::PostgrSQL(), &SqlQueryFormatter::Sqlite(),
        nullptr, // MySQL
    };
    return formatters[static_cast<size_t>(serverType)];
}

namespace
{

    /// Internal table name for SQLite's lock-table implementation. Exposed
    /// to tooling (e.g. `dbtool hard-reset`) via
    /// `SqlAdvisoryLockHandler::BookkeepingTableNames()` so the table is
    /// recognised as infrastructure rather than mistaken for user data.
    constexpr std::string_view kSqliteLockTableName = "_lightweight_locks";

    /// SQLite advisory-lock implementation: maintain a `_lightweight_locks`
    /// table whose `lock_name` column has a UNIQUE / PRIMARY KEY constraint.
    /// Acquiring is an `INSERT`; a duplicate insert throws and is mapped to a
    /// `Timeout`. `PRAGMA busy_timeout` ensures the insert blocks (up to
    /// `timeout`) when the database file is held by another connection.
    class SqliteAdvisoryLockHandler final: public SqlAdvisoryLockHandler
    {
      public:
        [[nodiscard]] std::expected<void, SqlLockError> TryAcquire(SqlConnection& connection,
                                                                   std::string_view lockName,
                                                                   std::chrono::milliseconds timeout) const override
        {
            try
            {
                auto stmt = SqlStatement { connection };

                [[maybe_unused]] auto busyCursor =
                    stmt.ExecuteDirect(std::format("PRAGMA busy_timeout = {};", timeout.count()));

                [[maybe_unused]] auto createCursor =
                    stmt.ExecuteDirect(std::format(R"(CREATE TABLE IF NOT EXISTS "{}" ()"
                                                   R"("lock_name" VARCHAR(255) PRIMARY KEY, )"
                                                   R"("acquired_at" TEXT DEFAULT CURRENT_TIMESTAMP);)",
                                                   kSqliteLockTableName));

                [[maybe_unused]] auto insertCursor =
                    stmt.ExecuteDirect(std::format(R"(INSERT INTO "{}" ("lock_name") VALUES ({});)",
                                                   kSqliteLockTableName,
                                                   SqlQueryFormatter::Sqlite().StringLiteral(lockName)));
                return {};
            }
            catch (SqlException const& ex)
            {
                // Duplicate-key collision is the SQLite signal for "lock is held".
                // We can't always tell from SQLSTATE whether it was a busy_timeout
                // or a constraint violation, so we report `Timeout` in either case
                // (both mean "couldn't acquire within budget").
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::Timeout,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message = std::format("SqlScopedLock: SQLite database is locked, "
                                           "could not acquire lock '{}' within {} ms",
                                           lockName,
                                           timeout.count()),
                    .info = ex.info(),
                });
            }
        }

        [[nodiscard]] std::expected<void, SqlLockError> Release(SqlConnection& connection,
                                                                std::string_view lockName) const override
        {
            try
            {
                auto stmt = SqlStatement { connection };
                [[maybe_unused]] auto deleteCursor =
                    stmt.ExecuteDirect(std::format(R"(DELETE FROM "{}" WHERE "lock_name" = {};)",
                                                   kSqliteLockTableName,
                                                   SqlQueryFormatter::Sqlite().StringLiteral(lockName)));
                return {};
            }
            catch (SqlException const& ex)
            {
                // Idempotent-Release contract: "lock that's already gone" is success.
                // After `dbtool hard-reset` drops `_lightweight_locks`, the holder
                // process's destructor still tries to release. The table is gone,
                // which means the lock is gone too — exactly the case the contract
                // says must be a no-op.
                if (ex.info().message.contains("no such table"))
                    return {};
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = {},
                    .message = std::format("SqlScopedLock: SQLite release of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }

        [[nodiscard]] std::vector<std::string_view> BookkeepingTableNames() const noexcept override
        {
            return { kSqliteLockTableName };
        }
    };

    /// SQL Server advisory-lock implementation: `sp_getapplock` /
    /// `sp_releaseapplock` with `@LockOwner=N'Session'`. The acquire stored
    /// procedure returns a result code:
    ///   0   granted synchronously
    ///   1   granted after waiting
    ///  -1   timeout
    ///  -2   request cancelled
    ///  -3   deadlock victim
    /// -999  parameter validation / call error
    /// We map each negative code to a distinct `SqlLockFailureReason` so
    /// callers can decide whether to retry, escalate, or surface to a human.
    class SqlServerAdvisoryLockHandler final: public SqlAdvisoryLockHandler
    {
      public:
        [[nodiscard]] std::expected<void, SqlLockError> TryAcquire(SqlConnection& connection,
                                                                   std::string_view lockName,
                                                                   std::chrono::milliseconds timeout) const override
        {
            // SET NOCOUNT ON suppresses the per-statement row-count "DONE"
            // tokens that would otherwise surface as additional result sets
            // on top of the SELECT @result we actually consume. Combined with
            // SqlStatement::CloseCursor draining via SQLMoreResults, this
            // guarantees no pending token survives the lock acquire. The
            // session's own NOCOUNT setting is restored before the batch ends,
            // since a SET in an ad-hoc batch would otherwise outlive it.
            auto const sql = std::format("DECLARE @nocount INT = @@OPTIONS & 512; "
                                         "SET NOCOUNT ON; "
                                         "DECLARE @result INT; "
                                         "DECLARE @resource NVARCHAR(255) = {}; "
                                         "EXEC @result = sp_getapplock @Resource = @resource, @LockMode = N'Exclusive', "
                                         "@LockTimeout = {}, @LockOwner = N'Session'; "
                                         "IF @nocount = 0 SET NOCOUNT OFF; "
                                         "SELECT @result;",
                                         SqlQueryFormatter::SqlServer().StringLiteral(lockName),
                                         timeout.count());

            try
            {
                auto stmt = SqlStatement { connection };
                auto cursor = stmt.ExecuteDirect(sql);

                if (!cursor.FetchRow())
                    return std::unexpected(SqlLockError {
                        .reason = SqlLockFailureReason::DriverError,
                        .lockName = std::string { lockName },
                        .timeout = timeout,
                        .message = std::format("SqlScopedLock: sp_getapplock returned no result row for '{}'", lockName),
                        .info = std::nullopt,
                    });

                auto const result = cursor.GetColumn<int>(1);
                if (result >= 0)
                    return {};

                auto const reason = [&]() -> SqlLockFailureReason {
                    switch (result)
                    {
                        case -1:
                            return SqlLockFailureReason::Timeout;
                        case -2:
                            return SqlLockFailureReason::Cancelled;
                        case -3:
                            return SqlLockFailureReason::Deadlock;
                        case -999:
                            return SqlLockFailureReason::ParameterError;
                        default:
                            return SqlLockFailureReason::DriverError;
                    }
                }();
                auto const reasonText = [&]() -> std::string_view {
                    switch (reason)
                    {
                        case SqlLockFailureReason::Timeout:
                            return "timeout";
                        case SqlLockFailureReason::Cancelled:
                            return "cancelled";
                        case SqlLockFailureReason::Deadlock:
                            return "deadlock victim";
                        case SqlLockFailureReason::ParameterError:
                            return "parameter error";
                        default:
                            return "driver error";
                    }
                }();
                return std::unexpected(SqlLockError {
                    .reason = reason,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message =
                        std::format("SqlScopedLock: sp_getapplock '{}' failed ({}, code {})", lockName, reasonText, result),
                    .info = std::nullopt,
                });
            }
            catch (SqlException const& ex)
            {
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message =
                        std::format("SqlScopedLock: SQL Server acquire of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }

        [[nodiscard]] std::expected<void, SqlLockError> Release(SqlConnection& connection,
                                                                std::string_view lockName) const override
        {
            try
            {
                auto stmt = SqlStatement { connection };
                // SET NOCOUNT ON, restored afterwards — see TryAcquire above.
                // sp_releaseapplock's return-status result set is never fetched
                // here; relying on CloseCursor's SQLMoreResults drain to keep
                // the connection clean.
                [[maybe_unused]] auto releaseCursor =
                    stmt.ExecuteDirect(std::format("DECLARE @nocount INT = @@OPTIONS & 512; SET NOCOUNT ON; "
                                                   "DECLARE @resource NVARCHAR(255) = {}; "
                                                   "EXEC sp_releaseapplock @Resource = @resource, @LockOwner = N'Session'; "
                                                   "IF @nocount = 0 SET NOCOUNT OFF;",
                                                   SqlQueryFormatter::SqlServer().StringLiteral(lockName)));
                return {};
            }
            catch (SqlException const& ex)
            {
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = {},
                    .message =
                        std::format("SqlScopedLock: SQL Server release of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }
    };

    /// PostgreSQL advisory-lock implementation: `pg_advisory_lock` keyed by
    /// the 64-bit hash of the lock name, preceded by `SET lock_timeout` so a
    /// contended lock fails instead of blocking forever. The timeout signal
    /// is SQLSTATE `55P03` (`lock_not_available`); anything else surfaces as
    /// `DriverError`.
    class PostgreSqlAdvisoryLockHandler final: public SqlAdvisoryLockHandler
    {
      public:
        [[nodiscard]] std::expected<void, SqlLockError> TryAcquire(SqlConnection& connection,
                                                                   std::string_view lockName,
                                                                   std::chrono::milliseconds timeout) const override
        {
            auto stmt = SqlStatement { connection };

            // SET lock_timeout: bound the wait. A separate try/catch so a setup failure
            // surfaces as DriverError and not Timeout.
            try
            {
                [[maybe_unused]] auto timeoutCursor =
                    stmt.ExecuteDirect(std::format("SET lock_timeout = '{} ms';", timeout.count()));
            }
            catch (SqlException const& ex)
            {
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message = std::format("SqlScopedLock: PostgreSQL SET lock_timeout failed: {}", ex.info().message),
                    .info = ex.info(),
                });
            }

            try
            {
                [[maybe_unused]] auto lockCursor =
                    stmt.ExecuteDirect(std::format("SELECT pg_advisory_lock(hashtext({})::bigint);",
                                                   SqlQueryFormatter::PostgrSQL().StringLiteral(lockName)));
                return {};
            }
            catch (SqlException const& ex)
            {
                // Postgres signals a `lock_timeout` expiry with SQLSTATE 55P03
                // ("lock_not_available"). Anything else (driver disconnected, syntax
                // error, etc.) is a real driver error.
                auto const reason =
                    (ex.info().sqlState == "55P03") ? SqlLockFailureReason::Timeout : SqlLockFailureReason::DriverError;
                return std::unexpected(SqlLockError {
                    .reason = reason,
                    .lockName = std::string { lockName },
                    .timeout = timeout,
                    .message =
                        (reason == SqlLockFailureReason::Timeout)
                            ? std::format(
                                  "SqlScopedLock: PostgreSQL lock '{}' timed out after {} ms", lockName, timeout.count())
                            : std::format(
                                  "SqlScopedLock: PostgreSQL acquire of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }

        [[nodiscard]] std::expected<void, SqlLockError> Release(SqlConnection& connection,
                                                                std::string_view lockName) const override
        {
            try
            {
                auto stmt = SqlStatement { connection };
                [[maybe_unused]] auto unlockCursor =
                    stmt.ExecuteDirect(std::format("SELECT pg_advisory_unlock(hashtext({})::bigint);",
                                                   SqlQueryFormatter::PostgrSQL().StringLiteral(lockName)));
                return {};
            }
            catch (SqlException const& ex)
            {
                return std::unexpected(SqlLockError {
                    .reason = SqlLockFailureReason::DriverError,
                    .lockName = std::string { lockName },
                    .timeout = {},
                    .message =
                        std::format("SqlScopedLock: PostgreSQL release of '{}' failed: {}", lockName, ex.info().message),
                    .info = ex.info(),
                });
            }
        }
    };

} // namespace

SqlAdvisoryLockHandler const& SqliteAdvisoryLockOps()
{
    static SqliteAdvisoryLockHandler const handler {};
    return handler;
}

SqlAdvisoryLockHandler const& SqlServerAdvisoryLockOps()
{
    static SqlServerAdvisoryLockHandler const handler {};
    return handler;
}

SqlAdvisoryLockHandler const& PostgreSqlAdvisoryLockOps()
{
    static PostgreSqlAdvisoryLockHandler const handler {};
    return handler;
}

} // namespace Lightweight
