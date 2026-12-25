// SPDX-License-Identifier: Apache-2.0

#include "../DataBinder/SqlDate.hpp"
#include "../DataBinder/SqlDateTime.hpp"
#include "../DataBinder/SqlGuid.hpp"
#include "../DataBinder/SqlRawColumn.hpp"
#include "../SqlColumnTypeDefinitions.hpp"
#include "../SqlQuery.hpp"
#include "../SqlQueryFormatter.hpp"
#include "../SqlStatement.hpp"
#include "../TracyProfiler.hpp"
#include "../Utils.hpp"
#include "ArchiveAdaption.hpp"
#include "Backup.hpp"
#include "Common.hpp"
#include "MsgPackChunkFormats.hpp"
#include "Sha256.hpp"
#include "SqlBackupFormats.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <print>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

// #define DEBUG_BACKUP_WORKER

#ifdef DEBUG_BACKUP_WORKER
    #include <iostream>
#endif

/// Compile-time constant for debug output. Enable by defining DEBUG_BACKUP_WORKER.
constexpr bool DebugBackupWorker =
#ifdef DEBUG_BACKUP_WORKER
    true;
#else
    false;
#endif

using namespace std::string_literals;

namespace Lightweight::SqlBackup::detail
{

/// Appends the SELECT column projection list (no leading "SELECT", no trailing space) to @p sql: each column
/// quoted, or the expression that reads it without losing anything (SqlQueryFormatter::LosslessColumnExpression(), or
/// SqlQueryFormatter::VerbatimColumnExpression() where IsReadVerbatim()).
///
/// @param sql The SQL buffer to append the projection list to.
/// @param formatter The formatter of the source database.
/// @param columns The column definitions.
static void AppendColumnProjection(std::string& sql,
                                   SqlQueryFormatter const& formatter,
                                   std::vector<SqlSchema::Column> const& columns)
{
    auto separator = std::string_view {};
    for (auto const& column: columns)
    {
        auto quotedName = SqlQueryFormatter::QuoteIdentifier(column.name);
        auto const expression = IsReadVerbatim(formatter, column)
                                    ? formatter.VerbatimColumnExpression(quotedName)
                                    : formatter.LosslessColumnExpression(column.type, quotedName);
        sql += std::exchange(separator, ", ");
        sql += expression.empty() ? quotedName : expression;
    }
}

/// Finds the column to order by for a table without a primary key.
///
/// SQL Server rejects `ORDER BY` on `TEXT`, `NTEXT` and `IMAGE` (error 306), so those are passed over.
///
/// @param columns The column definitions.
/// @return The name of the first sortable column, or an empty view if there is none.
static std::string_view FirstSortableColumn(std::vector<SqlSchema::Column> const& columns)
{
    auto const isSortable = [](SqlSchema::Column const& column) {
        return std::visit(
            [](auto const& type) {
                if constexpr (requires { type.legacyLob; })
                    return !type.legacyLob;
                else
                    return true;
            },
            column.type);
    };
    auto const sortable = std::ranges::find_if(columns, isSortable);
    return sortable != columns.end() ? std::string_view { sortable->name } : std::string_view {};
}

/// Builds a SELECT query restricted to a primary-key window: WHERE pk >= lo AND pk <= hi, ordered by pk.
///
/// Mirrors the projection logic of BuildSelectQueryWithOffset (AppendColumnProjection()) but expresses the row window as a
/// closed primary-key range rather than OFFSET/FETCH. A closed (inclusive) range is used so the final window can be clamped
/// exactly to MAX(pk) without an off-by-one or an unrepresentable exclusive upper bound at INT64_MAX. Identifiers are quoted
/// with ANSI double quotes on every path (SqlQueryFormatter::QuoteIdentifier(), as FormatTableName() does). The bounds are
/// plain integers, so no value escaping is required.
///
/// @param formatter The formatter of the source database.
/// @param table The table.
/// @param pkColumn The single numeric primary-key column name.
/// @param lo Inclusive lower bound of the window.
/// @param hi Inclusive upper bound of the window.
/// @return The SQL query string.
static std::string BuildSelectQueryWithPkRange(
    SqlQueryFormatter const& formatter, SqlSchema::Table const& table, std::string const& pkColumn, int64_t lo, int64_t hi)
{
    std::string sql;
    sql.reserve(256);
    sql += "SELECT ";
    AppendColumnProjection(sql, formatter, table.columns);

    std::format_to(std::back_inserter(sql),
                   " FROM {0} WHERE {1} >= {2} AND {1} <= {3} ORDER BY {1} ASC",
                   SourceTableReference(formatter, table),
                   SqlQueryFormatter::QuoteIdentifier(pkColumn),
                   lo,
                   hi);

    return sql;
}

std::string BuildSelectQueryWithOffset(SqlQueryFormatter const& formatter, SqlSchema::Table const& table, size_t offset)
{
    // An order is what makes the rows already read known when the query is resumed, and SQL Server
    // takes an OFFSET with one only: that of the key, or else of the first sortable column (less reliable).
    auto orderBy = std::string {};
    for (auto const& key: table.primaryKeys)
        orderBy += std::format("{}{} ASC", orderBy.empty() ? "" : ", ", SqlQueryFormatter::QuoteIdentifier(key));
    if (orderBy.empty())
        if (auto const sortable = FirstSortableColumn(table.columns); !sortable.empty())
            orderBy = std::format("{} ASC", SqlQueryFormatter::QuoteIdentifier(sortable));
    if (offset > 0 && orderBy.empty())
        throw std::runtime_error(
            std::format("Cannot resume the backup of table '{}': it has no primary key and no sortable column", table.name));
    if (!orderBy.empty())
        orderBy = std::format("\n ORDER BY {}", orderBy);

    auto fields = std::string {};
    AppendColumnProjection(fields, formatter, table.columns);
    auto const source = SourceTableReference(formatter, table);

    if (offset == 0)
        return formatter.SelectAll(/*distinct=*/false, fields, source, {}, {}, {}, orderBy, {});
    return formatter.SelectRange(
        /*distinct=*/false, fields, source, {}, {}, {}, orderBy, {}, offset, (std::numeric_limits<size_t>::max)());
}

/// Builds the zip entry name of a window sub-chunk: data/<folder>/<window+1>_<subChunk>.msgpack,
/// where <folder> comes from ChunkDirectory. Shared by the writing path (flushChunk) and the
/// stale-entry cleanup so the two can never disagree on naming.
static std::string BackupChunkEntryName(std::string_view chunkDirectory, uint32_t windowIndex, size_t subChunkId)
{
    return std::format("data/{}/{:04}_{:02}.msgpack", chunkDirectory, windowIndex + 1, subChunkId);
}

void DeleteStaleSubChunks(WorkerChunkArchive& archive,
                          BackupContext& ctx,
                          std::string_view chunkDirectory,
                          uint32_t windowIndex,
                          size_t firstStale,
                          size_t end)
{
    for (auto const subId: std::views::iota(firstStale, end))
    {
        auto const entryName = BackupChunkEntryName(chunkDirectory, windowIndex, subId);
        archive.Remove(entryName);
        if (ctx.checksums && ctx.checksumMutex)
        {
            auto const checksumLock = std::scoped_lock(*ctx.checksumMutex);
            ctx.checksums->erase(entryName);
        }
    }
}

std::optional<std::pair<int64_t, int64_t>> QueryPkBounds(SqlStatement& stmt,
                                                         SqlSchema::Table const& table,
                                                         std::string const& pkColumn)
{
    // Derive bounds from MIN/MAX(pk) instead of a SELECT COUNT(*) on large tables — one combined
    // round-trip. The pk column is quoted the same way as the table name (ANSI double quotes),
    // which QUOTED_IDENTIFIER-on MSSQL, PostgreSQL, and SQLite all accept.
    ZoneScopedN("Backup::PkBounds");
    auto const formattedTableName = SourceTableReference(stmt.Connection().QueryFormatter(), table);
    auto const quotedPk = SqlQueryFormatter::QuoteIdentifier(pkColumn);
    auto cursor = stmt.ExecuteDirect(std::format("SELECT MIN({0}), MAX({0}) FROM {1}", quotedPk, formattedTableName));
    if (!cursor.FetchRow())
        return std::nullopt;
    auto const minOpt = cursor.GetNullableColumn<int64_t>(1);
    auto const maxOpt = cursor.GetNullableColumn<int64_t>(2);
    if (!minOpt.has_value() || !maxOpt.has_value())
        return std::nullopt; // empty table: MIN/MAX are SQL NULL
    return std::pair { *minOpt, *maxOpt };
}

bool HasNullKey(SqlStatement& stmt, SqlSchema::Table const& table, std::string const& pkColumn)
{
    // An aggregate over no row is NULL; over a row without a key it is 1.
    return stmt
        .ExecuteDirectScalar<int64_t>(std::format("SELECT MAX(1) FROM {} WHERE {} IS NULL",
                                                  SourceTableReference(stmt.Connection().QueryFormatter(), table),
                                                  SqlQueryFormatter::QuoteIdentifier(pkColumn)))
        .has_value();
}

// Converts a UTF-16 column value to UTF-8 and aliases the result as the opaque std::string byte
// container that BackupValue uses for text on the wire. ToUtf8 yields a proper std::u8string (the
// UTF-8 *value* type); the std::string here is deliberately just those bytes for serialization.
[[nodiscard]] std::string Utf16ToBackupUtf8(std::u16string_view value)
{
    auto const utf8 = ToUtf8(value);
    return std::string { reinterpret_cast<char const*>(utf8.data()), utf8.size() };
}

// Reads a Bool cell from the bulk RowArrayCursor path however the driver described the column.
// Drivers that report BOOLEAN/BIT as SQL_BIT get it bound as int64 (0/1). psqlODBC with its default
// BoolsAsChar=1 reports BOOLEAN as SQL_VARCHAR instead, so the cell is bound as text holding the
// driver's character rendering of the value. Both decode to the bool the single-row SQL_C_BIT read
// produces; text that is not a known boolean spelling is rejected rather than guessed at.
std::optional<bool> ReadBatchedBool(RowArrayCursor const& cursor, std::size_t rowInBatch, SqlColumnIndex column)
{
    if (cursor.ColumnBoundType(column) == RowArrayCursor::BoundType::Int64)
        return cursor.GetI64(rowInBatch, column).transform([](int64_t v) { return v != 0; });

    // psqlODBC renders booleans as "1"/"0" ("-1" for true with TrueIsMinus1=1); the remaining
    // spellings are PostgreSQL's own text output for the type.
    using Spelling = std::pair<std::string_view, bool>;
    static constexpr auto BoolSpellings = std::array {
        Spelling { "1", true },  Spelling { "-1", true }, Spelling { "t", true },      Spelling { "true", true },
        Spelling { "0", false }, Spelling { "f", false }, Spelling { "false", false },
    };
    return cursor.GetString(rowInBatch, column).transform([](std::string const& text) {
        for (auto const& [spelling, value]: BoolSpellings)
            if (spelling == text)
                return value;
        throw std::runtime_error(std::format("Bool column holds the non-boolean text '{}'", text));
    });
}

// Decodes the text that SqlQueryFormatter::VerbatimColumnExpression() gives for a value: as the number it is where the
// column is one of numbers, else as it stands.
BackupValue DecodeVerbatimValue(SqlSchema::Column const& column, std::string text)
{
    using namespace SqlColumnTypeDefinitions;
    if (std::holds_alternative<Real>(column.type))
    {
        if (auto const value = Lightweight::detail::ParseFloat<double>(text.data(), text.data() + text.size()))
            return *value;
        // The SQLite of some ODBC driver builds computes the digits of the largest values imprecisely, and renders one
        // that is beyond the range of a double. An infinite value is rendered as "Inf", so this one was finite.
        if (text.ends_with("e+308"))
            return text.starts_with('-') ? std::numeric_limits<double>::lowest() : (std::numeric_limits<double>::max)();
        return text;
    }
    auto const isInteger = std::holds_alternative<Integer>(column.type) || std::holds_alternative<Bigint>(column.type)
                           || std::holds_alternative<Smallint>(column.type) || std::holds_alternative<Tinyint>(column.type);
    if (isInteger || std::holds_alternative<Bool>(column.type))
    {
        auto value = int64_t {};
        auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error == std::errc {} && end == text.data() + text.size())
            return value;
    }
    return text;
}

