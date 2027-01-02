// SPDX-License-Identifier: Apache-2.0

#include "../SqlAdvisoryLock.hpp"
#include "../SqlColumnTypeDefinitions.hpp"
#include "../SqlConnection.hpp"
#include "../SqlMigration.hpp"
#include "../SqlQuery.hpp"
#include "../SqlQueryFormatter.hpp"
#include "../SqlSchema.hpp"
#include "../SqlStatement.hpp"
#include "../ThreadSafeQueue.hpp"
#include "../TracyProfiler.hpp"
#include "../Zip/ZipArchive.hpp"
#include "../Zip/ZipPath.hpp"
#include "ArchiveAdaption.hpp"
#include "Backup.hpp"
#include "ChunkPlanner.hpp"
#include "Common.hpp"
#include "ConnectionPool.hpp"
#include "Restore.hpp"
#include "RestoreFailureLog.hpp"
#include "Sha256.hpp"
#include "SqlBackup.hpp"
#include "SqlBackupFormats.hpp"
#include "TableFilter.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <deque>
#include <expected>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#if defined(__clang__)
    #pragma clang diagnostic push
    #pragma clang diagnostic ignored "-Wnullability-extension"
#endif
#include <zip.h>
#if defined(__clang__)
    #pragma clang diagnostic pop
#endif

#include <nlohmann/json.hpp>

#if defined(__linux__)
    #include <sys/sysinfo.h>
#elif defined(_WIN32)
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#elif defined(__APPLE__)
    #include <sys/sysctl.h>

    #include <mach/mach.h>
#endif

using namespace std::string_literals;

namespace Lightweight::SqlBackup
{

std::size_t GetAvailableSystemMemory() noexcept
{
#if defined(__linux__)
    struct sysinfo info {};
    if (sysinfo(&info) == 0)
        return static_cast<std::size_t>(info.freeram) * static_cast<std::size_t>(info.mem_unit);
#elif defined(_WIN32)
    MEMORYSTATUSEX status;
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status))
        return static_cast<std::size_t>(status.ullAvailPhys);
#elif defined(__APPLE__)
    // On macOS, get total memory and estimate available as half
    int mib[2] = { CTL_HW, HW_MEMSIZE };
    uint64_t memsize = 0;
    size_t len = sizeof(memsize);
    if (sysctl(mib, 2, &memsize, &len, nullptr, 0) == 0)
        return static_cast<std::size_t>(memsize / 2); // Use half of total as "available"
#endif
    return std::size_t { 4 } * 1024 * 1024 * 1024; // Default: 4GB
}

RestoreSettings CalculateRestoreSettings(std::size_t availableMemory, unsigned concurrency)
{
    RestoreSettings settings;

    // Reserve memory for OS and other processes (use 75% of available)
    std::size_t const usableMemory = availableMemory * 3 / 4;
    std::size_t const memoryPerWorker = usableMemory / std::max(1U, concurrency);

    // Calculate batch size: assume ~1KB per row average
    // Target: each worker uses max 256MB for batch buffers
    std::size_t const maxBatchMemory = std::min(memoryPerWorker / 4, std::size_t { 256 } * 1024 * 1024);
    settings.batchSize = std::clamp(maxBatchMemory / 1024, std::size_t { 100 }, std::size_t { 4000 });

    // SQLite cache: 64MB per worker, max 256MB total
    settings.cacheSizeKB = std::min(std::size_t { 65536 }, memoryPerWorker / 1024 / 4);

    // Commit interval: more frequent commits if low memory
    settings.maxRowsPerCommit = (memoryPerWorker < 512 * 1024 * 1024) ? 5000 : 10000;

    settings.memoryLimitBytes = availableMemory;
    return settings;
}

bool IsCompressionMethodSupported(CompressionMethod method) noexcept
{
    // Check both compression (1) and decompression (0) support
    return zip_compression_method_supported(static_cast<zip_int32_t>(method), 1) != 0
           && zip_compression_method_supported(static_cast<zip_int32_t>(method), 0) != 0;
}

std::vector<CompressionMethod> GetSupportedCompressionMethods() noexcept
{
    std::vector<CompressionMethod> methods;
    constexpr std::array allMethods = {
        CompressionMethod::Store, CompressionMethod::Deflate, CompressionMethod::Bzip2,
        CompressionMethod::Lzma,  CompressionMethod::Zstd,    CompressionMethod::Xz,
    };

    for (auto method: allMethods)
    {
        if (IsCompressionMethodSupported(method))
            methods.push_back(method);
    }
    return methods;
}

std::string_view CompressionMethodName(CompressionMethod method) noexcept
{
    switch (method)
    {
        case CompressionMethod::Store:
            return "store";
        case CompressionMethod::Deflate:
            return "deflate";
        case CompressionMethod::Bzip2:
            return "bzip2";
        case CompressionMethod::Lzma:
            return "lzma";
        case CompressionMethod::Zstd:
            return "zstd";
        case CompressionMethod::Xz:
            return "xz";
    }
    return "unknown"; // LCOV_EXCL_LINE - unreachable default case
}

std::string RedactConnectionStringSecrets(std::string_view connectionString)
{
    return SqlConnectionString::SanitizePwd(connectionString);
}

namespace
{
    /// The format of an archive that holds one schema (or the tables of all schemas, unqualified).
    constexpr auto SingleSchemaFormatVersion = std::string_view { "1.0" };

    /// The format of an archive that records each table's schema.
    constexpr auto MultiSchemaFormatVersion = std::string_view { "2.0" };

    /// Re-keys the tables of a multi-schema archive by their bare names and drops their schemas, for
    /// a target without schemas.
    /// @param tableMap The tables of the archive.
    /// @param caseInsensitive Whether the target treats names that differ only in case as one.
    /// @return The flattened tables, or the names that occur in more than one schema.
    std::expected<std::map<std::string, TableInfo>, std::vector<std::string>> FlattenSchemas(
        std::map<std::string, TableInfo> const& tableMap, bool caseInsensitive)
    {
        std::map<std::string, TableInfo> flattened;
        std::map<std::string, std::string> seenNames; // compared spelling -> first name
        std::set<std::string> duplicates;
        for (auto const& [key, info]: tableMap)
        {
            auto table = info;
            table.schema.clear();
            for (auto& foreignKey: table.foreignKeys)
            {
                foreignKey.foreignKey.table.schema.clear();
                foreignKey.primaryKey.table.schema.clear();
            }
            auto const [seen, inserted] =
                seenNames.emplace(caseInsensitive ? detail::ToLowerAscii(info.name) : info.name, info.name);
            if (!inserted)
            {
                duplicates.insert(seen->second);
                duplicates.insert(info.name);
                continue;
            }
            flattened.emplace(info.name, std::move(table));
        }
        if (!duplicates.empty())
            return std::unexpected { std::vector<std::string>(duplicates.begin(), duplicates.end()) };
        return flattened;
    }

    /// Whether an archive holds every table with its data; stored as `metadata.json`'s `complete`.
    enum class ArchiveCompleteness : std::uint8_t
    {
        Complete, ///< Every table, with its data.
        Partial,  ///< Filtered, schema-only, or a table failed.
    };

    /// Tables a backup leaves out and a restore skips: the backup records and the bookkeeping of every
    /// advisory-lock handler (a held migration lock on SQLite). They describe the live database, not its data.
    [[nodiscard]] bool IsBookkeepingTable(std::string_view tableName)
    {
        if (tableName == SqlMigration::BackupRecordTableName)
            return true;
        auto const handlers =
            std::array { &SqliteAdvisoryLockOps(), &SqlServerAdvisoryLockOps(), &PostgreSqlAdvisoryLockOps() };
        return std::ranges::any_of(handlers, [tableName](SqlAdvisoryLockHandler const* handler) {
            return std::ranges::contains(handler->BookkeepingTableNames(), tableName);
        });
    }

    /// Forwards to another progress manager and counts the errors reported through it.
    class ErrorCountingProgress final: public ProgressManager
    {
      public:
        explicit ErrorCountingProgress(ProgressManager& inner) noexcept:
            _inner { &inner }
        {
        }

        void Update(Progress const& p) override
        {
            if (p.state == Progress::State::Error)
                ++_errors;
            _inner->Update(p);
        }
        void AllDone() override
        {
            _inner->AllDone();
        }
        void SetMaxTableNameLength(size_t len) override
        {
            _inner->SetMaxTableNameLength(len);
        }
        [[nodiscard]] size_t ErrorCount() const noexcept override
        {
            return _inner->ErrorCount();
        }
        void SetTotalItems(size_t totalItems) override
        {
            _inner->SetTotalItems(totalItems);
        }
        void AddTotalItems(size_t additionalItems) override
        {
            _inner->AddTotalItems(additionalItems);
        }
        void OnItemsProcessed(size_t count) override
        {
            _inner->OnItemsProcessed(count);
        }
        void SetTotalTables(size_t totalTables) override
        {
            _inner->SetTotalTables(totalTables);
        }

        /// @return The number of errors reported through this manager.
        [[nodiscard]] size_t ReportedErrors() const noexcept
        {
            return _errors.load();
        }

      private:
        ProgressManager* _inner;
        std::atomic<size_t> _errors { 0 };
    };

    /// Adds @p content to @p zip as the entry @p entryName, compressed as @p backupSettings asks.
    /// libzip reads the bytes only during zip_close, so @p content must stay alive until then.
    void AddBufferEntry(zip_t* zip,
                        std::string const& entryName,
                        std::span<std::byte const> content,
                        BackupSettings const& backupSettings)
    {
        zip_source_t* source = zip_source_buffer(zip, content.data(), content.size(), 0);
        if (!source)
            throw std::runtime_error(std::format("Failed to create the zip source of {}: {}", entryName, zip_strerror(zip)));
        zip_int64_t const index = zip_file_add(zip, entryName.c_str(), source, ZIP_FL_OVERWRITE | ZIP_FL_ENC_UTF_8);
        if (index < 0)
        {
            zip_source_free(source);
            throw std::runtime_error(std::format("Failed to add {} to zip: {}", entryName, zip_strerror(zip)));
        }
        zip_set_file_compression(
            zip, static_cast<zip_uint64_t>(index), static_cast<zip_int32_t>(backupSettings.method), backupSettings.level);
    }

    /// The names foreign-key actions have in the metadata; an absent one is NoAction.
    constexpr auto ForeignKeyActionNames = std::array {
        std::pair { SqlForeignKeyAction::NoAction, std::string_view { "no_action" } },
        std::pair { SqlForeignKeyAction::Restrict, std::string_view { "restrict" } },
        std::pair { SqlForeignKeyAction::Cascade, std::string_view { "cascade" } },
        std::pair { SqlForeignKeyAction::SetNull, std::string_view { "set_null" } },
        std::pair { SqlForeignKeyAction::SetDefault, std::string_view { "set_default" } },
    };

    /// @param action The action.
    /// @return Its name in the metadata.
    [[nodiscard]] std::string_view ForeignKeyActionName(SqlForeignKeyAction action)
    {
        return std::ranges::find(ForeignKeyActionNames, action, &std::pair<SqlForeignKeyAction, std::string_view>::first)
            ->second;
    }

    /// @param foreignKey A foreign key of the metadata.
    /// @param key The key of the action, `on_delete` or `on_update`.
    /// @return The action.
    /// @throws std::invalid_argument for a name of no action: without it the key would behave differently.
    [[nodiscard]] SqlForeignKeyAction ParseForeignKeyAction(nlohmann::json const& foreignKey, std::string const& key)
    {
        auto const name = foreignKey.value(key, std::string { ForeignKeyActionName(SqlForeignKeyAction::NoAction) });
        for (auto const& [action, actionName]: ForeignKeyActionNames)
            if (actionName == name)
                return action;
        throw std::invalid_argument(std::format("the {} action {} of a foreign key is unknown", key, name));
    }

