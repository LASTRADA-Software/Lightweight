// SPDX-License-Identifier: Apache-2.0

// What the regression tests of backup and restore share.

#pragma once

#include "../UniqueTempPath.hpp"
#include "../Utils.hpp"
#include "TestHelpers.hpp"

#include <Lightweight/SqlBackup.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

namespace Lightweight::SqlBackup::Tests
{

/// A database whose tables a test makes with SQL of its own, and one archive.
class BackupRegressionFixture: public SqlTestFixture
{
  public:
    BackupRegressionFixture():
        _archive { UniqueTempPath("backup-regression", ".zip") },
        _cleanup { _archive }
    {
    }

    [[nodiscard]] static SqlServerType Server()
    {
        return SqlConnection {}.ServerType();
    }

    /// Whether the tests run on @p server.
    [[nodiscard]] static bool Runs(SqlServerType server)
    {
        return Server() == server;
    }

    static void Execute(std::vector<std::string> const& statements)
    {
        auto stmt = SqlStatement {};
        for (auto const& sql: statements)
            (void) stmt.ExecuteDirect(sql);
    }

    template <typename T = int64_t>
    [[nodiscard]] static T Scalar(std::string_view sql)
    {
        return SqlStatement {}.ExecuteDirectScalar<T>(sql).value_or(T {});
    }

    /// Backs up into the archive and returns the errors it reported.
    [[nodiscard]] std::vector<std::string> Backup(std::string const& filter = "*", unsigned jobs = 1) const
    {
        auto progress = RecordingProgressManager {};
        SqlBackup::Backup(_archive, SqlConnection::DefaultConnectionString(), jobs, progress, {}, filter);
        return Errors(progress);
    }

    /// Restores the archive and returns the errors it reported.
    [[nodiscard]] std::vector<std::string> Restore(std::string const& filter = "*") const
    {
        auto progress = RecordingProgressManager {};
        (void) SqlBackup::Restore(_archive, SqlConnection::DefaultConnectionString(), 1, progress, {}, filter);
        return Errors(progress);
    }

    /// Backs up into the archive, which must succeed.
    /// @return The warnings it reported, one per line.
    [[nodiscard]] std::string BackupWarnings(std::string const& filter = "*") const
    {
        auto progress = RecordingProgressManager {};
        SqlBackup::Backup(_archive, SqlConnection::DefaultConnectionString(), 1, progress, {}, filter);
        CHECK(Errors(progress).empty());
        return Warnings(progress);
    }

    /// Restores the archive, which must succeed.
    /// @return The warnings it reported, one per line.
    [[nodiscard]] std::string RestoreWarnings() const
    {
        auto progress = RecordingProgressManager {};
        (void) SqlBackup::Restore(_archive, SqlConnection::DefaultConnectionString(), 1, progress);
        CHECK(Errors(progress).empty());
        return Warnings(progress);
    }

    /// Backs up everything and restores it over the original tables; both must succeed.
    void RoundTrip() const
    {
        auto const backupErrors = Backup();
        CAPTURE(backupErrors);
        CHECK(backupErrors.empty());
        auto const restoreErrors = Restore();
        CAPTURE(restoreErrors);
        CHECK(restoreErrors.empty());
    }

    [[nodiscard]] static SqlSchema::Table Read(std::string_view name)
    {
        auto stmt = SqlStatement {};
        auto const tables = SqlSchema::ReadAllTables(stmt, stmt.Connection().DatabaseName(), "");
        auto const found = std::ranges::find(tables, name, &SqlSchema::Table::name);
        REQUIRE(found != tables.end());
        return *found;
    }

    /// @return The archive the test writes.
    [[nodiscard]] std::filesystem::path const& Archive() const noexcept
    {
        return _archive;
    }

  private:
    [[nodiscard]] static std::string Warnings(RecordingProgressManager const& progress)
    {
        auto warnings = std::string {};
        for (auto const& [state, message]: std::views::zip(progress.states, progress.messages))
            if (state == SqlBackup::Progress::State::Warning)
                warnings += message + '\n';
        return warnings;
    }

    [[nodiscard]] static std::vector<std::string> Errors(RecordingProgressManager const& progress)
    {
        auto errors = std::vector<std::string> {};
        for (auto const& [state, message]: std::views::zip(progress.states, progress.messages))
            if (state == SqlBackup::Progress::State::Error)
                errors.push_back(message);
        return errors;
    }

    std::filesystem::path _archive;
    ScopedFileRemoved _cleanup;
};

} // namespace Lightweight::SqlBackup::Tests

#define ONLY_ON(server) \
    if (!Runs(server))  \
    SKIP("this finding is about another database system")