// Decodes one column cell of the current row from the single-row (SqlResultCursor) path into the
// BackupValue variant. Extracted from ProcessChunkBackup's per-row lambda so that decode ladder is
// not inlined into the lambda (keeping the lambda's cognitive complexity bounded). The branch order
// and per-type read strategy are byte-identical to the original inline ladder.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
BackupValue DecodeSingleRowColumn(SqlResultCursor& cursor,
                                  SqlSchema::Column const& colDef,
                                  SqlColumnIndex columnIndex,
                                  SqlServerType serverType,
                                  bool guidStoredAsText,
                                  bool isReadVerbatim)
{
    using namespace SqlColumnTypeDefinitions;
    auto const i = columnIndex;

    auto const orNull = [&](auto&& valueOpt, auto&& transform) -> BackupValue {
        if (valueOpt)
            return transform(*valueOpt);
        return std::monostate {};
    };

    if (isReadVerbatim)
        return orNull(cursor.GetNullableColumn<std::string>(i),
                      [&](auto& v) -> BackupValue { return DecodeVerbatimValue(colDef, std::move(v)); });
    if (std::holds_alternative<Binary>(colDef.type) || std::holds_alternative<VarBinary>(colDef.type))
    {
        auto valOpt = cursor.GetNullableColumn<SqlDynamicBinary<MaxBinaryLobBufferSize>>(i);
        return orNull(valOpt,
                      [](auto const& v) -> BackupValue { return std::vector<uint8_t>(v.data(), v.data() + v.size()); });
    }
    if (std::holds_alternative<Bool>(colDef.type))
        return orNull(cursor.GetNullableColumn<bool>(i), [](bool v) -> BackupValue { return v; });
    if (std::holds_alternative<Integer>(colDef.type) || std::holds_alternative<Bigint>(colDef.type)
        || std::holds_alternative<Smallint>(colDef.type) || std::holds_alternative<Tinyint>(colDef.type))
        return orNull(cursor.GetNullableColumn<int64_t>(i), [](int64_t v) -> BackupValue { return v; });
    if (std::holds_alternative<Real>(colDef.type))
        return orNull(cursor.GetNullableColumn<double>(i), [](double v) -> BackupValue { return v; });
    if (std::holds_alternative<NVarchar>(colDef.type) || std::holds_alternative<NChar>(colDef.type))
        return orNull(cursor.GetNullableColumn<std::u16string>(i),
                      [](auto const& v) -> BackupValue { return Utf16ToBackupUtf8(v); });
    if (std::holds_alternative<Guid>(colDef.type))
    {
        // A database without a native GUID type stores the column as free text (possibly braced, possibly
        // not a GUID at all); archive that text untouched instead of canonicalising it through SqlGuid.
        if (guidStoredAsText)
            return orNull(cursor.GetNullableColumn<std::string>(i), [](auto const& v) -> BackupValue { return v; });
        return orNull(cursor.GetNullableColumn<SqlGuid>(i), [](auto const& v) -> BackupValue { return to_string(v); });
    }
    if (std::holds_alternative<Decimal>(colDef.type))
        // Read Decimal as string to preserve full precision (double would lose digits beyond ~15-17).
        return orNull(cursor.GetNullableColumn<std::string>(i), [](auto const& v) -> BackupValue { return v; });
    if (std::holds_alternative<Date>(colDef.type))
        return orNull(cursor.GetNullableColumn<SqlDate>(i),
                      [](auto const& v) -> BackupValue { return std::format("{}", v); });
    if (std::holds_alternative<Time>(colDef.type))
        // TIME is read as driver text on every DBMS, keeping the fraction of a second that SqlTime
        // (SQL_C_TYPE_TIME) cannot carry: TIME(7) on SQL Server, TIME(6) on PostgreSQL, and on SQLite
        // the text the column holds. Restore binds the text back (StringTimeBatchColumn).
        return orNull(cursor.GetNullableColumn<std::string>(i), [](auto const& v) -> BackupValue { return v; });
    if (auto const* const timestamp = std::get_if<Timestamp>(&colDef.type); timestamp != nullptr && timestamp->withTimeZone)
        // The text of the date, the time and the zone (SqlQueryFormatter::LosslessColumnExpression()).
        return orNull(cursor.GetNullableColumn<std::string>(i), [](auto const& v) -> BackupValue { return v; });
    if (std::holds_alternative<DateTime>(colDef.type) || std::holds_alternative<Timestamp>(colDef.type))
        // Native SqlDateTime read avoids MSSQL SQL_TYPE_TIMESTAMP -> SQL_C_CHAR conversion error 22003.
        return orNull(cursor.GetNullableColumn<SqlDateTime>(i),
                      [](auto const& v) -> BackupValue { return FormatBackupDateTime(v); });
    if (std::holds_alternative<Varchar>(colDef.type) || std::holds_alternative<Char>(colDef.type)
        || std::holds_alternative<Text>(colDef.type))
    {
        // psqlODBC narrows SQL_C_CHAR to the client codepage (losing non-ASCII); read PG text through
        // the wide (UTF-16 -> UTF-8) path, the same as the NVarchar branch. Other DBs read narrow.
        if (serverType == SqlServerType::POSTGRESQL)
            return orNull(cursor.GetNullableColumn<std::u16string>(i),
                          [](auto const& v) -> BackupValue { return Utf16ToBackupUtf8(v); });
        return orNull(cursor.GetNullableColumn<std::string>(i), [](auto const& v) -> BackupValue { return v; });
    }
    // Fallback for any unhandled type: read as string.
    return orNull(cursor.GetNullableColumn<std::string>(i), [](auto const& v) -> BackupValue { return v; });
}