    /// Warns about what the metadata of @p table cannot hold, so that a restore will not bring it back.
    /// @param table The table.
    /// @param progress Receives the warnings.
    void WarnAboutUndescribed(SqlSchema::Table const& table, ProgressManager& progress)
    {
        auto const warn = [&](std::string const& what) {
            detail::Warn(progress, table.name, std::format("Not in the archive as it is in the database: {}", what));
        };
        for (auto const& description: table.undescribed)
            warn(description);
        for (auto const& index: table.indexes)
            if (index.isPartial)
                warn(std::format("the index \"{}\" has a filter or an expression and is left out", index.name));
    }

    /// Warns about what the archive holds that a restore refuses by design (see docs/sql-backup-format.md), so that it
    /// does not first show when the backup is needed.
    /// @param table The table.
    /// @param formatter The formatter of the database it is from, whose defaults a restore into the same kind checks.
    /// @param progress Receives the warnings.
    void WarnAboutRefusedOnRestore(SqlSchema::Table const& table,
                                   SqlQueryFormatter const& formatter,
                                   ProgressManager& progress)
    {
        auto const warn = [&](std::string message) {
            detail::Warn(progress, table.name, std::move(message));
        };
        auto const checkName = [&](std::string_view what, std::string_view name) {
            if (::Lightweight::detail::HoldsControlCharacter(name))
                warn(std::format("A restore will refuse the whole archive, because {} {} holds a control character",
                                 what,
                                 detail::QuotedName(name)));
        };

        checkName("the table name", table.name);
        for (auto const& column: table.columns)
        {
            checkName("the column name", column.name);
            if (column.defaultValue.empty())
                continue;
            if (auto const problem = formatter.ColumnDefaultProblem(column.defaultValue))
                warn(std::format("A restore will refuse the default of the column {}, and with it the table, unless it is "
                                 "told to drop such defaults (dbtool: --drop-refused-defaults): {}",
                                 detail::QuotedName(column.name),
                                 *problem));
        }
        for (auto const& foreignKey: table.foreignKeys)
            checkName("a foreign key names the table", foreignKey.primaryKey.table.table);
        for (auto const& index: table.indexes)
            if (!index.isPartial)
                checkName("the index name", index.name);
    }

    /// Opens @p path for reading, as a source of zip entries.
    /// @param path The archive.
    /// @return The archive; the caller closes it.
    /// @throws std::runtime_error if it cannot be opened.
    [[nodiscard]] zip_t* OpenMergeSource(std::filesystem::path const& path)
    {
        int error = 0;
        zip_t* const source = zip_open(Zip::ZipPathUtf8(path).c_str(), ZIP_RDONLY, &error);
        if (!source)
            throw std::runtime_error("Failed to open worker chunk archive for merge: " + Zip::ZipPathUtf8(path));
        return source;
    }

    /// Adds every entry of @p source to @p destination, compressed as it is. An entry of the same name is replaced.
    /// libzip reads the bytes when @p destination is closed, so @p source must stay open until then.
    /// @param destination The archive to add to.
    /// @param source The archive to add.
    /// @param tombstones The names of entries to leave out.
    /// @throws std::runtime_error if an entry cannot be added.
    void MergeArchive(zip_t* destination, zip_t* source, std::set<std::string> const& tombstones)
    {
        for (auto const entry: std::views::iota(zip_int64_t { 0 }, zip_get_num_entries(source, 0)))
        {
            char const* const name = zip_get_name(source, static_cast<zip_uint64_t>(entry), 0);
            if (!name || tombstones.contains(name))
                continue;
            // zip_source_zip_file (and its trailing password argument) was added in
            // libzip 1.8; older libzip (e.g. Ubuntu 24.04's apt libzip 1.7) only has
            // the deprecated zip_source_zip with no password parameter. Same guard as
            // the round-trip merge in the SqlBackup tests.
#if LIBZIP_VERSION_MAJOR > 1 || (LIBZIP_VERSION_MAJOR == 1 && LIBZIP_VERSION_MINOR >= 8)
            zip_source_t* const entrySource = zip_source_zip_file(
                destination, source, static_cast<zip_uint64_t>(entry), ZIP_FL_COMPRESSED, 0, -1, nullptr);
#else
            // NOLINTNEXTLINE(clang-diagnostic-deprecated-declarations)
            zip_source_t* const entrySource =
                zip_source_zip(destination, source, static_cast<zip_uint64_t>(entry), ZIP_FL_COMPRESSED, 0, -1);
#endif
            if (!entrySource)
                throw std::runtime_error(std::format("Failed to create merge source for {}", name));
            if (zip_file_add(destination, name, entrySource, ZIP_FL_OVERWRITE | ZIP_FL_ENC_UTF_8) < 0)
            {
                zip_source_free(entrySource);
                throw std::runtime_error(std::format("Failed to merge {} into the backup archive", name));
            }
        }
    }

    /// Closes archives opened as merge sources when it goes out of scope.
    struct MergeSourcesGuard
    {
        std::vector<zip_t*> sources;
        MergeSourcesGuard() = default;
        MergeSourcesGuard(MergeSourcesGuard const&) = delete;
        MergeSourcesGuard& operator=(MergeSourcesGuard const&) = delete;
        MergeSourcesGuard(MergeSourcesGuard&&) = delete;
        MergeSourcesGuard& operator=(MergeSourcesGuard&&) = delete;
        ~MergeSourcesGuard()
        {
            for (auto* source: sources)
                zip_close(source);
        }
    };

    /// The most archives one merge has open. A process may often open 256 files only.
    constexpr auto MaxMergeSources = std::size_t { 64 };

    /// Merges @p archives into fewer ones until one more merge can take them all.
    /// @param archives The archives; where two hold an entry of the same name, that of the later one counts. Merged ones are
    ///                 deleted.
    /// @param tombstones The names of entries to leave out.
    /// @param directory Where to write the merged archives.
    /// @return At most MaxMergeSources archives, in the same order.
    [[nodiscard]] std::vector<std::filesystem::path> ReduceMergeSources(std::vector<std::filesystem::path> archives,
                                                                        std::set<std::string> const& tombstones,
                                                                        std::filesystem::path const& directory)
    {
        auto mergeCount = std::size_t { 0 };
        while (archives.size() > MaxMergeSources)
        {
            auto merged = std::vector<std::filesystem::path> {};
            auto remaining = std::span { archives };
            while (!remaining.empty())
            {
                auto const group = remaining.first((std::min) (MaxMergeSources, remaining.size()));
                remaining = remaining.subspan(group.size());
                auto const path = directory / std::format("merged-{}.zip", mergeCount++);
                {
                    auto guard = MergeSourcesGuard {};
                    int error = 0;
                    zip_t* const destination = zip_open(Zip::ZipPathUtf8(path).c_str(), ZIP_CREATE | ZIP_TRUNCATE, &error);
                    if (!destination)
                        throw std::runtime_error("Failed to create merged chunk archive: " + Zip::ZipPathUtf8(path));
                    try
                    {
                        for (auto const& archive: group)
                        {
                            guard.sources.push_back(OpenMergeSource(archive));
                            MergeArchive(destination, guard.sources.back(), tombstones);
                        }
                        if (zip_close(destination) < 0)
                            throw std::runtime_error(std::format("Failed to write {}: {}",
                                                                 Zip::ZipPathUtf8(path),
                                                                 zip_error_strerror(zip_get_error(destination))));
                    }
                    catch (...)
                    {
                        zip_discard(destination);
                        throw;
                    }
                }
                // Their bytes are in the merged archive, so the disk space is freed at once.
                for (auto const& archive: group)
                    std::filesystem::remove(archive);
                // libzip writes no file for an archive without entries.
                if (std::filesystem::exists(path))
                    merged.push_back(path);
            }
            archives = std::move(merged);
        }
        return archives;
    }

    /// Builds checksums.json from the SHA-256 (lowercase hex) of each listed entry.
    std::string CreateChecksumsJson(std::map<std::string, std::string> const& checksums)
    {
        auto checksumsJson = nlohmann::json { { "algorithm", "sha256" }, { "files", nlohmann::json::object() } };
        for (auto const& [entryName, hash]: checksums)
            checksumsJson["files"][entryName] = hash;
        return checksumsJson.dump();
    }
} // namespace

