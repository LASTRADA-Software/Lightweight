// SPDX-License-Identifier: Apache-2.0

#include "../../DataBinder/Core.hpp"
#include "../../SqlLogger.hpp"
#include "../../SqlServerType.hpp"
#include "../../SqliteDeclaredTypes.hpp"
#include "Diagnostics.hpp"
#include "State.hpp"
#include "Statement.hpp"

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <sqlite3.h>

namespace Lightweight::Driver::Sqlite3
{

namespace
{

    /// The SQLSTATE of a fetch or a column read without a current row or result set.
    constexpr std::string_view InvalidCursorState = "24000";

    /// The SQLSTATE of a column outside the result set.
    constexpr std::string_view InvalidColumnState = "07009";

    /// The SQLSTATE of an operation that needs a prepared statement on one that has none.
    constexpr std::string_view FunctionSequenceState = "HY010";

    /// The message of a statement executed with a parameter that has no value since its bindings were released;
    /// the argument is the first such parameter.
    constexpr auto UnboundParametersMessage =
        std::string_view { "parameters are not bound (parameter {} has no value): bind every parameter before Execute()" };

    /// What an empty text or blob is bound to: SQLite turns a null pointer into SQL NULL, so an empty value
    /// needs a pointer, and one that lives forever can be referenced by every statement.
    constexpr char EmptyValue[1] = {};

    /// SQLite's destructor argument that makes it reference bound bytes rather than copy them (SQLITE_STATIC is
    /// a null destructor; spelled without its macro's cast).
    constexpr ::sqlite3_destructor_type ReferenceBoundBytes = nullptr;

    /// Records a failure the driver itself diagnosed. @return @c Error.
    SqlResult FailWith(StatementState& state, std::string_view sqlState, std::string_view message) noexcept
    {
        KeepError(state.lastError, [&] {
            return SqlErrorInfo {
                .nativeErrorCode = 0,
                .sqlState = std::string { sqlState },
                .message = std::string { message },
            };
        });
        return SqlResult::Error;
    }

    /// Records the failure of the SQLite call that just failed on @p database, read at once: the connection-wide
    /// last error is replaced by the next call of any statement of the connection. @return @c Error.
    SqlResult FailWithDatabaseError(StatementState& state, ::sqlite3* database) noexcept
    {
        KeepError(state.lastError, [database] { return ErrorInfoOf(database); });
        return SqlResult::Error;
    }

    /// Tells whether @p state's connection has an open database.
    [[nodiscard]] bool IsOpen(StatementState const& state) noexcept
    {
        return state.connection && state.connection->database;
    }

    /// Records that @p state's connection is closed (orphaned) or not open yet. @return @c Error.
    SqlResult FailNotOpen(StatementState& state) noexcept
    {
        return FailWith(
            state, ConnectionNotOpenState, state.connection ? "the connection is not open" : "the connection is closed");
    }

    /// The state of @p stmt when its connection is open; otherwise null, with @c 08003 recorded.
    [[nodiscard]] StatementState* UsableState(Statement const& stmt) noexcept
    {
        auto* const state = stmt.state;
        if (!state)
            return nullptr;
        if (IsOpen(*state)) [[likely]]
            return state;
        std::ignore = FailNotOpen(*state);
        return nullptr;
    }

    /// Records why an operation needing a prepared statement found none: @c 08003 when the connection is not
    /// open, else @p sqlState with @p message. @return @c Error.
    SqlResult FailWithoutNative(Statement const& stmt, std::string_view sqlState, std::string_view message) noexcept
    {
        auto* const state = stmt.state;
        if (!state)
            return SqlResult::Error;
        if (!IsOpen(*state))
            return FailNotOpen(*state);
        return FailWith(*state, sqlState, message);
    }

    /// Resets a statement that was stepped, so that it can be bound and stepped again; bindings stay.
    void ResetIfStepped(StatementState& state) noexcept
    {
        if (state.phase == StatementPhase::Idle)
            return;
        // Returns the error of the last step, which was reported when it happened.
        sqlite3_reset(state.native);
        state.phase = StatementPhase::Idle;
    }

    /// Finalizes the prepared statement and forgets everything that belonged to it (not the readers).
    void FinalizeNative(StatementState& state) noexcept
    {
        sqlite3_finalize(std::exchange(state.native, nullptr));
        state.columnCount = 0;
        state.parameterCount = 0;
        state.phase = StatementPhase::Idle;
        state.readOnly = true;
        state.boundParameters.clear();
        state.boundParameterCount = 0;
        state.rowsAffected = 0;
    }

    /// Forgets which parameters are bound (after SQLite's bindings were cleared); keeps the storage.
    void ForgetBoundParameters(StatementState& state) noexcept
    {
        std::ranges::fill(state.boundParameters, false);
        state.boundParameterCount = 0;
    }

    /// Fails with @c 07002 unless every parameter has been bound since the bindings were last cleared.
    /// @return @c Success, or @c Error naming the first unbound parameter.
    [[nodiscard]] SqlResult RequireAllParametersBound(StatementState& state) noexcept
    {
        if (state.boundParameterCount == state.parameterCount) [[likely]]
            return SqlResult::Success;
        auto const unbound = std::ranges::find(state.boundParameters, false);
        auto const parameter = std::ranges::distance(state.boundParameters.begin(), unbound) + 1;
        KeepError(state.lastError, [parameter] {
            return SqlErrorInfo {
                .nativeErrorCode = 0,
                .sqlState = "07002",
                .message = std::format(UnboundParametersMessage, parameter),
            };
        });
        return SqlResult::Error;
    }