// Tells, per column of @p table, whether it is declared as a GUID but the result set describes it as
// something other than a native GUID (SQLite: free text), so its cells must be archived verbatim.
// Decided from the driver's result-set metadata (SQLDescribeCol), not from the server type. Must be
// called on the executed SELECT of @p table's columns, in column order. Empty for a table without a
// GUID column (see IsGuidStoredAsText()).
std::vector<bool> DescribeGuidStoredAsText(SqlResultCursor const& cursor, SqlSchema::Table const& table)
{
    auto const isGuid = [](SqlSchema::Column const& column) {
        return std::holds_alternative<SqlColumnTypeDefinitions::Guid>(column.type);
    };
    if (std::ranges::none_of(table.columns, isGuid))
        return {};
    auto result = std::vector<bool>(table.columns.size(), false);
    for (auto const index: std::views::iota(std::size_t { 0 }, table.columns.size()))
        if (isGuid(table.columns[index]))
            result[index] = cursor.ColumnSqlType(static_cast<SqlColumnIndex>(index + 1))
                                .transform([](SqlResultColumnType type) { return type != SqlResultColumnType::Guid; })
                                .value_or(false);
    return result;
}

// Looks up column @p index (0-based) in what DescribeGuidStoredAsText() returned.
bool IsGuidStoredAsText(std::vector<bool> const& guidStoredAsText, std::size_t index)
{
    return index < guidStoredAsText.size() && guidStoredAsText[index];
}