/// Builds metadata.json; @p schemaNames with two or more entries makes it a multi-schema archive, and @p failedTables are
/// those of @p tables whose rows are not all in it.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static std::string CreateArchiveMetadata(SqlConnectionString const& connectionString,
                                         SqlSchema::TableList const& tables,
                                         std::string const& schema,
                                         std::vector<std::string> const& schemaNames,
                                         ArchiveCompleteness completeness,
                                         std::set<SqlSchema::Table const*> const& failedTables = {})
{
    bool const multiSchema = schemaNames.size() > 1;
    nlohmann::json metadata;
    metadata["format_version"] = multiSchema ? MultiSchemaFormatVersion : SingleSchemaFormatVersion;
    metadata["creation_time"] = detail::CurrentDateTime();
    metadata["complete"] = completeness == ArchiveCompleteness::Complete;
    // Redact PWD/Password so a secretRef-resolved plaintext credential is never
    // persisted into the archive's metadata. Nothing reads this field back at
    // restore time; it is diagnostic only.
    metadata["original_connection_string"] = RedactConnectionStringSecrets(connectionString.value);
    metadata["schema_name"] = schema;
    if (multiSchema)
        metadata["schema_names"] = schemaNames;
    metadata["schema"] = nlohmann::json::array();

    SqlConnection conn { std::nullopt };
    if (!conn.Connect(connectionString))
        throw std::runtime_error("Failed to connect for metadata creation: " + conn.LastError().message);
    SqlStatement stmt { conn };

    // Add server identification information
    nlohmann::json serverInfo;
    serverInfo["name"] = conn.ServerName();
    serverInfo["version"] = conn.ServerVersion();
    serverInfo["driver"] = conn.DriverName();

    // Query full version string using dialect-specific query
    try
    {
        auto const versionQuery = conn.QueryFormatter().QueryServerVersion();
        auto const fullVersion = stmt.ExecuteDirectScalar<std::string>(versionQuery);
        if (fullVersion.has_value())
            serverInfo["full_version"] = fullVersion.value();
    }
    catch (...) // NOLINT(bugprone-empty-catch)
    {
        // Best-effort - if the query fails, we still have the basic server info
    }

    metadata["server"] = serverInfo;

    for (auto const& table: tables)
    {
        nlohmann::json t;
        t["name"] = table.name;
        if (multiSchema)
            t["schema"] = table.schema;
        else if (!table.schema.empty())
            t["source_schema"] = table.schema;
        if (failedTables.contains(&table))
            t["failed"] = true;

        try
        {
            t["rows"] = static_cast<size_t>(
                stmt.ExecuteDirectScalar<int64_t>(
                        std::format("SELECT COUNT(*) FROM {}", detail::SourceTableReference(conn.QueryFormatter(), table)))
                    .value_or(0));
        }
        catch (...)
        {
            t["rows"] = 0;
        }

        t["columns"] = nlohmann::json::array();
        for (auto const& col: table.columns)
        {
            nlohmann::json c;
            c["name"] = col.name;
            c["is_primary_key"] = col.isPrimaryKey;
            c["is_auto_increment"] = col.isAutoIncrement;
            c["is_nullable"] = col.isNullable;
            c["is_unique"] = col.isUnique;
            if (col.identity)
                c["identity"] = { { "start", col.identity->start },
                                  { "increment", col.identity->increment },
                                  { "always", col.identity->generatedAlways } };
            if (col.lastIdentityValue)
                c["last_identity_value"] = *col.lastIdentityValue;
            if (!col.defaultValue.empty())
                c["default_value"] = col.defaultValue;
            if (!col.collation.empty())
                c["collation"] = col.collation;
            auto const& type = col.type;
            if (col.holdsForeignValues
                || (detail::IsReadVerbatim(conn.QueryFormatter(), col)
                    && !std::holds_alternative<SqlColumnTypeDefinitions::Real>(type)))
                c["verbatim_values"] = true;
            if (std::holds_alternative<SqlColumnTypeDefinitions::Integer>(type))
                c["type"] = "integer";
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Bigint>(type))
                c["type"] = "bigint";
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Smallint>(type))
                c["type"] = "smallint";
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Tinyint>(type))
                c["type"] = "tinyint";
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Real>(type))
            {
                c["type"] = "real";
                c["precision"] = std::get<SqlColumnTypeDefinitions::Real>(type).precision;
            }
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Text>(type))
            {
                c["type"] = "text";
                c["size"] = std::get<SqlColumnTypeDefinitions::Text>(type).size;
            }
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Varchar>(type))
            {
                c["type"] = "varchar";
                c["size"] = std::get<SqlColumnTypeDefinitions::Varchar>(type).size;
                if (std::get<SqlColumnTypeDefinitions::Varchar>(type).legacyLob)
                    c["legacyLob"] = true;
            }
            else if (std::holds_alternative<SqlColumnTypeDefinitions::NVarchar>(type))
            {
                c["type"] = "nvarchar";
                c["size"] = std::get<SqlColumnTypeDefinitions::NVarchar>(type).size;
                if (std::get<SqlColumnTypeDefinitions::NVarchar>(type).legacyLob)
                    c["legacyLob"] = true;
            }
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Char>(type))
            {
                c["type"] = "char";
                c["size"] = std::get<SqlColumnTypeDefinitions::Char>(type).size;
            }
            else if (std::holds_alternative<SqlColumnTypeDefinitions::NChar>(type))
            {
                c["type"] = "nchar";
                c["size"] = std::get<SqlColumnTypeDefinitions::NChar>(type).size;
            }
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Bool>(type))
                c["type"] = "bool";
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Binary>(type))
            {
                c["type"] = "binary";
                c["size"] = std::get<SqlColumnTypeDefinitions::Binary>(type).size;
            }
            else if (std::holds_alternative<SqlColumnTypeDefinitions::VarBinary>(type))
            {
                c["type"] = "varbinary";
                c["size"] = std::get<SqlColumnTypeDefinitions::VarBinary>(type).size;
                if (std::get<SqlColumnTypeDefinitions::VarBinary>(type).legacyLob)
                    c["legacyLob"] = true;
                if (std::get<SqlColumnTypeDefinitions::VarBinary>(type).rowVersion)
                    c["row_version"] = true;
            }
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Date>(type))
                c["type"] = "date";
            else if (std::holds_alternative<SqlColumnTypeDefinitions::DateTime>(type))
                c["type"] = "datetime";
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Time>(type))
                c["type"] = "time";
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Timestamp>(type))
            {
                auto const& timestamp = std::get<SqlColumnTypeDefinitions::Timestamp>(type);
                c["type"] = "timestamp";
                if (timestamp.fractionDigits)
                    c["fraction_digits"] = *timestamp.fractionDigits;
                if (timestamp.withTimeZone)
                    c["time_zone"] = true;
            }
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Guid>(type))
                c["type"] = "guid";
            else if (std::holds_alternative<SqlColumnTypeDefinitions::Decimal>(type))
            {
                c["type"] = "decimal";
                c["precision"] = std::get<SqlColumnTypeDefinitions::Decimal>(type).precision;
                c["scale"] = std::get<SqlColumnTypeDefinitions::Decimal>(type).scale;
            }
            else
                throw std::runtime_error(
                    std::format("Unsupported column type for column '{}' in table '{}'", col.name, table.name));

            t["columns"].push_back(c);
        }

        t["foreign_keys"] = nlohmann::json::array();
        for (auto const& fk: table.foreignKeys)
        {
            nlohmann::json f;
            f["name"] = fk.name;
            f["columns"] = fk.foreignKey.columns;
            f["referenced_table"] = fk.primaryKey.table.table;
            f["referenced_columns"] = fk.primaryKey.columns;
            f["on_delete"] = ForeignKeyActionName(fk.onDelete);
            f["on_update"] = ForeignKeyActionName(fk.onUpdate);
            auto const& referenced = fk.primaryKey.table;
            if (multiSchema)
                f["referenced_schema"] = referenced.schema.empty() ? table.schema : referenced.schema;
            else if (!referenced.schema.empty() && referenced.schema != table.schema
                     && std::ranges::none_of(tables, [&](SqlSchema::Table const& other) {
                            return other.schema == referenced.schema && other.name == referenced.table;
                        }))
                // The key leaves the archive, whose tables all go into one schema.
                f["referenced_schema"] = referenced.schema;
            t["foreign_keys"].push_back(f);
        }

        t["indexes"] = nlohmann::json::array();
        for (auto const& idx: table.indexes)
        {
            // Its filter or expression is SQL text, which a restore would have to run as it stands in the archive.
            if (idx.isPartial)
                continue;
            nlohmann::json indexJson;
            indexJson["name"] = idx.name;
            indexJson["columns"] = idx.columns;
            indexJson["is_unique"] = idx.isUnique;
            if (!idx.descendingColumns.empty())
                indexJson["descending_columns"] = idx.descendingColumns;
            t["indexes"].push_back(indexJson);
        }

        t["primary_keys"] = table.primaryKeys;

        metadata["schema"].push_back(t);
    }

    return metadata.dump();
}

std::string CreateMetadata(SqlConnectionString const& connectionString,
                           SqlSchema::TableList const& tables,
                           std::string const& schema)
{
    return CreateArchiveMetadata(connectionString, tables, schema, {}, ArchiveCompleteness::Complete);
}