    /// The number of result columns of @p native.
    [[nodiscard]] int ColumnCountOf(::sqlite3_stmt* native) noexcept
    {
        return sqlite3_column_count(native);
    }

    /// The most parameters or result columns a statement may have: the concept reports both counts as
    /// @c std::int16_t. SQLite caps result columns below it, but a build may allow up to 250000 parameters.
    constexpr int MaxReportableCount = std::numeric_limits<std::int16_t>::max();

    /// What a bind function returns when the driver could not allocate the copy of a value; SQLite's result codes
    /// are never negative.
    constexpr int CopyAllocationFailed = -1;

    /// Records the change count of a statement that just completed: SQLite's @c sqlite3_changes64 when the
    /// connection's total change count moved since @ref StatementState::totalChangesAtExecute, else 0 — @c
    /// sqlite3_changes64 keeps the count of the last completed INSERT/UPDATE/DELETE, which a DDL, transaction
    /// control, PRAGMA or SELECT executed after it does not replace.
    /// A read-only statement always records 0: the total can also move because another statement of the
    /// connection wrote while this one's cursor was open.
    void RecordRowsAffected(StatementState& state) noexcept
    {
        auto* const database = state.connection->database;
        state.rowsAffected = !state.readOnly && sqlite3_total_changes64(database) != state.totalChangesAtExecute
                                 ? sqlite3_changes64(database)
                                 : 0;
    }

    /// Runs a statement without result columns to completion, then resets it; its bindings stay for the next
    /// execution, as an ODBC driver keeps them.
    /// @param stepResult What the first step returned.
    /// @return @c Success, or @c Error with the failure captured.
    SqlResult CompleteWithoutResultColumns(StatementState& state, int stepResult) noexcept
    {
        while (stepResult == SQLITE_ROW)
            stepResult = sqlite3_step(state.native);

        auto result = SqlResult::Success;
        if (stepResult == SQLITE_DONE)
            RecordRowsAffected(state);
        else
            result = FailWithDatabaseError(state, state.connection->database);

        sqlite3_reset(state.native);
        state.phase = StatementPhase::Idle;
        return result;
    }

    /// Binds through @p bind (called as `bind(native, index)`, returning SQLite's result code) and counts the
    /// bind call; a statement that was stepped is reset first (SQLite binds only to a reset statement).
    template <typename Bind>
    SqlResult BindWith(Statement& stmt, SqlColumnIndex parameter, Bind const& bind) noexcept
    {
        auto* const state = stmt.state;
        if (!state || !state->native) [[unlikely]]
            return FailWithoutNative(stmt, FunctionSequenceState, "no statement is prepared");
        ResetIfStepped(*state);
        if (auto const result = bind(state->native, static_cast<int>(parameter)); result != SQLITE_OK) [[unlikely]]
        {
            // A failed bind leaves an already bound index unbound: SQLite releases the old value before its own
            // bind fails (too big, out of memory). The driver's copy allocation (HY001) fails before SQLite is
            // called, so the old value is still bound there; the flag is cleared all the same, out of caution, so
            // that Execute refuses rather than run with a value the caller believes replaced.
            if (parameter >= 1 && std::cmp_less_equal(parameter, state->boundParameters.size()))
            {
                auto&& bound = state->boundParameters[parameter - 1U];
                if (bound)
                {
                    bound = false;
                    --state->boundParameterCount;
                }
            }
            // The driver's own allocation failure is not on the connection: its last error is unrelated.
            if (result == CopyAllocationFailed)
                return FailWith(*state, "HY001", "memory allocation error: copying a bound value");
            return FailWithDatabaseError(*state, state->connection->database);
        }
        // SQLite accepted the index, so it is within 1..parameterCount; binding it again counts once.
        auto&& bound = state->boundParameters[parameter - 1U];
        if (!bound)
        {
            bound = true;
            ++state->boundParameterCount;
        }
        return SqlResult::Success;
    }

    /// Binds @p size bytes at @p data through @p bind (called as `bind(native, index, bytes, size, destructor)`).
    ///
    /// The one place that decides whether bound bytes are referenced or copied: a statement without result
    /// columns references them (they must live as long as the binding is executed: until the parameter is bound
    /// again, the parameters are reset or the statement is prepared again, as an ODBC driver reads a bound buffer
    /// at every execution); a statement with result columns, whose rows are computed while the caller's value may
    /// be gone, gets a copy that SQLite frees. An empty value is bound to @ref EmptyValue, never to a null pointer (which
    /// SQLite binds as NULL).
    template <typename Bind>
    SqlResult BindBytes(
        Statement& stmt, SqlColumnIndex parameter, void const* data, std::size_t size, Bind const& bind) noexcept
    {
        return BindWith(stmt, parameter, [&](::sqlite3_stmt* native, int index) {
            if (size == 0)
                return bind(native, index, static_cast<void const*>(EmptyValue), std::size_t { 0 }, ReferenceBoundBytes);
            if (stmt.state->columnCount == 0)
                return bind(native, index, data, size, ReferenceBoundBytes);
            auto* const copy = sqlite3_malloc64(size);
            if (!copy)
                return CopyAllocationFailed;
            std::memcpy(copy, data, size);
            // SQLite calls the destructor on failure too, so the copy never leaks.
            return bind(native, index, static_cast<void const*>(copy), size, &sqlite3_free);
        });
    }

