// SPDX-License-Identifier: Apache-2.0

#include "../AsciiCase.hpp"
#include "../Driver/Odbc/Diagnostics.hpp"
#include "../SqlColumnText.hpp"
#include "../SqlErrorDetection.hpp"
#include "../SqlQueryFormatter.hpp"
#include "../SqlStatement.hpp"
#include "../SqlTransaction.hpp"
#include "../TracyProfiler.hpp"
#include "ArchiveAdaption.hpp"
#include "BatchManager.hpp"
#include "Common.hpp"
#include "MsgPackChunkFormats.hpp"
#include "Restore.hpp"
#include "Sha256.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace std::string_literals;

namespace Lightweight::SqlBackup::detail
{

namespace
{
    /// Switches SQL Server's IDENTITY_INSERT on for a table, and off again when it goes out of scope.
    class IdentityInsertScope
    {
      public:
        /// Switches IDENTITY_INSERT on for @p formattedTableName.
        /// @param connection The connection the inserts run on.
        /// @param formattedTableName The quoted, schema-qualified table name.
        IdentityInsertScope(SqlConnection& connection, std::string formattedTableName):
            _connection { connection },
            _table { std::move(formattedTableName) }
        {
            (void) SqlStatement { _connection }.ExecuteDirect(std::format("SET IDENTITY_INSERT {} ON", _table));
        }

        IdentityInsertScope(IdentityInsertScope const&) = delete;
        IdentityInsertScope(IdentityInsertScope&&) = delete;
        IdentityInsertScope& operator=(IdentityInsertScope const&) = delete;
        IdentityInsertScope& operator=(IdentityInsertScope&&) = delete;

        ~IdentityInsertScope()
        {
            try
            {
                (void) SqlStatement { _connection }.ExecuteDirect(std::format("SET IDENTITY_INSERT {} OFF", _table));
            }
            catch (...) // NOLINT(bugprone-empty-catch): a destructor must not throw
            {
                // A lingering IDENTITY_INSERT fails the next table's ON, which reports it.
            }
        }

      private:
        SqlConnection& _connection;
        std::string _table;
    };

    /// Applies the dialect's settings for a restore session of kind @p session to its (re)connected
    /// connection (see SqlQueryFormatter::RestoreSessionStatements()).
    /// @param connection The session's connection.
    /// @param session The kind of session.
    /// @param cacheSizeKB The page cache the session may use, in KiB; 0 for the database's default.
    void ApplyRestoreSessionSettings(SqlConnection& connection, RestoreSession session, std::size_t cacheSizeKB)
    {
        for (auto const& statement: connection.QueryFormatter().RestoreSessionStatements(session, cacheSizeKB))
            (void) SqlStatement { connection }.ExecuteDirect(statement);
    }

    /// Reads the next batch of @p reader into @p batch.
    /// @param reader The chunk reader.
    /// @param batch Receives the batch.
    /// @param columnCount The number of columns of the table.
    /// @return Whether a batch was read, or why the chunk's content cannot be read (it does not decode,
    ///         or its column count does not match the table's).
    std::expected<bool, std::string> ReadNextBatch(ChunkReader& reader, ColumnBatch& batch, std::size_t columnCount)
    {
        ZoneScopedN("Restore::ReadBatch");
        try
        {
            if (!reader.ReadBatch(batch))
                return false;
        }
        catch (std::exception const& e)
        {
            return std::unexpected(std::string { e.what() });
        }
        if (batch.rowCount > 0 && batch.columns.size() != columnCount)
            return std::unexpected(std::format(
                "Column count mismatch in backup data: expected {} columns, got {}", columnCount, batch.columns.size()));
        return true;
    }

    /// Returns the rows of @p status that the driver reported as `SQL_PARAM_ERROR` — and only those.
    /// @param status A parameter status array.
    /// @return The zero-based indices of the failed rows.
    std::vector<std::size_t> RowsWithParamError(std::span<SQLUSMALLINT const> status)
    {
        std::vector<std::size_t> rows;
        for (auto const row: std::views::iota(std::size_t { 0 }, status.size()))
            if (status[row] == SQL_PARAM_ERROR)
                rows.push_back(row);
        return rows;
    }

    /// Renders @p error as `"<sqlState> <message>"`, the form a table failure is reported in.
    /// @param error The error.
    /// @return The text.
    std::string DescribeError(SqlErrorInfo const& error)
    {
        return std::format("{} {}", error.sqlState, error.message);
    }

    /// Renders the terminal progress message of a table with failures.
    /// @param report The table's failures.
    /// @return `"<n> rows failed, <m> cells set to NULL"`, followed by the table failure and the
    ///         number of unreadable chunks, if any.
    std::string DescribeTableFailures(TableRestoreReport const& report)
    {
        auto message = report.FailureSummary();
        if (report.tableFailure)
            message += std::format(", table failed: {}", *report.tableFailure);
        if (report.unreadableChunks > 0)
            message += std::format(", {} unreadable", CountOf(report.unreadableChunks, "chunk", "chunks"));
        return message;
    }

    /// How an attempt at a chunk commits its rows.
    enum class ChunkInsertMode : std::uint8_t
    {
        /// The whole chunk is one transaction, committed after its last batch (and, where the dialect
        /// bounds bulk-load transactions, every RestoreSettings::maxRowsPerCommit rows). The first row
        /// the database rejects, or the first value that does not convert, rolls back the rows since
        /// the last commit and throws IsolationRequired. Nothing is reported, so a clean chunk costs
        /// one commit.
        SingleTransaction,
        /// Each batch commits on its own; failing rows are isolated and reported.
        IsolateFailures,
    };

    /// Thrown by a ChunkInsertMode::SingleTransaction attempt that met a row or value it cannot
    /// insert as is. The attempt's transaction is rolled back; the chunk is then replayed with
    /// ChunkInsertMode::IsolateFailures.
    struct IsolationRequired
    {
    };

    /// What one chunk's restore attempts share across retries.
    struct ChunkRestoreState
    {
        /// The leading rows of the chunk that are committed or reported; a retry skips them.
        std::size_t settledRows = 0;
        /// The leading rows of the chunk counted into the table's progress. Each attempt first
        /// brings it to `settledRows`, so that rows are counted once however often they are retried.
        std::size_t countedRows = 0;
        /// The leading rows of the chunk reported via ProgressManager::OnItemsProcessed(); unlike
        /// `countedRows` never taken back, so that a replayed row is reported once.
        std::size_t reportedItems = 0;
        /// How the next attempt commits; switches to IsolateFailures for good once a row failed.
        ChunkInsertMode mode = ChunkInsertMode::SingleTransaction;
        /// Whether a row of the chunk failed or a value of it was set to NULL.
        bool hadFailures = false;
    };

    /// What the inserts of one attempt at a chunk share.
    struct ChunkInsertTarget
    {
        /// The restore context.
        RestoreContext& ctx;
        /// The worker connection.
        SqlConnection& workerConn;
        /// The chunk.
        RestoreChunkInfo const& chunk;
        /// The retries consumed so far, for classifying insert errors.
        unsigned retryCount;
        /// Updated as rows settle and fail.
        ChunkRestoreState& state;
        /// The prepared INSERT.
        SqlStatement& stmt;
        /// The table's committed row count.
        std::atomic<std::uint64_t>& committedRows;
        /// The chunk transaction of a ChunkInsertMode::SingleTransaction attempt; empty otherwise.
        std::optional<SqlTransaction>& chunkTransaction;
        /// The settled rows after which a ChunkInsertMode::SingleTransaction attempt commits and
        /// begins a new chunk transaction; 0 commits only after the last batch.
        std::size_t rowsPerCommit;
        /// The parameter status array of the last batch.
        std::vector<SQLUSMALLINT> paramStatus;
    };

    /// Classifies a failed insert of @p target's chunk.
    /// @param target The chunk attempt.
    /// @param error The error.
    /// @return FailTable for a bind-class error, IsolateRows for any other error that is not about
    ///         the connection, Propagate otherwise.
    ::Lightweight::detail::FailureDisposition ClassifyInsertError(ChunkInsertTarget const& target, SqlErrorInfo const& error)
    {
        using ::Lightweight::detail::FailureDisposition;
        if (IsBindClassError(error))
            return FailureDisposition::FailTable;
        if (IsPermanentError(target.workerConn, error, target.retryCount, target.ctx.retrySettings))
            return FailureDisposition::IsolateRows;
        return FailureDisposition::Propagate;
    }

