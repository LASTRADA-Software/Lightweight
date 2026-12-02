// SPDX-License-Identifier: Apache-2.0

#include "../../tools/dbtool/BackupDiff.hpp"
#include "../Utils.hpp"
#include "TestHelpers.hpp"

#include <Lightweight/SqlBackup.hpp>
#include <Lightweight/SqlBackup/Common.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>
#include <Lightweight/Zip/ZipArchive.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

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
    REQUIRES_ODBC_DRIVER();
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
    REQUIRES_ODBC_DRIVER();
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
    REQUIRES_ODBC_DRIVER();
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
    REQUIRES_ODBC_DRIVER();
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
    REQUIRES_ODBC_DRIVER();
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

namespace
{

/// Copies @p source to @p target, adding the entry @p name with the contents of the source's entry @p copyOf.
void AddEntryCopy(std::filesystem::path const& source,
                  std::filesystem::path const& target,
                  std::string_view copyOf,
                  std::string_view name)
{
    auto const input = Zip::ZipArchive::Open(source);
    REQUIRE(input.has_value());
    auto output = Zip::ZipArchive::CreateOrTruncate(target);
    REQUIRE(output.has_value());
    auto copied = std::vector<uint8_t> {};
    for (auto const& entry: input->GetAllEntries())
    {
        auto content = input->ReadEntry(entry.index);
        REQUIRE(content.has_value());
        if (entry.name == copyOf)
            copied = *content;
        REQUIRE(output->AddBuffer(entry.name, *content).has_value());
    }
    REQUIRE_FALSE(copied.empty());
    REQUIRE(output->AddBuffer(name, copied).has_value());
    REQUIRE(output->Close().has_value());
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: restore reads no archive entry as a chunk that backup would not have written",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    std::filesystem::path const archive = "chunk_names.zip";
    std::filesystem::path const rewritten = "chunk_names_rewritten.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const rewrittenCleaner = ScopedFileRemoved { rewritten };
    BackupOneLargeRow(archive, 10);

    auto chunkName = std::string {};
    {
        auto const zip = Zip::ZipArchive::Open(archive);
        REQUIRE(zip.has_value());
        for (auto const& entry: zip->GetAllEntries())
            if (entry.name.starts_with("data/"))
                chunkName = entry.name;
    }
    REQUIRE(SqlBackup::detail::IsChunkFileName(chunkName));
    // The same rows once more, under a name of the table's folder that backup does not write.
    auto const folder = chunkName.substr(0, chunkName.rfind('/') + 1);
    // A C1 control (CSI): libzip refuses to write a C0 control into an entry name, a crafted archive need not.
    AddEntryCopy(archive,
                 rewritten,
                 chunkName,
                 folder
                     + "\xC2\x9B"
                       "2J.msgpack");

    auto progress = RecordingProgressManager {};
    (void) SqlBackup::Restore(rewritten, SqlConnection::DefaultConnectionString(), 1, progress);
    CHECK(progress.ErrorCount() == 0);
    CHECK(SqlStatement {}.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "BkLimits")").value_or(-1) == 1);
    auto const ignored = std::ranges::count_if(
        progress.messages, [](std::string const& message) { return message.contains(R"(Ignoring archive entry)"); });
    CHECK(ignored == 1);
    for (auto const& message: progress.messages)
    {
        INFO(message);
        CHECK_FALSE(Lightweight::detail::HoldsControlCharacter(message));
    }
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: the restore failure report writes a control character of an archive value escaped",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    std::filesystem::path const archive = "report_values.zip";
    std::filesystem::path const rewritten = "report_values_rewritten.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const rewrittenCleaner = ScopedFileRemoved { rewritten };
    auto stmt = SqlStatement {};
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkReport" ("k" VARCHAR(20) NOT NULL, "v" INT NULL))");
    stmt.Prepare(R"(INSERT INTO "BkReport" ("k", "v") VALUES (?, ?))");
    (void) stmt.Execute(std::string { "k\x1B[2J" }, 1);
    (void) stmt.Execute(std::string { "k\x1B[2J" }, 2);
    auto backup = RecordingProgressManager {};
    SqlBackup::Backup(archive, SqlConnection::DefaultConnectionString(), 1, backup);
    REQUIRE(backup.ErrorCount() == 0);

    // The archive claims "k" is the primary key although it holds the same key twice.
    RewriteArchiveMetadata(archive, rewritten, [](std::string const& text) {
        auto metadata = nlohmann::json::parse(text);
        for (auto& table: metadata["schema"])
            if (table["name"].get<std::string>() == "BkReport")
            {
                for (auto& column: table["columns"])
                    if (column["name"].get<std::string>() == "k")
                        column["is_primary_key"] = true;
                table["primary_keys"] = nlohmann::json::array({ "k" });
            }
        return metadata.dump();
    });