    /// Checks that @p column of @p stmt can be read in the current row and reads it through @p read (called as
    /// `read(native, index)`), handling SQL NULL. @return As the @c Read* functions document.
    template <typename Read>
    SqlResult ReadWith(Statement& stmt, SqlColumnIndex column, SqlIndicator* indicator, Read const& read) noexcept
    {
        auto* const state = stmt.state;
        if (!state || !state->native) [[unlikely]]
            return FailWithoutNative(stmt, InvalidCursorState, "there is no current row");
        if (state->phase != StatementPhase::Fetching) [[unlikely]]
            return FailWith(*state, InvalidCursorState, "there is no current row");
        if (column == 0 || std::cmp_greater(column, state->columnCount)) [[unlikely]]
            return FailWith(*state, InvalidColumnState, "column index out of range");

        auto const index = static_cast<int>(column) - 1;
        if (sqlite3_column_type(state->native, index) == SQLITE_NULL)
        {
            if (!indicator) [[unlikely]]
                return FailWith(*state, "22002", "indicator variable required but not supplied");
            *indicator = SqlNullData;
            return SqlResult::Success;
        }
        return read(*state, index);
    }

    /// Reads a text or blob value whose pointer @p fetch returns (called as `fetch(native, index)`) and whose byte
    /// length @p length then returns, into @p out as @p View; a null pointer is an empty value unless SQLite ran
    /// out of memory.
    template <typename View, typename Fetch, typename Length>
    SqlResult ReadBytes(Statement& stmt,
                        SqlColumnIndex column,
                        View& out,
                        SqlIndicator* indicator,
                        Fetch const& fetch,
                        Length const& length) noexcept
    {
        return ReadWith(stmt, column, indicator, [&](StatementState& state, int index) {
            // The pointer first, then the length: SQLite computes the length of the converted value.
            void const* const bytes = fetch(state.native, index);
            auto const byteCount = length(state.native, index);
            if (!bytes && sqlite3_errcode(state.connection->database) == SQLITE_NOMEM) [[unlikely]]
                return FailWithDatabaseError(state, state.connection->database);
            using Element = View::value_type;
            auto const elementCount = static_cast<std::size_t>(byteCount) / sizeof(Element);
            out = bytes ? View { static_cast<Element const*>(bytes), elementCount } : View {};
            if (indicator)
                *indicator = static_cast<SqlIndicator>(byteCount);
            return SqlResult::Success;
        });
    }

    /// The binder callback the readers of @c RegisterOutputColumn hand to @c GetColumn: it names the native
    /// SQLite driver and refers to no statement. Only its const members are reachable: @c GetColumn takes it
    /// const, and it is handed to nothing else. The non-const members exist because the interface declares them;
    /// they are unreachable and do nothing.
    class OutputReaderCallbackImpl final: public SqlDataBinderCallback
    {
      public:
        void PlanPostExecuteCallback(std::function<void()>&& callback) override
        {
            [[maybe_unused]] auto const released = std::move(callback); // unreachable; released unrun
        }

        void PlanPostProcessOutputColumn(std::function<void()>&& callback) override
        {
            [[maybe_unused]] auto const released = std::move(callback); // unreachable; released unrun
        }

        void PlanPreFetchOutputColumn(SqlOutputColumnPreFetch const& /*step*/) override {}

        SqlIndicator* ProvideInputIndicator() override
        {
            return nullptr;
        }

        SqlIndicator* ProvideInputIndicators(std::size_t /*rowCount*/) override
        {
            return nullptr;
        }

        std::byte* ProvideBatchStagingBuffer(std::size_t /*byteCount*/) override
        {
            return nullptr;
        }

        [[nodiscard]] SqlServerType ServerType() const noexcept override
        {
            return SqlServerType::SQLITE;
        }

        [[nodiscard]] std::string const& DriverName() const noexcept override
        {
            return _driverName;
        }

        // The ODBC bound-column mechanics: a staging the driver writes into between fetches, converted afterwards
        // (bool, a staged integer). A native reader converts the stored value itself on every row, so nothing is
        // staged; the binders' native overloads never ask.
        [[nodiscard]] SqlOutputColumnStaging* ProvideOutputColumnStaging(SqlColumnIndex /*column*/) override
        {
            return nullptr;
        }

        // ODBC SQL type codes, which the native binders do not read: they read the value's storage class and the
        // declared type (ColumnStorageClass, ColumnType).
        [[nodiscard]] std::optional<std::int16_t> DescribeResultColumnType(SqlColumnIndex /*column*/) const noexcept override
        {
            return std::nullopt;
        }

        // The native binders store the true value of every integer type (the ODBC SQLite driver does not convert
        // SQL_C_STINYINT and SQL_C_ULONG over their range); nothing is staged here either way.
        [[nodiscard]] bool ConvertsNarrowIntegerCTypes() const noexcept override
        {
            return true;
        }

        // SQLite reports a boolean true as 1; the native bool reader takes 0 and 1 only.
        [[nodiscard]] bool BooleanTrueMayBeMinusOne() const noexcept override
        {
            return false;
        }

      private:
        std::string _driverName { NativeDriverName };
    };

    /// Runs the reader @p bound of @p column on the current row. A reader may throw (a binder running out of memory,
    /// a user's composing binder refusing a value): the exception is caught here and kept as the statement's failure
    /// (a @c SqlException's own diagnostics, @c HY001 for @c std::bad_alloc, @c HY000 with the message of any other
    /// exception, as @c SqlStatement reports a throwing binder callback on the ODBC path), so that @c Fetch reports it as @c
    /// Error and no exception crosses the noexcept dispatch above it.
    /// @return What the reader returned, or @c Error when it threw.
    [[nodiscard]] SqlResult RunReader(Statement& stmt, BoundColumn const& bound, SqlColumnIndex column) noexcept
    {
        auto& state = *stmt.state;
        try
        {
            return bound.reader(stmt, column, bound.target, bound.indicator);
        }
        catch (SqlException const& error)
        {
            KeepError(state.lastError, [&error] { return error.info(); });
        }
        catch (std::bad_alloc const&)
        {
            return FailWith(state, "HY001", "memory allocation error: reading a bound column");
        }
        catch (std::exception const& error)
        {
            KeepError(state.lastError, [&error] {
                return SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "HY000", .message = error.what() };
            });
        }
        catch (...)
        {
            return FailWith(state, "HY000", "reading a bound column failed: its reader threw");
        }
        return SqlResult::Error;
    }