    /// Ends a ChunkInsertMode::SingleTransaction attempt that failed with @p error: a row-level error
    /// hands the chunk over to ChunkInsertMode::IsolateFailures, the others are thrown as there.
    /// @param target The chunk attempt.
    /// @param error The error.
    /// @throws IsolationRequired for a row-level error.
    /// @throws SqlException for an error that is not about the data.
    /// @throws TableRestoreFailure for an error that fails the table.
    [[noreturn]] void ThrowForSingleTransaction(ChunkInsertTarget const& target, SqlErrorInfo const& error)
    {
        switch (ClassifyInsertError(target, error))
        {
            case ::Lightweight::detail::FailureDisposition::Propagate:
                throw SqlException(SqlErrorInfo { error });
            case ::Lightweight::detail::FailureDisposition::FailTable:
                throw ::Lightweight::detail::TableRestoreFailure(error);
            case ::Lightweight::detail::FailureDisposition::IsolateRows:
                break;
        }
        throw IsolationRequired {};
    }

    /// Commits @p transaction, the chunk transaction of a ChunkInsertMode::SingleTransaction attempt
    /// whose rows up to @p settledRows are each inserted, and advances the resume watermark to them.
    /// A watermark already past @p settledRows (an earlier attempt committed further) stays where it is.
    /// @param target The chunk attempt.
    /// @param transaction The chunk transaction.
    /// @param settledRows The settled rows of the attempt's BatchManager.
    /// @throws as ThrowForSingleTransaction() if the commit fails.
    void CommitChunkTransaction(ChunkInsertTarget& target, SqlTransaction& transaction, std::size_t settledRows)
    {
        ZoneScopedN("Restore::Commit");
        if (!transaction.TryCommit())
            ThrowForSingleTransaction(target, transaction.LastError().value_or(SqlErrorInfo {}));
        if (settledRows <= target.state.settledRows)
            return;
        target.committedRows.fetch_add(settledRows - target.state.settledRows);
        target.state.settledRows = settledRows;
    }

    /// The hooks of a ChunkInsertMode::SingleTransaction attempt: every batch executes within the
    /// chunk transaction, and anything that would be reported throws IsolationRequired instead. Every
    /// `target.rowsPerCommit` settled rows, the chunk transaction is committed and a new one begun,
    /// so that a later failure rolls back only the rows after that commit.
    /// @param target The chunk attempt; must outlive the hooks.
    /// @return The hooks.
    ::Lightweight::detail::BatchManagerHooks SingleTransactionHooks(ChunkInsertTarget& target)
    {
        auto const throwIsolationRequired = [](auto&&...) {
            throw IsolationRequired {};
        };
        return ::Lightweight::detail::BatchManagerHooks {
            // The status array still tells a partial success (SQL_SUCCESS_WITH_INFO) from a full one.
            .tryInsert = [&target](std::span<SqlRawColumn const> slice,
                                   std::size_t rowCount) -> std::expected<void, ::Lightweight::detail::BatchInsertError> {
                ZoneScopedN("Restore::ExecuteBatch");
                ZoneValue(rowCount);
                target.paramStatus.resize(rowCount);
                auto processed = SQLULEN { 0 };
                try
                {
                    (void) target.stmt.ExecuteBatch(slice, rowCount, target.paramStatus, processed);
                }
                catch (SqlException const& e)
                {
                    ThrowForSingleTransaction(target, e.info());
                }
                return {};
            },
            .classify = {},
            .onRowFailed = throwIsolationRequired,
            .onCellNulled = throwIsolationRequired,
            .onSettled =
                [&target](std::size_t settledRows) {
                    // A retry skipping the rows an earlier attempt committed settles them again, in
                    // steps that may end before the watermark: those have nothing to commit.
                    if (!target.chunkTransaction || target.rowsPerCommit == 0 || settledRows <= target.state.settledRows
                        || settledRows - target.state.settledRows < target.rowsPerCommit)
                        return;
                    CommitChunkTransaction(target, *target.chunkTransaction, settledRows);
                    target.chunkTransaction.emplace(target.workerConn, SqlTransactionMode::ROLLBACK);
                },
        };
    }

    /// The hooks of a ChunkInsertMode::IsolateFailures attempt.
    /// @param target The chunk attempt; must outlive the hooks.
    /// @return The hooks.
    ::Lightweight::detail::BatchManagerHooks IsolatingHooks(ChunkInsertTarget& target)
    {
        // Without a trustworthy status array the failing rows of a batch are found by bisection.
        auto const trustsParamStatus = target.workerConn.QueryFormatter().ParameterStatusIdentifiesFailedRows();
        return ::Lightweight::detail::BatchManagerHooks {
            // Each batch is its own transaction: committed when every row went in, rolled back otherwise,
            // which leaves the connection ready for the next attempt (on PostgreSQL, out of 25P02).
            .tryInsert = [&target, trustsParamStatus](std::span<SqlRawColumn const> slice, std::size_t rowCount)
                -> std::expected<void, ::Lightweight::detail::BatchInsertError> {
                ZoneScopedN("Restore::ExecuteBatch");
                ZoneValue(rowCount);
                target.paramStatus.assign(rowCount, SQL_PARAM_UNUSED);
                auto processed = SQLULEN { 0 };
                try
                {
                    auto transaction = SqlTransaction { target.workerConn, SqlTransactionMode::ROLLBACK };
                    (void) target.stmt.ExecuteBatch(slice, rowCount, target.paramStatus, processed);
                    if (!transaction.TryCommit())
                        return std::unexpected(::Lightweight::detail::BatchInsertError {
                            .error = transaction.LastError().value_or(SqlErrorInfo {}),
                            .reportedFailedRows = {},
                        });
                    target.committedRows.fetch_add(rowCount);
                    return {};
                }
                catch (SqlException const& e)
                {
                    return std::unexpected(::Lightweight::detail::BatchInsertError {
                        .error = e.info(),
                        .reportedFailedRows =
                            trustsParamStatus ? RowsWithParamError(target.paramStatus) : std::vector<std::size_t> {},
                    });
                }
            },
            .classify = [&target](SqlErrorInfo const& error) { return ClassifyInsertError(target, error); },
            .onRowFailed =
                [&target](std::size_t rowInChunk,
                          std::string_view sqlState,
                          std::string_view message,
                          std::string const& sampleKey) {
                    target.state.hadFailures = true;
                    target.ctx.failureLog.RecordRowFailure(
                        target.chunk.tableName, target.chunk.chunkPath, rowInChunk, sqlState, message, sampleKey);
                },
            .onCellNulled =
                [&target](std::string_view column, std::string_view reason) {
                    target.state.hadFailures = true;
                    target.ctx.failureLog.RecordNulledCell(target.chunk.tableName, column, reason);
                },
            .onSettled =
                [&target](std::size_t settledRows) {
                    target.state.settledRows = std::max(target.state.settledRows, settledRows);
                },
        };
    }

    /// The columns of a table that a restore writes: all but those whose values the database gives itself.
    struct LoadedColumns
    {
        std::vector<SqlColumnDeclaration> columns;
        std::vector<bool> isVerbatim;
        /// Their quoted names, separated by commas.
        std::string fields;
        /// The indices of the other columns in the archive, the last one first.
        std::vector<std::size_t> others;

        /// @param table The table.
        /// @return Its columns to write.
        [[nodiscard]] static LoadedColumns Of(TableInfo const& table)
        {
            auto result = LoadedColumns {};
            for (auto const index: std::views::iota(std::size_t { 0 }, table.columns.size()))
            {
                auto const& column = table.columns[index];
                auto const* const binary = std::get_if<SqlColumnTypeDefinitions::VarBinary>(&column.type);
                if (binary != nullptr && binary->rowVersion)
                {
                    result.others.insert(result.others.begin(), index);
                    continue;
                }
                if (!result.columns.empty())
                    result.fields += ",";
                SqlQueryFormatter::AppendQuotedIdentifier(result.fields, column.name);
                result.columns.push_back(column);
                result.isVerbatim.push_back(index < table.isVerbatimColumn.size() && table.isVerbatimColumn[index]);
            }
            return result;
        }

        /// Takes the values of the other columns out of a batch of the archive.
        /// @param batch The batch.
        void EraseOthersFrom(ColumnBatch& batch) const
        {
            for (auto const index: others)
            {
                batch.columns.erase(batch.columns.begin() + static_cast<std::ptrdiff_t>(index));
                batch.nullIndicators.erase(batch.nullIndicators.begin() + static_cast<std::ptrdiff_t>(index));
            }
        }
    };