void Backup(std::filesystem::path const& outputFile,
            SqlConnectionString const& connectionString,
            unsigned concurrency,
            ProgressManager& progress,
            std::string const& schema,
            std::string const& tableFilter,
            RetrySettings const& retrySettings,
            BackupSettings const& backupSettings)
{
    BackupSchemas(
        outputFile, connectionString, concurrency, progress, { schema }, tableFilter, retrySettings, backupSettings);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void BackupSchemas(std::filesystem::path const& outputFile,
                   SqlConnectionString const& connectionString,
                   unsigned concurrency,
                   ProgressManager& outerProgress,
                   std::vector<std::string> const& schemas,
                   std::string const& tableFilter,
                   RetrySettings const& retrySettings,
                   BackupSettings const& backupSettings)
{
    ZoneScopedN("SqlBackup::Backup");
    // Counts the table errors, which make the archive partial.
    auto progress = ErrorCountingProgress { outerProgress };
    auto const attachmentNameView = backupSettings.attachments | std::views::transform(&BackupAttachment::name);
    auto const attachmentNames = std::vector<std::string>(attachmentNameView.begin(), attachmentNameView.end());
    if (auto const valid = detail::ValidateAttachmentNames(attachmentNames); !valid)
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = "Backup failed: " + valid.error() });
        return;
    }
    {
        auto const sanitized = SqlConnectionString::SanitizePwd(connectionString.value);
        ZoneTextObject(sanitized);
    }
    ZoneValue(concurrency);

    SqlConnection mainConn { std::nullopt };
    if (!mainConn.Connect(connectionString))
    {
        auto const error = mainConn.LastError();
        throw std::runtime_error(std::format("Failed to connect to database: {}", error.message));
    }

    auto const schemaNames =
        detail::NormalizeSchemaNames(schemas, mainConn.QueryFormatter().IdentifiersAreCaseInsensitive());
    bool const multiSchema = schemaNames.size() > 1;
    if (multiSchema && std::ranges::contains(schemaNames, std::string {}))
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = "Backup failed: an empty schema name cannot be combined with other schemas" });
        return;
    }
    // The schema of a single-schema archive; a multi-schema archive records one per table instead.
    std::string const schema = multiSchema ? std::string {} : schemaNames.front();

    // All databases run multi-threaded. (Historically MS SQL Server was clamped to a single worker
    // over a suspected ODBC driver data race. Each worker uses its own independent SqlConnection,
    // and an initial multi-threaded backup compared byte-identical to a single-threaded baseline via
    // backup-diff; broader stress validation is ongoing. Re-introduce a clamp if a real race surfaces.)
    concurrency = std::max(1U, concurrency);

    // Create ZIP archive early so workers can write to it. It gets its name once it is written, so that
    // a run that fails does not cost the archive of an earlier one.
    auto partialFile = outputFile;
    partialFile += ".partial";
    int err = 0;
    zip_t* zip = zip_open(Zip::ZipPathUtf8(partialFile).c_str(), ZIP_CREATE | ZIP_TRUNCATE, &err);
    if (!zip)
    {
        zip_error_t zerr;
        zip_error_init_with_code(&zerr, err);
        std::string errMsg = zip_error_strerror(&zerr);
        zip_error_fini(&zerr);

        progress.Update({ .state = Progress::State::Error,
                          .tableName = "Unknown",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = "Failed to create ZIP archive: " + errMsg });
        return;
    }

    // Discards the archive handle on every error path (the merge phase alone has several throw
    // sites) so a failed backup does not leak the libzip handle and its pending entry state when
    // Backup() is used as a long-lived library API. Disarmed after the successful zip_close.
    struct ZipDiscardGuard
    {
        zip_t* zip;
        explicit ZipDiscardGuard(zip_t* z) noexcept:
            zip { z }
        {
        }
        ZipDiscardGuard(ZipDiscardGuard const&) = delete;
        ZipDiscardGuard& operator=(ZipDiscardGuard const&) = delete;
        ZipDiscardGuard(ZipDiscardGuard&&) = delete;
        ZipDiscardGuard& operator=(ZipDiscardGuard&&) = delete;
        ~ZipDiscardGuard()
        {
            if (zip)
                zip_discard(zip);
        }
    };
    auto zipGuard = ZipDiscardGuard { zip };

    try
    {
        // Temp directory for flushed chunk payloads (same volume as the archive). libzip defers
        // reading sources until zip_close, so buffering chunks in memory would hold the entire
        // uncompressed backup in RAM; file-backed sources keep RSS bounded for huge databases.
        // The guard removes the directory after zip_close (and on any exception, where the
        // abandoned archive's sources are never read).
        struct TempDirGuard
        {
            std::filesystem::path dir;
            explicit TempDirGuard(std::filesystem::path d) noexcept:
                dir { std::move(d) }
            {
            }
            TempDirGuard(TempDirGuard const&) = delete;
            TempDirGuard& operator=(TempDirGuard const&) = delete;
            TempDirGuard(TempDirGuard&&) = delete;
            TempDirGuard& operator=(TempDirGuard&&) = delete;
            ~TempDirGuard()
            {
                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
            }
        };
        auto tempDirectory = outputFile;
        tempDirectory += ".tmp";
        auto const tempDirGuard = TempDirGuard { std::move(tempDirectory) };
        std::filesystem::create_directories(tempDirGuard.dir);

        // The merge keeps the workers' sealed archives open as raw-copy sources until the final
        // zip_close has streamed their bytes; this guard closes them afterwards (and on error
        // paths). Declared after tempDirGuard so the handles are closed before the files vanish.
        auto mergeSources = MergeSourcesGuard {};

        std::mutex zipMutex;
        std::map<std::string, std::string> checksums;
        std::mutex checksumMutex;

        // Thread-safe queue for streaming chunks of work to the backup workers.
        ThreadSafeQueue<detail::Chunk> chunkQueue;

        // The tables that failed, whose rows are not all in the archive.
        auto failedTables = std::set<SqlSchema::Table const*> {};

        // Storage for completed tables (for metadata creation after workers finish)
        std::vector<SqlSchema::Table> completedTables;
        std::mutex completedTablesMutex;

        // Parse the table filter
        auto const filter = TableFilter::Parse(tableFilter);

        // Track max table name length for progress display
        std::atomic<size_t> maxTableNameLength { 0 };

        detail::BackupContext ctx {
            .zip = zip,
            .zipMutex = zipMutex,
            .progress = progress,
            .connectionString = connectionString,
            .schema = schema,
            .checksums = &checksums,
            .checksumMutex = &checksumMutex,
            .retrySettings = retrySettings,
            .backupSettings = backupSettings,
            .multiSchema = multiSchema,
        };

        // Schema progress callback
        SqlSchema::ReadAllTablesCallback schemaCallback =
            [&progress](std::string_view tableName, size_t const current, size_t const total) {
                progress.Update({ .state = Progress::State::InProgress,
                                  .tableName = "Scanning schema",
                                  .currentRows = current,
                                  .totalRows = total,
                                  .message = std::format("Scanning table {}", tableName) });
            };

        // Table-ready callback: called when each table's schema is complete.
        // Collect tables for later processing (after schema scanning completes).
        SqlSchema::TableReadyCallback tableReadyCallback = [&](SqlSchema::Table&& table) {
            if (table.isVirtual)
            {
                detail::Warn(progress,
                             table.name,
                             "Not in the archive: a virtual table, which has to be created and filled "
                             "again after a restore");
                return;
            }

            // Update max table name length for progress display
            size_t currentMax = maxTableNameLength.load();
            while (table.name.size() > currentMax
                   && !maxTableNameLength.compare_exchange_weak(currentMax, table.name.size()))
            {
            }

            // Store for metadata creation, counter thread, AND worker processing
            std::scoped_lock lock(completedTablesMutex);
            completedTables.push_back(std::move(table));
        };

        // Run schema scanning FIRST - collect all tables before starting workers.
        // This avoids data races in the ODBC driver during concurrent query execution.
        // The MS SQL ODBC driver and OpenSSL have shared internal state that's not thread-safe
        // when multiple connections are executing queries concurrently with schema queries.
        auto stmt = SqlStatement { mainConn };
        for (auto const& scannedSchema: schemaNames)
        {
            ZoneScopedN("Backup::Phase::SchemaScan");
            // Skips reading the schema of tables the filter rejects, and of the bookkeeping tables.
            SqlSchema::TableFilterPredicate const tableFilterPredicate =
                [&filter, &scannedSchema](std::string_view catalogSchema, std::string_view tableName) {
                    return !IsBookkeepingTable(tableName)
                           && filter.Matches(catalogSchema.empty() ? scannedSchema : catalogSchema, tableName);
                };
            SqlSchema::ReadAllTables(
                stmt, mainConn.DatabaseName(), scannedSchema, schemaCallback, tableReadyCallback, tableFilterPredicate);
        }

        progress.Update({ .state = Progress::State::Finished,
                          .tableName = "Scanning schema",
                          .currentRows = completedTables.size(),
                          .totalRows = completedTables.size(),
                          .message = "" });

        // An archive without tables is what the caller asked for only when there are none.
        if (completedTables.empty() && !filter.MatchesAll())
        {
            progress.Update({ .state = Progress::State::Error,
                              .tableName = "",
                              .currentRows = 0,
                              .totalRows = 0,
                              .message = detail::DescribeUnmatchedFilter(tableFilter) });
            return;
        }

        if (auto const collisions = detail::DescribeTableNameCollisions(completedTables, multiSchema); !collisions.empty())
        {
            progress.Update({ .state = Progress::State::Error,
                              .tableName = "",
                              .currentRows = 0,
                              .totalRows = 0,
                              .message = "Backup failed: " + collisions });
            return;
        }

        progress.SetMaxTableNameLength(maxTableNameLength.load());

        detail::AdaptTablesToArchive(stmt, completedTables, progress);
        if (!backupSettings.schemaOnly)
        {
            detail::FindForeignValues(stmt, completedTables, progress);
            detail::ReadLastIdentityValues(stmt, completedTables, progress);
        }

        for (auto const& table: completedTables)
        {
            WarnAboutUndescribed(table, progress);
            WarnAboutRefusedOnRestore(table, mainConn.QueryFormatter(), progress);
        }

        // The schema scan above enumerated every table that will be backed up,
        // so the denominator for a "n / total tables" readout is known here —
        // before any data export emits its first per-table Update(). Publishing
        // it now is what stops a consumer having to infer the total from the
        // table names it has happened to see, which made the total climb during
        // the run instead of staying put.
        progress.SetTotalTables(completedTables.size());

        // Back up data (unless schema-only mode)
        if (!backupSettings.schemaOnly)
        {
            ZoneScopedN("Backup::Phase::DataExport");
            // Now that schema scanning is complete, pre-create the worker connection pool.
            // All connections are established sequentially to avoid ODBC driver races.
            detail::ConnectionPool pool { connectionString, concurrency, retrySettings, progress };

            // Plan the chunk work-list: every PK-range window is its own queue entry so multiple
            // workers can process one table concurrently. Window bounds (MIN/MAX per PK table) are
            // queried on the main connection here, before the workers start. The plan owns the
            // per-table states the chunks point into; it outlives the workers (joined below).
            auto planStmt = SqlStatement { mainConn };
            auto const plan = detail::PlanChunks(
                completedTables,
                backupSettings.rowsPerChunk,
                [&planStmt](SqlSchema::Table const& table, std::string const& pkColumn) {
                    return detail::QueryPkBounds(planStmt, table, pkColumn);
                },
                mainConn.ServerType(),
                [&planStmt](SqlSchema::Table const& table, std::string const& pkColumn) {
                    return detail::HasNullKey(planStmt, table, pkColumn);
                });

            // Plan-time progress: PK-range totals are known now (estimate = key span; their state
            // carries it). OFFSET tables have totalRows == 0 here and report their exact total
            // from the worker after COUNT(*), as before. Empty PK tables have no chunks and are
            // reported done immediately.
            for (auto const& tableState: plan.tableStates)
                progress.AddTotalItems(tableState.totalRows.load());
            for (auto const* emptyTable: plan.emptyTables)
            {
                progress.AddTotalItems(0);
                progress.Update({ .state = Progress::State::Finished,
                                  .tableName = emptyTable->name,
                                  .currentRows = 0,
                                  .totalRows = size_t { 0 },
                                  .message = "Finished table backup" });
            }

            for (auto const& chunk: plan.chunks)
                chunkQueue.Push(chunk);
            chunkQueue.MarkFinished();

            // One private compressed chunk archive per worker (deque: stable addresses for the
            // thread lambdas). Chunk compression happens inside the workers as rotations fill,
            // overlapped with the network-bound fetch.
            std::deque<detail::WorkerChunkArchive> workerArchives;
            for (auto const workerId: std::views::iota(0U, concurrency))
                workerArchives.emplace_back(tempDirGuard.dir,
                                            workerId,
                                            backupSettings.workerArchiveBytes,
                                            backupSettings.method,
                                            backupSettings.level);

            // Start data worker threads - schema scanning is already complete.
            // Each worker borrows a connection lease from the pool for its lifetime.
            std::vector<std::thread> workers;
            workers.reserve(concurrency);
            for (auto const workerId: std::views::iota(0U, concurrency))
            {
                auto& archive = workerArchives[workerId];
                workers.emplace_back([&chunkQueue, ctx, &pool, &archive] {
                    auto lease = pool.Acquire();
                    detail::ChunkWorker(chunkQueue, ctx, lease.Get(), archive);
                });
            }

            // Wait for all workers to complete
            for (auto& t: workers)
                t.join();

            // A chunk no worker took is missing just as one that failed.
            for (auto const& chunk: plan.chunks)
                if (chunk.state->failed.load() || chunk.state->remainingChunks.load() > 0)
                    failedTables.insert(chunk.table);

            // Raw-merge the workers' sealed archives into the final zip: every entry is copied
            // COMPRESSED (zipmerge-style, ZIP_FL_COMPRESSED carries the source's compression
            // method), so the final zip_close below only streams already-compressed bytes instead
            // of deflating gigabytes single-threadedly. Tombstoned names (stale sub-chunks of
            // retried windows; unique per worker by plan-time naming) are skipped; rotation order
            // plus ZIP_FL_OVERWRITE makes a retried window's latest attempt win.
            {
                ZoneScopedN("Backup::Phase::Merge");
                auto tombstones = std::set<std::string> {};
                for (auto const& archive: workerArchives)
                    tombstones.insert(archive.Tombstones().begin(), archive.Tombstones().end());

                auto archivePaths = std::vector<std::filesystem::path> {};
                for (auto const& archive: workerArchives)
                    std::ranges::copy(archive.SealedArchives(), std::back_inserter(archivePaths));

                for (auto const& path: ReduceMergeSources(std::move(archivePaths), tombstones, tempDirGuard.dir))
                {
                    mergeSources.sources.push_back(OpenMergeSource(path));
                    MergeArchive(zip, mergeSources.sources.back(), tombstones);
                }
            }
        }
        else
        {
            progress.Update({ .state = Progress::State::InProgress,
                              .tableName = "",
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message = "Schema-only backup: skipping data export" });
        }

        // Finalize: write metadata + checksums and close the archive. Data entries were merged in
        // precompressed (raw copy), so Backup::ZipClose below only streams bytes — the heavy
        // deflate work already happened inside the workers.
        ZoneScopedN("Backup::Phase::Finalize");

        // Create metadata.json from completed tables (moved to end since we need full list)
        auto const completeness = filter.MatchesAll() && !backupSettings.schemaOnly && progress.ReportedErrors() == 0
                                      ? ArchiveCompleteness::Complete
                                      : ArchiveCompleteness::Partial;
        // The buffers added below (metadata, checksums, attachments) stay alive until zip_close reads them.
        auto const metadataJson =
            CreateArchiveMetadata(connectionString, completedTables, schema, schemaNames, completeness, failedTables);
        AddBufferEntry(zip, "metadata.json", std::as_bytes(std::span { metadataJson }), backupSettings);

        for (auto const& attachment: backupSettings.attachments)
        {
            auto entryName = std::format("{}{}", detail::AttachmentsPrefix, attachment.name);
            AddBufferEntry(zip, entryName, std::as_bytes(std::span { attachment.content }), backupSettings);
            checksums.insert_or_assign(std::move(entryName),
                                       Sha256::Hash(attachment.content.data(), attachment.content.size()));
        }

        // A schema-only backup without attachments has nothing to checksum.
        auto const checksumsJson = CreateChecksumsJson(checksums);
        if (!backupSettings.schemaOnly || !backupSettings.attachments.empty())
            AddBufferEntry(zip, "checksums.json", std::as_bytes(std::span { checksumsJson }), backupSettings);

        int zipCloseResult = 0;
        {
            ZoneScopedN("Backup::ZipClose");
            zipCloseResult = zip_close(zip);
        }
        if (zipCloseResult < 0)
        {
            zip_error_t* zerr = zip_get_error(zip);
            throw std::runtime_error(std::format("Failed to close zip: {}", zip_error_strerror(zerr)));
        }
        zipGuard.zip = nullptr; // zip_close succeeded and consumed the handle

        if (progress.ReportedErrors() == 0 || !std::filesystem::exists(outputFile))
            std::filesystem::rename(partialFile, outputFile);
        else
            progress.Update({ .state = Progress::State::Warning,
                              .tableName = "",
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message = std::format("The backup has errors, so the archive {} of an earlier run is kept; "
                                                     "what was backed up now is in {}",
                                                     Zip::ZipPathUtf8(outputFile),
                                                     Zip::ZipPathUtf8(partialFile)) });
        progress.AllDone();
    }
    // LCOV_EXCL_START - Exception handlers for backup failures
    catch (std::exception const& e)
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "Unknown",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = "Backup failed: "s + e.what() });
    }
    catch (...)
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "Unknown",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = "Backup failed: Unknown error" });
    }
    // LCOV_EXCL_STOP
}

namespace
{
    /// Reads the DBMS an archive was taken from.
    /// @param metadata The archive's parsed metadata.json.
    /// @return The type named by `server.name`, or UNKNOWN if absent or unrecognized.
    SqlServerType ParseSourceServerType(nlohmann::json const& metadata)
    {
        // Found by reference, never copied: copying a deeply nested value recurses once per level.
        auto const server = metadata.find("server");
        if (server == metadata.end() || !server->is_object())
            return SqlServerType::UNKNOWN;
        auto const name = server->find("name");
        return name != server->end() && name->is_string() ? ServerTypeFromServerName(name->get<std::string>())
                                                          : SqlServerType::UNKNOWN;
    }

    /// The string @p metadata holds under @p key, or empty when it holds none there: no such key, a value
    /// of another type, or no object at all. Archive text is read by reference, never copied.
    [[nodiscard]] std::string StringValue(nlohmann::json const& metadata, std::string const& key)
    {
        auto const found = metadata.find(key);
        return found != metadata.end() && found->is_string() ? found->get<std::string>() : std::string {};
    }