    /// The message of a text holding more than one statement handed to @c Prepare.
    constexpr std::string_view PrepareTakesOneStatementMessage = "Prepare() takes one statement";

    /// The message of a text SQLite stopped parsing at a NUL character with text left after it.
    constexpr std::string_view NulInTextMessage = "the SQL text holds a NUL character";

    /// Prepares the first statement of @p text into @p state, finalizing what it held, and caches its counts.
    /// Empty statements (blanks, comments, bare semicolons) are skipped: SQLite prepares them to no statement.
    /// @param rest Receives the text after the prepared statement (after the whole text when none was found).
    /// @return @c Success, with @ref StatementState::native null when the text holds no statement; or @c Error.
    SqlResult PrepareFirst(StatementState& state, std::string_view text, std::string_view& rest) noexcept
    {
        FinalizeNative(state);
        state.lastError.reset();
        auto* const database = state.connection->database;
        rest = text;
        while (!state.native)
        {
            // SQLite takes a null text as misuse; an empty view may carry a null pointer.
            auto const* const begin = rest.empty() ? EmptyValue : rest.data();
            ::sqlite3_stmt* prepared {};
            char const* tail {};
            if (sqlite3_prepare_v3(database, begin, static_cast<int>(rest.size()), 0, &prepared, &tail) != SQLITE_OK)
                return FailWithDatabaseError(state, database); // SQLite leaves no statement behind on failure.
            state.native = prepared;                           // Owned by the state from here on, see ConnectionState.
            auto const consumed = static_cast<std::size_t>(tail - begin);
            // SQLite consumes everything but a NUL, where it stops: the text after it would be dropped silently.
            if (consumed == 0 && !rest.empty())
            {
                FinalizeNative(state);
                return FailWith(state, "42000", NulInTextMessage);
            }
            rest.remove_prefix(std::min(consumed, rest.size()));
            if (rest.empty())
                break;
        }
        if (!state.native)
            return SqlResult::Success;

        state.columnCount = ColumnCountOf(state.native);
        state.parameterCount = sqlite3_bind_parameter_count(state.native);
        if (state.columnCount > MaxReportableCount || state.parameterCount > MaxReportableCount)
        {
            FinalizeNative(state);
            KeepError(state.lastError, [] {
                return SqlErrorInfo {
                    .nativeErrorCode = 0,
                    .sqlState = "HY000",
                    .message = std::format("the SQLite3 driver supports at most {} parameters and {} result columns "
                                           "per statement",
                                           MaxReportableCount,
                                           MaxReportableCount),
                };
            });
            return SqlResult::Error;
        }
        state.readOnly = sqlite3_stmt_readonly(state.native) != 0;
        try
        {
            // Sized once here, so binding and executing never allocate for it.
            state.boundParameters.assign(static_cast<std::size_t>(state.parameterCount), false);
        }
        catch (std::bad_alloc const&)
        {
            FinalizeNative(state);
            return FailWith(state, "HY001", "memory allocation error: preparing a statement");
        }
        return SqlResult::Success;
    }

    /// What the text after the one statement of @c Prepare holds.
    enum class TextAfterStatement : std::uint8_t
    {
        /// Only blanks, comments and semicolons.
        Nothing,
        /// A further statement, or something that fails to prepare.
        Statement,
        /// A NUL character, where SQLite stops parsing.
        Nul,
    };

    /// Tells what @p text holds: a statement when it prepares to one or fails to prepare, a NUL when SQLite stops
    /// at one. Each probe is finalized at once, before anything can return.
    [[nodiscard]] TextAfterStatement InspectTextAfterStatement(::sqlite3* database, std::string_view text) noexcept
    {
        while (!text.empty())
        {
            ::sqlite3_stmt* probe {};
            char const* tail {};
            auto const result = sqlite3_prepare_v3(database, text.data(), static_cast<int>(text.size()), 0, &probe, &tail);
            auto const found = probe != nullptr;
            sqlite3_finalize(probe);
            if (result != SQLITE_OK || found)
                return TextAfterStatement::Statement;
            auto const consumed = static_cast<std::size_t>(tail - text.data());
            if (consumed == 0)
                return TextAfterStatement::Nul;
            text.remove_prefix(std::min(consumed, text.size()));
        }
        return TextAfterStatement::Nothing;
    }

