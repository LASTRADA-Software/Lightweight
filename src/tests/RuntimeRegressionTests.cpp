// SPDX-License-Identifier: Apache-2.0

// Regression tests for the findings of the bug review (#732) about statistics, the connection pool, asynchronous
// transactions, the trace logger, the plugin loader and connection string keys. The number in a test's comment is the
// finding's.

#include "Async/AsyncTestUtils.hpp"
#include "UniqueTempPath.hpp"
#include "Utils.hpp"

#include <Lightweight/Async/AsyncSqlTransaction.hpp>
#include <Lightweight/Async/ManualExecutor.hpp>
#include <Lightweight/Async/ThreadPoolExecutor.hpp>
#include <Lightweight/DataMapper/Pool.hpp>
#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SqlConnectInfo.hpp>
#include <Lightweight/SqlLogger.hpp>
#include <Lightweight/SqlStatistics.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <clocale>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <PluginIngestion.hpp>

using namespace Lightweight;
using namespace Lightweight::Async;
using namespace std::chrono_literals;

// Finding 73
TEST_CASE("The percentile of the open bucket is the longest latency", "[SqlStatistics][regression]")
{
    SqlStatistics::Enable();
    auto& stats = SqlStatistics::Instance();
    stats.Reset();
    stats.RecordPoolAcquire(2h, true, true);
    CHECK(stats.Snapshot()[SqlStatisticsOperation::PoolAcquire].latency.PercentileMicroseconds(0.99) == 7'200'000'000ULL);
    stats.Reset();
}

// Finding 73
TEST_CASE_METHOD(SqlTestFixture, "A failed connect is no acquisition of the pool", "[SqlStatistics][regression]")
{
    SqlStatistics::Enable();
    auto& stats = SqlStatistics::Instance();
    auto pool = Pool<PoolConfig { .initialSize = 0, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }> {};
    stats.Reset();
    auto const good = SqlConnection::DefaultConnectInfo();
    auto const restore = Lightweight::detail::Finally([&] { SqlConnection::SetDefaultConnectInfo(good); });
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    SqlConnection::SetDefaultConnectInfo(SqlConnectionString { "DRIVER=NoSuchDriver;Database=x" });
#else
    SqlConnection::SetDefaultConnectInfo(SqliteConnectInfo { .database = "/no/such/directory/x.db" });
#endif
    {
        auto const quiet = ScopedSqlNullLogger {};
        CHECK_THROWS(pool.Acquire());
    }
    CHECK(stats.Snapshot().pool.acquired == stats.Snapshot().pool.released);
    stats.Reset();
}

// Finding 120
TEST_CASE_METHOD(SqlTestFixture, "A waited AcquireAsync gives its slot back once", "[Async][Pool][regression]")
{
    auto dbWorkers = ThreadPoolExecutor { 1 };
    auto appLoop = ManualExecutor {};
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }>();
    auto holder = std::optional { pool.Acquire() };
    auto secondWhileHeld = true;

    // Runs once the coroutine below waits for the connection.
    appLoop.Post([&holder] { holder.reset(); });
    RunPumped(
        [&]() -> Task<void> {
            auto dm = co_await pool.AcquireAsync(dbWorkers, appLoop);
            secondWhileHeld = pool.Acquire(0ms).has_value();
        },
        appLoop);
    CHECK_FALSE(secondWhileHeld);
    CHECK(pool.IdleCount() == 1);
}

// Finding 157
TEST_CASE_METHOD(SqlTestFixture, "An AsyncSqlTransaction can begin again after the database ended it", "[Async][regression]")
{
    auto dbWorkers = ThreadPoolExecutor { 1 };
    auto appLoop = ManualExecutor {};
    auto dm = DataMapper {};
    if (dm.Connection().ServerType() != SqlServerType::SQLITE)
        SKIP("INSERT OR ROLLBACK is SQLite's");
    auto stmt = SqlStatement { dm.Connection() };
    (void) stmt.ExecuteDirect(R"(CREATE TABLE "R" ("id" INTEGER PRIMARY KEY))");
    dm.Connection().EnableAsync(dbWorkers, appLoop);
    auto const quiet = ScopedSqlNullLogger {};
    auto begun = 0;
    RunPumped(
        [&]() -> Task<void> {
            auto tx = AsyncSqlTransaction { dm.Connection() };
            co_await tx.BeginAsync();
            ++begun;
            (void) stmt.ExecuteDirect(R"(INSERT INTO "R" VALUES (1))");
            CHECK_THROWS((void) stmt.ExecuteDirect(R"(INSERT OR ROLLBACK INTO "R" VALUES (1))"));
            try
            {
                co_await tx.RollbackAsync();
            }
            catch (std::exception const&)
            {
                CHECK_FALSE(dm.Connection().TransactionActive());
            }
            co_await tx.BeginAsync();
            ++begun;
            co_await tx.RollbackAsync();
        },
        appLoop);
    CHECK(begun == 2);
}