    /// The strings @p metadata holds under @p key; empty when it holds no array of strings there.
    [[nodiscard]] std::vector<std::string> StringsValue(nlohmann::json const& metadata, std::string const& key)
    {
        auto const found = metadata.find(key);
        if (found == metadata.end() || !found->is_array()
            || !std::ranges::all_of(*found, [](nlohmann::json const& item) { return item.is_string(); }))
            return {};
        return found->get<std::vector<std::string>>();
    }
} // namespace

SqlServerType ArchiveSourceServerType(std::string_view metadataJson)
{
    return ParseSourceServerType(nlohmann::json::parse(metadataJson, nullptr, /*allow_exceptions=*/false));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
std::map<std::string, TableInfo> ParseSchema(std::string_view metadataJson, ProgressManager* progress)
{
    auto const metadata = nlohmann::json::parse(metadataJson);
    // Bound by reference: copying a deeply nested value recurses once per level.
    auto const schemaEntry = metadata.find("schema");
    auto const noTables = nlohmann::json::array();
    if (schemaEntry != metadata.end() && !schemaEntry->is_array())
        throw std::invalid_argument("metadata.json: \"schema\" is not an array");
    auto const& schema = schemaEntry != metadata.end() ? *schemaEntry : noTables;

    std::map<std::string, TableInfo> tableMap;

    // The archive is untrusted input: a required key is read with at(), which throws for a missing one
    // (the const operator[] does not check), so the archive is refused as metadata that cannot be restored.
    for (auto const& tableJson: schema)
    {
        auto const tableName = tableJson.at("name").get<std::string>();
        TableInfo info;
        info.name = tableName;
        info.schema = tableJson.value("schema", "");
        info.sourceSchema = info.schema.empty() ? tableJson.value("source_schema", "") : info.schema;
        info.rowCount = tableJson.value<size_t>("rows", 0);
        info.backupFailed = tableJson.value("failed", false);
        bool first = true;

        for (auto const& colJson: tableJson.at("columns"))
        {
            SqlColumnDeclaration col;
            col.name = colJson.at("name").get<std::string>();
            auto const isPk = colJson.at("is_primary_key").get<bool>();
            auto const isAuto = colJson.at("is_auto_increment").get<bool>();

            if (isPk && isAuto)
                col.primaryKey = SqlPrimaryKeyType::AUTO_INCREMENT;
            else if (isPk)
                col.primaryKey = SqlPrimaryKeyType::MANUAL;
            else
                col.primaryKey = SqlPrimaryKeyType::NONE;

            if (colJson.contains("identity"))
            {
                auto const& identityJson = colJson.at("identity");
                col.identity = SqlIdentityDefinition { .start = identityJson.value("start", std::int64_t { 1 }),
                                                       .increment = identityJson.value("increment", std::int64_t { 1 }),
                                                       .generatedAlways = identityJson.value("always", false) };
            }
            else if (isAuto && !isPk)
                col.identity = SqlIdentityDefinition {}; // an older archive, which does not tell more

            if (colJson.contains("last_identity_value"))
                info.lastIdentityValues.emplace(col.name, colJson.at("last_identity_value").get<std::int64_t>());

            col.required = !colJson.value("is_nullable", true);
            col.unique = colJson.value("is_unique", false);
            col.defaultValue = colJson.value("default_value", "");
            col.collation = colJson.value("collation", "");
            info.isVerbatimColumn.push_back(colJson.value("verbatim_values", false));

            auto const typeStr = colJson.at("type").get<std::string>();

            if (typeStr == "integer")
                col.type = SqlColumnTypeDefinitions::Integer {};
            else if (typeStr == "bigint")
                col.type = SqlColumnTypeDefinitions::Bigint {};
            else if (typeStr == "smallint")
                col.type = SqlColumnTypeDefinitions::Smallint {};
            else if (typeStr == "tinyint")
                col.type = SqlColumnTypeDefinitions::Tinyint {};
            else if (typeStr == "real")
                col.type = SqlColumnTypeDefinitions::Real { .precision = colJson.value<size_t>("precision", 53) };
            else if (typeStr == "text")
                col.type = SqlColumnTypeDefinitions::Text {};
            else if (typeStr == "varchar")
                col.type = SqlColumnTypeDefinitions::Varchar { .size = colJson.value<size_t>("size", 8192),
                                                               .legacyLob = colJson.value("legacyLob", false) };
            else if (typeStr == "nvarchar")
                col.type = SqlColumnTypeDefinitions::NVarchar { .size = colJson.value<size_t>("size", 8192),
                                                                .legacyLob = colJson.value("legacyLob", false) };
            else if (typeStr == "char")
                col.type = SqlColumnTypeDefinitions::Char { .size = colJson.value<size_t>("size", 255) };
            else if (typeStr == "nchar")
                col.type = SqlColumnTypeDefinitions::NChar { .size = colJson.value<size_t>("size", 255) };
            else if (typeStr == "bool")
                col.type = SqlColumnTypeDefinitions::Bool {};
            else if (typeStr == "binary")
            {
                auto s = colJson.value<size_t>("size", 8192);
                col.type = SqlColumnTypeDefinitions::Binary { .size = s ? s : 65535 };
            }
            else if (typeStr == "varbinary")
            {
                auto s = colJson.value<size_t>("size", 8192);
                col.type = SqlColumnTypeDefinitions::VarBinary { .size = s ? s : 65535,
                                                                 .legacyLob = colJson.value("legacyLob", false),
                                                                 .rowVersion = colJson.value("row_version", false) };
            }
            else if (typeStr == "date")
                col.type = SqlColumnTypeDefinitions::Date {};
            else if (typeStr == "datetime")
                col.type = SqlColumnTypeDefinitions::DateTime {};
            else if (typeStr == "time")
                col.type = SqlColumnTypeDefinitions::Time {};
            else if (typeStr == "timestamp")
            {
                auto timestamp = SqlColumnTypeDefinitions::Timestamp { .fractionDigits = std::nullopt,
                                                                       .withTimeZone = colJson.value("time_zone", false) };
                constexpr auto MaxFractionDigits = std::uint8_t { 9 };
                if (colJson.contains("fraction_digits"))
                    timestamp.fractionDigits =
                        (std::min) (colJson.at("fraction_digits").get<std::uint8_t>(), MaxFractionDigits);
                col.type = timestamp;
            }
            else if (typeStr == "decimal")
            {
                col.type = SqlColumnTypeDefinitions::Decimal { .precision = colJson.value<size_t>("precision", 18),
                                                               .scale = colJson.value<size_t>("scale", 2) };
            }
            else if (typeStr == "guid")
                col.type = SqlColumnTypeDefinitions::Guid {};
            else
            {
                // Still unvalidated archive text: quoted, so it cannot drive the terminal.
                if (progress)
                {
                    progress->Update({ .state = Progress::State::Warning,
                                       .tableName = detail::QuotedName(tableName),
                                       .currentRows = 0,
                                       .totalRows = std::nullopt,
                                       .message = std::format("Column {} has unknown type {}",
                                                              detail::QuotedName(col.name),
                                                              detail::QuotedName(typeStr)) });
                }
                // Fallback to TEXT
                col.type = SqlColumnTypeDefinitions::Text {};
            }

            info.columns.push_back(col);

            if (!first)
                info.fields += ",";
            SqlQueryFormatter::AppendQuotedIdentifier(info.fields, col.name);
            first = false;

            bool const isBinary = typeStr == "binary" || typeStr == "varbinary";
            info.isBinaryColumn.push_back(isBinary);
        }

        if (tableJson.contains("foreign_keys"))
        {
            for (auto const& fkJson: tableJson.at("foreign_keys"))
            {
                SqlSchema::ForeignKeyConstraint fk;
                // Only a multi-schema archive records schemas; otherwise both tables share the restore's schema.
                fk.foreignKey.table.schema = info.schema;
                fk.foreignKey.table.table = tableName;
                fk.foreignKey.columns = fkJson.at("columns").get<std::vector<std::string>>();

                fk.primaryKey.table.schema = fkJson.value("referenced_schema", "");
                fk.primaryKey.table.table = fkJson.at("referenced_table").get<std::string>();
                fk.primaryKey.columns = fkJson.at("referenced_columns").get<std::vector<std::string>>();
                fk.name = fkJson.value("name", "");
                fk.onDelete = ParseForeignKeyAction(fkJson, "on_delete");
                fk.onUpdate = ParseForeignKeyAction(fkJson, "on_update");

                info.foreignKeys.push_back(fk);
            }
        }

        // Parse indexes (backward compatible - older backups may not have this field)
        if (tableJson.contains("indexes"))
        {
            for (auto const& indexJson: tableJson.at("indexes"))
            {
                SqlSchema::IndexDefinition idx;
                idx.name = indexJson.at("name").get<std::string>();
                idx.columns = indexJson.at("columns").get<std::vector<std::string>>();
                idx.isUnique = indexJson.value("is_unique", false);
                idx.descendingColumns = indexJson.value("descending_columns", std::vector<std::string> {});
                info.indexes.push_back(idx);
            }
        }

        if (tableJson.contains("primary_keys"))
        {
            auto const pks = tableJson.at("primary_keys").get<std::vector<std::string>>();
            for (auto const i: std::views::iota(size_t { 0 }, pks.size()))
            {
                auto const& pkName = pks[i];
                auto it =
                    std::ranges::find_if(info.columns, [&](SqlColumnDeclaration const& d) { return d.name == pkName; });
                if (it != info.columns.end())
                {
                    it->primaryKeyIndex = static_cast<uint16_t>(i + 1);
                    // Ensure primaryKey type is set to MANUAL if it was NONE, but don't overwrite AUTO_INCREMENT
                    if (it->primaryKey == SqlPrimaryKeyType::NONE)
                        it->primaryKey = SqlPrimaryKeyType::MANUAL;
                }
            }
        }

        auto key = info.schema.empty() ? tableName : std::format("{}.{}", info.schema, tableName);
        tableMap[std::move(key)] = std::move(info);
    }
    // The archive is untrusted input: refuse what no quoting can make safe before anything is created.
    detail::ValidateArchiveSchema(tableMap);
    return tableMap;
}

std::expected<std::vector<std::string>, std::string> ReadArchiveSchemas(std::filesystem::path const& archiveFile)
{
    int error = 0;
    auto const zip =
        std::unique_ptr<zip_t, decltype(&zip_close)> { zip_open(Zip::ZipPathUtf8(archiveFile).c_str(), ZIP_RDONLY, &error),
                                                       &zip_close };
    if (!zip)
        return std::unexpected { std::format("Failed to open backup archive {}", Zip::ZipPathUtf8(archiveFile)) };

    zip_stat_t metadataStat;
    zip_int64_t const metadataIndex = zip_name_locate(zip.get(), "metadata.json", 0);
    if (metadataIndex < 0 || zip_stat_index(zip.get(), static_cast<zip_uint64_t>(metadataIndex), 0, &metadataStat) < 0)
        return std::unexpected { "metadata.json not found in archive" };
    auto const metadataText =
        detail::ReadZipEntry<std::string>(zip.get(), metadataIndex, metadataStat.size, detail::MaxMetadataEntryBytes);
    if (!metadataText)
        return std::unexpected { std::format("metadata.json cannot be read: {}", metadataText.error()) };

    try
    {
        auto const metadata = nlohmann::json::parse(*metadataText);
        if (metadata.value("format_version", "") == MultiSchemaFormatVersion)
            return metadata.value("schema_names", std::vector<std::string> {});
        return std::vector<std::string> { metadata.value("schema_name", "") };
    }
    catch (nlohmann::json::exception const& exception)
    {
        return std::unexpected { std::format("Malformed metadata.json: {}", detail::EscapedName(exception.what())) };
    }
}

namespace
{
    using ChecksumList = std::map<std::string, std::string>;

    /// Opens a backup archive for reading; @return the archive, or a message naming the file.
    std::expected<Zip::ZipArchive, std::string> OpenBackupArchive(std::filesystem::path const& archiveFile)
    {
        return Zip::ZipArchive::Open(archiveFile).transform_error([&archiveFile](Zip::ZipError const& error) {
            return std::format("Failed to open backup archive {}: {}", Zip::ZipPathUtf8(archiveFile), error.message);
        });
    }

    /// The entries `checksums.json` lists with their hashes; empty when the archive has none.
    /// `metadata.json`'s `complete`; true when the key is missing (archives of older versions).
    std::expected<bool, std::string> ReadArchiveCompleteness(Zip::ZipArchive const& archive)
    {
        auto const index = archive.LocateEntry("metadata.json");
        if (!index)
            return std::unexpected { "metadata.json not found in archive" };
        auto const text = archive.ReadEntryAsString(*index, detail::MaxMetadataEntryBytes);
        if (!text)
            return std::unexpected { std::format("Failed to read metadata.json: {}", text.error().message) };
        try
        {
            return nlohmann::json::parse(*text).value("complete", true);
        }
        catch (nlohmann::json::exception const& exception)
        {
            return std::unexpected { std::format("Malformed metadata.json: {}", detail::EscapedName(exception.what())) };
        }
    }

    std::expected<ChecksumList, std::string> ReadListedChecksums(Zip::ZipArchive const& archive)
    {
        auto const index = archive.LocateEntry("checksums.json");
        if (!index)
            return ChecksumList {};
        auto const text = archive.ReadEntryAsString(*index, detail::MaxMetadataEntryBytes);
        if (!text)
            return std::unexpected { std::format("Failed to read checksums.json: {}", text.error().message) };
        try
        {
            auto listed = ChecksumList {};
            // Named: a range-for does not keep the parsed document alive before C++23's lifetime extension.
            auto const checksums = nlohmann::json::parse(*text);
            for (auto const& [name, hash]: checksums.at("files").items())
                listed.emplace(name, hash.get<std::string>());
            return listed;
        }
        catch (nlohmann::json::exception const& exception)
        {
            return std::unexpected { std::format("Malformed checksums.json: {}", detail::EscapedName(exception.what())) };
        }
    }

    /// The piece size in which an entry is read to hash it.
    constexpr std::size_t HashPieceBytes = 1024 * 1024;

    /// SHA-256 of entry @p index, lowercase hex, read in pieces: however large the archive declares the
    /// entry, hashing it sets no more memory aside than one piece.
    std::expected<std::string, Zip::ZipError> HashEntry(Zip::ZipArchive const& archive, zip_int64_t index)
    {
        auto entry = archive.OpenEntry(index);
        if (!entry)
            return std::unexpected { entry.error() };
        auto buffer = std::vector<uint8_t>(HashPieceBytes);
        auto hasher = Sha256 {};
        while (true)
        {
            auto const read = entry->Read(buffer);
            if (!read)
                return std::unexpected { read.error() };
            if (*read == 0)
                break;
            hasher.Update(buffer.data(), *read);
        }
        return Sha256::ToHex(hasher.Finalize());
    }

    /// Hashes each listed entry; @return how many matched, or a message naming the first that does not.
    std::expected<std::size_t, std::string> VerifyListedEntries(Zip::ZipArchive const& archive, ChecksumList const& listed)
    {
        auto verified = std::size_t { 0 };
        for (auto const& [name, expectedHash]: listed)
        {
            auto const index = archive.LocateEntry(name);
            if (!index)
                return std::unexpected { std::format("{} is listed in checksums.json but missing from the archive",
                                                     detail::QuotedName(name)) };
            auto const hash = HashEntry(archive, *index);
            if (!hash)
                return std::unexpected { std::format(
                    "Failed to read {}: {}", detail::QuotedName(name), hash.error().message) };
            if (*hash != expectedHash)
                return std::unexpected { std::format("checksum mismatch in {}", detail::QuotedName(name)) };
            ++verified;
        }
        return verified;
    }

    /// SHA-256 of the whole file in 1 MiB chunks, lowercase hex.
    std::expected<std::string, std::string> HashFile(std::filesystem::path const& path)
    {
        auto file = std::ifstream { path, std::ios::binary };
        if (!file)
            return std::unexpected { std::format("Failed to open backup archive {}", Zip::ZipPathUtf8(path)) };
        constexpr std::size_t chunkSize = 1024 * 1024;
        auto buffer = std::vector<char>(chunkSize);
        auto hasher = Sha256 {};
        while (file.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || file.gcount() > 0)
            hasher.Update(buffer.data(), static_cast<std::size_t>(file.gcount()));
        if (!file.eof())
            return std::unexpected { std::format("Failed to read backup archive {}", Zip::ZipPathUtf8(path)) };
        return Sha256::ToHex(hasher.Finalize());
    }
} // namespace

namespace
{
    /// Whether @p entryName is an attachment: an entry below `attachments/` that is no folder entry.
    bool IsAttachmentEntry(std::string_view entryName)
    {
        return entryName.starts_with(detail::AttachmentsPrefix) && !entryName.ends_with('/');
    }

    /// Runs @p read and turns an exception it throws (e.g. allocating a corrupt entry size) into a message.
    template <typename Read>
    auto Guarded(std::filesystem::path const& archiveFile, std::string_view action, Read const& read) -> decltype(read())
    {
        try
        {
            return read();
        }
        catch (std::exception const& exception)
        {
            return std::unexpected { std::format(
                "Failed to {} backup archive {}: {}", action, Zip::ZipPathUtf8(archiveFile), exception.what()) };
        }
    }

    std::expected<ArchiveVerification, std::string> VerifyArchiveUnguarded(std::filesystem::path const& archiveFile)
    {
        auto const archive = OpenBackupArchive(archiveFile);
        if (!archive)
            return std::unexpected { archive.error() };

        if (!archive->LocateEntry("metadata.json"))
            return std::unexpected { "metadata.json not found in archive" };

        auto checksummedEntries = std::vector<std::string> {};
        for (auto const& entry: archive->GetAllEntries())
            if (entry.name.starts_with("data/") || IsAttachmentEntry(entry.name))
                checksummedEntries.push_back(entry.name);

        auto const listed = ReadListedChecksums(*archive);
        if (!listed)
            return std::unexpected { listed.error() };
        if (listed->empty() && !checksummedEntries.empty() && !archive->LocateEntry("checksums.json"))
            return std::unexpected { "checksums.json not found in archive" };
        for (auto const& entryName: checksummedEntries)
            if (!listed->contains(entryName))
                return std::unexpected { std::format("{} is not listed in checksums.json", detail::QuotedName(entryName)) };

        auto const verified = VerifyListedEntries(*archive, *listed);
        if (!verified)
            return std::unexpected { verified.error() };

        auto const complete = ReadArchiveCompleteness(*archive);
        if (!complete)
            return std::unexpected { complete.error() };

        auto const archiveSha256 = HashFile(archiveFile);
        if (!archiveSha256)
            return std::unexpected { archiveSha256.error() };
        return ArchiveVerification { .archiveSha256 = *archiveSha256, .verifiedEntries = *verified, .complete = *complete };
    }

    std::expected<std::vector<std::string>, std::string> ListArchiveAttachmentsUnguarded(
        std::filesystem::path const& archiveFile)
    {
        auto const archive = OpenBackupArchive(archiveFile);
        if (!archive)
            return std::unexpected { archive.error() };

        auto names = std::vector<std::string> {};
        for (auto const& entry: archive->GetAllEntries())
            if (IsAttachmentEntry(entry.name))
                names.push_back(entry.name.substr(detail::AttachmentsPrefix.size()));
        std::ranges::sort(names);
        if (auto const valid = detail::ValidateAttachmentNames(names); !valid)
            return std::unexpected { std::format(
                "Backup archive {} holds an invalid attachment: {}", Zip::ZipPathUtf8(archiveFile), valid.error()) };
        return names;
    }

    std::expected<std::vector<std::uint8_t>, std::string> ReadArchiveAttachmentUnguarded(
        std::filesystem::path const& archiveFile, std::string_view name)
    {
        auto const archive = OpenBackupArchive(archiveFile);
        if (!archive)
            return std::unexpected { archive.error() };

        auto const entryName = std::format("{}{}", detail::AttachmentsPrefix, name);
        auto const index = archive->LocateEntry(entryName);
        if (!index)
            return std::unexpected { std::format(
                "Attachment {} not found in backup archive {}", name, Zip::ZipPathUtf8(archiveFile)) };

        auto const listed = ReadListedChecksums(*archive);
        if (!listed)
            return std::unexpected { listed.error() };
        auto const expectedHash = listed->find(entryName);
        if (expectedHash == listed->end())
            return std::unexpected { std::format("{} is not listed in checksums.json", entryName) };

        auto content = archive->ReadEntry(*index, RestoreSettings {}.maxEntryBytes);
        if (!content)
            return std::unexpected { std::format("Failed to read attachment {}: {}", name, content.error().message) };
        if (Sha256::Hash(content->data(), content->size()) != expectedHash->second)
            return std::unexpected { std::format("checksum mismatch in {}", entryName) };
        return std::move(*content);
    }
} // namespace

namespace
{
    /// Counts the tables of @p report that are missing their data, not just some of their rows.
    /// @param report The restore's failures.
    /// @return The number of distinct tables that failed as a whole or were left unfinished.
    [[nodiscard]] std::size_t CountUnrestoredTables(RestoreReport const& report)
    {
        auto tables = std::set<std::string_view>(report.incompleteTables.begin(), report.incompleteTables.end());
        tables.insert(report.refusedTables.begin(), report.refusedTables.end());
        for (auto const& table: report.tables)
        {
            if (table.tableFailure.has_value())
                tables.insert(table.tableName);
        }
        return tables.size();
    }

    /// Words the error of a table a stopped worker left unfinished, in the rows a user knows about.
    /// @param restoredRows The rows of the table committed to the target.
    /// @param archivedRows The rows the archive holds for the table; 0 if it does not know.
    /// @return The message.
    [[nodiscard]] std::string DescribeUnfinishedTable(std::uint64_t restoredRows, std::size_t archivedRows)
    {
        auto const restored = archivedRows > 0 ? std::format("{} of {} rows", restoredRows, archivedRows)
                                               : std::format("{} rows", restoredRows);
        return std::format("Not fully restored: {} restored, the restore stopped after an earlier error", restored);
    }

    /// Reports that an incomplete restore leaves foreign key constraints and indexes unapplied.
    /// @param progress The progress manager.
    /// @param unrestoredTables The number of tables that did not restore.
    /// @param totalTables The number of tables to restore.
    void ReportConstraintsSkipped(ProgressManager& progress, std::size_t unrestoredTables, std::size_t totalTables)
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = std::format("Restore incomplete: {} of {} tables did not restore; "
                                                 "foreign key constraints and indexes were not applied",
                                                 unrestoredTables,
                                                 totalTables) });
    }
} // namespace