    /// Warns, once per column, about decimals that lose digits in a database that stores them as `double`.
    /// @param ctx The restore context.
    /// @param tableName The table.
    /// @param columns The columns of @p batch.
    /// @param batch The values.
    void WarnAboutRoundedDecimals(RestoreContext& ctx,
                                  std::string const& tableName,
                                  std::vector<SqlColumnDeclaration> const& columns,
                                  ColumnBatch const& batch)
    {
        for (auto const index: std::views::iota(std::size_t { 0 }, columns.size()))
        {
            auto const* const texts = std::get_if<std::vector<std::string>>(&batch.columns[index]);
            auto const* const decimal = std::get_if<SqlColumnTypeDefinitions::Decimal>(&columns[index].type);
            // A `double` holds every decimal of up to 15 digits; a precision of 0 is one without a limit.
            constexpr auto SafePrecision = 15;
            if (texts == nullptr || decimal == nullptr || (decimal->precision != 0 && decimal->precision <= SafePrecision))
                continue;
            auto const rounded =
                std::ranges::find_if_not(*texts, [](std::string const& text) { return SurvivesAsDouble(text); });
            if (rounded == texts->end() || !ctx.roundedColumns.Add(std::format("{}.{}", tableName, columns[index].name)))
                continue;
            detail::Warn(ctx.progress,
                         tableName,
                         std::format("Values of the column {} lose digits, as the database stores a "
                                     "decimal as a floating-point number: the first is {}",
                                     QuotedName(columns[index].name),
                                     EscapedName(*rounded)));
        }
    }

    /// Warns, once per column, about values that the database stores as NULL because it has no NaN.
    /// @param ctx The restore context.
    /// @param tableName The table.
    /// @param columns The columns of @p batch.
    /// @param batch The values.
    void WarnAboutNotANumber(RestoreContext& ctx,
                             std::string const& tableName,
                             std::vector<SqlColumnDeclaration> const& columns,
                             ColumnBatch const& batch)
    {
        for (auto const index: std::views::iota(std::size_t { 0 }, columns.size()))
        {
            auto const* const numbers = std::get_if<std::vector<double>>(&batch.columns[index]);
            if (numbers == nullptr || std::ranges::none_of(*numbers, [](double number) { return std::isnan(number); })
                || !ctx.notANumberColumns.Add(std::format("{}.{}", tableName, columns[index].name)))
                continue;
            detail::Warn(ctx.progress,
                         tableName,
                         std::format("Values of the column {} are NaN, which the database stores as NULL",
                                     QuotedName(columns[index].name)));
        }
    }

    /// Warns, once per column, about numbers that the database cannot store as they are.
    /// @param ctx The restore context.
    /// @param formatter The formatter of the database.
    /// @param tableName The table.
    /// @param columns The columns of @p batch.
    /// @param batch The values.
    void WarnAboutLostNumbers(RestoreContext& ctx,
                              SqlQueryFormatter const& formatter,
                              std::string const& tableName,
                              std::vector<SqlColumnDeclaration> const& columns,
                              ColumnBatch const& batch)
    {
        if (!formatter.StoresExactDecimals())
            WarnAboutRoundedDecimals(ctx, tableName, columns, batch);
        if (!formatter.KeepsNotANumber())
            WarnAboutNotANumber(ctx, tableName, columns, batch);
    }

    /// Inserts the rows of @p chunk that @p state does not mark settled, as `state.mode` says: in one
    /// transaction, or one committed batch at a time. The watermark `state.settledRows` advances only
    /// with a commit.
    ///
    /// @param ctx The restore context.
    /// @param workerConn The worker connection.
    /// @param chunk The chunk.
    /// @param batchCapacity The batch size.
    /// @param retryCount The retries consumed so far, for classifying insert errors.
    /// @param state Updated as rows settle and fail.
    /// @return Why the chunk's content (from some row on) cannot be read; std::nullopt if it was read in full.
    /// @throws SqlException for an insert error that is not about the data (e.g. a lost connection).
    /// @throws TableRestoreFailure for an insert error that fails the table.
    /// @throws IsolationRequired for a row or value that a ChunkInsertMode::SingleTransaction attempt
    ///         cannot insert; nothing of the attempt is committed.
    std::optional<std::string> InsertChunkRows(RestoreContext& ctx,
                                               SqlConnection& workerConn,
                                               RestoreChunkInfo const& chunk,
                                               std::size_t batchCapacity,
                                               unsigned retryCount,
                                               ChunkRestoreState& state)
    {
        auto const& tableInfo = *chunk.tableInfo;
        std::string const& tableName = chunk.tableName;
        std::string const targetSchema = TargetSchema(tableInfo, ctx.schema);
        std::string const targetTableName = TargetTableName(tableName, tableInfo);

        std::unique_ptr<ChunkReader> reader;
        try
        {
            // Zero-copy reader directly over the buffer.
            reader = CreateMsgPackChunkReaderFromBuffer(chunk.content, tableInfo.columns.size());
        }
        catch (std::exception const& e)
        {
            return std::string { e.what() };
        }

        // Switched off again on every exit, so that a worker going on after a failed table can
        // switch it on for the next one (SQL Server allows it for one table at a time).
        std::optional<IdentityInsertScope> identityInsert;
        if (workerConn.ServerType() == SqlServerType::MICROSOFT_SQL
            && std::ranges::any_of(tableInfo.columns, [](auto const& col) {
                   return col.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT || col.identity.has_value();
               }))
            identityInsert.emplace(workerConn, FormatTableName(targetSchema, targetTableName));

        // SingleTransaction: rolled back on every exit but the commit at the end.
        std::optional<SqlTransaction> chunkTransaction;
        if (state.mode == ChunkInsertMode::SingleTransaction)
            chunkTransaction.emplace(workerConn, SqlTransactionMode::ROLLBACK);

        SqlStatement stmt { workerConn };
        auto const loaded = LoadedColumns::Of(tableInfo);
        auto const placeholders = std::ranges::fold_left(
            std::views::iota(0UZ, loaded.columns.size()), std::string {}, [](std::string const& acc, size_t) {
                return acc.empty() ? std::string("?") : acc + ", ?";
            });
        {
            ZoneScopedN("Restore::Prepare");
            stmt.Prepare(workerConn.QueryFormatter().Insert(targetSchema, targetTableName, loaded.fields, placeholders));
        }

        auto target = ChunkInsertTarget {
            .ctx = ctx,
            .workerConn = workerConn,
            .chunk = chunk,
            .retryCount = retryCount,
            .state = state,
            .stmt = stmt,
            .committedRows = *ctx.committedRows.at(tableName),
            .chunkTransaction = chunkTransaction,
            .rowsPerCommit =
                workerConn.QueryFormatter().BoundsBulkLoadTransactionSize() ? ctx.restoreSettings.maxRowsPerCommit : 0,
            .paramStatus = {},
        };
        auto hooks =
            state.mode == ChunkInsertMode::SingleTransaction ? SingleTransactionHooks(target) : IsolatingHooks(target);
        ::Lightweight::detail::BatchManager batchManager(std::move(hooks),
                                                         loaded.columns,
                                                         batchCapacity,
                                                         workerConn.ServerType(),
                                                         ctx.sourceServerType,
                                                         workerConn.NarrowTextBindingMode(),
                                                         loaded.isVerbatim);

        // This attempt counts the rows after the settled ones: those an earlier attempt counted are
        // uncounted, and the settled ones it did not count (it failed before counting them) counted.
        auto& tableProgress = *ctx.tableProgress.at(tableName);
        if (state.countedRows > state.settledRows)
            tableProgress.fetch_sub(state.countedRows - state.settledRows);
        else
            tableProgress.fetch_add(state.settledRows - state.countedRows);
        state.countedRows = state.settledRows;

        std::optional<std::string> unreadable;
        std::size_t rowsReadBefore = 0;
        ColumnBatch batch;
        while (true)
        {
            auto const hasBatch = ReadNextBatch(*reader, batch, tableInfo.columns.size());
            if (!hasBatch)
            {
                unreadable = hasBatch.error();
                break;
            }
            if (!*hasBatch)
                break;
            if (batch.rowCount == 0)
                continue;
            loaded.EraseOthersFrom(batch);
            WarnAboutLostNumbers(ctx, workerConn.QueryFormatter(), tableName, loaded.columns, batch);

            // Rows an earlier attempt settled are not inserted again.
            auto const skipRows =
                state.settledRows > rowsReadBefore ? std::min(state.settledRows - rowsReadBefore, batch.rowCount) : 0;
            rowsReadBefore += batch.rowCount;
            {
                ZoneScopedN("Restore::PushBatch");
                batchManager.PushBatch(batch, skipRows);
            }

            auto const newRows = batch.rowCount - skipRows;
            state.countedRows = std::max(state.countedRows, rowsReadBefore);
            size_t const currentTotal = tableProgress.fetch_add(newRows) + newRows;
            ctx.progress.Update({ .state = Progress::State::InProgress,
                                  .tableName = tableName,
                                  .currentRows = currentTotal,
                                  .totalRows = chunk.displayTotal,
                                  .message = "Restoring chunk " + chunk.chunkPath });

            // Report items processed for ETA calculation, each row once however often it is replayed.
            if (rowsReadBefore > state.reportedItems)
            {
                ctx.progress.OnItemsProcessed(rowsReadBefore - state.reportedItems);
                state.reportedItems = rowsReadBefore;
            }
        }

        {
            ZoneScopedN("Restore::Flush");
            batchManager.Flush();
        }

        // Nothing failed, so every row up to the watermark is inserted.
        if (chunkTransaction)
            CommitChunkTransaction(target, *chunkTransaction, batchManager.SettledRows());
        return unreadable;
    }