    /// Runs the statements of @p text in order, one prepared statement at a time in @ref StatementState::native.
    ///
    /// A statement without result columns runs to completion; the first with result columns becomes the current
    /// result set, and the text after it is kept as @ref StatementState::pendingTail. A failing statement stops
    /// the text. The change count is that of the last statement that completed (@p rowsAffected before the
    /// first), until the current result set completes itself.
    ///
    /// @param rowsAffected The change count of the last statement completed before @p text.
    /// @return @c Success when a result set became current; @c NoData when the text ran to its end; @c Error.
    SqlResult RunStatements(Statement& stmt, std::string_view text, std::int64_t rowsAffected) noexcept
    {
        auto& state = *stmt.state;
        while (true)
        {
            auto rest = std::string_view {};
            if (auto const prepared = PrepareFirst(state, text, rest); !Succeeded(prepared))
            {
                state.rowsAffected = rowsAffected; // A failed text reports its last completed statement.
                return prepared;
            }
            if (!state.native)
            {
                state.rowsAffected = rowsAffected;
                return SqlResult::NoData;
            }
            if (auto const executed = Execute(stmt); !Succeeded(executed))
            {
                state.rowsAffected = rowsAffected;
                return executed;
            }
            if (state.phase == StatementPhase::Idle)
            {
                // No result columns: completed inside Execute. The last statement of the text stays prepared.
                rowsAffected = state.rowsAffected;
                if (rest.empty())
                    return SqlResult::NoData;
                text = rest;
                continue;
            }
            if (state.phase == StatementPhase::PendingRow)
                state.rowsAffected = rowsAffected; // Not completed yet: the count stays the last completed one.
            try
            {
                state.pendingTail.assign(rest);
            }
            catch (std::bad_alloc const&)
            {
                FinalizeNative(state);
                return FailWith(state, "HY001", "memory allocation error: keeping the rest of the statement text");
            }
            return SqlResult::Success;
        }
    }

    /// Runs the pending tail of @p stmt to its end or its first failing statement, as @c DiscardResults does; the
    /// failure is dropped and the statement keeps the last error it had before. An orphaned statement has no tail
    /// (orphaning dropped it), so this never reaches SQLite for one.
    void RunPendingTail(Statement& stmt) noexcept
    {
        auto& state = *stmt.state;
        if (state.pendingTail.empty())
            return;
        auto savedError = std::exchange(state.lastError, std::nullopt);
        while (MoreResults(stmt) == SqlResult::Success)
        {
            // Each further result set is discarded unread.
        }
        state.lastError = std::move(savedError);
    }

    /// Runs the pending tail of a statement that is being freed, as @c DiscardResults does, so that freeing a
    /// statement whose multi-statement text is not exhausted (a cursor kept open, a prepared-statement cache hit
    /// replacing the handle) does not drop the rest of the text unrun. @c Free returns nothing, so the failure of a
    /// statement of the tail is reported to the @c SqlLogger (@c OnError with its diagnostics), and the statements
    /// after it do not run. Nothing for an orphaned statement (its tail was dropped when its connection closed).
    void RunPendingTailBeforeFree(Statement& stmt) noexcept
    {
        auto* const state = stmt.state;
        if (!state || state->pendingTail.empty() || !IsOpen(*state))
            return;
        CloseCursor(stmt);
        auto result = MoreResults(stmt);
        while (result == SqlResult::Success)
            result = MoreResults(stmt);
        if (result != SqlResult::Error)
            return;
        try
        {
            SqlLogger::GetLogger().OnError(Diagnose(stmt));
        }
        catch (...)
        {
            return; // a logger that throws cannot be reported to
        }
    }

} // namespace

// {{{ The statement half of the SqlDriver concept

SqlResult Allocate(Connection const& connection, Statement& stmt) noexcept
{
    if (!connection.state)
        return SqlResult::Error;

    auto* state = stmt.state;
    if (state)
    {
        // Only a direct driver call reaches this (Driver::AllocateStatement always passes an empty struct). Reused,
        // but indistinguishable from a new state: no readers into an earlier scope's targets, no error, no
        // bindings, no row.
        sqlite3_finalize(std::exchange(state->native, nullptr));
        DetachStatement(*state);
        *state = StatementState {};
    }
    else
    {
        try
        {
            // The unique_ptr owns the new state until release() hands it over, which cannot throw.
            state = std::make_unique<StatementState>().release();
        }
        catch (std::bad_alloc const&)
        {
            return SqlResult::Error;
        }
    }

    AttachStatement(*connection.state, *state);
    stmt.state = state;
    return SqlResult::Success;
}

void Free(Statement& stmt) noexcept
{
    RunPendingTailBeforeFree(stmt);
    // Re-adopted, so the state is destroyed however this function is left.
    auto const state = std::unique_ptr<StatementState> { std::exchange(stmt.state, nullptr) };
    if (!state)
        return;
    sqlite3_finalize(std::exchange(state->native, nullptr));
    DetachStatement(*state);
}

void Abandon(Statement& stmt) noexcept
{
    // Never touches the connection: the statement's session ended, so the rest of a text it still holds (a state still
    // attached to the database of a moved-from SqlConnection, say) is dropped unrun, not run on whoever owns it now.
    if (stmt.state)
        stmt.state->pendingTail.clear();
    Free(stmt);
}

SqlResult Prepare(Statement& stmt, std::string_view query, bool /*wideQueryText*/)
{
    auto* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;

    RunPendingTail(stmt);
    FinalizeNative(*state);
    state->lastError.reset();

    if (std::cmp_greater(query.size(), INT_MAX))
        return FailWith(*state, "HY090", "the query text is too long");

    auto rest = std::string_view {};
    if (auto const prepared = PrepareFirst(*state, query, rest); !Succeeded(prepared))
        return prepared;

    // A prepared statement has one parameter set: a further statement in the text is refused, not run.
    if (!state->native)
        return SqlResult::Success;
    switch (InspectTextAfterStatement(state->connection->database, rest))
    {
        case TextAfterStatement::Nothing:
            break;
        case TextAfterStatement::Statement:
            FinalizeNative(*state);
            return FailWith(*state, "42000", PrepareTakesOneStatementMessage);
        case TextAfterStatement::Nul:
            FinalizeNative(*state);
            return FailWith(*state, "42000", NulInTextMessage);
    }
    return SqlResult::Success;
}