std::expected<ArchiveVerification, std::string> VerifyArchive(std::filesystem::path const& archiveFile)
{
    return Guarded(archiveFile, "verify", [&archiveFile] { return VerifyArchiveUnguarded(archiveFile); });
}

std::expected<std::vector<std::string>, std::string> ListArchiveAttachments(std::filesystem::path const& archiveFile)
{
    return Guarded(archiveFile, "read", [&archiveFile] { return ListArchiveAttachmentsUnguarded(archiveFile); });
}

std::expected<std::vector<std::uint8_t>, std::string> ReadArchiveAttachment(std::filesystem::path const& archiveFile,
                                                                            std::string_view name)
{
    return Guarded(archiveFile, "read", [&archiveFile, name] { return ReadArchiveAttachmentUnguarded(archiveFile, name); });
}

std::string DefaultRestoreSchema(std::filesystem::path const& archiveFile,
                                 std::string const& defaultSchema,
                                 bool caseInsensitive)
{
    auto const archiveSchemas = ReadArchiveSchemas(archiveFile);
    if (defaultSchema.empty() || !archiveSchemas || archiveSchemas->size() <= 1)
        return defaultSchema;
    auto const comparable = [caseInsensitive](std::string const& name) {
        return caseInsensitive ? detail::ToLowerAscii(name) : name;
    };
    auto const wanted = comparable(defaultSchema);
    bool const recorded = std::ranges::any_of(
        *archiveSchemas, [&](std::string const& archiveSchema) { return comparable(archiveSchema) == wanted; });
    return recorded ? std::string {} : defaultSchema;
}