    auto restore = RecordingProgressManager {};
    auto const report = SqlBackup::Restore(rewritten, SqlConnection::DefaultConnectionString(), 1, restore);
    auto const& table = TableReportOf(report, "BkReport");
    REQUIRE(table.failedRowCount == 1);
    REQUIRE_FALSE(table.reasons.empty());
    for (auto const& reason: table.reasons)
    {
        INFO(reason.message);
        CHECK_FALSE(Lightweight::detail::HoldsControlCharacter(reason.message));
        for (auto const& key: reason.sampleKeys)
        {
            INFO(key);
            CHECK_FALSE(Lightweight::detail::HoldsControlCharacter(key));
        }
    }
    CHECK(std::ranges::any_of(table.reasons, [](SqlBackup::FailureReason const& reason) {
        return std::ranges::any_of(reason.sampleKeys, [](std::string const& key) { return key.contains(R"(\x1B)"); });
    }));
}

TEST_CASE_METHOD(SqlTestFixture, "SqlBackup: backup-diff compares only the entries restore reads as chunks", "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    std::filesystem::path const archive = "diff_chunk_names.zip";
    std::filesystem::path const rewritten = "diff_chunk_names_rewritten.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const rewrittenCleaner = ScopedFileRemoved { rewritten };
    BackupOneLargeRow(archive, 10);
    auto chunkName = std::string {};
    {
        auto const zip = Zip::ZipArchive::Open(archive);
        REQUIRE(zip.has_value());
        for (auto const& entry: zip->GetAllEntries())
            if (entry.name.starts_with("data/"))
                chunkName = entry.name;
    }
    // The same rows once more, under a name that restore does not read as a chunk.
    AddEntryCopy(archive, rewritten, chunkName, chunkName.substr(0, chunkName.rfind('/') + 1) + "extra.msgpack");

    auto const result = Tools::BackupDiff(archive, rewritten, /*ignoreTables=*/ {}, /*observer=*/nullptr);
    CHECK_FALSE(result.differenceFound);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "SqlBackup: a table whose column default is refused keeps its existing foreign key",
                 "[SqlBackup]")
{
    REQUIRES_ODBC_DRIVER();
    std::filesystem::path const archive = "refused_keeps_fk.zip";
    std::filesystem::path const rewritten = "refused_keeps_fk_rewritten.zip";
    auto const archiveCleaner = ScopedFileRemoved { archive };
    auto const rewrittenCleaner = ScopedFileRemoved { rewritten };
    auto stmt = SqlStatement {};
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkFkParent" ("id" INT NOT NULL PRIMARY KEY))");
    // Named as restore names the foreign keys it adds, which it drops before it recreates the tables.
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "BkFkChild" ("id" INT NOT NULL PRIMARY KEY, "pid" INT NULL, )"
                              R"("val" VARCHAR(20) NULL, )"
                              R"(CONSTRAINT "FK_BkFkChild_pid" FOREIGN KEY ("pid") REFERENCES "BkFkParent" ("id")))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "BkFkParent" ("id") VALUES (1))");
    (void) stmt.ExecuteDirect(R"(INSERT INTO "BkFkChild" ("id", "pid", "val") VALUES (1, 1, 'a'))");
    auto backup = RecordingProgressManager {};
    SqlBackup::Backup(archive, SqlConnection::DefaultConnectionString(), 1, backup);
    REQUIRE(backup.ErrorCount() == 0);

    RewriteArchiveMetadata(archive, rewritten, [](std::string const& text) {
        auto metadata = nlohmann::json::parse(text);
        for (auto& table: metadata["schema"])
            if (table["name"].get<std::string>() == "BkFkChild")
                for (auto& column: table["columns"])
                    if (column["name"].get<std::string>() == "val")
                        column["default_value"] = "lower('A')";
        return metadata.dump();
    });

    // The child alone, over the existing database: its default is refused, so nothing of it is touched.
    auto restore = RecordingProgressManager {};
    (void) SqlBackup::Restore(rewritten,
                              SqlConnection::DefaultConnectionString(),
                              1,
                              restore,
                              {},
                              "BkFkChild",
                              SqlBackup::RetrySettings {},
                              SqlBackup::RestoreSettings {});
    CHECK(restore.HasErrorContaining("The default of column 'val' is refused"));
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "BkFkChild")").value_or(0) == 1);
    auto const child =
        SqlSchema::ReadTable(stmt, SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = {}, .table = "BkFkChild" });
    REQUIRE(child.has_value());
    auto const foreignKeys = child.value_or(SqlSchema::Table {}).foreignKeys;
    CHECK(foreignKeys.size() == 1);
}