    /// Records that @p chunk's table fails as a whole, for @p reason, unless it already failed.
    /// @param ctx The restore context.
    /// @param chunk The chunk the table failed on.
    /// @param reason Why it failed.
    /// @return ChunkRestoreOutcome::TableFailed.
    ChunkRestoreOutcome FailTable(RestoreContext& ctx, RestoreChunkInfo const& chunk, std::string const& reason)
    {
        // Workers in other chunks of the table may fail it at the same time: only the first records it.
        // Its failed row count is settled once its chunks are processed (SettleFailedTableRows()).
        if (!ctx.failedTables.Add(chunk.tableName))
            return ChunkRestoreOutcome::TableFailed;
        ctx.failureLog.RecordTableFailure(chunk.tableName, reason);
        ctx.progress.Update({ .state = Progress::State::Error,
                              .tableName = chunk.tableName,
                              .currentRows = 0,
                              .totalRows = 0,
                              .message = std::format("Table failed: {} (chunk {})", EscapedName(reason), chunk.chunkPath) });
        return ChunkRestoreOutcome::TableFailed;
    }

    /// Reads the indexes the target table has right after it was created: those the database made for
    /// its UNIQUE constraints (SQLite's sqlite_autoindex_*, PostgreSQL's <table>_<column>_key). The
    /// schema reader reported the same indexes of the source table, so the archive lists them as well.
    /// @param conn The connection to the target database.
    /// @param schema The target schema, or empty.
    /// @param table The target table.
    /// @return The table's indexes; none when the table cannot be read.
    [[nodiscard]] std::vector<SqlSchema::IndexDefinition> IndexesOfCreatedTable(SqlConnection& conn,
                                                                                std::string const& schema,
                                                                                std::string const& table)
    {
        try
        {
            auto stmt = SqlStatement { conn };
            auto const created = SqlSchema::ReadTable(
                stmt, SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = schema, .table = table });
            return created ? created->indexes : std::vector<SqlSchema::IndexDefinition> {};
        }
        catch (SqlException const&)
        {
            return {};
        }
    }

    /// Tells whether SQLite reserves @p indexName: it names the indexes of UNIQUE and PRIMARY KEY
    /// constraints sqlite_autoindex_*, and refuses a statement that creates any name starting with
    /// "sqlite_", in any letter case.
    /// @param indexName The index name.
    /// @return Whether the name is reserved.
    [[nodiscard]] bool IsSqliteReservedName(std::string_view indexName)
    {
        constexpr auto reservedPrefix = std::string_view { "sqlite_" };
        return indexName.size() >= reservedPrefix.size()
               && Lightweight::detail::EqualsIgnoreAsciiCase(indexName.substr(0, reservedPrefix.size()), reservedPrefix);
    }

    /// The name restore creates @p index of table @p tableName under: its own, unless SQLite reserves
    /// it, then one made of the table and column names - as an archive of a SQLite database names the
    /// index of a multi-column UNIQUE constraint, which no column declaration carries.
    /// @param tableName The name of the table the index is created on.
    /// @param index The index.
    /// @return The name to create the index under.
    [[nodiscard]] std::string RestoredIndexName(std::string_view tableName, SqlSchema::IndexDefinition const& index)
    {
        if (!IsSqliteReservedName(index.name))
            return index.name;
        auto name = std::string { tableName };
        for (auto const& column: index.columns)
            name += std::format("_{}", column);
        name += index.isUnique ? "_key" : "_index";
        return name;
    }

    /// Tells whether @p index is named as a database names the index it makes for a UNIQUE constraint:
    /// SQLite sqlite_autoindex_<table>_<n>, PostgreSQL <table>_<columns>_key, SQL Server UQ__<...>.
    /// @param tableName The name of the table in the archive.
    /// @param index An index from the archive.
    /// @return Whether the name is such a constraint's.
    [[nodiscard]] bool IsConstraintIndexName(std::string_view tableName, SqlSchema::IndexDefinition const& index)
    {
        auto postgreSqlName = std::string { tableName };
        for (auto const& column: index.columns)
            postgreSqlName += std::format("_{}", column);
        postgreSqlName += "_key";
        return IsSqliteReservedName(index.name) || index.name == postgreSqlName || index.name.starts_with("UQ__");
    }

    /// Returns the archive indexes of a table that creating the table did not make already. An index the
    /// table has accounts for one archive index: first for the archive index of its name on the same
    /// columns; then, if no archive index has its name, for a unique archive index on the same columns
    /// that is named as a UNIQUE constraint's index (see IsConstraintIndexName()). Each database names
    /// such an index its own way, so an archive taken on one database names it as the target does not;
    /// an index of a name of its own is created, even when a constraint covers the same columns.
    /// @param tableName The name of the table in the archive.
    /// @param existing The indexes the target table has.
    /// @param archived The table's indexes in the archive.
    /// @return The archive indexes to create, in archive order.
    [[nodiscard]] std::vector<SqlSchema::IndexDefinition> MissingIndexes(
        std::string_view tableName,
        std::vector<SqlSchema::IndexDefinition> existing,
        std::vector<SqlSchema::IndexDefinition> const& archived)
    {
        // Takes the first index of `existing` that `matches`, and tells whether there was one.
        auto const take = [&existing](auto const& matches) {
            auto const found = std::ranges::find_if(existing, matches);
            if (found == existing.end())
                return false;
            existing.erase(found);
            return true;
        };
        auto unmatched = std::vector<SqlSchema::IndexDefinition> {};
        for (auto const& index: archived)
            if (!take([&index](SqlSchema::IndexDefinition const& candidate) {
                    return candidate.name == index.name && candidate.columns == index.columns
                           && candidate.descendingColumns == index.descendingColumns;
                }))
                unmatched.push_back(index);

        auto const isArchivedName = [&archived](std::string const& name) {
            return std::ranges::contains(archived, name, &SqlSchema::IndexDefinition::name);
        };
        auto missing = std::vector<SqlSchema::IndexDefinition> {};
        for (auto const& index: unmatched)
        {
            auto const constraintIndex = index.isUnique && IsConstraintIndexName(tableName, index);
            if (!constraintIndex || !take([&](SqlSchema::IndexDefinition const& candidate) {
                    return candidate.isUnique && candidate.columns == index.columns && !isArchivedName(candidate.name);
                }))
                missing.push_back(index);
        }
        return missing;
    }
} // namespace

void SettleFailedTableRows(RestoreContext& ctx, std::string const& tableName)
{
    if (!ctx.failedTables.Contains(tableName))
        return;
    auto const archived = std::uint64_t { ctx.tableMap.at(tableName).rowCount };
    auto const committed = ctx.committedRows.at(tableName)->load();
    ctx.failureLog.SetFailedTableRowCount(tableName, archived > committed ? archived - committed : 0);
}

void IncrementChunkCounter(RestoreContext& ctx, std::string const& tableName)
{
    auto& chunkCounter = *ctx.chunksProcessed.at(tableName);
    size_t const processedChunks = chunkCounter.fetch_add(1) + 1;
    if (processedChunks < ctx.totalChunks.at(tableName))
        return;

    SettleFailedTableRows(ctx, tableName);
    size_t const actualRowCount = ctx.tableProgress.at(tableName)->load();
    auto const failures = ctx.failureLog.TableSnapshot(tableName);
    auto const failed = failures.HasFailures();
    ctx.progress.Update({ .state = failed ? Progress::State::Error : Progress::State::Finished,
                          .tableName = tableName,
                          .currentRows = actualRowCount,
                          .totalRows = actualRowCount,
                          .message = failed ? DescribeTableFailures(failures) : "Restore complete" });
}