namespace
{
    /// @return Each of @p names quoted for a message (see detail::QuotedName()).
    std::vector<std::string> QuotedNames(std::vector<std::string> const& names)
    {
        auto quoted = std::vector<std::string> {};
        quoted.reserve(names.size());
        std::ranges::transform(names, std::back_inserter(quoted), detail::QuotedName);
        return quoted;
    }
} // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
RestoreReport Restore(std::filesystem::path const& inputFile,
                      SqlConnectionString const& connectionString,
                      unsigned concurrency,
                      ProgressManager& progress,
                      std::string const& schema,
                      std::string const& tableFilter,
                      RetrySettings const& retrySettings,
                      RestoreSettings const& restoreSettings)
{
    ZoneScopedN("SqlBackup::Restore");
    {
        auto const inputFileStr = Zip::ZipPathUtf8(inputFile);
        ZoneTextObject(inputFileStr);
    }
    ZoneValue(concurrency);

    concurrency = std::max(1U, concurrency);

    if (!std::filesystem::exists(inputFile))
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = "Input file does not exist" });
        return {};
    }

    int err = 0;
    // Closed on every way out of the restore, including an exception.
    auto const archive =
        std::unique_ptr<zip_t, decltype(&zip_close)> { zip_open(Zip::ZipPathUtf8(inputFile).c_str(), ZIP_RDONLY, &err),
                                                       &zip_close };
    zip_t* const zip = archive.get();
    // LCOV_EXCL_START - Error handling for zip file operations
    if (!zip)
    {
        zip_error_t zerr;
        zip_error_init_with_code(&zerr, err);
        std::string errMsg = zip_error_strerror(&zerr);
        zip_error_fini(&zerr);
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = "Failed to open ZIP archive: " + errMsg });
        return {};
    }
    // LCOV_EXCL_STOP

    zip_int64_t metadataIndex = zip_name_locate(zip, "metadata.json", 0);
    // LCOV_EXCL_START - Error handling for missing metadata
    if (metadataIndex < 0)
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = "metadata.json not found in archive" });
        return {};
    }
    // LCOV_EXCL_STOP

    zip_stat_t metaStat;
    // LCOV_EXCL_START - Error handling for metadata stat failure
    if (zip_stat_index(zip, static_cast<zip_uint64_t>(metadataIndex), 0, &metaStat) < 0)
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = "Failed to stat metadata.json" });
        return {};
    }
    // LCOV_EXCL_STOP

    auto const metadataRead = detail::ReadZipEntry<std::string>(
        zip, metadataIndex, metaStat.size, detail::MetadataEntryLimit(restoreSettings.maxEntryBytes));
    if (!metadataRead)
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = std::format("metadata.json cannot be read: {}", metadataRead.error()) });
        return {};
    }
    auto const& metadataStr = *metadataRead;
    auto metadata = nlohmann::json {};
    try
    {
        metadata = nlohmann::json::parse(metadataStr);
    }
    catch (nlohmann::json::exception const& exception)
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = 0,
                          .message = std::format("Malformed metadata.json: {}", detail::EscapedName(exception.what())) });
        return {};
    }

    // Validate format version
    std::string const formatVersion = StringValue(metadata, "format_version");
    if (!formatVersion.empty() && formatVersion != SingleSchemaFormatVersion && formatVersion != MultiSchemaFormatVersion)
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = std::format("Unsupported backup format version: {}. Expected: {} or {}",
                                                 detail::QuotedName(formatVersion),
                                                 SingleSchemaFormatVersion,
                                                 MultiSchemaFormatVersion) });
        return {};
    }

    bool const multiSchema = formatVersion == MultiSchemaFormatVersion;
    if (multiSchema && !schema.empty())
    {
        progress.Update(
            { .state = Progress::State::Error,
              .tableName = "",
              .currentRows = 0,
              .totalRows = std::nullopt,
              .message = std::format("Restore refused: the archive holds several schemas ({}), which are restored into "
                                     "the schemas they come from; a target schema ('{}') cannot be applied to it",
                                     detail::JoinNames(QuotedNames(StringsValue(metadata, "schema_names"))),
                                     schema) });
        return {};
    }

    std::string effectiveSchema = !schema.empty() ? schema : StringValue(metadata, "schema_name");

    // Load checksums if available
    std::map<std::string, std::string> checksums;
    zip_int64_t const checksumIndex = zip_name_locate(zip, "checksums.json", 0);
    if (checksumIndex >= 0)
    {
        zip_stat_t checksumStat;
        if (zip_stat_index(zip, static_cast<zip_uint64_t>(checksumIndex), 0, &checksumStat) >= 0)
        {
            auto const checksumsStr = detail::ReadZipEntry<std::string>(
                zip, checksumIndex, checksumStat.size, detail::MetadataEntryLimit(restoreSettings.maxEntryBytes));
            if (!checksumsStr)
            {
                progress.Update({ .state = Progress::State::Error,
                                  .tableName = "",
                                  .currentRows = 0,
                                  .totalRows = 0,
                                  .message = std::format("checksums.json cannot be read: {}", checksumsStr.error()) });
                return {};
            }
            try
            {
                nlohmann::json const checksumsJson = nlohmann::json::parse(*checksumsStr);
                if (checksumsJson.contains("files") && checksumsJson["files"].is_object())
                {
                    for (auto const& [name, hash]: checksumsJson["files"].items())
                        checksums[name] = hash.get<std::string>();
                }
            }
            // LCOV_EXCL_START - Error handling for checksums parsing failure
            catch (...)
            {
                progress.Update({ .state = Progress::State::Warning,
                                  .tableName = "",
                                  .currentRows = 0,
                                  .totalRows = std::nullopt,
                                  .message = "Failed to parse checksums.json, skipping verification" });
            }
            // LCOV_EXCL_STOP
        }
    }

    auto tableMap = std::map<std::string, TableInfo> {};
    try
    {
        tableMap = ParseSchema(metadataStr, &progress);
        detail::ValidateArchiveName("the schema name", effectiveSchema);
    }
    catch (std::exception const& e)
    {
        // Nothing has been created or dropped yet.
        progress.Update(
            { .state = Progress::State::Error,
              .tableName = "",
              .currentRows = 0,
              .totalRows = std::nullopt,
              .message = std::format("The archive's metadata cannot be restored: {}", detail::EscapedName(e.what())) });
        return {};
    }
    auto const sourceServerType = ParseSourceServerType(metadata);

    // Older archives may hold bookkeeping tables; the live ones stay as they are.
    std::erase_if(tableMap, [](auto const& pair) {
        auto const& [key, info] = pair;
        return IsBookkeepingTable(info.name.empty() ? key : info.name);
    });

    // Apply table filter
    auto const filter = TableFilter::Parse(tableFilter);
    if (!filter.MatchesAll())
    {
        std::erase_if(tableMap,
                      [&](auto const& pair) { return !detail::SelectsTable(filter, pair.second, effectiveSchema); });
        if (tableMap.empty())
        {
            progress.Update({ .state = Progress::State::Error,
                              .tableName = "",
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message = detail::DescribeUnmatchedFilter(tableFilter) });
            return {};
        }
    }

    // A table whose rows are not all in the archive would replace a complete one.
    auto refusedTables = std::vector<std::string> {};
    if (!restoreSettings.restoreFailedTables && !restoreSettings.schemaOnly)
    {
        for (auto const& [key, info]: tableMap)
        {
            if (!info.backupFailed)
                continue;
            refusedTables.push_back(key);
            progress.Update({ .state = Progress::State::Error,
                              .tableName = key,
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message =
                                  "Not restored: the table failed while it was backed up, so the archive lacks rows of "
                                  "it; the table in the database is left as it is" });
        }
        for (auto const& key: refusedTables)
            tableMap.erase(key);
    }
    auto const refusedReport = [&refusedTables] {
        auto report = RestoreReport {};
        report.refusedTables = refusedTables;
        return report;
    };
    if (tableMap.empty() && !refusedTables.empty())
    {
        progress.AllDone();
        return refusedReport();
    }

    // The archive folder of each table's chunks -> its key in tableMap.
    std::map<std::string, std::string> chunkTables;
    for (auto const& [key, info]: tableMap)
        chunkTables.emplace(detail::ChunkDirectory(info.schema, info.name.empty() ? key : info.name), key);

    if (multiSchema)
    {
        SqlConnection probe { std::nullopt };
        if (!probe.Connect(connectionString))
        {
            progress.Update({ .state = Progress::State::Error,
                              .tableName = "",
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message = "Failed to connect to the target database: " + probe.LastError().message });
            return {};
        }
        if (!probe.QueryFormatter().SupportsSchemas())
        {
            auto flattened = FlattenSchemas(tableMap, probe.QueryFormatter().IdentifiersAreCaseInsensitive());
            if (!flattened)
            {
                progress.Update({ .state = Progress::State::Error,
                                  .tableName = "",
                                  .currentRows = 0,
                                  .totalRows = std::nullopt,
                                  .message = std::format("Restore refused: the target database has no schemas, and "
                                                         "these tables exist in more than one schema of the archive: {}",
                                                         detail::JoinNames(flattened.error())) });
                return {};
            }
            for (auto& [directory, key]: chunkTables)
                key = tableMap.at(key).name;
            tableMap = std::move(*flattened);
        }
    }

    // The tables go into another database than they come from, perhaps. One that cannot be asked is reported below.
    if (SqlConnection probe { std::nullopt }; probe.Connect(connectionString))
    {
        auto const& target = probe.QueryFormatter();
        if (schema.empty())
            effectiveSchema = std::string { target.RestoredSchemaName(effectiveSchema) };
        if (auto const adapted = detail::AdaptTablesToTarget(tableMap, sourceServerType, target, progress); !adapted)
        {
            progress.Update({ .state = Progress::State::Error,
                              .tableName = "",
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message = "Restore refused: " + adapted.error() });
            return {};
        }
    }

    // The foreign keys of tables outside this restore go with the tables they refer to, and come back afterwards.
    auto otherForeignKeys = std::vector<SqlSchema::ForeignKeyConstraint> {};
    std::set<std::string> const createdTables = detail::RecreateDatabaseSchema(
        connectionString, effectiveSchema, tableMap, progress, restoreSettings.refusedColumnDefault, &otherForeignKeys);
    auto const finishOtherForeignKeys = [&] {
        detail::ReapplyForeignKeys(connectionString, std::exchange(otherForeignKeys, {}), progress);
    };
    // They come back when the restore ends with an exception, too. A failure here must not hide that one.
    auto const finishOnException = Lightweight::detail::Finally([&]() noexcept {
        try
        {
            finishOtherForeignKeys();
        }
        catch (std::exception const& error)
        {
            Lightweight::detail::ReportToLogger([&](SqlLogger& logger) {
                logger.OnWarning(std::format("Creating the foreign keys of other tables again failed: {}", error.what()));
            });
        }
    });

    // Report summary of schema creation
    size_t const failedTables = tableMap.size() - createdTables.size();
    if (failedTables > 0)
    {
        progress.Update({ .state = Progress::State::Warning,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = std::format("Schema creation: {} of {} tables created, {} failed",
                                                 createdTables.size(),
                                                 tableMap.size(),
                                                 failedTables) });
    }

    // Early exit if all tables failed
    if (createdTables.empty() && !tableMap.empty())
    {
        progress.Update({ .state = Progress::State::Error,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = "Restore aborted: No tables could be created" });
        finishOtherForeignKeys();
        progress.AllDone();
        return refusedReport();
    }

    // Schema-only mode: create schema and apply constraints/indexes, then exit early
    if (restoreSettings.schemaOnly)
    {
        // Filter tableMap to only include created tables
        std::map<std::string, TableInfo> filteredTableMap;
        for (auto const& [name, info]: tableMap)
        {
            if (createdTables.contains(name))
                filteredTableMap[name] = info;
        }

        // A table that could not be created makes the schema partial; constraining it would only
        // produce misleading foreign-key errors naming the referencing tables.
        if (failedTables > 0)
        {
            ReportConstraintsSkipped(progress, failedTables, tableMap.size());
            finishOtherForeignKeys();
            progress.AllDone();
            return {};
        }

        // Without the rows, the columns count from the start.
        for (auto& info: filteredTableMap | std::views::values)
            info.lastIdentityValues.clear();
        detail::FinishLoadingIdentityColumns(connectionString, effectiveSchema, filteredTableMap, progress);
        detail::ApplyDatabaseConstraints(connectionString, effectiveSchema, filteredTableMap, progress);
        detail::RestoreIndexes(connectionString, effectiveSchema, filteredTableMap, progress);
        finishOtherForeignKeys();

        progress.Update({ .state = Progress::State::Finished,
                          .tableName = "",
                          .currentRows = 0,
                          .totalRows = std::nullopt,
                          .message = "Schema-only restore complete" });
        progress.AllDone();
        return {};
    }

    std::deque<detail::ZipEntryInfo> dataQueue;
    std::map<std::string, size_t> totalChunksPerTable; // Count chunks per table for completion detection
    zip_int64_t const numEntries = zip_get_num_entries(zip, 0);
    for (auto const i: std::views::iota(zip_int64_t { 0 }, numEntries))
    {
        zip_stat_t stat;
        if (zip_stat_index(zip, static_cast<zip_uint64_t>(i), 0, &stat) < 0)
            continue;

        std::string name = stat.name;
        auto const directory = detail::ChunkDirectoryOf(name);
        if (!directory)
            continue;
        auto const table = chunkTables.find(std::string { *directory });
        // Skip chunks of tables that were filtered out or failed to create
        if (table == chunkTables.end() || !createdTables.contains(table->second))
            continue;
        // Backup names every chunk NNNN[_NN].msgpack: any other entry is none of its.
        if (!detail::IsChunkFileName(name))
        {
            progress.Update({ .state = Progress::State::Warning,
                              .tableName = table->second,
                              .currentRows = 0,
                              .totalRows = std::nullopt,
                              .message = std::format("Ignoring archive entry {}: no data chunk name backup writes",
                                                     detail::QuotedName(name)) });
            continue;
        }

        // Count chunks per table for chunk-based completion detection
        totalChunksPerTable[table->second]++;

        // Only add entries that pass validation AND are counted
        dataQueue.push_back(detail::ZipEntryInfo {
            .index = i,
            .name = std::move(name),
            .size = stat.size,
            .valid = true,
        });
    }

    std::mutex queueMutex;
    std::mutex fileMutex;

    std::map<std::string, std::shared_ptr<std::atomic<size_t>>> tableProgress;
    std::map<std::string, std::shared_ptr<std::atomic<size_t>>> chunksProcessed;
    std::map<std::string, std::shared_ptr<std::atomic<std::uint64_t>>> committedRows;
    size_t totalRows = 0;
    for (auto const& [name, info]: tableMap)
    {
        // Only track progress for successfully created tables
        if (createdTables.contains(name))
        {
            tableProgress[name] = std::make_shared<std::atomic<size_t>>(0);
            chunksProcessed[name] = std::make_shared<std::atomic<size_t>>(0);
            committedRows[name] = std::make_shared<std::atomic<std::uint64_t>>(0);
            totalRows += info.rowCount;
        }
    }

    // Set total items for ETA calculation. Even if some tables have unknown row counts (0),
    // the sum of known counts provides a reasonable approximation for progress display.
    if (totalRows > 0)
        progress.SetTotalItems(totalRows);

    // `tableProgress` was just populated with exactly the tables that will be
    // restored, so — as on the backup path — the "n / total tables" denominator
    // is known before the first per-table Update() and is published once here
    // rather than being inferred from the table names a consumer has seen.
    progress.SetTotalTables(tableProgress.size());

    // Filter tableMap to only include created tables for RestoreContext
    std::map<std::string, TableInfo> filteredTableMap;
    for (auto const& [name, info]: tableMap)
    {
        if (createdTables.contains(name))
            filteredTableMap[name] = info;
    }

    // Calculate restore settings based on available memory and concurrency
    RestoreSettings effectiveSettings = restoreSettings.memoryLimitBytes > 0
                                            ? restoreSettings
                                            : CalculateRestoreSettings(GetAvailableSystemMemory(), concurrency);
    effectiveSettings.maxEntryBytes = restoreSettings.maxEntryBytes; // a limit, not a memory-derived tuning

    detail::FailedTables failedDataTables;
    detail::FailedTables roundedColumns;
    detail::FailedTables notANumberColumns;
    detail::RestoreFailureLog failureLog;
    detail::RestoreContext ctx {
        .connectionString = connectionString,
        .schema = effectiveSchema,
        .tableMap = filteredTableMap,
        .chunkTables = chunkTables,
        .dataQueue = dataQueue,
        .zip = zip,
        .queueMutex = queueMutex,
        .fileMutex = fileMutex,
        .progress = progress,
        .tableProgress = tableProgress,
        .chunksProcessed = chunksProcessed,
        .totalChunks = totalChunksPerTable,
        .committedRows = committedRows,
        .checksums = checksums.empty() ? nullptr : &checksums,
        .retrySettings = retrySettings,
        .restoreSettings = effectiveSettings,
        .failedTables = failedDataTables,
        .failureLog = failureLog,
        .sourceServerType = sourceServerType,
        .roundedColumns = roundedColumns,
        .notANumberColumns = notANumberColumns,
    };

    // All databases restore multi-threaded. (Historically MS SQL Server was clamped to a single
    // worker over a suspected ODBC driver data race — the same clamp the backup side dropped.
    // Each worker uses its own independent SqlConnection and works on its own chunk; restored
    // data is verified via backup-diff round trips. Re-introduce a clamp if a real race surfaces.)

    // Pre-create worker connections to avoid data races in the ODBC driver
    // during concurrent connection establishment.
    std::vector<std::unique_ptr<SqlConnection>> workerConnections;
    workerConnections.reserve(concurrency);
    for (auto const i: std::views::iota(0U, concurrency))
    {
        auto conn = std::make_unique<SqlConnection>(std::nullopt);
        if (!detail::ConnectWithRetry(
                *conn, connectionString, retrySettings, progress, std::format("RestoreWorker {}", i + 1)))
            throw std::runtime_error(
                std::format("Failed to create restore worker connection {}: {}", i + 1, conn->LastError().message));
        workerConnections.push_back(std::move(conn));
    }

    std::vector<std::thread> threads;
    threads.reserve(concurrency);
    for (auto const i: std::views::iota(0U, concurrency))
        threads.emplace_back(detail::RestoreWorker, ctx, std::ref(*workerConnections[i]));

    for (auto& t: threads)
        t.join();

    // A failed table whose chunks a stopped worker left unprocessed is settled here.
    for (auto const& tableName: chunksProcessed | std::views::keys)
        detail::SettleFailedTableRows(ctx, tableName);
    auto report = failureLog.Snapshot();
    report.refusedTables = refusedTables;

    // Whether or not every row went in: the next insert must not meet a value that is there.
    detail::FinishLoadingIdentityColumns(connectionString, effectiveSchema, filteredTableMap, progress);

    // A worker stops on a lost connection; once all have stopped, chunks may be left unrestored.
    for (auto const& [tableName, processed]: chunksProcessed)
    {
        if (processed->load() >= totalChunksPerTable[tableName])
            continue;
        report.incompleteTables.push_back(tableName);
        progress.Update(
            { .state = Progress::State::Error,
              .tableName = tableName,
              .currentRows = tableProgress.at(tableName)->load(),
              .totalRows = std::nullopt,
              .message = DescribeUnfinishedTable(committedRows.at(tableName)->load(), tableMap.at(tableName).rowCount) });
    }

    // A table that failed as a whole, that a stopped worker left unfinished, or that could not be
    // created is missing its data. Constraining such a database only produces misleading foreign-key
    // errors naming the referencing tables, so leave it unfinished for the caller to rerun the
    // restore. Rows left out one by one, or an unreadable chunk, do not count: the table is there and
    // holds everything else, and the report names what it lacks.
    if (auto const unrestoredTables = CountUnrestoredTables(report) + failedTables; unrestoredTables > 0)
    {
        ReportConstraintsSkipped(progress, unrestoredTables, tableMap.size() + refusedTables.size());
        finishOtherForeignKeys();
        progress.AllDone();
        return report;
    }

    detail::ApplyDatabaseConstraints(connectionString, effectiveSchema, filteredTableMap, progress);
    detail::RestoreIndexes(connectionString, effectiveSchema, filteredTableMap, progress);
    finishOtherForeignKeys();

    progress.Update({ .state = Progress::State::Finished,
                      .tableName = "",
                      .currentRows = 0,
                      .totalRows = std::nullopt,
                      .message = "Restore complete" });
    progress.AllDone();
    return report;
}

