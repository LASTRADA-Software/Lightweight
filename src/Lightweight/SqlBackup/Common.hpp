// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../DataBinder/SqlDateTime.hpp"
#include "../SqlConnection.hpp"
#include "../SqlError.hpp"
#include "../SqlRetryPolicy.hpp"
#include "SqlBackup.hpp"
#include "TableFilter.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <expected>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__clang__)
    #pragma clang diagnostic push
    #pragma clang diagnostic ignored "-Wnullability-extension"
#endif
#include <zip.h>
#if defined(__clang__)
    #pragma clang diagnostic pop
#endif

namespace Lightweight::SqlBackup::detail
{

/// @brief Reports a warning about a table.
/// @param progress Receives it.
/// @param tableName The table.
/// @param message What to say.
inline void Warn(ProgressManager& progress, std::string tableName, std::string message)
{
    progress.Update({ .state = Progress::State::Warning,
                      .tableName = std::move(tableName),
                      .currentRows = 0,
                      .totalRows = std::nullopt,
                      .message = std::move(message) });
}

/// Maximum declared buffer size for binary LOB columns during backup.
/// The actual data can grow beyond this via automatic ODBC buffer resizing.
/// Set to 16MB to handle typical BLOB/VARBINARY(MAX) columns.
inline constexpr size_t MaxBinaryLobBufferSize = 16 * 1024 * 1024;

/// Metadata for a ZIP entry used during restore operations.
struct ZipEntryInfo
{
    zip_int64_t index {};
    std::string name;
    zip_uint64_t size {};
    bool valid = false;
};

/// Determines if the given SQL error is a transient error that can be retried.
///
/// Thin adapter over @ref Lightweight::GenericRetryOps(), which is where the classification
/// actually lives — the backup engine no longer carries its own copy of the heuristics. The
/// dialect-agnostic classifier is used because this helper is reached from contexts that have an
/// error but not the connection it came from; a caller that does have a connection should build a
/// @ref Lightweight::SqlRetryPolicy with @c SqlRetryPolicy::For() and get the sharper per-DBMS
/// classification instead.
///
/// Transient errors include:
/// - Connection errors (ODBC class 08)
/// - Timeout errors (HYT00, HYT01)
/// - Transaction rollback due to deadlock/serialization (class 40)
/// - Database locked (common in SQLite)
///
/// @param error The SQL error information to check.
/// @return true if the error is transient and the operation can be retried.
LIGHTWEIGHT_API bool IsTransientError(SqlErrorInfo const& error);

/// Calculates the delay for the given retry attempt using exponential backoff.
///
/// Delegates to @ref Lightweight::SqlRetryPolicy::DelayFor().
///
/// @param attempt The current retry attempt number (0-based).
/// @param settings The retry configuration.
/// @return The delay to wait before the next retry.
LIGHTWEIGHT_API std::chrono::milliseconds CalculateRetryDelay(unsigned attempt, RetrySettings const& settings) noexcept;

/// What a retry loop should do after an attempt failed.
///
/// An alias for @ref Lightweight::SqlRetryAction; the backup engine shares the library-wide
/// vocabulary rather than defining its own.
///
/// @see ClassifyRetryOutcome
using RetryAction = SqlRetryAction;

/// @brief Decides whether a failed attempt should be retried.
///
/// Extracted from the retry loops so the policy can be exercised without provoking a real
/// transient driver failure. This performs no I/O and touches no handle, so a test drives it by
/// constructing a @ref SqlErrorInfo — the same approach the `IsTransientError` cases above use.
///
/// Delegates to @ref Lightweight::SqlRetryPolicy::Decide(), keeping the decision in one place.
///
/// @param error The error reported by the failed attempt.
/// @param attemptsSoFar How many retries have already been consumed.
/// @param settings The retry configuration supplying the budget.
/// @return @ref RetryAction::Retry when the caller should back off and try again.
[[nodiscard]] LIGHTWEIGHT_API RetryAction ClassifyRetryOutcome(SqlErrorInfo const& error,
                                                               unsigned attemptsSoFar,
                                                               RetrySettings const& settings);

/// @brief Decides whether and why a failed attempt on @p conn is retried, with the classifier of
///        the connection's DBMS (@ref Lightweight::SqlRetryPolicy::For()).
///
/// Unlike @ref ClassifyRetryOutcome, the decision says why the policy gives up, so a caller can tell
/// an error that is not transient (@ref SqlRetryGiveUpReason::NotTransient) from a retry budget
/// that ran out.
///
/// @param conn The connection the attempt ran on; selects the DBMS-specific classifier.
/// @param error The error reported by the failed attempt.
/// @param attemptsSoFar How many retries have already been consumed.
/// @param settings The retry configuration supplying the budget.
/// @return The decision, with its give-up reason.
[[nodiscard]] LIGHTWEIGHT_API SqlRetryDecision ClassifyRetryDecision(SqlConnection const& conn,
                                                                     SqlErrorInfo const& error,
                                                                     unsigned attemptsSoFar,
                                                                     RetrySettings const& settings);

/// @brief Tests whether the retry policy of @p conn's DBMS gives up on @p error as not transient: the
///        error is about the data or the statement, not about the connection.
///
/// @param conn The connection the attempt ran on; selects the DBMS-specific classifier.
/// @param error The error reported by the failed attempt.
/// @param attemptsSoFar How many retries have already been consumed.
/// @param settings The retry configuration supplying the budget.
/// @return true if ClassifyRetryDecision() gives up with @ref SqlRetryGiveUpReason::NotTransient.
[[nodiscard]] LIGHTWEIGHT_API bool IsPermanentError(SqlConnection const& conn,
                                                    SqlErrorInfo const& error,
                                                    unsigned attemptsSoFar,
                                                    RetrySettings const& settings);

/// The ODBC connection string a connect info stands for: a connection string is returned unchanged, a data source is
/// flattened to its connection string.
///
/// @param info The connect info the public SqlBackup overloads were given.
/// @return The ODBC connection string to back up from or restore into.
/// @throws SqlException with SQLSTATE IM001 for a SqliteConnectInfo: SqlBackup is ODBC-only.
[[nodiscard]] LIGHTWEIGHT_API SqlConnectionString OdbcConnectionStringOf(SqlConnectInfo const& info);

/// Connects to the database with retry logic for transient errors.
///
/// @param conn The connection object to use.
/// @param connectionString The connection string.
/// @param settings The retry configuration.
/// @param progress Progress manager for reporting retry attempts.
/// @param operation Name of the operation for progress messages.
/// @return true if connection succeeded, false if failed after all retries.
LIGHTWEIGHT_API bool ConnectWithRetry(SqlConnection& conn,
                                      SqlConnectionString const& connectionString,
                                      RetrySettings const& settings,
                                      ProgressManager& progress,
                                      std::string const& operation);

/// Retries a function on transient errors with exponential backoff.
///
/// A thin wrapper over @ref Lightweight::SqlRetryPolicy::Execute() that routes each retry notice
/// into @p progress. @p func is taken by value because it is invoked repeatedly — forwarding an
/// rvalue more than once would use a moved-from callable.
///
/// @tparam Func The callable type.
/// @param func The function to execute.
/// @param settings Retry configuration.
/// @param progress Progress manager for reporting retry attempts.
/// @param operation Name of the operation for progress messages.
/// @return The result of the function.
/// @throws SqlException if max retries exceeded or non-transient error occurs.
template <typename Func>
auto RetryOnTransientError(Func func, RetrySettings const& settings, ProgressManager& progress, std::string const& operation)
    -> decltype(func())
{
    auto policy = SqlRetryPolicy { settings };

    policy.SetRetryObserver([&progress, &operation, &settings](SqlRetryAttempt const& attempt) {
        progress.Update({ .state = Progress::State::Warning,
                          .tableName = operation,
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          // Formatting the error info reproduces SqlException::what() exactly, so
                          // the wording of these progress lines is unchanged by the migration.
                          .message = std::format("Transient error, retry {}/{}: {}",
                                                 attempt.retryNumber,
                                                 settings.maxRetries,
                                                 std::format("{}", attempt.error)) });
    });

    return policy.Execute(std::move(func));
}

/// Returns the current date and time in ISO 8601 format.
///
/// @return ISO 8601 formatted timestamp string.
LIGHTWEIGHT_API std::string CurrentDateTime();

/// Reads a ZIP entry into a container.
///
/// The entry's size is the uncompressed size the archive declares, which an untrusted archive may
/// state at will: it is checked against @p maxBytes before it sizes the container, and the read
/// never yields more than it.
///
/// @tparam Container The container type (e.g., std::string, std::vector<uint8_t>).
/// @param zip The ZIP archive handle.
/// @param index The index of the entry to read.
/// @param size The size of the entry in bytes, as the archive declares it.
/// @param maxBytes The largest size accepted (see RestoreSettings::maxEntryBytes).
/// @return The entry's contents, or why they were not read.
template <typename Container>
std::expected<Container, std::string> ReadZipEntry(zip_t* zip, zip_int64_t index, zip_uint64_t size, std::size_t maxBytes)
{
    if (size > maxBytes)
        return std::unexpected { std::format(
            "the archive declares {} bytes for it, more than the {} bytes restore reads for one entry", size, maxBytes) };

    zip_file_t* file = zip_fopen_index(zip, static_cast<zip_uint64_t>(index), 0);
    if (!file)
        return std::unexpected { std::string { "it cannot be opened" } }; // LCOV_EXCL_LINE

    Container data;
    data.resize(static_cast<std::size_t>(size));

    auto filled = zip_uint64_t { 0 };
    auto bytesRead = zip_int64_t { 0 };
    while (filled < size && (bytesRead = zip_fread(file, data.data() + filled, size - filled)) > 0)
        filled += static_cast<zip_uint64_t>(bytesRead);
    // libzip compares the entry's CRC with its content only when it reads the end of the entry.
    auto beyond = char {};
    if (bytesRead >= 0 && filled == size)
        bytesRead = zip_fread(file, &beyond, 1);
    auto const closed = zip_fclose(file);

    if (bytesRead > 0)
        return std::unexpected { std::string { "it is longer than the archive declares" } };
    if (bytesRead < 0 || closed != 0 || filled != size)
        return std::unexpected { std::string { "it cannot be read in full, or its content does not match its CRC" } };

    return data;
}

/// The largest `metadata.json` or `checksums.json` restore reads, whatever RestoreSettings::maxEntryBytes
/// allows: each is parsed into a document several times its size, and the metadata of a large schema
/// stays far below it.
inline constexpr std::size_t MaxMetadataEntryBytes = 64ULL * 1024 * 1024;

/// The limit for `metadata.json` and `checksums.json` under @p maxEntryBytes.
/// @param maxEntryBytes The limit for one archive entry (see RestoreSettings::maxEntryBytes).
/// @return The smaller of @p maxEntryBytes and MaxMetadataEntryBytes.
[[nodiscard]] constexpr std::size_t MetadataEntryLimit(std::size_t maxEntryBytes) noexcept
{
    return std::min(maxEntryBytes, MaxMetadataEntryBytes);
}

/// @p name for a message about an archive, without quotes: control characters (see
/// Lightweight::detail::ControlCharacterLength()), and every byte above 0x7F of a name that is no
/// well-formed UTF-8, are written as `\xHH`.
/// @param name The name, as the archive holds it.
/// @return The name for a message.
[[nodiscard]] LIGHTWEIGHT_API std::string EscapedName(std::string_view name);

/// Tells whether @p entryName ends in a data chunk file name as backup writes them: `NNNN.msgpack` or
/// `NNNN_NN.msgpack`, digits only. Restore reads no other entry as a chunk.
/// @param entryName The archive entry name.
/// @return Whether its file name is a chunk's.
[[nodiscard]] LIGHTWEIGHT_API bool IsChunkFileName(std::string_view entryName) noexcept;

/// @p name in double quotes for a message about an archive. Control characters (see
/// Lightweight::detail::ControlCharacterLength()), and every byte above 0x7F of a name that is no
/// well-formed UTF-8, are written as `\xHH`, so a name from an archive cannot drive the terminal.
/// @param name The name, as the archive holds it.
/// @return The name for a message.
[[nodiscard]] LIGHTWEIGHT_API std::string QuotedName(std::string_view name);

/// @brief The text a backup stores a date and time as: `YYYY-MM-DDTHH:MM:SS.` and the fraction of a second, three
/// digits of it, or as many more (up to nine) as the value has.
/// @param value The date and time.
/// @return The text.
[[nodiscard]] LIGHTWEIGHT_API std::string FormatBackupDateTime(SqlDateTime const& value);

/// Formats a table name with optional schema prefix.
///
/// @param schema The schema name (may be empty).
/// @param table The table name.
/// @return Quoted table name, optionally prefixed with quoted schema.
LIGHTWEIGHT_API std::string FormatTableName(std::string_view schema, std::string_view table);

/// Returns the archive folder below `data/` that holds a table's chunks.
///
/// A single-schema archive uses `<table>`, a multi-schema archive `<schema>/<table>`. Dots in
/// either name become underscores, so the folder never adds a path segment of its own.
///
/// @param schema The table's schema in a multi-schema archive; empty in a single-schema archive.
/// @param table The table name.
/// @return The folder, relative to `data/`.
LIGHTWEIGHT_API std::string ChunkDirectory(std::string_view schema, std::string_view table);

/// Extracts the folder below `data/` from a chunk entry name `data/<folder>/<chunk>.msgpack`.
///
/// @param entryName The ZIP entry name.
/// @return The folder (see @ref ChunkDirectory), or `std::nullopt` if @p entryName is no chunk entry.
LIGHTWEIGHT_API std::optional<std::string_view> ChunkDirectoryOf(std::string_view entryName);

/// The archive folder that holds the caller-supplied attachments (see @ref BackupAttachment).
inline constexpr std::string_view AttachmentsPrefix = "attachments/";

/// Checks that attachment names can be extracted below `attachments/` (see @ref BackupAttachment::name).
///
/// Each name must be a relative, `/`-separated path of well-formed UTF-8 without control characters. Names
/// are compared ignoring ASCII letter case, since archives get extracted on case-insensitive file systems: no
/// two may be equal, and none may also be the folder of another.
///
/// @param names The attachment names, without the `attachments/` prefix.
/// @return Nothing when all names are valid, otherwise a message naming the first offending name.
[[nodiscard]] LIGHTWEIGHT_API std::expected<void, std::string> ValidateAttachmentNames(std::span<std::string const> names);

/// Joins @p names with ", ", for messages.
///
/// A plain loop: libc++ lacks views::join_with, and Clang cannot compile its `| ranges::to` pipe
/// against libstdc++ 14.
///
/// @param names The names to join.
/// @return The joined names.
LIGHTWEIGHT_API std::string JoinNames(std::vector<std::string> const& names);

/// Lower-cases ASCII letters, for comparing identifiers of a case-insensitive dialect.
///
/// @param text The identifier.
/// @return @p text with A-Z lower-cased.
LIGHTWEIGHT_API std::string ToLowerAscii(std::string_view text);

/// Drops duplicates from @p schemas, keeping the first spelling, and sorts them; an empty list
/// becomes the one unnamed schema.
///
/// @param schemas The schemas to back up.
/// @param caseInsensitive Whether names that differ only in case are one schema.
/// @return The schemas a backup covers.
LIGHTWEIGHT_API std::vector<std::string> NormalizeSchemaNames(std::vector<std::string> schemas, bool caseInsensitive);

/// Whether a table of an archive is one that @p filter names: by the schema it is restored into, or by the one it was
/// backed up from. An archive of the connection's default schema is restored without a schema name, and `dbo.Users`
/// must find its table all the same.
///
/// @param filter The table filter.
/// @param table The table.
/// @param targetSchema The schema a single-schema archive is restored into; may be empty.
/// @return Whether the table is selected.
[[nodiscard]] LIGHTWEIGHT_API bool SelectsTable(TableFilter const& filter,
                                                TableInfo const& table,
                                                std::string_view targetSchema);

/// The message for a table filter that names no table, which must not look like a successful run.
///
/// @param tableFilter The text of the filter.
/// @return The message.
[[nodiscard]] LIGHTWEIGHT_API std::string DescribeUnmatchedFilter(std::string_view tableFilter);

/// Describes why @p tables cannot go into one archive, because two of them would share an archive
/// key or chunk folder.
///
/// Two causes exist: same-named tables of different schemas in an archive that records no schema
/// (the message points to a multi-schema archive), and names that differ only in a dot and an
/// underscore, which the chunk folder writes alike.
///
/// @param tables The tables to back up.
/// @param multiSchema Whether the archive records each table's schema.
/// @return The description, or an empty string if no two tables collide.
LIGHTWEIGHT_API std::string DescribeTableNameCollisions(SqlSchema::TableList const& tables, bool multiSchema);

/// Drops a table if it exists, handling FK constraints via cascade.
///
/// @param conn The database connection.
/// @param schema The schema name.
/// @param tableName The table name.
/// @param progress Progress manager for reporting errors.
/// @return true if table was dropped or didn't exist, false on error.
LIGHTWEIGHT_API bool DropTableIfExists(SqlConnection& conn,
                                       std::string const& schema,
                                       std::string const& tableName,
                                       ProgressManager& progress);

/// Throws if @p name, a name an archive's metadata gives, holds a control character (0x00-0x1F, 0x7F).
///
/// Such a name could not be quoted as an identifier (NUL), or would carry terminal control sequences into
/// the progress and error messages that name it. No catalog of the supported databases needs one.
///
/// @param entry Which entry of the metadata it is, for the message.
/// @param name The name.
/// @throws std::invalid_argument naming the entry.
LIGHTWEIGHT_API void ValidateArchiveName(std::string_view entry, std::string_view name);

/// Checks the names the schema an archive's metadata describes before anything is created from it:
/// no table, schema, column, key or index name may hold a control character (see ValidateArchiveName()).
/// Column defaults are checked per table when it is created, against the target dialect
/// (SqlQueryFormatter::ColumnDefaultProblem()).
///
/// @param tableMap The tables, as ParseSchema() read them.
/// @throws std::invalid_argument naming the first entry that fails, and why.
LIGHTWEIGHT_API void ValidateArchiveSchema(std::map<std::string, TableInfo> const& tableMap);

} // namespace Lightweight::SqlBackup::detail