SqlResult Execute(Statement& stmt) noexcept
{
    auto* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;
    if (!state->native)
        return FailWith(*state, FunctionSequenceState, "no statement is prepared");

    state->lastError.reset();
    ResetIfStepped(*state);
    state->rowsAffected = 0;
    state->totalChangesAtExecute = sqlite3_total_changes64(state->connection->database);

    // Every statement, as on ODBC: an unbound parameter is an error, never a silent NULL. The bindings and their
    // flags stay across executions, as on ODBC, so binding once suffices and a parameter can be bound again alone.
    if (auto const bound = RequireAllParametersBound(*state); !Succeeded(bound))
        return bound;

    // Decided before stepping, as the bindings were: by the result columns of the statement as prepared.
    if (state->columnCount == 0)
        return CompleteWithoutResultColumns(*state, sqlite3_step(state->native));

    switch (sqlite3_step(state->native))
    {
        case SQLITE_ROW:
            state->phase = StatementPhase::PendingRow;
            break;
        case SQLITE_DONE:
            state->phase = StatementPhase::Done;
            RecordRowsAffected(*state);
            break;
        default: {
            auto const result = FailWithDatabaseError(*state, state->connection->database);
            sqlite3_reset(state->native);
            state->phase = StatementPhase::Idle;
            return result;
        }
    }
    // SQLite re-prepares a statement whose schema changed on its first step; its columns may have changed with it.
    state->columnCount = ColumnCountOf(state->native);
    return SqlResult::Success;
}

SqlResult ExecuteDirect(Statement& stmt, std::string_view query, bool /*wideQueryText*/)
{
    auto* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;

    RunPendingTail(stmt);
    FinalizeNative(*state);
    state->lastError.reset();

    if (std::cmp_greater(query.size(), INT_MAX))
        return FailWith(*state, "HY090", "the query text is too long");
    // SQLite stops parsing at a NUL; refused before anything runs, so that a text holding one runs none of it.
    if (query.contains('\0'))
        return FailWith(*state, "42000", NulInTextMessage);

    // A text that ran to its end (or held no statement) succeeded as well.
    auto const result = RunStatements(stmt, query, 0);
    return result == SqlResult::NoData ? SqlResult::Success : result;
}

SqlResult Fetch(Statement& stmt) noexcept
{
    auto* const state = stmt.state;
    if (!state || !state->native) [[unlikely]]
        return FailWithoutNative(stmt, InvalidCursorState, "there is no result set");

    switch (state->phase)
    {
        case StatementPhase::PendingRow:
            state->lastError.reset();
            state->phase = StatementPhase::Fetching;
            break;
        case StatementPhase::Fetching:
            state->lastError.reset();
            switch (sqlite3_step(state->native))
            {
                case SQLITE_ROW:
                    break;
                case SQLITE_DONE:
                    state->phase = StatementPhase::Done;
                    RecordRowsAffected(*state);
                    return SqlResult::NoData;
                default:
                    state->phase = StatementPhase::Done;
                    return FailWithDatabaseError(*state, state->connection->database);
            }
            break;
        case StatementPhase::Done:
            return SqlResult::NoData;
        case StatementPhase::Idle:
            return FailWith(*state,
                            InvalidCursorState,
                            state->columnCount == 0 ? "the statement has no result set"
                                                    : "the statement has not been executed");
    }

    // The readers in column order. An entry is copied before its reader runs and the size is checked on every
    // turn, so a reader that registers readers cannot make this loop read freed memory.
    for (auto const index: std::views::iota(std::size_t { 0 }, state->boundColumns.size()))
    {
        if (index >= state->boundColumns.size())
            break;
        auto const bound = state->boundColumns[index];
        if (!bound.reader)
            continue;
        if (auto const result = RunReader(stmt, bound, static_cast<SqlColumnIndex>(index + 1)); !Succeeded(result))
            return result;
    }
    return SqlResult::Success;
}

SqlResult MoreResults(Statement& stmt) noexcept
{
    auto* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;
    state->lastError.reset();
    if (state->pendingTail.empty())
    {
        if (state->native)
            ResetIfStepped(*state);
        return SqlResult::NoData;
    }
    // Moved out first: running it keeps the text after the next result set as the new tail.
    auto const tail = std::exchange(state->pendingTail, std::string {});
    return RunStatements(stmt, tail, state->rowsAffected);
}

void CloseCursor(Statement& stmt) noexcept
{
    if (stmt.state && stmt.state->native)
        ResetIfStepped(*stmt.state);
}

void DiscardResults(Statement& stmt) noexcept
{
    CloseCursor(stmt);
    if (stmt.state && IsOpen(*stmt.state))
        RunPendingTail(stmt);
}

SqlResult UnbindColumns(Statement& stmt) noexcept
{
    if (stmt.state)
        stmt.state->boundColumns.clear();
    return UsableState(stmt) ? SqlResult::Success : SqlResult::Error;
}

SqlResult ResetParameters(Statement& stmt) noexcept
{
    auto* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;
    if (state->native)
    {
        // A running statement may still use its bound values; it is reset before they are released.
        ResetIfStepped(*state);
        sqlite3_clear_bindings(state->native);
    }
    ForgetBoundParameters(*state);
    return SqlResult::Success;
}

void ResetParameterArrays(Statement& /*stmt*/) noexcept {}

SqlResult NumResultColumns(Statement const& stmt, std::int16_t& count) noexcept
{
    auto const* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;
    count = static_cast<std::int16_t>(state->columnCount); // Prepare refused anything wider.
    return SqlResult::Success;
}

SqlResult NumParameters(Statement const& stmt, std::int16_t& count) noexcept
{
    auto const* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;
    count = static_cast<std::int16_t>(state->parameterCount); // Prepare refused anything wider.
    return SqlResult::Success;
}