std::expected<RestoreChunkInfo, FetchChunkError> FetchNextRestoreChunk(RestoreContext& ctx)
{
    ZoneScopedN("Restore::FetchChunk");
    ZipEntryInfo entryInfo;
    {
        auto const lock = std::scoped_lock(ctx.queueMutex);
        if (ctx.dataQueue.empty())
            return RestoreChunkInfo { .tableName = {},
                                      .chunkPath = {},
                                      .content = {},
                                      .tableInfo = nullptr,
                                      .displayTotal = std::nullopt,
                                      .isEndOfStream = true }; // Signal worker to exit - queue empty
        entryInfo = ctx.dataQueue.front();
        ctx.dataQueue.pop_front();
    }

    if (!entryInfo.valid)
        return std::unexpected(
            FetchChunkError { .tableName = "", .message = std::format("Invalid zip entry: {}", entryInfo.name) });

    // Parse the path before reading the chunk, so that a chunk of a failed table is neither read nor hashed.
    // Path format: data/<folder>/chunk_ID.msgpack, where <folder> is the table's ChunkDirectory.
    std::string const path = entryInfo.name;
    auto const directory = ChunkDirectoryOf(path);
    if (!directory)
        return std::unexpected(
            FetchChunkError { .tableName = "", .message = std::format("Malformed chunk path: {}", path) });

    auto const table = ctx.chunkTables.find(std::string { *directory });
    if (table == ctx.chunkTables.end() || !ctx.tableMap.contains(table->second))
        return std::unexpected(
            FetchChunkError { .tableName = "", .message = std::format("Unknown table in backup: {}", *directory) });
    std::string const& tableName = table->second;

    auto const& tableInfo = ctx.tableMap.at(tableName);
    std::optional<size_t> const displayTotal = tableInfo.rowCount > 0 ? std::optional { tableInfo.rowCount } : std::nullopt;

    // A table never leaves the failed set, so RestoreWorker() skips this chunk without looking at its content.
    if (ctx.failedTables.Contains(tableName))
        return RestoreChunkInfo {
            .tableName = tableName,
            .chunkPath = path,
            .content = {},
            .tableInfo = &tableInfo,
            .displayTotal = displayTotal,
        };

    std::vector<uint8_t> content;
    {
        ZoneScopedN("Restore::UnzipChunk");
        auto const lock = std::scoped_lock(ctx.fileMutex);
        auto read =
            ReadZipEntry<std::vector<uint8_t>>(ctx.zip, entryInfo.index, entryInfo.size, ctx.restoreSettings.maxEntryBytes);
        if (!read)
            return std::unexpected(FetchChunkError {
                .tableName = tableName, .message = std::format("Unreadable chunk {}: {}", path, read.error()) });
        content = std::move(*read);
    }

    // Verify checksum if available
    if (ctx.checksums)
    {
        auto const it = ctx.checksums->find(entryInfo.name);
        if (it != ctx.checksums->end())
        {
            ZoneScopedN("Restore::Sha256Verify");
            std::string const actualHash = Sha256::Hash(content.data(), content.size());
            if (actualHash != it->second)
            {
                return std::unexpected(
                    FetchChunkError { .tableName = tableName,
                                      .message = std::format("Checksum mismatch for {}: expected {}, got {}",
                                                             detail::QuotedName(entryInfo.name),
                                                             detail::QuotedName(it->second),
                                                             actualHash) });
            }
        }
    }

    return RestoreChunkInfo {
        .tableName = tableName,
        .chunkPath = path,
        .content = std::move(content),
        .tableInfo = &tableInfo,
        .displayTotal = displayTotal,
    };
}

ChunkRestoreOutcome RestoreChunkData(RestoreContext& ctx,
                                     SqlConnection& workerConn,
                                     RestoreChunkInfo const& chunk,
                                     size_t batchCapacity)
{
    ZoneScopedN("SqlBackup::RestoreChunkData");
    ZoneTextObject(chunk.tableName);
    ZoneValue(batchCapacity);
    std::string const& tableName = chunk.tableName;

    ctx.progress.Update({ .state = Progress::State::InProgress,
                          .tableName = tableName,
                          .currentRows = ctx.tableProgress.at(tableName)->load(),
                          .totalRows = chunk.displayTotal,
                          .message = "Restoring chunk " + chunk.chunkPath });

    // Outlives each attempt (and its BatchManager), so that a retry resumes after the settled rows.
    auto state = ChunkRestoreState {};
    unsigned retryCount = 0;
    while (true)
    {
        try
        {
            if (auto const unreadable = InsertChunkRows(ctx, workerConn, chunk, batchCapacity, retryCount, state))
            {
                // Not a lost connection: the rows read before stay committed, the rest is skipped.
                ctx.failureLog.RecordUnreadableChunk(tableName);
                ctx.progress.Update({ .state = Progress::State::Error,
                                      .tableName = tableName,
                                      .currentRows = 0,
                                      .totalRows = 0,
                                      .message = std::format("Unreadable chunk {}: {}", chunk.chunkPath, *unreadable) });
                return ChunkRestoreOutcome::RestoredWithFailures;
            }
            return state.hadFailures ? ChunkRestoreOutcome::RestoredWithFailures : ChunkRestoreOutcome::Restored;
        }
        catch (IsolationRequired const&)
        {
            // The chunk transaction is rolled back: replay the chunk, committing batch by batch.
            state.mode = ChunkInsertMode::IsolateFailures;
        }
        catch (::Lightweight::detail::TableRestoreFailure const& e)
        {
            return FailTable(ctx, chunk, DescribeError(e.error));
        }
        catch (SqlException const& e)
        {
            // Not about the connection, and not raised by an insert (e.g. the table cannot be prepared).
            if (IsPermanentError(workerConn, e.info(), retryCount, ctx.retrySettings))
                return FailTable(ctx, chunk, DescribeError(e.info()));

            if (ClassifyRetryDecision(workerConn, e.info(), retryCount, ctx.retrySettings).action == SqlRetryAction::GiveUp)
            {
                ctx.progress.Update({ .state = Progress::State::Error,
                                      .tableName = tableName,
                                      .currentRows = 0,
                                      .totalRows = 0,
                                      .message = "Insert failed: "s + EscapedName(e.what()) });
                return ChunkRestoreOutcome::WorkerFailed;
            }

            ++retryCount;
            ctx.progress.Update({ .state = Progress::State::Warning,
                                  .tableName = tableName,
                                  .currentRows = 0,
                                  .totalRows = chunk.tableInfo->rowCount,
                                  .message = std::format("Transient error, retry {}/{}: {}",
                                                         retryCount,
                                                         ctx.retrySettings.maxRetries,
                                                         EscapedName(e.what())) });

            // Reconnect before retry
            workerConn.Close();
            std::this_thread::sleep_for(CalculateRetryDelay(retryCount - 1, ctx.retrySettings));

            if (!ConnectWithRetry(workerConn, ctx.connectionString, ctx.retrySettings, ctx.progress, tableName))
            {
                ctx.progress.Update({ .state = Progress::State::Error,
                                      .tableName = tableName,
                                      .currentRows = 0,
                                      .totalRows = 0,
                                      .message = "Failed to reconnect after transient error" });
                return ChunkRestoreOutcome::WorkerFailed;
            }
            ApplyRestoreSessionSettings(workerConn, RestoreSession::LoadData, ctx.restoreSettings.cacheSizeKB);

            // Loop will re-process the same chunk, after its settled rows.
        }
        catch (std::exception const& e)
        {
            return FailTable(ctx, chunk, e.what());
        }
    }
}

void RestoreWorker(RestoreContext ctx, SqlConnection& workerConn)
{
    static std::atomic<int> workerCounter { 0 };
    auto const workerName = std::format("RestoreWorker-{}", workerCounter.fetch_add(1));
    TracySetThreadName(workerName.c_str());

    size_t const batchCapacity = ctx.restoreSettings.batchSize > 0 ? ctx.restoreSettings.batchSize : 4000;

    try
    {
        // SQLite optimization: Turn off synchronization for faster restore
        ApplyRestoreSessionSettings(workerConn, RestoreSession::LoadData, ctx.restoreSettings.cacheSizeKB);

        while (true)
        {
            auto const fetchResult = FetchNextRestoreChunk(ctx);

            // Handle fetch errors (invalid entry, malformed path, checksum mismatch, etc.)
            if (!fetchResult.has_value())
            {
                auto const& error = fetchResult.error();
                ctx.progress.Update({ .state = Progress::State::Error,
                                      .tableName = error.tableName,
                                      .currentRows = 0,
                                      .totalRows = std::nullopt,
                                      .message = error.message });
                // The chunk is skipped; an unknown table counts as unattributed.
                ctx.failureLog.RecordUnreadableChunk(error.tableName);
                if (!error.tableName.empty())
                    IncrementChunkCounter(ctx, error.tableName);
                continue;
            }

            auto const& chunk = *fetchResult;

            // Check if queue was empty (isEndOfStream signals end of data)
            if (chunk.isEndOfStream)
                return; // Queue empty, worker done

            if (ctx.failedTables.Contains(chunk.tableName))
            {
                IncrementChunkCounter(ctx, chunk.tableName); // the table already failed
                continue;
            }

            auto const outcome = RestoreChunkData(ctx, workerConn, chunk, batchCapacity);
            // The connection is gone: stop, leaving the chunk uncounted so that its table shows as incomplete.
            if (outcome == ChunkRestoreOutcome::WorkerFailed)
                return;
            IncrementChunkCounter(ctx, chunk.tableName);
        }
    }
    catch (std::exception const& e)
    {
        ctx.progress.Update({ .state = Progress::State::Error,
                              .tableName = "",
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message = "Worker failed: "s + e.what() });
    }
    catch (...)
    {
        ctx.progress.Update({ .state = Progress::State::Error,
                              .tableName = "",
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message = "Worker failed: Unknown error" });
    }
}

