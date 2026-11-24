// SPDX-License-Identifier: Apache-2.0

#include "../Utils.hpp"
#include "TestHelpers.hpp"

#include <Lightweight/SqlBackup.hpp>
#include <Lightweight/SqlBackup/Common.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlStatement.hpp>
#include <Lightweight/Zip/ZipArchive.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <string>
#include <system_error>

using namespace Lightweight;
using namespace Lightweight::SqlBackup::Tests;

namespace
{

/// Backs up a table "BkLimits" holding one row with a value of @p valueBytes characters into @p archive.
/// @param archive The archive to write.
/// @param valueBytes The length of the row's text value.
void BackupOneLargeRow(std::filesystem::path const& archive, std::size_t valueBytes)
{
    auto stmt = SqlStatement {};
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkLimits" ("id" INT NOT NULL PRIMARY KEY, "val" VARCHAR(8000) NULL))");
    stmt.Prepare(R"(INSERT INTO "BkLimits" ("id", "val") VALUES (?, ?))");
    (void) stmt.Execute(1, std::string(valueBytes, 'x'));

    auto backup = RecordingProgressManager {};
    SqlBackup::Backup(archive, SqlConnection::DefaultConnectionString(), 1, backup);
    REQUIRE(backup.ErrorCount() == 0);
}

/// Restores @p archive with @p maxEntryBytes as the entry size limit.
/// @param archive The archive.
/// @param maxEntryBytes The limit.
/// @param progress Receives the restore's updates.
/// @return The restore's report.
SqlBackup::RestoreReport RestoreWithEntryLimit(std::filesystem::path const& archive,
                                               std::size_t maxEntryBytes,
                                               RecordingProgressManager& progress)
{
    auto settings = SqlBackup::RestoreSettings {};
    settings.maxEntryBytes = maxEntryBytes;
    return SqlBackup::Restore(
        archive, SqlConnection::DefaultConnectionString(), 1, progress, {}, "*", SqlBackup::RetrySettings {}, settings);
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: restore refuses a data chunk larger than it reads for one archive entry",
                 "[SqlBackup]")
{
    std::filesystem::path const archive = "entry_limit_chunk.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    BackupOneLargeRow(archive, 6000);

    // metadata.json and checksums.json fit, the chunk with the 6000-byte value does not.
    auto progress = RecordingProgressManager {};
    auto const report = RestoreWithEntryLimit(archive, 5000, progress);

    CHECK(TableReportOf(report, "BkLimits").unreadableChunks == 1);
    CHECK(progress.HasErrorContaining("more than the 5000 bytes restore reads for one entry"));
    CHECK(SqlStatement {}.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "BkLimits")").value_or(-1) == 0);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: restore refuses archive metadata larger than it reads for one archive entry",
                 "[SqlBackup]")
{
    std::filesystem::path const archive = "entry_limit_metadata.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    BackupOneLargeRow(archive, 10);

    auto progress = RecordingProgressManager {};
    (void) RestoreWithEntryLimit(archive, 16, progress);
    CHECK(progress.HasErrorContaining("metadata.json cannot be read"));
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: restore reads at most 64 MiB of metadata whatever the entry limit",
                 "[SqlBackup]")
{
    std::filesystem::path const archive = "metadata_limit.zip";
    std::filesystem::path const rewritten = "metadata_limit_rewritten.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const rewrittenCleaner = ScopedFileRemoved { rewritten };
    BackupOneLargeRow(archive, 10);
    // Still the same document, padded with white space past 64 MiB.
    RewriteArchiveMetadata(archive, rewritten, [](std::string const& metadata) {
        return metadata + std::string(SqlBackup::detail::MaxMetadataEntryBytes, ' ');
    });

    auto progress = RecordingProgressManager {};
    (void) SqlBackup::Restore(rewritten, SqlConnection::DefaultConnectionString(), 1, progress);
    CHECK(progress.HasErrorContaining("metadata.json cannot be read"));
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: a restore refusing malformed metadata reports it and lets go of the archive",
                 "[SqlBackup]")
{
    std::filesystem::path const archive = "malformed_metadata.zip";
    std::filesystem::path const rewritten = "malformed_metadata_rewritten.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const rewrittenCleaner = ScopedFileRemoved { rewritten };
    BackupOneLargeRow(archive, 10);
    RewriteArchiveMetadata(archive, rewritten, [](std::string const&) { return std::string { "{ \"tables\": [" }; });

    auto progress = RecordingProgressManager {};
    CHECK_NOTHROW((void) SqlBackup::Restore(rewritten, SqlConnection::DefaultConnectionString(), 1, progress));
    CHECK(progress.HasErrorContaining("Malformed metadata.json"));

    // The archive is closed: on Windows an open handle would keep it from being removed.
    auto error = std::error_code {};
    std::filesystem::remove(rewritten, error);
    CHECK_FALSE(error);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: a table name holding path separators and dots keeps its chunks below data/",
                 "[SqlBackup]")
{
    std::filesystem::path const archive = "path_like_table_name.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const tableName = std::string { "../../lw_bk_path" };
    auto stmt = SqlStatement {};
    (void) stmt.ExecuteDirect(std::format(R"(CREATE TABLE "{}" ("id" INT NOT NULL PRIMARY KEY))", tableName));
    (void) stmt.ExecuteDirect(std::format(R"(INSERT INTO "{}" ("id") VALUES (1))", tableName));

    auto backup = RecordingProgressManager {};
    SqlBackup::Backup(archive, SqlConnection::DefaultConnectionString(), 1, backup);
    REQUIRE(backup.ErrorCount() == 0);

    // A dot becomes "_" in an archive folder, so no ".." segment can lead an extracted entry out of
    // the folder it is extracted into.
    auto const zip = Zip::ZipArchive::Open(archive);
    REQUIRE(zip.has_value());
    auto chunkEntries = std::size_t { 0 };
    for (auto const& entry: zip->GetAllEntries())
    {
        INFO(entry.name);
        CHECK_FALSE(entry.name.contains(".."));
        if (entry.name.starts_with("data/"))
            ++chunkEntries;
    }
    CHECK(chunkEntries == 1);

    (void) stmt.ExecuteDirect(std::format(R"(DROP TABLE "{}")", tableName));
    auto restore = RecordingProgressManager {};
    SqlBackup::Restore(archive, SqlConnection::DefaultConnectionString(), 1, restore);
    CHECK(restore.ErrorCount() == 0);
    CHECK(stmt.ExecuteDirectScalar<int>(std::format(R"(SELECT COUNT(*) FROM "{}")", tableName)).value_or(0) == 1);
    (void) stmt.ExecuteDirect(std::format(R"(DROP TABLE "{}")", tableName));
}