// Decodes one column cell of row @p rowInBatch from the bulk RowArrayCursor path into BackupValue.
// Extracted from ProcessChunkBackup's batched lambda for the same complexity reason; the alternatives
// produced are byte-identical to the single-row path (see TableIsArrayFetchable's safe set).
BackupValue DecodeBatchedColumn(RowArrayCursor& cursor,
                                SqlSchema::Column const& colDef,
                                std::size_t rowInBatch,
                                SqlColumnIndex columnIndex)
{
    using namespace SqlColumnTypeDefinitions;
    auto const r = rowInBatch;
    auto const i = columnIndex;

    auto const orNull = [&](auto&& valueOpt, auto&& transform) -> BackupValue {
        if (valueOpt)
            return transform(*valueOpt);
        return std::monostate {};
    };

    if (std::holds_alternative<Bool>(colDef.type))
        // Decode to bool so the variant alternative (and thus the serialized bytes) matches the
        // single-row path, whether the driver bound the column as int64 or as text.
        return orNull(ReadBatchedBool(cursor, r, i), [](bool v) -> BackupValue { return v; });
    if (std::holds_alternative<Integer>(colDef.type) || std::holds_alternative<Bigint>(colDef.type)
        || std::holds_alternative<Smallint>(colDef.type) || std::holds_alternative<Tinyint>(colDef.type))
        return orNull(cursor.GetI64(r, i), [](int64_t v) -> BackupValue { return v; });
    if (std::holds_alternative<Real>(colDef.type))
        return orNull(cursor.GetF64(r, i), [](double v) -> BackupValue { return v; });
    if (std::holds_alternative<Varchar>(colDef.type) || std::holds_alternative<Char>(colDef.type)
        || std::holds_alternative<Decimal>(colDef.type) || std::holds_alternative<NVarchar>(colDef.type)
        || std::holds_alternative<NChar>(colDef.type) || std::holds_alternative<Time>(colDef.type))
        // Text-family cells: GetString returns UTF-8 regardless of how the driver bound the column,
        // matching the single-row path's std::string / (u16string -> ToUtf8) decode. Time reaches
        // here only on PG/MSSQL (gated by TableIsArrayFetchable); it is read as driver text on both paths.
        return orNull(cursor.GetString(r, i), [](auto& v) -> BackupValue { return std::move(v); });
    if (std::holds_alternative<Date>(colDef.type))
        // Native SQL_DATE_STRUCT array bind; same std::format as the single-row SqlDate read.
        return orNull(cursor.GetDate(r, i), [](auto const& v) -> BackupValue { return std::format("{}", v); });
    if (std::holds_alternative<DateTime>(colDef.type) || std::holds_alternative<Timestamp>(colDef.type))
        // Native SQL_TIMESTAMP_STRUCT array bind; same text as the single-row SqlDateTime read.
        return orNull(cursor.GetTimestamp(r, i), [](auto const& v) -> BackupValue { return FormatBackupDateTime(v); });
    if (std::holds_alternative<Guid>(colDef.type))
        // Raw SQL_C_GUID array bind (MSSQL/PG only); same to_string as the single-row SqlGuid read.
        return orNull(cursor.GetGuid(r, i), [](auto const& v) -> BackupValue { return to_string(v); });

    // Unreachable: TableIsArrayFetchable admits only the safe set. Reaching here means the safe-set
    // and this decode ladder drifted.
    throw std::logic_error(std::format("DecodeBatchedColumn: column '{}' has a type not in the "
                                       "array-fetch safe set; TableIsArrayFetchable / decode ladder drift",
                                       colDef.name));
}