namespace
{
    /// Builds the statement that creates @p index on the restored table.
    /// @param targetSchema The target schema, or empty.
    /// @param targetTableName The target table.
    /// @param indexName The name to create the index under.
    /// @param index The index, as the archive describes it.
    /// @return The CREATE INDEX statement.
    [[nodiscard]] std::string CreateIndexStatement(std::string const& targetSchema,
                                                   std::string const& targetTableName,
                                                   std::string const& indexName,
                                                   SqlSchema::IndexDefinition const& index)
    {
        auto columnList = std::string {};
        for (auto const& column: index.columns)
        {
            if (!columnList.empty())
                columnList += ", ";
            SqlQueryFormatter::AppendQuotedIdentifier(columnList, column);
            if (std::ranges::contains(index.descendingColumns, column))
                columnList += " DESC";
        }
        return std::format("CREATE {}INDEX {} ON {} ({})",
                           index.isUnique ? "UNIQUE " : "",
                           SqlQueryFormatter::QuoteIdentifier(indexName),
                           FormatTableName(targetSchema, targetTableName),
                           columnList);
    }
} // namespace

void RestoreIndexes(SqlConnectionString const& connectionString,
                    std::string const& schema,
                    std::map<std::string, TableInfo> const& tableMap,
                    ProgressManager& progress)
{
    SqlConnection conn { std::nullopt };
    if (!conn.Connect(connectionString))
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = "Failed to connect for index restoration: " + conn.LastError().message });
        return;
    }
    ApplyRestoreSessionSettings(conn, RestoreSession::CreateIndexes, 0);

    // A database without schemas (SQLite) gets no schema prefix.
    bool const supportsSchemas = conn.QueryFormatter().SupportsSchemas();

    // The index names given so far, by schema, for a database where two tables of a schema cannot share one.
    auto usedNames = std::set<std::pair<std::string, std::string>> {};
    auto const uniqueName =
        [&](std::string const& targetSchema, std::string const& targetTableName, SqlSchema::IndexDefinition const& index) {
            auto name = RestoredIndexName(targetTableName, index);
            if (conn.QueryFormatter().IndexNamesAreTableScoped())
                return name;
            auto const take = [&](std::string const& candidate) {
                return usedNames.emplace(targetSchema, ToLowerAscii(candidate)).second;
            };
            if (!take(name))
            {
                name = std::format("{}_{}", targetTableName, name);
                (void) take(name);
            }
            return name;
        };

    for (auto const& [tableName, info]: tableMap)
    {
        if (info.indexes.empty())
            continue;

        auto const targetSchema = supportsSchemas ? TargetSchema(info, schema) : std::string {};
        auto const targetTableName = TargetTableName(tableName, info);
        for (auto const& idx: MissingIndexes(info.name.empty() ? tableName : info.name,
                                             IndexesOfCreatedTable(conn, targetSchema, targetTableName),
                                             info.indexes))
        {
            try
            {
                SqlStatement { conn }
                    .ExecuteDirect(CreateIndexStatement(
                        targetSchema, targetTableName, uniqueName(targetSchema, targetTableName, idx), idx))
                    .ConsumePendingResults();

                progress.Update({ .state = Progress::State::InProgress,
                                  .tableName = tableName,
                                  .currentRows = 0,
                                  .totalRows = std::nullopt,
                                  .message = std::format("Created index {}", idx.name) });
            }
            catch (std::exception const& e)
            {
                // Index may already exist or there might be other issues
                // Log as warning but continue with other indexes
                detail::Warn(
                    progress, tableName, std::format("Failed to create index {}: {}", idx.name, EscapedName(e.what())));
            }
        }
    }
}

namespace
{
    /// The foreign keys to create for a table. A database can hold the same key twice, under two names; it is created
    /// once. Two different keys can share their columns; their names, which are made of these, are then numbered.
    /// @param targetTableName The table.
    /// @param foreignKeys The foreign keys of the archive.
    /// @return The keys, each with its name.
    [[nodiscard]] std::vector<SqlAlterTableCommands::AddCompositeForeignKey> NamedForeignKeys(
        std::string const& targetTableName, std::vector<SqlSchema::ForeignKeyConstraint> const& foreignKeys)
    {
        auto result = std::vector<SqlAlterTableCommands::AddCompositeForeignKey> {};
        auto seen = std::set<std::tuple<std::vector<std::string>, std::string, std::string, std::vector<std::string>>> {};
        auto usesOfColumns = std::map<std::vector<std::string>, int> {};
        for (auto const& [foreignKey, primaryKey, onDelete, onUpdate, name]: foreignKeys)
        {
            if (!seen.emplace(foreignKey.columns, primaryKey.table.schema, primaryKey.table.table, primaryKey.columns)
                     .second)
                continue;
            auto constraintName = SqlQueryFormatter::BuildForeignKeyConstraintName(targetTableName, foreignKey.columns);
            if (auto const use = ++usesOfColumns[foreignKey.columns]; use > 1)
                constraintName = SqlQueryFormatter::ShortenConstraintName(std::format("{}_{}", constraintName, use));
            result.push_back(SqlAlterTableCommands::AddCompositeForeignKey {
                .columns = foreignKey.columns,
                .referencedTableName = primaryKey.table.table,
                .referencedColumns = primaryKey.columns,
                .referencedSchemaName = primaryKey.table.schema,
                .onDelete = onDelete,
                .onUpdate = onUpdate,
                .constraintName = std::move(constraintName),
            });
        }
        return result;
    }

    /// Opens a connection for a step after the rows are loaded.
    /// @param conn The connection to open.
    /// @param connectionString The connection string.
    /// @param progress Receives an error if it cannot be opened.
    /// @param purpose What the connection is for, for that error.
    /// @return Whether the connection is open.
    [[nodiscard]] bool ConnectForStep(SqlConnection& conn,
                                      SqlConnectionString const& connectionString,
                                      ProgressManager& progress,
                                      std::string_view purpose)
    {
        if (conn.Connect(connectionString))
            return true;
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = std::format("Failed to connect for {}: {}", purpose, conn.LastError().message) });
        return false;
    }
} // namespace

void ReapplyForeignKeys(SqlConnectionString const& connectionString,
                        std::vector<SqlSchema::ForeignKeyConstraint> const& foreignKeys,
                        ProgressManager& progress)
{
    if (foreignKeys.empty())
        return;
    auto conn = SqlConnection { std::nullopt };
    if (!ConnectForStep(conn, connectionString, progress, "the foreign keys of other tables"))
        return;
    ApplyRestoreSessionSettings(conn, RestoreSession::AddForeignKeys, 0);

    for (auto const& foreignKey: foreignKeys)
    {
        auto const& table = foreignKey.foreignKey.table;
        auto const& referenced = foreignKey.primaryKey.table;
        try
        {
            auto stmt = SqlStatement { conn };
            auto const present = SqlSchema::AllForeignKeysFrom(stmt, table);
            if (std::ranges::any_of(present, [&](SqlSchema::ForeignKeyConstraint const& candidate) {
                    return candidate.foreignKey.columns == foreignKey.foreignKey.columns
                           && candidate.primaryKey.table.table == referenced.table
                           && candidate.primaryKey.table.schema == referenced.schema
                           && candidate.primaryKey.columns == foreignKey.primaryKey.columns;
                }))
                continue;
            auto const commands = std::vector<SqlAlterTableCommand> { SqlAlterTableCommands::AddCompositeForeignKey {
                .columns = foreignKey.foreignKey.columns,
                .referencedTableName = referenced.table,
                .referencedColumns = foreignKey.primaryKey.columns,
                .referencedSchemaName = referenced.schema,
                .onDelete = foreignKey.onDelete,
                .onUpdate = foreignKey.onUpdate,
                .constraintName = foreignKey.name,
            } };
            for (auto const& sql: conn.QueryFormatter().AlterTable(table.schema, table.table, commands))
                SqlStatement { conn }.ExecuteDirect(sql).ConsumePendingResults();
        }
        catch (std::exception const& e)
        {
            progress.Update({ .state = Progress::State::Error,
                              .tableName = table.table,
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message = std::format(
                                  "The foreign key {} on the restored table {} was dropped and cannot be added again: {}",
                                  QuotedName(foreignKey.name),
                                  QuotedName(referenced.table),
                                  EscapedName(e.what())) });
        }
    }
}