SqlResult NumRowsAffected(Statement const& stmt, std::ptrdiff_t& count) noexcept
{
    auto const* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;
    count = static_cast<std::ptrdiff_t>(state->rowsAffected);
    return SqlResult::Success;
}

std::expected<SqlResultColumnType, SqlErrorInfo> ColumnType(Statement const& stmt, SqlColumnIndex column)
{
    auto* const state = UsableState(stmt);
    if (!state)
        return std::unexpected { Diagnose(stmt) };
    if (column == 0 || std::cmp_greater(column, state->columnCount))
    {
        std::ignore = FailWith(*state, InvalidColumnState, "column index out of range");
        return std::unexpected { Diagnose(stmt) };
    }
    if (auto const declared = SqliteListedDeclaredType(ColumnDeclaredType(stmt, column)))
        return declared->type;
    return TypeOfStorageClass(ColumnStorageClass(stmt, column));
}

SqlResult SetQueryTimeout(Statement& stmt, std::chrono::seconds /*timeout*/) noexcept
{
    return UsableState(stmt) ? SqlResult::Success : SqlResult::Error;
}

SqlResult QueryTimeout(Statement const& stmt, std::chrono::seconds& timeout) noexcept
{
    if (!UsableState(stmt))
        return SqlResult::Error;
    timeout = std::chrono::seconds { 0 };
    return SqlResult::Success;
}

SqlErrorInfo Diagnose(Statement const& stmt)
{
    if (!stmt.state)
        return SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = std::string { ConnectionNotOpenState },
            .message = "the statement is not allocated",
        };
    if (stmt.state->lastError.has_value())
        return *stmt.state->lastError;
    return SqlErrorInfo {};
}

void RequireSuccess(Statement const& stmt, SqlResult result, std::source_location location)
{
    if (Succeeded(result))
        return;

    auto const errorInfo = Diagnose(stmt);
    switch (::Lightweight::Driver::ClassifyResult(result, errorInfo))
    {
        case SqlFailureAction::ThrowInvalidArgument:
            throw std::invalid_argument(
                std::format("SQL error: {} in {}:{}", errorInfo, location.file_name(), location.line()));
        case SqlFailureAction::ThrowSqlException:
            throw SqlException(errorInfo);
        case SqlFailureAction::None:
            break;
    }
}

// }}}

// {{{ Typed bind and read functions

SqlResult OpenCatalog(Statement const& stmt, SqlCatalogRequest const& /*request*/) noexcept
{
    auto* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;
    KeepError(state->lastError, [] { return NotSupportedByDriver(Driver::Id, "catalog access"); });
    return SqlResult::Error;
}

SqlResult DescribeColumn(Statement const& stmt, SqlColumnIndex column, SqlColumnDescription& description)
{
    auto const type = ColumnType(stmt, column);
    if (!type)
        return SqlResult::Error; // ColumnType kept the diagnostics
    description = SqlColumnDescription { .type = *type, .columnSize = 0 };
    return SqlResult::Success;
}

std::size_t DeclaredBoundColumnSize(Statement const& /*stmt*/,
                                    SqlColumnIndex /*column*/,
                                    SqlOutputColumnLength /*length*/) noexcept
{
    return ::Lightweight::detail::DefaultBoundColumnSize;
}

void ResetRowArrayAttributes(Statement& /*stmt*/) noexcept {}

SqlResult BindUtf16TextParameter(Statement& stmt,
                                 std::uint16_t parameter,
                                 char16_t* text,
                                 std::size_t /*columnSize*/,
                                 SqlIndicator& lengthIndicator) noexcept
{
    if (lengthIndicator < 0)
        return Fail(stmt, "HY090", "the byte length of a UTF-16 text parameter must not be negative");
    auto const length = static_cast<std::size_t>(lengthIndicator) / sizeof(char16_t);
    return BindText16(stmt, parameter, std::u16string_view { text, length });
}

SqlResult Fail(Statement& stmt, std::string_view sqlState, std::string_view message) noexcept
{
    if (!stmt.state)
        return SqlResult::Error;
    return FailWith(*stmt.state, sqlState, message);
}

SqlResult BindNull(Statement& stmt, SqlColumnIndex parameter) noexcept
{
    return BindWith(stmt, parameter, [](::sqlite3_stmt* native, int index) { return sqlite3_bind_null(native, index); });
}

SqlResult BindInt64(Statement& stmt, SqlColumnIndex parameter, std::int64_t value) noexcept
{
    return BindWith(stmt, parameter, [value](::sqlite3_stmt* native, int index) {
        return sqlite3_bind_int64(native, index, static_cast<sqlite3_int64>(value));
    });
}

SqlResult BindDouble(Statement& stmt, SqlColumnIndex parameter, double value) noexcept
{
    return BindWith(
        stmt, parameter, [value](::sqlite3_stmt* native, int index) { return sqlite3_bind_double(native, index, value); });
}

SqlResult BindText(Statement& stmt, SqlColumnIndex parameter, std::string_view utf8) noexcept
{
    return BindBytes(
        stmt,
        parameter,
        utf8.data(),
        utf8.size(),
        [](::sqlite3_stmt* native, int index, void const* bytes, std::size_t size, ::sqlite3_destructor_type destructor) {
            return sqlite3_bind_text64(native, index, static_cast<char const*>(bytes), size, destructor, SQLITE_UTF8);
        });
}