// Decodes a whole fetched row from the single-row cursor into @p row (cleared first), wrapping each
// column decode with the debug-trace + rethrow the inline loop had. Extracted from processQuery so
// that lambda's cognitive complexity stays under the clang-tidy threshold.
void DecodeRowSingle(SqlResultCursor& cursor,
                     SqlSchema::Table const& table,
                     SqlServerType serverType,
                     std::string_view tableName,
                     std::vector<bool> const& guidStoredAsText,
                     std::vector<bool> const& isReadVerbatim,
                     std::vector<BackupValue>& row)
{
    ZoneScopedN("Backup::DecodeRow");
    row.clear();
    auto const cols = static_cast<SqlColumnIndex>(table.columns.size());
    for (SqlColumnIndex i = 1; i <= cols; ++i)
    {
        auto const& colDef = table.columns[i - 1];
        try
        {
            if constexpr (DebugBackupWorker)
                std::println(stderr, "DEBUG: Processing col {} ({}) type index: {}", i, colDef.name, colDef.type.index());
            row.emplace_back(DecodeSingleRowColumn(
                cursor, colDef, i, serverType, IsGuidStoredAsText(guidStoredAsText, i - 1), isReadVerbatim[i - 1]));
        }
        catch ([[maybe_unused]] std::exception const& e)
        {
            if constexpr (DebugBackupWorker)
                std::println(stderr,
                             "DEBUG: Exception processing row for table {} col {} ({}): {}",
                             tableName,
                             i,
                             colDef.name,
                             e.what());
            throw;
        }
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void ProcessChunkBackup(BackupContext& ctx, SqlConnection& conn, detail::Chunk const& chunk, WorkerChunkArchive& archive)
{
    auto const& table = *chunk.table;
    ZoneScopedN("SqlBackup::ProcessChunkBackup");
    ZoneTextObject(table.name);
    std::string const& tableName = table.name;
    auto const chunkDirectory =
        ChunkDirectory(ctx.multiSchema ? std::string_view { table.schema } : std::string_view {}, tableName);
    auto& state = *chunk.state;

    if (table.columns.empty())
    {
        state.failed.store(true);
        ctx.progress.Update({ .state = Progress::State::Error,
                              .tableName = tableName,
                              .currentRows = 0,
                              .totalRows = 0,
                              .message = "No columns found for table "s + tableName });
        return;
    }

    SqlStatement stmt { conn };
    auto const& formatter = conn.QueryFormatter();

    auto const formattedTableName = SourceTableReference(formatter, table);
    bool const usePkRange = chunk.strategy == detail::ChunkStrategy::PrimaryKeyRange && !chunk.pkColumn.empty();

    if (!usePkRange)
    {
        // OFFSET path: exact total via COUNT(*), discovered by the (single) worker of this table.
        // PK-range totals were estimated (key span) and reported at plan time.
        ZoneScopedN("Backup::CountRows");
        auto const counted = static_cast<size_t>(
            stmt.ExecuteDirectScalar<int64_t>(std::format("SELECT COUNT(*) FROM {}", formattedTableName)).value_or(0));
        state.totalRows.store(counted);
        ctx.progress.AddTotalItems(counted);
    }
    size_t const totalRows = state.totalRows.load();

    // First chunk of the table to start fires the Started event (chunks run on many workers).
    if (!state.started.exchange(true))
        ctx.progress.Update({ .state = Progress::State::Started,
                              .tableName = tableName,
                              .currentRows = 0,
                              .totalRows = totalRows,
                              .message = "Started backup"s });

    if constexpr (DebugBackupWorker)
    {
        std::println(stderr, "DEBUG: ProcessChunkBackup: Starting backup for {} ({} rows)", tableName, totalRows);
        std::println(stderr, "DEBUG: Creating writer...");
    }
    auto writer = CreateMsgPackChunkWriter(ctx.backupSettings.chunkSizeBytes);
    if constexpr (DebugBackupWorker)
        std::println(stderr, "DEBUG: Writer created.");

    size_t subChunkId = 0;
    // Rows read by THIS chunk in the current attempt; for the OFFSET path this doubles as the
    // resume cursor (seeded from the chunk's offset). Reset to 0 on a PK-range window retry.
    size_t processedRows = chunk.offset;
    // Progress high-water mark across attempts: rows are only reported to the progress manager
    // (and the shared per-table counter) beyond this, so a retried window never double-counts.
    size_t reportedRows = 0;
    unsigned retryCount = 0;

    size_t rowsAtLastFlush = 0;
    // Highest sub-chunk count any abandoned attempt of this chunk flushed; used to delete stale
    // sub-chunk files if the next attempt produces fewer.
    size_t maxSubChunksFlushed = 0;

    // Abandons what the current attempt read; the next one reads the chunk from its first row.
    auto const restartChunk = [&] {
        maxSubChunksFlushed = std::max(maxSubChunksFlushed, subChunkId);
        writer->Clear();
        subChunkId = 0;
        processedRows = chunk.offset;
        rowsAtLastFlush = chunk.offset;
    };

    auto flushChunk = [&]() {
        ZoneScopedN("Backup::FlushChunk");
        std::string data = writer->Flush();
        if (data.empty())
            return;

        // Throughput plots (emitted only at flush boundaries, negligible cost).
        TracyPlot("Backup.ChunkBytes", static_cast<int64_t>(data.size()));

        std::string const entryName = BackupChunkEntryName(chunkDirectory, chunk.windowIndex, subChunkId);

        // Checksum semantics unchanged: SHA-256 of the UNCOMPRESSED chunk bytes (restore verifies
        // after libzip's transparent decompression).
        std::string checksum;
        {
            ZoneScopedN("Backup::Sha256");
            checksum = Sha256::Hash(data);
        }
        if (ctx.checksums && ctx.checksumMutex)
        {
            auto const checksumLock = std::scoped_lock(*ctx.checksumMutex);
            (*ctx.checksums)[entryName] = checksum;
        }

        // Hand the chunk to the worker's private archive: compression happens in THIS worker
        // thread when the archive's rotation fills (overlapped with the network-bound fetch), and
        // the finalize phase raw-merges the precompressed entries into the final zip. No shared
        // zip lock on the data path anymore.
        archive.Add(entryName, data);

        TracyPlot("Backup.RowsPerChunk", static_cast<int64_t>(processedRows - rowsAtLastFlush));
        rowsAtLastFlush = processedRows;
        writer->Clear();
        subChunkId++;
    };

    if constexpr (DebugBackupWorker)
        std::println(stderr, "DEBUG: Reserving row...");
    std::vector<BackupValue> row;
    row.reserve(table.columns.size());
    if constexpr (DebugBackupWorker)
        std::println(stderr, "DEBUG: Row reserved. Entering FetchRow loop...");

    auto const columnCount = table.columns.size();

    // Shared fetch-decode-write body for both strategies. The ONLY difference between the OFFSET and
    // PK-range paths is the query string passed here; this loop (cursor + the per-column decode switch +
    // WriteRow + flush) is identical, so the decode ladder is not duplicated. The OFFSET path calls this
    // once per retry attempt; the PK-range path calls it once per primary-key window.
    auto processQuery = [&](std::string const& selectQuery) {
        auto cursor = [&] {
            ZoneScopedN("Backup::ExecuteSelect");
            return stmt.ExecuteDirect(selectQuery);
        }();

        auto const guidStoredAsText = DescribeGuidStoredAsText(cursor, table);
        auto isReadVerbatim = std::vector<bool> {};
        std::ranges::transform(table.columns, std::back_inserter(isReadVerbatim), [&](SqlSchema::Column const& column) {
            return IsReadVerbatim(formatter, column);
        });

        while (true)
        {
            bool hasRow = false;
            {
                ZoneScopedN("Backup::FetchRow");
                hasRow = cursor.FetchRow();
            }
            if (!hasRow)
                break;

            if constexpr (DebugBackupWorker)
                std::println(stderr, "DEBUG: FetchRow returned true for {}", tableName);
            DecodeRowSingle(cursor, table, conn.ServerType(), tableName, guidStoredAsText, isReadVerbatim, row);

            try
            {
                ZoneScopedN("Backup::WriteRow");
                writer->WriteRow(row);
            }
            catch ([[maybe_unused]] std::exception const& e)
            {
                if constexpr (DebugBackupWorker)
                    std::println(stderr, "DEBUG: Exception in WriteRow for table {}: {}", tableName, e.what());
                throw;
            }
            processedRows++;
            if (processedRows > reportedRows)
            {
                // Beyond the high-water mark: report for rate calculation and the shared
                // per-table cumulative counter (a retried window never double-counts).
                reportedRows = processedRows;
                state.processedRows.fetch_add(1, std::memory_order_relaxed);
                ctx.progress.OnItemsProcessed(1);
            }

            if (writer->IsChunkFull())
            {
                flushChunk();
                ctx.progress.Update({ .state = Progress::State::InProgress,
                                      .tableName = tableName,
                                      .currentRows = state.processedRows.load(std::memory_order_relaxed),
                                      .totalRows = totalRows,
                                      .message = "Writing chunk..."s });
            }
        }
    };

    // Bulk array-fetch fetch-decode-write body, used only for "array-fetchable" tables
    // (chunk.arrayFetchable, classified by TableIsArrayFetchable). Instead of one SQLGetData per
    // cell, ExecuteBatchFetch binds a contiguous per-column buffer and the driver materializes whole
    // blocks of rows per round-trip — this delivers the bulk of the SQLGetData reduction for the
    // simple-column tables. The per-column decode mirrors processQuery's switch but is restricted to
    // the safe type set TableIsArrayFetchable allows (integer family + Bool -> int64; Real -> double;
    // Varchar/Char/Decimal -> narrow text). The BackupValue alternative produced for each type
    // is identical to the single-row path: int64_t for the integer family, double for Real, bool for
    // Bool, std::string for the text/decimal types, and std::monostate for SQL NULL.
    //
    // Unlike processQuery, this path has NO transient-error retry: a transient error propagates and
    // fails the table. Re-running the backup is idempotent (every chunk entry is added with
    // ZIP_FL_OVERWRITE), the same simplification adopted for the PK-range single-row path in P3.
    auto processQueryBatched = [&](std::string const& selectQuery) {
        using namespace SqlColumnTypeDefinitions;

        // Array depth: rows materialized per SQLFetchScroll round-trip. 512 balances per-round-trip
        // amortization against the per-column buffer footprint (arrayDepth * MaxCharColumnBytes).
        [[maybe_unused]] constexpr std::size_t ArrayDepth = 512;
        auto const cols = static_cast<SqlColumnIndex>(columnCount);

        auto cursor = [&] {
            ZoneScopedN("Backup::ExecuteBatchFetch");
            return stmt.ExecuteBatchFetch(selectQuery, ArrayDepth);
        }();

        while (true)
        {
            std::size_t n = 0;
            {
                ZoneScopedN("Backup::FetchArray");
                n = cursor.FetchArray();
            }
            if (n == 0)
                break;

            for (std::size_t r = 0; r < n; ++r)
            {
                row.clear();
                {
                    ZoneScopedN("Backup::DecodeRow");
                    for (SqlColumnIndex i = 1; i <= cols; ++i)
                        row.emplace_back(DecodeBatchedColumn(cursor, table.columns[i - 1], r, i));
                } // End DecodeRow zone

                {
                    ZoneScopedN("Backup::WriteRow");
                    writer->WriteRow(row);
                }
                processedRows++;
                if (processedRows > reportedRows)
                {
                    // Beyond the high-water mark: report for rate calculation and the shared
                    // per-table cumulative counter (a retried window never double-counts).
                    reportedRows = processedRows;
                    state.processedRows.fetch_add(1, std::memory_order_relaxed);
                    ctx.progress.OnItemsProcessed(1);
                }

                if (writer->IsChunkFull())
                {
                    flushChunk();
                    ctx.progress.Update({ .state = Progress::State::InProgress,
                                          .tableName = tableName,
                                          .currentRows = state.processedRows.load(std::memory_order_relaxed),
                                          .totalRows = totalRows,
                                          .message = "Writing chunk..."s });
                }
            }
        }
    };

    // Runs one chunk's query, preferring the bulk array-fetch path for array-fetchable tables but
    // transparently falling back to the proven single-row path when the cursor cannot be built.
    // The planner classifies a table as array-fetchable from its schema, yet a driver can still
    // describe a column in a way the fixed-stride cursor cannot bind — notably SQLite, whose dynamic
    // typing makes SQLDescribeCol report some columns as unbounded LONGVARCHAR. RowArrayCursor throws
    // RowArrayCursorUnsupported from its constructor, BEFORE any row is fetched or any chunk flushed,
    // so falling back here is safe (no partial output) and keeps the backup correct rather than
    // failing the whole table on a misclassification. A text longer than its column was reported to be shows
    // only when its row is read (RowArrayCursorTruncated): the chunk is then read again from its first row.
    auto const runChunk = [&](std::string const& selectQuery) {
        if (chunk.arrayFetchable && !state.hasOverlongText.load(std::memory_order_relaxed))
        {
            try
            {
                processQueryBatched(selectQuery);
                return;
            }
            catch (RowArrayCursorUnsupported const& e)
            {
                ctx.progress.Update(
                    { .state = Progress::State::Warning,
                      .tableName = tableName,
                      .currentRows = state.processedRows.load(),
                      .totalRows = totalRows,
                      .message = std::format("Table not bulk-fetchable ({}); using single-row path", e.what()) });
            }
            catch (RowArrayCursorTruncated const&)
            {
                // Not worth a warning: nothing is lost, and the table may hold such a text in every chunk.
                state.hasOverlongText.store(true, std::memory_order_relaxed);
                restartChunk();
            }
        }
        processQuery(selectQuery);
    };

    if (usePkRange)
    {
        // One chunk == one plan-time window [chunk.lo, chunk.hi]; other windows of this table run
        // on other workers concurrently. Transient errors re-run the WHOLE window: filenames repeat
        // across attempts (ZIP_FL_OVERWRITE -> idempotent), `reportedRows` keeps progress from
        // double-counting, and stale sub-chunks of longer earlier attempts are deleted after the
        // final flush below. Hard errors propagate and fail the table.
        while (true)
        {
            try
            {
                std::string selectQuery;
                {
                    ZoneScopedN("Backup::BuildQuery");
                    selectQuery = BuildSelectQueryWithPkRange(formatter, table, chunk.pkColumn, chunk.lo, chunk.hi);
                }
                // Array-fetch simple-column tables; everything else (and any table the cursor can't
                // bind) keeps the proven single-row path.
                runChunk(selectQuery);
                break;
            }
            catch (SqlException const& e)
            {
                if (ClassifyRetryOutcome(e.info(), retryCount, ctx.retrySettings) == RetryAction::GiveUp)
                    throw;
                ++retryCount;
                restartChunk();
                ctx.progress.Update({ .state = Progress::State::Warning,
                                      .tableName = tableName,
                                      .currentRows = state.processedRows.load(),
                                      .totalRows = totalRows,
                                      .message = std::format("Transient error, retry {}/{}, re-reading window {}: {}",
                                                             retryCount,
                                                             ctx.retrySettings.maxRetries,
                                                             chunk.windowIndex,
                                                             e.what()) });
                conn.Close();
                std::this_thread::sleep_for(CalculateRetryDelay(retryCount - 1, ctx.retrySettings));
                if (!ConnectWithRetry(conn, ctx.connectionString, ctx.retrySettings, ctx.progress, tableName))
                {
                    state.failed.store(true);
                    ctx.progress.Update({ .state = Progress::State::Error,
                                          .tableName = tableName,
                                          .currentRows = state.processedRows.load(),
                                          .totalRows = totalRows,
                                          .message = "Failed to reconnect after transient error" });
                    return;
                }
                stmt = SqlStatement { conn };
            }
        }
    }
    else if (chunk.arrayFetchable)
    {
        // OFFSET path, array-fetchable table: single SELECT (offset 0) read in bulk. Like the
        // PK-range batched path, there is NO transient-error retry here — a transient error
        // propagates and fails the table; re-running the backup is idempotent (ZIP_FL_OVERWRITE).
        // The transient-retry/resume machinery below is reserved for the single-row path.
        std::string selectQuery;
        {
            ZoneScopedN("Backup::BuildQuery");
            selectQuery = BuildSelectQueryWithOffset(formatter, table, processedRows);
        }
        runChunk(selectQuery);
    }
    else
    {
        // OFFSET path: retry loop with offset-based resumption (unchanged behavior).
        while (retryCount <= ctx.retrySettings.maxRetries)
        {
            try
            {
                // Build query with current offset for resumption
                std::string selectQuery;
                {
                    ZoneScopedN("Backup::BuildQuery");
                    selectQuery = BuildSelectQueryWithOffset(formatter, table, processedRows);
                }
                processQuery(selectQuery);

                // Successfully completed - exit retry loop
                break;
            }
            catch (SqlException const& e)
            {
                if (ClassifyRetryOutcome(e.info(), retryCount, ctx.retrySettings) == RetryAction::GiveUp)
                {
                    if constexpr (DebugBackupWorker)
                        std::println(stderr, "DEBUG: Exception in FetchRow loop for table {}: {}", tableName, e.what());
                    throw;
                }

                ++retryCount;
                flushChunk(); // Save completed rows before retry

                ctx.progress.Update({ .state = Progress::State::Warning,
                                      .tableName = tableName,
                                      .currentRows = processedRows,
                                      .totalRows = totalRows,
                                      .message = std::format("Transient error, retry {}/{}, resuming from row {}: {}",
                                                             retryCount,
                                                             ctx.retrySettings.maxRetries,
                                                             processedRows,
                                                             e.what()) });

                // Reconnect and resume from last successful row
                conn.Close();
                std::this_thread::sleep_for(CalculateRetryDelay(retryCount - 1, ctx.retrySettings));

                if (!ConnectWithRetry(conn, ctx.connectionString, ctx.retrySettings, ctx.progress, tableName))
                {
                    state.failed.store(true);
                    ctx.progress.Update({ .state = Progress::State::Error,
                                          .tableName = tableName,
                                          .currentRows = processedRows,
                                          .totalRows = totalRows,
                                          .message = "Failed to reconnect after transient error" });
                    return;
                }
                stmt = SqlStatement { conn };
                // Loop will rebuild query with new offset
            }
            catch (std::exception const& e)
            {
                if constexpr (DebugBackupWorker)
                    std::println(stderr, "DEBUG: Exception in FetchRow loop for table {}: {}", tableName, e.what());
                throw;
            }
            catch (...)
            {
                if constexpr (DebugBackupWorker)
                    std::println(stderr, "DEBUG: Unknown exception in FetchRow loop for table {}", tableName);
                throw;
            }
        }
    }

    try
    {
        flushChunk(); // Final flush
        // The last attempt may have produced fewer sub-chunks than an earlier one flushed; remove the
        // leftovers so restore never reads stale rows.
        if (maxSubChunksFlushed > subChunkId)
            DeleteStaleSubChunks(archive, ctx, chunkDirectory, chunk.windowIndex, subChunkId, maxSubChunksFlushed);
    }
    catch (std::exception const& e)
    {
        if constexpr (DebugBackupWorker)
            std::println(stderr, "DEBUG: Exception in Final FlushChunk for table {}: {}", tableName, e.what());
        throw;
    }
}

void ChunkWorker(ThreadSafeQueue<detail::Chunk>& chunkQueue,
                 BackupContext ctx,
                 SqlConnection& conn,
                 WorkerChunkArchive& archive)
{
    static std::atomic<int> workerCounter { 0 };
    auto const workerName = std::format("BackupWorker-{}", workerCounter.fetch_add(1));
    TracySetThreadName(workerName.c_str());

    // The tables this worker read. Should its last archive get lost, rows of theirs are missing.
    auto readTables = std::set<TableBackupState*> {};
    auto const failReadTables = [&readTables] {
        for (auto* const state: readTables)
            state->failed.store(true);
    };

    try
    {
        detail::Chunk chunk;
        while (chunkQueue.WaitAndPop(chunk))
        {
            if (chunk.state)
                readTables.insert(chunk.state);
            try
            {
                ProcessChunkBackup(ctx, conn, chunk, archive);
            }
            catch (std::exception const& e)
            {
                if (chunk.state)
                    chunk.state->failed.store(true);
                ctx.progress.Update({ .state = Progress::State::Error,
                                      .tableName = chunk.table ? chunk.table->name : "Unknown",
                                      .currentRows = 0,
                                      .totalRows = 0,
                                      .message = std::string("Backup failed: ") + e.what() });
            }

            // The worker that completes the table's last chunk reports it finished (suppressed if
            // any chunk of the table failed — the Error event above already told the user).
            if (chunk.state && chunk.state->remainingChunks.fetch_sub(1) == 1 && !chunk.state->failed.load() && chunk.table)
                ctx.progress.Update({ .state = Progress::State::Finished,
                                      .tableName = chunk.table->name,
                                      .currentRows = chunk.state->processedRows.load(),
                                      .totalRows = chunk.state->totalRows.load(),
                                      .message = "Finished table backup"s });
        }

        // Seal the worker's final (partially filled) archive so its entries reach the merge;
        // the compression of this tail runs here, still inside the worker thread.
        archive.Seal();
    }
    catch (std::exception const& e)
    {
        failReadTables();
        ctx.progress.Update({ .state = Progress::State::Error,
                              .tableName = "Unknown",
                              .currentRows = 0,
                              .totalRows = 0,
                              .message = "Worker Fatal: "s + e.what() });
    }
    catch (...)
    {
        failReadTables();
        ctx.progress.Update({ .state = Progress::State::Error,
                              .tableName = "Unknown",
                              .currentRows = 0,
                              .totalRows = 0,
                              .message = "Worker Fatal: Unknown exception" });
    }
}

} // namespace Lightweight::SqlBackup::detail
