// SPDX-License-Identifier: Apache-2.0

// Regression test for https://github.com/LASTRADA-Software/Lightweight/issues/649.
//
// A process that applies migrations and then returns from main() must exit cleanly. The
// MigrationManager singleton is constructed during static initialisation (by the migration below),
// owns a DataMapper, and so closes SQL statements and a connection during static destruction, after
// main() returned. Those destructors report to the SQL logger, which must therefore still be alive.
//
// The test passes iff this process exits with status 0; it aborted with "pure virtual method called"
// before the fix.
//
// The argument is an ODBC connection string, or `sqlite3:<path>` for a database file opened by the native SQLite3
// driver (the form a build without ODBC is tested with).

#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlMigration.hpp>
#include <Lightweight/SqlQuery/Migrate.hpp>

#include <cstdlib>
#include <exception>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include <NoErrorDialogs.hpp>

using namespace Lightweight;

namespace
{

/// The connect info the test's argument names.
/// @param argument `sqlite3:<path>` for a database file opened by the native SQLite3 driver; otherwise an ODBC
///                 connection string.
/// @return The connect info.
/// @throws std::invalid_argument for an ODBC connection string in a build without ODBC.
SqlConnectInfo ParseConnectArgument(std::string_view argument)
{
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    if (constexpr auto prefix = std::string_view { "sqlite3:" }; argument.starts_with(prefix))
        return SqliteConnectInfo { .database = std::string { argument.substr(prefix.size()) } };
#endif
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    return SqlConnectionString { std::string { argument } };
#else
    throw std::invalid_argument { "an ODBC connection string needs a build with ODBC" };
#endif
}

} // namespace

LIGHTWEIGHT_SQL_MIGRATION(20260101000000, "Create migration_exit_table")
{
    plan.CreateTable("migration_exit_table").PrimaryKey("id", SqlColumnTypeDefinitions::Integer());
}

int main(int argc, char const* argv[])
{
    Lightweight::Tools::DisableErrorDialogs();

    auto const args = std::span(argv, static_cast<std::size_t>(argc));
    if (args.size() != 2)
    {
        std::println(stderr, "Usage: {} <ODBC connection string | sqlite3:<path>>", args[0]);
        return EXIT_FAILURE;
    }

    try
    {
        SqlConnection::SetDefaultConnectInfo(ParseConnectArgument(args[1]));

        auto& manager = SqlMigration::MigrationManager::GetInstance();
        manager.CreateMigrationHistory();
        manager.ApplyPendingMigrations();

        // A rerun applies nothing, but CreateMigrationHistory() has still opened the manager's DataMapper.
        // Deliberately no CloseDataMapper(): the manager's DataMapper is torn down after main().
    }
    catch (std::exception const& ex)
    {
        std::println(stderr, "Migration failed: {}", ex.what());
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