// Finding 156
TEST_CASE("The trace logger keeps nested statements apart", "[SqlLogger][regression]")
{
    auto& logger = SqlLogger::TraceLogger();
    auto captured = std::vector<std::string> {};
    logger.SetLoggingSink([&](std::string message) { captured.push_back(std::move(message)); });
    auto const restore = Lightweight::detail::Finally([&] { logger.SetLoggingSink({}); });

    logger.OnPrepare("SELECT 11 WHERE 1 = ?");
    logger.OnExecute("SELECT 11 WHERE 1 = ?");
    logger.OnBind("", "1");
    logger.OnFetchRow();
    logger.OnPrepare("SELECT 22 WHERE 2 = ?");
    logger.OnExecute("SELECT 22 WHERE 2 = ?");
    logger.OnBind("", "2");
    logger.OnFetchRow();
    logger.OnFetchEnd();

    auto const logged = [&](std::string_view text) {
        return std::ranges::any_of(captured, [&](std::string const& line) { return line.contains(text); });
    };
    CHECK(logged("SELECT 11 WHERE 1 = ? WITH [1]"));
    CHECK(logged("SELECT 22 WHERE 2 = ? WITH [2]"));
}

// Finding 77
TEST_CASE("A plugin found under two names is ingested once", "[PluginIngestion][regression]")
{
    auto const directory = UniqueTempPath("plugin-twice");
    std::filesystem::create_directories(directory);
    auto const cleanup = Lightweight::detail::Finally([&] {
        auto ec = std::error_code {};
        std::filesystem::remove_all(directory, ec);
    });
#if defined(_WIN32)
    auto const extension = std::string { ".dll" };
#elif defined(__APPLE__)
    auto const extension = std::string { ".dylib" };
#else
    auto const extension = std::string { ".so" };
#endif
    std::ofstream { directory / ("OnePlugin" + extension) } << "x";
    std::ofstream { directory / ("TwoPlugin" + extension) } << "x";

    auto const library = 1;
    auto central = SqlMigration::MigrationManager {};
    auto plugin = SqlMigration::MigrationManager {};
    auto const loader = [&](std::filesystem::path const& path) -> std::optional<Tools::LoadedPlugin> {
        auto loaded = Tools::LoadedPlugin {};
        loaded.path = path;
        loaded.handle = std::make_shared<int>(0);
        loaded.nativeHandle = &library;
        loaded.pluginManager = &plugin;
        return loaded;
    };
    auto const directories = std::vector { directory };
    auto options = Tools::PluginIngestOptions {};
    options.throwOnLoadError = false;
    CHECK(Tools::IngestPlugins(directories, loader, central, options).size() == 1);
}

// Finding 160
TEST_CASE("Connection string keys do not depend on the locale", "[SqlConnectInfo][regression]")
{
    auto const* const current = std::setlocale(LC_CTYPE, nullptr);
    auto const previous = std::string { current != nullptr ? current : "C" };
    if (std::setlocale(LC_CTYPE, "tr_TR.UTF-8") == nullptr)
        SKIP("this system has no Turkish locale");
    auto const restore = Lightweight::detail::Finally([&] { std::setlocale(LC_CTYPE, previous.c_str()); });
    auto const attributes = ParseConnectionString(SqlConnectionString { "Driver=x;Uid=u;Timeout=3" });
    CHECK(attributes.contains("DRIVER"));
    CHECK(attributes.contains("UID"));
    CHECK(attributes.contains("TIMEOUT"));
}