void FinishLoadingIdentityColumns(SqlConnectionString const& connectionString,
                                  std::string const& schema,
                                  std::map<std::string, TableInfo> const& tableMap,
                                  ProgressManager& progress)
{
    auto conn = SqlConnection { std::nullopt };
    if (!ConnectForStep(conn, connectionString, progress, "the identity columns"))
        return;
    for (auto const& [tableName, info]: tableMap)
    {
        auto const keyColumnCount = std::ranges::count_if(
            info.columns, [](SqlColumnDeclaration const& column) { return column.primaryKey != SqlPrimaryKeyType::NONE; });
        for (auto column: info.columns)
        {
            // As the table was created: in a key of several columns, one that counts is an identity column.
            if (keyColumnCount > 1 && column.primaryKey == SqlPrimaryKeyType::AUTO_INCREMENT)
            {
                column.primaryKey = SqlPrimaryKeyType::MANUAL;
                column.identity = column.identity.value_or(SqlIdentityDefinition {});
            }
            auto const last = info.lastIdentityValues.find(column.name);
            auto const lastValue = last != info.lastIdentityValues.end() ? std::optional { last->second } : std::nullopt;
            try
            {
                for (auto const& sql: conn.QueryFormatter().FinishLoadingIdentityColumn(
                         TargetSchema(info, schema), TargetTableName(tableName, info), column, lastValue))
                    SqlStatement { conn }.ExecuteDirect(sql).ConsumePendingResults();
            }
            catch (std::exception const& e)
            {
                progress.Update({ .state = Progress::State::Error,
                                  .tableName = tableName,
                                  .currentRows = 0,
                                  .totalRows = std::nullopt,
                                  .message = std::format("The next value of column {} cannot be set: {}",
                                                         QuotedName(column.name),
                                                         EscapedName(e.what())) });
            }
        }
    }
}

void ApplyDatabaseConstraints(SqlConnectionString const& connectionString,
                              std::string const& schema,
                              std::map<std::string, TableInfo> const& tableMap,
                              ProgressManager& progress)
{
    SqlConnection conn { std::nullopt };
    if (!conn.Connect(connectionString))
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = "Failed to connect for FK constraints: " + conn.LastError().message });
        return;
    }
    if (conn.ServerType() == SqlServerType::SQLITE)
        return;
    ApplyRestoreSessionSettings(conn, RestoreSession::AddForeignKeys, 0);

    auto const& formatter = conn.QueryFormatter(); // NOLINT(misc-const-correctness)

    for (auto const& [tableName, info]: tableMap)
    {
        if (info.foreignKeys.empty())
            continue;

        auto const targetTableName = TargetTableName(tableName, info);
        auto const foreignKeys = NamedForeignKeys(targetTableName, info.foreignKeys);
        auto const commands = std::vector<SqlAlterTableCommand>(foreignKeys.begin(), foreignKeys.end());
        if (commands.empty())
            continue;

        try
        {
            auto sqls = formatter.AlterTable(TargetSchema(info, schema), targetTableName, commands);
            for (auto const& sql: sqls)
                SqlStatement { conn }.ExecuteDirect(sql).ConsumePendingResults();
        }
        catch (std::exception const& e)
        {
            progress.Update({ .state = Progress::State::Error,
                              .tableName = tableName,
                              .currentRows = 0,
                              .totalRows = 0,
                              .message = std::string("AddForeignKey failed: ") + EscapedName(e.what()) });
        }
    }
}

/// Computes table creation order using topological sort based on FK dependencies.
///
/// For SQLite, tables must be created in dependency order (referenced tables first)
/// because SQLite validates FK references on CREATE TABLE even with foreign_keys = OFF.
/// For other databases, returns tables in map iteration order since FKs are added later via ALTER TABLE.
///
/// @param tableMap Map of table names to their metadata.
/// @param isSQLite Whether the target database is SQLite.
/// @return Vector of table names in creation order.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
std::vector<std::string> ComputeTableCreationOrder(std::map<std::string, TableInfo> const& tableMap, bool isSQLite)
{
    std::vector<std::string> tableOrder;

    if (isSQLite)
    {
        // Build dependency graph and topologically sort
        std::set<std::string> remaining;
        std::set<std::string> created;
        for (auto const& [tableName, _]: tableMap)
            remaining.insert(tableName);

        while (!remaining.empty())
        {
            bool progressMade = false;
            for (auto it = remaining.begin(); it != remaining.end();)
            {
                auto const& tableName = *it;
                auto const& info = tableMap.at(tableName);

                // Check if all referenced tables are already created
                bool canCreate = true;
                for (auto const& fk: info.foreignKeys)
                {
                    std::string const& referencedTable = fk.primaryKey.table.table;
                    // Self-reference is OK, and tables not in our map are assumed external
                    if (referencedTable != tableName && remaining.contains(referencedTable))
                    {
                        canCreate = false;
                        break;
                    }
                }

                if (canCreate)
                {
                    tableOrder.push_back(tableName);
                    created.insert(tableName);
                    it = remaining.erase(it);
                    progressMade = true;
                }
                else
                {
                    ++it;
                }
            }

            if (!progressMade && !remaining.empty())
            {
                // Circular dependency - add remaining tables anyway and let the DB handle errors
                for (auto const& name: remaining)
                    tableOrder.push_back(name);
                break;
            }
        }
    }
    else
    {
        // For other databases, alphabetical order is fine (FKs added later via ALTER TABLE)
        for (auto const& [tableName, _]: tableMap)
            tableOrder.push_back(tableName);
    }

    return tableOrder;
}

/// Returns the columns of @p info to create the table with, after applying @p policy to each default the
/// target dialect does not accept from an archive (SqlQueryFormatter::ColumnDefaultProblem()).
///
/// @param formatter The target database's formatter.
/// @param tableName The table's key, for the messages.
/// @param info The table, as the archive describes it.
/// @param policy What to do with a refused default.
/// @param progress Receives an error per refused default (the table is not created), or a warning per
///                 dropped default.
/// @return The columns, or `std::nullopt` when the table is not to be created.
std::optional<std::vector<SqlColumnDeclaration>> ColumnsWithAcceptedDefaults(SqlQueryFormatter const& formatter,
                                                                             std::string const& tableName,
                                                                             TableInfo const& info,
                                                                             RefusedColumnDefault policy,
                                                                             ProgressManager& progress)
{
    auto columns = info.columns;
    auto refused = false;
    for (auto& column: columns)
    {
        if (column.defaultValue.empty())
            continue;
        auto const problem = formatter.ColumnDefaultProblem(column.defaultValue);
        if (!problem)
            continue;
        auto const drop = policy == RefusedColumnDefault::DropDefault;
        progress.Update({ .state = drop ? Progress::State::Warning : Progress::State::Error,
                          .tableName = tableName,
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = std::format("The default of column '{}' {}: {}",
                                                 column.name,
                                                 drop ? "is dropped" : "is refused, so the table is not restored",
                                                 *problem) });
        if (drop)
            column.defaultValue.clear();
        else
            refused = true;
    }
    if (refused)
        return std::nullopt;
    return columns;
}

/// Warns about the views that go with a table when it is dropped.
///
/// @param conn The database connection.
/// @param schema The schema name.
/// @param tableName The table that is about to be dropped.
/// @param progress Receives a warning per view.
static void WarnAboutDependentViews(SqlConnection& conn,
                                    std::string const& schema,
                                    std::string const& tableName,
                                    ProgressManager& progress)
{
    auto const query = conn.QueryFormatter().DependentViewsQuery(schema, tableName);
    if (query.empty())
        return;
    auto stmt = SqlStatement { conn };
    auto cursor = stmt.ExecuteDirect(query);
    while (cursor.FetchRow())
        detail::Warn(progress,
                     tableName,
                     std::format("The view {} reads this table and is dropped with it; it must be created again",
                                 QuotedName(Lightweight::detail::GetTextColumn(cursor, 1))));
}