SqlResult BindText16(Statement& stmt, SqlColumnIndex parameter, std::u16string_view utf16) noexcept
{
    return BindBytes(
        stmt,
        parameter,
        utf16.data(),
        utf16.size() * sizeof(char16_t),
        [](::sqlite3_stmt* native, int index, void const* bytes, std::size_t size, ::sqlite3_destructor_type destructor) {
            // SQLITE_UTF16: native byte order.
            return sqlite3_bind_text64(native, index, static_cast<char const*>(bytes), size, destructor, SQLITE_UTF16);
        });
}

SqlResult BindBlob(Statement& stmt, SqlColumnIndex parameter, std::span<std::byte const> bytes) noexcept
{
    return BindBytes(
        stmt,
        parameter,
        bytes.data(),
        bytes.size(),
        [](::sqlite3_stmt* native, int index, void const* data, std::size_t size, ::sqlite3_destructor_type destructor) {
            return sqlite3_bind_blob64(native, index, data, size, destructor);
        });
}

SqlResult ReadInt64(Statement& stmt, SqlColumnIndex column, std::int64_t& value, SqlIndicator* indicator) noexcept
{
    return ReadWith(stmt, column, indicator, [&](StatementState& state, int index) {
        value = static_cast<std::int64_t>(sqlite3_column_int64(state.native, index));
        if (indicator)
            *indicator = static_cast<SqlIndicator>(sizeof(value));
        return SqlResult::Success;
    });
}

SqlResult ReadDouble(Statement& stmt, SqlColumnIndex column, double& value, SqlIndicator* indicator) noexcept
{
    return ReadWith(stmt, column, indicator, [&](StatementState& state, int index) {
        value = sqlite3_column_double(state.native, index);
        if (indicator)
            *indicator = static_cast<SqlIndicator>(sizeof(value));
        return SqlResult::Success;
    });
}

SqlResult ReadText(Statement& stmt, SqlColumnIndex column, std::string_view& utf8, SqlIndicator* indicator) noexcept
{
    return ReadBytes(
        stmt,
        column,
        utf8,
        indicator,
        [](::sqlite3_stmt* native, int index) { return static_cast<void const*>(sqlite3_column_text(native, index)); },
        [](::sqlite3_stmt* native, int index) { return sqlite3_column_bytes(native, index); });
}

SqlResult ReadText16(Statement& stmt, SqlColumnIndex column, std::u16string_view& utf16, SqlIndicator* indicator) noexcept
{
    return ReadBytes(
        stmt,
        column,
        utf16,
        indicator,
        [](::sqlite3_stmt* native, int index) { return sqlite3_column_text16(native, index); },
        [](::sqlite3_stmt* native, int index) { return sqlite3_column_bytes16(native, index); });
}

SqlResult ReadBlob(Statement& stmt,
                   SqlColumnIndex column,
                   std::span<std::byte const>& bytes,
                   SqlIndicator* indicator) noexcept
{
    return ReadBytes(
        stmt,
        column,
        bytes,
        indicator,
        [](::sqlite3_stmt* native, int index) { return sqlite3_column_blob(native, index); },
        [](::sqlite3_stmt* native, int index) { return sqlite3_column_bytes(native, index); });
}

StorageClass ColumnStorageClass(Statement const& stmt, SqlColumnIndex column) noexcept
{
    auto const* const state = stmt.state;
    if (!state || !state->native || column == 0 || std::cmp_greater(column, state->columnCount))
        return StorageClass::Null;
    if (state->phase != StatementPhase::PendingRow && state->phase != StatementPhase::Fetching)
        return StorageClass::Null;

    switch (sqlite3_column_type(state->native, static_cast<int>(column) - 1))
    {
        case SQLITE_INTEGER:
            return StorageClass::Integer;
        case SQLITE_FLOAT:
            return StorageClass::Float;
        case SQLITE_TEXT:
            return StorageClass::Text;
        case SQLITE_BLOB:
            return StorageClass::Blob;
        default:
            return StorageClass::Null;
    }
}

std::string_view ColumnDeclaredType(Statement const& stmt, SqlColumnIndex column) noexcept
{
    auto const* const state = stmt.state;
    if (!state || !state->native || column == 0 || std::cmp_greater(column, state->columnCount))
        return {};
    auto const* const declaredType = sqlite3_column_decltype(state->native, static_cast<int>(column) - 1);
    return declaredType ? std::string_view { declaredType } : std::string_view {};
}

SqlResult RegisterOutputReader(
    Statement& stmt, SqlColumnIndex column, OutputReader reader, void* target, SqlIndicator* indicator) noexcept
{
    auto* const state = UsableState(stmt);
    if (!state)
        return SqlResult::Error;
    if (column == 0)
        return FailWith(*state, InvalidColumnState, "column index out of range");

    auto& boundColumns = state->boundColumns;
    try
    {
        if (boundColumns.size() < column)
            boundColumns.resize(column);
    }
    catch (std::bad_alloc const&)
    {
        return FailWith(*state, "HY001", "out of memory registering an output column");
    }
    boundColumns[column - 1U] = BoundColumn { .reader = reader, .target = target, .indicator = indicator };
    return SqlResult::Success;
}

SqlDataBinderCallback const& OutputReaderCallback() noexcept
{
    static auto const callback = OutputReaderCallbackImpl {};
    return callback;
}

// }}}

std::string ExpandedSql(Statement const& stmt)
{
    if (!stmt.state || !stmt.state->native)
        return {};
    auto const expanded =
        std::unique_ptr<char, decltype(&sqlite3_free)> { sqlite3_expanded_sql(stmt.state->native), &sqlite3_free };
    return expanded ? std::string { expanded.get() } : std::string {};
}

::sqlite3_stmt* NativeHandle(Statement const& stmt) noexcept
{
    return stmt.state ? stmt.state->native : nullptr;
}

} // namespace Lightweight::Driver::Sqlite3