RestoreReport Restore(std::filesystem::path const& inputFile,
                      SqlConnectionString const& connectionString,
                      unsigned concurrency,
                      ProgressManager& progress,
                      std::string const& schema,
                      std::string const& tableFilter,
                      RetrySettings const& retrySettings)
{
    // Forward to the main implementation with default RestoreSettings
    return Restore(
        inputFile, connectionString, concurrency, progress, schema, tableFilter, retrySettings, RestoreSettings {});
}

namespace detail
{

    SqlConnectionString OdbcConnectionStringOf(SqlConnectInfo const& info)
    {
        if (auto const* connectionString = std::get_if<SqlConnectionString>(&info))
            return *connectionString;
        if (auto const* dataSource = std::get_if<SqlConnectionDataSource>(&info))
            return dataSource->ToConnectionString();
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0, .sqlState = "IM001", .message = "SqlBackup is not supported by the SQLite3 driver" });
    }

} // namespace detail

void Backup(std::filesystem::path const& outputFile,
            SqlConnectInfo const& connectInfo,
            unsigned concurrency,
            ProgressManager& progress,
            std::string const& schema,
            std::string const& tableFilter,
            RetrySettings const& retrySettings,
            BackupSettings const& backupSettings)
{
    Backup(outputFile,
           detail::OdbcConnectionStringOf(connectInfo),
           concurrency,
           progress,
           schema,
           tableFilter,
           retrySettings,
           backupSettings);
}

void BackupSchemas(std::filesystem::path const& outputFile,
                   SqlConnectInfo const& connectInfo,
                   unsigned concurrency,
                   ProgressManager& progress,
                   std::vector<std::string> const& schemas,
                   std::string const& tableFilter,
                   RetrySettings const& retrySettings,
                   BackupSettings const& backupSettings)
{
    BackupSchemas(outputFile,
                  detail::OdbcConnectionStringOf(connectInfo),
                  concurrency,
                  progress,
                  schemas,
                  tableFilter,
                  retrySettings,
                  backupSettings);
}

RestoreReport Restore(std::filesystem::path const& inputFile,
                      SqlConnectInfo const& connectInfo,
                      unsigned concurrency,
                      ProgressManager& progress,
                      std::string const& schema,
                      std::string const& tableFilter,
                      RetrySettings const& retrySettings)
{
    return Restore(
        inputFile, detail::OdbcConnectionStringOf(connectInfo), concurrency, progress, schema, tableFilter, retrySettings);
}

RestoreReport Restore(std::filesystem::path const& inputFile,
                      SqlConnectInfo const& connectInfo,
                      unsigned concurrency,
                      ProgressManager& progress,
                      std::string const& schema,
                      std::string const& tableFilter,
                      RetrySettings const& retrySettings,
                      RestoreSettings const& restoreSettings)
{
    return Restore(inputFile,
                   detail::OdbcConnectionStringOf(connectInfo),
                   concurrency,
                   progress,
                   schema,
                   tableFilter,
                   retrySettings,
                   restoreSettings);
}

} // namespace Lightweight::SqlBackup