/// Reads the foreign keys that tables outside a restore have on the tables of it.
///
/// @param conn The database connection.
/// @param schema The schema name.
/// @param tableMap The tables of the restore.
/// @return The foreign keys.
static std::vector<SqlSchema::ForeignKeyConstraint> ForeignKeysOfOtherTables(
    SqlConnection& conn, std::string const& schema, std::map<std::string, TableInfo> const& tableMap)
{
    auto restored = std::set<std::pair<std::string, std::string>> {};
    for (auto const& [tableName, info]: tableMap)
        restored.emplace(TargetSchema(info, schema), TargetTableName(tableName, info));
    auto const isRestored = [&](SqlSchema::FullyQualifiedTableName const& table) {
        // Without a schema, the restore writes to the default one, whose name the catalog tells.
        return restored.contains({ table.schema, table.table })
               || (schema.empty() && restored.contains({ std::string {}, table.table }));
    };

    auto result = std::vector<SqlSchema::ForeignKeyConstraint> {};
    auto stmt = SqlStatement { conn };
    for (auto const& [targetSchema, targetTableName]: restored)
        for (auto& foreignKey: SqlSchema::AllForeignKeysTo(
                 stmt,
                 SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = targetSchema, .table = targetTableName }))
            if (!isRestored(foreignKey.foreignKey.table))
                result.push_back(std::move(foreignKey));
    return result;
}

/// Creates tables from the backup metadata in the specified order.
///
/// @param conn The database connection.
/// @param schema The schema name.
/// @param tableMap Map of table names to their metadata.
/// @param tableOrder Vector of table names in creation order.
/// @param isSQLite Whether the target database is SQLite.
/// @param refusedDefault What to do with a column default the target dialect does not accept.
/// @param progress Progress manager for reporting status.
/// @return Set of successfully created table names.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
std::set<std::string> CreateTablesInOrder(SqlConnection& conn,
                                          std::string const& schema,
                                          std::map<std::string, TableInfo> const& tableMap,
                                          std::vector<std::string> const& tableOrder,
                                          bool isSQLite,
                                          RefusedColumnDefault refusedDefault,
                                          ProgressManager& progress)
{
    std::set<std::string> createdTables;
    auto const& formatter = conn.QueryFormatter();

    // Before anything is dropped: a table whose default is refused is left alone, its constraints too.
    auto acceptedColumns = std::map<std::string, std::vector<SqlColumnDeclaration>> {};
    for (auto const& tableName: tableOrder)
        if (auto columns =
                ColumnsWithAcceptedDefaults(formatter, tableName, tableMap.at(tableName), refusedDefault, progress))
        {
            for (auto& column: *columns)
            {
                if (!column.identity)
                    continue;
                // Until the rows are loaded with the values they have (FinishLoadingIdentityColumns()).
                column.identity->generatedAlways = false;
                if (!formatter.SupportsIdentityColumns() && column.primaryKey != SqlPrimaryKeyType::AUTO_INCREMENT)
                    detail::Warn(progress,
                                 tableName,
                                 std::format("The column {} does not count itself up here, as the database "
                                             "does so for an integer primary key only",
                                             QuotedName(column.name)));
            }
            acceptedColumns.emplace(tableName, std::move(*columns));
        }

    // Pass 0 (non-SQLite only): Drop all existing FK constraints that might prevent table drops.
    // This handles cases where tables from previous test runs have FKs pointing to tables we need to drop.
    if (!isSQLite)
    {
        for (auto const& [tableName, info]: tableMap)
        {
            if (!acceptedColumns.contains(tableName))
                continue;
            for (auto const& fk: info.foreignKeys)
            {
                // Construct FK constraint name (matching the format used in AddForeignKey)
                auto const targetTableName = TargetTableName(tableName, info);
                std::string const fkName =
                    std::format("FK_{}_{}", targetTableName, fk.foreignKey.columns.empty() ? "" : fk.foreignKey.columns[0]);
                std::string const formattedTableName = FormatTableName(TargetSchema(info, schema), targetTableName);
                try
                {
                    (void) SqlStatement { conn }.ExecuteDirect(std::format("ALTER TABLE {} DROP CONSTRAINT IF EXISTS {}",
                                                                           formattedTableName,
                                                                           SqlQueryFormatter::QuoteIdentifier(fkName)));
                }
                catch (...) // NOLINT(bugprone-empty-catch)
                {
                    // Best-effort cleanup - constraint might not exist
                }
            }
        }
    }

    // Pass 1: Create Tables (without FKs for non-SQLite)
    for (auto const& tableName: tableOrder)
    {
        auto const& info = tableMap.at(tableName);
        auto const targetSchema = TargetSchema(info, schema);
        auto const targetTableName = TargetTableName(tableName, info);

        // A table whose default is refused leaves the existing one alone.
        auto const columns = acceptedColumns.find(tableName);
        if (columns == acceptedColumns.end())
            continue;

        WarnAboutDependentViews(conn, targetSchema, targetTableName, progress);
        if (!DropTableIfExists(conn, targetSchema, targetTableName, progress))
            continue;

        bool tableCreated = true;
        try
        {
            // Elsewhere the foreign keys are added once every table is there.
            auto foreignKeys = std::vector<SqlCompositeForeignKeyConstraint> {};
            if (isSQLite)
                for (auto& foreignKey: NamedForeignKeys(targetTableName, info.foreignKeys))
                    foreignKeys.push_back(SqlCompositeForeignKeyConstraint {
                        .columns = std::move(foreignKey.columns),
                        .referencedTableName = std::move(foreignKey.referencedTableName),
                        .referencedColumns = std::move(foreignKey.referencedColumns),
                        .onDelete = foreignKey.onDelete,
                        .onUpdate = foreignKey.onUpdate,
                        .constraintName = std::move(foreignKey.constraintName),
                    });

            auto const createSqls = formatter.CreateTable(targetSchema, targetTableName, columns->second, foreignKeys);
            for (auto const& sql: createSqls)
            {
                try
                {
                    SqlStatement { conn }.ExecuteDirect(sql).ConsumePendingResults();
                }
                catch (std::exception const& e)
                {
                    tableCreated = false;
                    progress.Update(
                        { .state = Progress::State::Error,
                          .tableName = tableName,
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = std::format("CreateTable failed: {} SQL: {}", EscapedName(e.what()), sql) });
                }
            }
        }
        catch (std::exception const& e)
        {
            tableCreated = false;
            progress.Update({ .state = Progress::State::Error,
                              .tableName = tableName,
                              .currentRows = 0,
                              .totalRows = 0,
                              .message = std::string("CreateTable generation failed: ") + e.what() });
        }

        if (tableCreated)
            createdTables.insert(tableName);
    }

    return createdTables;
}

/// Creates each schema that a multi-schema archive records for @p tableMap, unless it exists.
///
/// @param conn The database connection.
/// @param tableMap Map of table names to their metadata.
/// @param progress Progress manager for reporting errors.
void CreateRecordedSchemas(SqlConnection& conn, std::map<std::string, TableInfo> const& tableMap, ProgressManager& progress)
{
    std::set<std::string> schemas;
    for (auto const& [tableName, info]: tableMap)
        if (!info.schema.empty())
            schemas.insert(info.schema);

    for (auto const& schemaName: schemas)
    {
        auto const sql = conn.QueryFormatter().CreateSchemaIfNotExists(schemaName);
        if (sql.empty())
            continue;
        try
        {
            SqlStatement { conn }.ExecuteDirect(sql).ConsumePendingResults();
        }
        catch (std::exception const& e)
        {
            progress.Update(
                { .state = Progress::State::Error,
                  .tableName = "",
                  .currentRows = 0,
                  .totalRows = 0,
                  .message = std::format("CreateSchema {} failed: {} SQL: {}", schemaName, EscapedName(e.what()), sql) });
        }
    }
}

std::set<std::string> RecreateDatabaseSchema(SqlConnectionString const& connectionString,
                                             std::string const& schema,
                                             std::map<std::string, TableInfo> const& tableMap,
                                             ProgressManager& progress,
                                             RefusedColumnDefault refusedDefault,
                                             std::vector<SqlSchema::ForeignKeyConstraint>* otherForeignKeys)
{
    SqlConnection conn { std::nullopt };
    if (!conn.Connect(connectionString))
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = "Failed to connect for schema recreation: " + conn.LastError().message });
        return {};
    }

    bool const isSQLite = conn.ServerType() == SqlServerType::SQLITE;

    // What the statements below rely on (PostgreSQL: a backslash is an ordinary character in a literal),
    // and on SQLite the bulk-load settings.
    ApplyRestoreSessionSettings(conn, RestoreSession::CreateSchema, 0);

    CreateRecordedSchemas(conn, tableMap, progress);

    if (otherForeignKeys != nullptr && !isSQLite)
        *otherForeignKeys = ForeignKeysOfOtherTables(conn, schema, tableMap);

    auto const tableOrder = ComputeTableCreationOrder(tableMap, isSQLite);
    return CreateTablesInOrder(conn, schema, tableMap, tableOrder, isSQLite, refusedDefault, progress);
}

} // namespace Lightweight::SqlBackup::detail
