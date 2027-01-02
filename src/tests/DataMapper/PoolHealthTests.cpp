// SPDX-License-Identifier: Apache-2.0

#include "../Utils.hpp"

#include <Lightweight/DataMapper/Pool.hpp>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <ranges>
#include <string>
#include <thread>
#include <vector>

using namespace Lightweight;
using namespace std::chrono_literals;

namespace
{

/// A clock the test drives by hand, so the pool's time-based retirement is exercised deterministically
/// rather than by sleeping for the length of the configured bound.
///
/// Seeded from the real clock so that entries created before the pool's clock is overridden (the
/// pre-created ones, made in the constructor) still carry sensible timestamps.
class FakeClock
{
  public:
    [[nodiscard]] std::chrono::steady_clock::time_point Now() const noexcept
    {
        return _now;
    }

    void Advance(std::chrono::milliseconds delta) noexcept
    {
        _now += delta;
    }

  private:
    std::chrono::steady_clock::time_point _now { std::chrono::steady_clock::now() };
};

// A pool of exactly one connection, so the second acquirer is guaranteed to find it exhausted.
constexpr auto SingleSlotWaitConfig = PoolConfig {
    .initialSize = 0,
    .maxSize = 1,
    .growthStrategy = GrowthStrategy::BoundedWait,
};

// Time-bounded, but with no clock injected: the pool must fall back to the real steady_clock. The
// lifetime is far longer than the test runs, so nothing is retired and the assertions stay
// deterministic despite the real clock.
constexpr auto RealClockLifetimeConfig = PoolConfig {
    .initialSize = 1,
    .maxSize = 2,
    .growthStrategy = GrowthStrategy::BoundedOverflow,
    .maxLifetimeMs = 60'000,
};

// UnboundedGrow keeps every returned connection, which makes it the strategy where a lifetime bound
// is the *only* thing that can retire one.
constexpr auto UnboundedLifetimeConfig = PoolConfig {
    .initialSize = 1,
    .maxSize = 0,
    .growthStrategy = GrowthStrategy::UnboundedGrow,
    .maxLifetimeMs = 100,
};

} // namespace

// ================================================================================================
// Acquire timeout
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "Pool: Acquire with timeout reports Timeout on an exhausted pool", "[Pool]")
{
    auto pool = Pool<SingleSlotWaitConfig> {};
    auto const held = pool.Acquire(); // occupies the pool's only slot

    auto const start = std::chrono::steady_clock::now();
    auto second = pool.Acquire(50ms);
    auto const elapsed = std::chrono::steady_clock::now() - start;

    REQUIRE_FALSE(second.has_value());
    CHECK(second.error() == PoolError::Timeout);
    // Slack against clock granularity and an early wake-up: the point is that it genuinely waited
    // rather than failing instantly, not that the wait was accurate to the millisecond.
    CHECK(elapsed >= 40ms);
    // The timed-out acquirer must de-register itself, or the pool would later hand a connection to a
    // waiter that no longer exists.
    CHECK(pool.WaiterCount() == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: a timed-out acquirer leaves no ghost waiter behind", "[Pool]")
{
    auto pool = Pool<SingleSlotWaitConfig> {};
    {
        auto const held = pool.Acquire();
        REQUIRE_FALSE(pool.Acquire(20ms).has_value());
        REQUIRE(pool.WaiterCount() == 0);
    } // held is returned here

    // With the abandoned waiter properly removed, the returned connection goes idle rather than being
    // handed off into a dead node (which would lose it, leaving the pool permanently short).
    CHECK(pool.IdleCount() == 1);
    CHECK(pool.Acquire(0ms).has_value());
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: Acquire with timeout succeeds once a connection is returned", "[Pool]")
{
    auto pool = Pool<SingleSlotWaitConfig> {};
    auto held = std::optional { pool.Acquire() };

    auto releaser = std::jthread { [&held] {
        std::this_thread::sleep_for(20ms);
        held.reset(); // returns the connection to the pool
    } };

    auto acquired = pool.Acquire(10s);
    releaser.join();

    CHECK(acquired.has_value());
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: Acquire with timeout never fails for the non-waiting strategies", "[Pool]")
{
    constexpr auto Config = PoolConfig {
        .initialSize = 0,
        .maxSize = 1,
        .growthStrategy = GrowthStrategy::BoundedOverflow,
    };
    auto pool = Pool<Config> {};

    auto const held = pool.Acquire();
    // Past maxSize, but this strategy creates rather than waits, so even a zero timeout succeeds.
    auto overflow = pool.Acquire(0ms);
    CHECK(overflow.has_value());
}

// ================================================================================================
// Validation on borrow
//
// A connection closed via SqlConnection::Close() reports IsAlive() == false, which is what the pool's
// borrow-time check keys on. Closing one before it goes idle therefore reproduces exactly what a
// firewall or a server restart leaves behind, without needing either.
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "Pool: a dead connection is replaced when validation is enabled", "[Pool]")
{
    constexpr auto Config = PoolConfig {
        .initialSize = 0,
        .maxSize = 4,
        .growthStrategy = GrowthStrategy::BoundedOverflow,
        .validateOnBorrow = ValidateOnBorrow::Yes,
    };
    auto pool = Pool<Config> {};

    {
        auto held = pool.Acquire();
        held->Connection().Close();
        REQUIRE_FALSE(held->Connection().IsAlive());
    } // the dead connection is idled here
    REQUIRE(pool.IdleCount() == 1);

    auto const acquired = pool.Acquire();
    CHECK(acquired->Connection().IsAlive());
    // The dead one was retired rather than parked back in the idle set.
    CHECK(pool.IdleCount() == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: a dead connection is handed out when validation is disabled", "[Pool]")
{
    constexpr auto Config = PoolConfig {
        .initialSize = 0,
        .maxSize = 4,
        .growthStrategy = GrowthStrategy::BoundedOverflow,
        .validateOnBorrow = ValidateOnBorrow::No,
    };
    auto pool = Pool<Config> {};

    {
        auto held = pool.Acquire();
        held->Connection().Close();
    }
    REQUIRE(pool.IdleCount() == 1);

    // Establishes the baseline the other tests rely on: without a check of some kind, the pool really
    // does hand the broken connection straight back to the next caller.
    auto const acquired = pool.Acquire();
    CHECK_FALSE(acquired->Connection().IsAlive());
}

// ================================================================================================
// Idle-time and lifetime bounds
//
// Validation is switched off in these tests so that retirement can only be attributed to the time
// bound under test: the pooled connection is deliberately dead, so a live connection coming back out
// proves the bound retired it and the pool built a replacement.
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "Pool: maxIdleTime retires a connection that sat idle too long", "[Pool]")
{
    constexpr auto Config = PoolConfig {
        .initialSize = 0,
        .maxSize = 4,
        .growthStrategy = GrowthStrategy::BoundedOverflow,
        .validateOnBorrow = ValidateOnBorrow::No,
        .maxIdleTimeMs = 1000,
    };
    auto pool = Pool<Config> {};
    auto clock = FakeClock {};
    pool.SetClock([&clock] { return clock.Now(); });

    {
        auto held = pool.Acquire();
        held->Connection().Close();
    }
    REQUIRE(pool.IdleCount() == 1);

    {
        // Still within the bound: the same (dead) connection comes back.
        clock.Advance(500ms);
        auto const acquired = pool.Acquire();
        CHECK_FALSE(acquired->Connection().IsAlive());
    }

    clock.Advance(1500ms);
    auto const acquired = pool.Acquire();
    CHECK(acquired->Connection().IsAlive()); // retired past the bound, replaced with a fresh connection
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: maxLifetime retires a connection on its way back to the pool", "[Pool]")
{
    constexpr auto Config = PoolConfig {
        .initialSize = 0,
        .maxSize = 4,
        .growthStrategy = GrowthStrategy::BoundedOverflow,
        .validateOnBorrow = ValidateOnBorrow::No,
        .maxLifetimeMs = 1000,
    };
    auto pool = Pool<Config> {};
    auto clock = FakeClock {};
    pool.SetClock([&clock] { return clock.Now(); });

    {
        auto held = pool.Acquire();
        clock.Advance(1500ms); // ages past the lifetime bound while checked out
    }

    // Retired on return rather than idled, so the connection is released as soon as it is unwanted
    // instead of lingering until the next acquire.
    CHECK(pool.IdleCount() == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: maxLifetime measures total age, not time since last use", "[Pool]")
{
    constexpr auto Config = PoolConfig {
        .initialSize = 0,
        .maxSize = 4,
        .growthStrategy = GrowthStrategy::BoundedOverflow,
        .validateOnBorrow = ValidateOnBorrow::No,
        .maxLifetimeMs = 1000,
    };
    auto pool = Pool<Config> {};
    auto clock = FakeClock {};
    pool.SetClock([&clock] { return clock.Now(); });

    // Churn the connection repeatedly, each time well inside the bound. Were the age reset on every
    // return, this connection would live forever.
    {
        auto held = pool.Acquire();
        held->Connection().Close();
    }
    for ([[maybe_unused]] auto const _: std::views::iota(0, 3))
    {
        clock.Advance(300ms);
        auto const held = pool.Acquire();
        CHECK_FALSE(held->Connection().IsAlive()); // same connection each time: still within its lifetime
    }

    clock.Advance(300ms); // cumulative age now exceeds 1000ms
    auto const acquired = pool.Acquire();
    CHECK(acquired->Connection().IsAlive());
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: BoundedWait releases capacity when it retires a connection", "[Pool]")
{
    constexpr auto Config = PoolConfig {
        .initialSize = 0,
        .maxSize = 1,
        .growthStrategy = GrowthStrategy::BoundedWait,
        .validateOnBorrow = ValidateOnBorrow::No,
        .maxLifetimeMs = 1000,
    };
    auto pool = Pool<Config> {};
    auto clock = FakeClock {};
    pool.SetClock([&clock] { return clock.Now(); });

    {
        auto held = pool.Acquire();
        clock.Advance(1500ms);
    } // retired instead of idled

    REQUIRE(pool.IdleCount() == 0);
    // The retired connection must still have given its slot back, or this bounded pool would be
    // permanently exhausted with nothing to hand out.
    CHECK(pool.Acquire(0ms).has_value());
}

// ================================================================================================
// Clock selection
// ================================================================================================

TEST_CASE_METHOD(SqlTestFixture, "Pool: a time-bounded pool with no injected clock uses the real clock", "[Pool]")
{
    // Every other time-based test drives an injected clock, which leaves the production branch — the
    // one every real deployment takes — untaken. Here the pool must stamp its entries from
    // steady_clock::now() and keep working.
    auto pool = Pool<RealClockLifetimeConfig> {};

    {
        auto const held = pool.Acquire();
        CHECK(held->Connection().IsAlive());
        CHECK(pool.IdleCount() == 0);
    }

    // Well inside the 60s lifetime, so the connection comes back rather than being retired.
    CHECK(pool.IdleCount() == 1);

    {
        auto const reacquired = pool.Acquire();
        CHECK(reacquired->Connection().IsAlive());
    }
    CHECK(pool.IdleCount() == 1);
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: UnboundedGrow retires a connection that outlived its lifetime", "[Pool]")
{
    auto pool = Pool<UnboundedLifetimeConfig> {};
    auto clock = FakeClock {};
    pool.SetClock([&clock] { return clock.Now(); });

    {
        auto const held = pool.Acquire();
        REQUIRE(pool.IdleCount() == 0);
        // Age the connection past its bound while it is checked out, so the decision is taken on the
        // way back in — UnboundedGrow otherwise keeps every returned connection unconditionally.
        clock.Advance(200ms);
    }

    // Retired on return, outside the lock, rather than idled: an expired connection must never be
    // handed to the next caller.
    CHECK(pool.IdleCount() == 0);

    // ... and the pool still works, creating a fresh connection for the next acquirer.
    auto const fresh = pool.Acquire();
    CHECK(fresh->Connection().IsAlive());
}

// ================================================================================================
// Default connection string changes
//
// Re-setting the default to its own current value advances the generation without switching the
// database, so these tests exercise the retirement logic on every backend and leave nothing to restore.
// ================================================================================================

namespace
{

constexpr auto OverflowOfOneConfig = PoolConfig {
    .initialSize = 1,
    .maxSize = 1,
    .growthStrategy = GrowthStrategy::BoundedOverflow,
};

constexpr auto UnboundedEmptyConfig = PoolConfig {
    .initialSize = 0,
    .maxSize = 0,
    .growthStrategy = GrowthStrategy::UnboundedGrow,
};

} // namespace

TEST_CASE("SqlConnection: every default-connection-string change advances the generation", "[Pool][SqlConnection]")
{
    auto const before = SqlConnection::DefaultConnectInfoGeneration();
    SqlConnection::SetDefaultConnectInfo(SqlConnection::DefaultConnectInfo());
    CHECK(SqlConnection::DefaultConnectInfoGeneration() != before);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Pool: an idle connection made before the default connection string changed is not reused",
                 "[Pool]")
{
    auto pool = Pool<OverflowOfOneConfig> {};
    auto const firstId = pool.Acquire()->Connection().ConnectionId(); // returned straight away

    SqlConnection::SetDefaultConnectInfo(SqlConnection::DefaultConnectInfo());
    auto const second = pool.Acquire();
    CHECK(second->Connection().ConnectionId() != firstId);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Pool: a connection returned after the default connection string changed is retired",
                 "[Pool]")
{
    auto pool = Pool<UnboundedEmptyConfig> {};
    {
        auto const held = pool.Acquire();
        SqlConnection::SetDefaultConnectInfo(SqlConnection::DefaultConnectInfo());
    }
    CHECK(pool.IdleCount() == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: a BoundedWait waiter is not handed a connection to the old default", "[Pool]")
{
    auto pool = Pool<SingleSlotWaitConfig> {};
    auto held = std::optional { pool.Acquire() };
    auto const heldId = (*held)->Connection().ConnectionId();

    auto waiterId = std::uint64_t {};
    auto waiter = std::thread { [&] { waiterId = pool.Acquire()->Connection().ConnectionId(); } };
    while (pool.WaiterCount() == 0)
        std::this_thread::yield();

    SqlConnection::SetDefaultConnectInfo(SqlConnection::DefaultConnectInfo());
    held.reset(); // stale on return: retired, and its slot is handed to the waiter bare
    waiter.join();

    CHECK(waiterId != 0);
    CHECK(waiterId != heldId);
    // The waiter's fresh connection is current, so it came back to the idle set: no capacity leaked.
    CHECK(pool.IdleCount() == 1);
    CHECK(pool.Acquire(0ms).has_value());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Pool: a BoundedWait waiter that fails to connect for its handed-over slot gives the slot back",
                 "[Pool]")
{
    auto pool = Pool<SingleSlotWaitConfig> {};
    auto held = std::optional { pool.Acquire() };

    auto waiterFailed = std::atomic_bool { false };
    auto waiter = std::thread { [&] {
        try
        {
            std::ignore = pool.Acquire();
        }
        catch (SqlException const&)
        {
            waiterFailed = true;
        }
    } };
    while (pool.WaiterCount() == 0)
        std::this_thread::yield();

    // The returned connection is stale, so the waiter is handed the bare slot and has to connect -
    // to a default nothing can connect to.
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    SqlConnection::SetDefaultConnectInfo(UnconnectableConnectInfo());
    held.reset();
    waiter.join();
    restoreDefault.Restore();

    CHECK(waiterFailed);
    // The failed connect released the slot rather than leaking the pool's only one.
    CHECK(pool.Acquire(0ms).has_value());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Pool: a BoundedWait connection returned stale with nobody waiting frees its slot",
                 "[Pool]")
{
    auto pool = Pool<SingleSlotWaitConfig> {};
    {
        auto const held = pool.Acquire();
        SqlConnection::SetDefaultConnectInfo(SqlConnection::DefaultConnectInfo());
    }
    CHECK(pool.IdleCount() == 0);
    CHECK(pool.Acquire(0ms).has_value());
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: follows the default connect info to a different database", "[Pool]")
{
    auto const otherFile = ScopedDatabaseFile { "pool-generation-other.db" }; // before the pool: removed after it
    auto const other = DefaultConnectInfoOnDatabase(otherFile.Path());
    if (!other.has_value())
    {
        SKIP("needs a second, independent database; trivially a second SQLite file");
        return;
    }

    {
        auto otherConnection = SqlConnection { other };
        auto stmt = SqlStatement { otherConnection };
        (void) stmt.ExecuteDirect(R"(CREATE TABLE "OnlyInOther" ("Id" INTEGER))");
    }

    auto pool = Pool<OverflowOfOneConfig> {}; // its idle connection points at the test database
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    SqlConnection::SetDefaultConnectInfo(*other);

    auto const pooled = pool.Acquire();
    auto stmt = SqlStatement { pooled->Connection() };
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "OnlyInOther")").value_or(-1) == 0);
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
TEST_CASE("SqlConnection: the default connection string can be replaced while other threads read it",
          "[Pool][SqlConnection]")
{
    // The connect info, not its connection string: a native default has no ODBC string to restore it from.
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    auto const first = SqlConnectionString { "DRIVER=A;Database=first" };
    auto const second = SqlConnectionString { "DRIVER=B;Database=second-with-a-longer-value-to-force-reallocation" };
    SqlConnection::SetDefaultConnectionString(first);

    auto stop = std::atomic<bool> { false };
    auto torn = std::atomic<int> { 0 };
    auto readers = std::vector<std::thread> {};
    for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
        readers.emplace_back([&] {
            while (!stop.load())
            {
                auto const& value = SqlConnection::DefaultConnectionString().value;
                if (value != first.value && value != second.value)
                    ++torn;
            }
        });
    for (auto const i: std::views::iota(0, 2'000))
        SqlConnection::SetDefaultConnectionString(i % 2 == 0 ? second : first);
    stop = true;
    for (auto& reader: readers)
        reader.join();

    CHECK(torn == 0);
}
#endif

// The same with native connect infos, so a build without ODBC has a concurrency test of the default's snapshot too.
TEST_CASE("SqlConnection: the default connect info can be replaced while other threads read it", "[Pool][SqlConnection]")
{
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    auto const first = SqliteConnectInfo { .database = "first.db" };
    auto const second = SqliteConnectInfo { .database = "second-with-a-longer-value-to-force-reallocation.db" };
    SqlConnection::SetDefaultConnectInfo(first);

    auto stop = std::atomic<bool> { false };
    auto torn = std::atomic<int> { 0 };
    auto readers = std::vector<std::thread> {};
    for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
        readers.emplace_back([&] {
            while (!stop.load())
            {
                auto const* const value = std::get_if<SqliteConnectInfo>(&SqlConnection::DefaultConnectInfo());
                if (value == nullptr || (*value != first && *value != second))
                    ++torn;
            }
        });
    for (auto const i: std::views::iota(0, 2'000))
        SqlConnection::SetDefaultConnectInfo(i % 2 == 0 ? second : first);
    stop = true;
    for (auto& reader: readers)
        reader.join();

    CHECK(torn == 0);
}

// ================================================================================================
// Transaction state on return (#583)
//
// A connection handed back with a transaction still open used to be idled as it was, so the next,
// unrelated caller silently ran inside it - and on SQLite could stall on the lock it held.
// ================================================================================================

namespace
{

/// Leaves a transaction open on a pooled connection, returns it, and checks what the next caller of
/// the same connection gets.
template <PoolConfig Config>
void CheckReturnRollsBackAnOpenTransaction()
{
    auto pool = Pool<Config> {};

    auto firstId = std::uint64_t {};
    {
        auto held = pool.Acquire();
        firstId = held->Connection().ConnectionId();
        auto stmt = SqlStatement { held->Connection() };
        (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "PoolTx")"); // left behind by a previous section
        stmt.MigrateDirect([](auto& migration) {
            migration.CreateTable("PoolTx").RequiredColumn("id", SqlColumnTypeDefinitions::Integer {});
        });

        // SqlTransactionMode::NONE ends the transaction object without ending the transaction: the
        // shape of a caller whose cleanup path was skipped.
        auto transaction = SqlTransaction { held->Connection(), SqlTransactionMode::NONE };
        (void) stmt.ExecuteDirect(R"(INSERT INTO "PoolTx" ("id") VALUES (1))");
        REQUIRE(held->Connection().TransactionActive());
    }

    auto const next = pool.Acquire();
    REQUIRE(next->Connection().ConnectionId() == firstId); // the same connection, not a fresh one
    CHECK_FALSE(next->Connection().TransactionActive());

    // The abandoned work was rolled back, not committed on the next caller's behalf.
    auto stmt = SqlStatement { next->Connection() };
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "PoolTx")").value_or(-1) == 0);
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "Pool: a returned connection's open transaction is rolled back", "[Pool],[PoolTransaction]")
{
    SECTION("UnboundedGrow")
    {
        CheckReturnRollsBackAnOpenTransaction<PoolConfig {
            .initialSize = 0, .maxSize = 1, .growthStrategy = GrowthStrategy::UnboundedGrow }>();
    }
    SECTION("BoundedOverflow")
    {
        CheckReturnRollsBackAnOpenTransaction<PoolConfig {
            .initialSize = 0, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedOverflow }>();
    }
    SECTION("BoundedWait")
    {
        CheckReturnRollsBackAnOpenTransaction<SingleSlotWaitConfig>();
    }
}

// Finding 8 of #743
TEST_CASE_METHOD(SqlTestFixture, "Pool: a returned connection gets its read settings back", "[Pool]")
{
    auto pool = Pool<SingleSlotWaitConfig> {};
    auto firstId = std::uint64_t {};
    auto prefetchDepth = std::size_t {};
    auto cacheCapacity = std::size_t {};
    {
        auto held = pool.Acquire();
        auto& connection = held->Connection();
        firstId = connection.ConnectionId();
        prefetchDepth = connection.DefaultPrefetchDepth();
        cacheCapacity = connection.PreparedStatementCacheCapacity();
        connection.SetDefaultPrefetchDepth(prefetchDepth + 7);
        connection.SetPreparedStatementCacheCapacity(cacheCapacity + 3);
    }
    auto const next = pool.Acquire();
    REQUIRE(next->Connection().ConnectionId() == firstId);
    CHECK(next->Connection().DefaultPrefetchDepth() == prefetchDepth);
    CHECK(next->Connection().PreparedStatementCacheCapacity() == cacheCapacity);
}

// Native only: the native driver sees a raw BEGIN (ODBC does not, see Pool.hpp).
TEST_CASE_METHOD(SqlTestFixture,
                 "Pool: a native connection returned inside a raw BEGIN is rolled back",
                 "[Pool],[PoolTransaction]")
{
    if (SqlConnection {}.DriverId() != SqlDriverId::Sqlite3)
        SKIP("a raw BEGIN is visible to the native driver only");
    auto pool = Pool<SingleSlotWaitConfig> {};
    auto firstId = std::uint64_t {};
    {
        auto held = pool.Acquire();
        firstId = held->Connection().ConnectionId();
        auto stmt = SqlStatement { held->Connection() };
        (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "PoolRawTx")");
        (void) stmt.ExecuteDirect(R"(CREATE TABLE "PoolRawTx"("id" INTEGER))");
        (void) stmt.ExecuteDirect("BEGIN");
        (void) stmt.ExecuteDirect(R"(INSERT INTO "PoolRawTx" VALUES (1))");
        REQUIRE(held->Connection().TransactionActive());
    }
    auto next = pool.Acquire(10s); // timed: a slot leaked on return fails here instead of waiting for ever
    REQUIRE(next.has_value());
    auto& connection = next.value()->Connection();
    REQUIRE(connection.ConnectionId() == firstId); // rolled back, not retired for a fresh connection
    CHECK_FALSE(connection.TransactionActive());
    auto stmt = SqlStatement { connection };
    CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "PoolRawTx")").value_or(-1) == 0);
}

// The ODBC counterpart of the native test above: ODBC does not see a raw BEGIN (see Pool.hpp), so the pool does not end
// it, and the next caller of that connection finds the transaction still open - its writes visible, its rollback and
// commit still owed. Measured on Windows; elsewhere a different outcome is reported, not failed.
TEST_CASE_METHOD(SqlTestFixture, "ODBC SQLite: a raw BEGIN stays open when a mapper returns to the pool", "[Pool]")
{
    auto const connection = SqlConnection {};
    if (connection.DriverId() != SqlDriverId::Odbc || connection.ServerType() != SqlServerType::SQLITE)
        SKIP("a raw BEGIN is invisible to the ODBC driver only, and this is the SQLite pin");
    auto pool = Pool<SingleSlotWaitConfig> {};
    // The pool never ends the raw transaction: end it, and drop the table, on every way out of this test, so no test after
    // this one meets them. Nothing here may throw: a build of the SQLite ODBC driver that ended the transaction already
    // must leave the WARN of the pin below, not an exception.
    auto const cleanUp = ::Lightweight::detail::Finally([&pool] {
        (void) OutcomeOf([&pool] {
            auto lease = pool.Acquire(10s);
            if (!lease.has_value())
                return;
            auto stmt = SqlStatement { lease.value()->Connection() };
            (void) OutcomeOf([&stmt] { (void) stmt.ExecuteDirect("ROLLBACK"); });
            (void) OutcomeOf([&stmt] { (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "PoolRawTxOdbc")"); });
        });
    });
    auto firstId = std::uint64_t {};
    {
        auto held = pool.Acquire();
        firstId = held->Connection().ConnectionId();
        auto stmt = SqlStatement { held->Connection() };
        (void) stmt.ExecuteDirect(R"(DROP TABLE IF EXISTS "PoolRawTxOdbc")");
        (void) stmt.ExecuteDirect(R"(CREATE TABLE "PoolRawTxOdbc"("id" INTEGER))");
        (void) stmt.ExecuteDirect("BEGIN");
        (void) stmt.ExecuteDirect(R"(INSERT INTO "PoolRawTxOdbc" VALUES (1))");
        CHECK_FALSE(held->Connection().TransactionActive()); // ODBC does not know of it
    }
    auto next = pool.Acquire(10s); // timed: a slot leaked on return fails here instead of waiting for ever
    REQUIRE(next.has_value());
    auto& pooled = next.value()->Connection();
    auto stmt = SqlStatement { pooled };
    auto const rows = stmt.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "PoolRawTxOdbc")").value_or(-1);
    CheckWindowsMeasuredOdbcOutcome("the connection after a raw BEGIN was returned",
                                    std::format("same connection {}, transaction active {}, rows {}",
                                                pooled.ConnectionId() == firstId,
                                                pooled.TransactionActive(),
                                                rows),
                                    "same connection true, transaction active false, rows 1");
} // next goes back to the pool before cleanUp runs

TEST_CASE_METHOD(SqlTestFixture, "Pool: validate-on-borrow keeps a live connection", "[Pool]")
{
    auto pool = Pool<PoolConfig { .initialSize = 1,
                                  .maxSize = 1,
                                  .growthStrategy = GrowthStrategy::BoundedWait,
                                  .validateOnBorrow = ValidateOnBorrow::Yes }> {};
    auto firstId = std::uint64_t {};
    {
        auto const held = pool.Acquire();
        firstId = held->Connection().ConnectionId();
        CHECK(held->Connection().IsAlive());
    }
    auto const next = pool.Acquire(10s); // timed: a slot the validation leaked fails here, not waits for ever
    REQUIRE(next.has_value());
    CHECK(next.value()->Connection().ConnectionId() == firstId); // reused, not discarded as dead
}

// A connection closed while borrowed is not alive when the pool checks it on borrow: the pool discards it and builds a
// fresh one. On a single-slot BoundedWait pool that also proves the discard gives the slot back, or the next Acquire
// would wait for ever. The same sequence holds through ODBC and natively (measured on both).
TEST_CASE_METHOD(SqlTestFixture, "Pool: a connection closed while borrowed is discarded on the next borrow", "[Pool]")
{
    auto pool = Pool<PoolConfig { .initialSize = 0,
                                  .maxSize = 1,
                                  .growthStrategy = GrowthStrategy::BoundedWait,
                                  .validateOnBorrow = ValidateOnBorrow::Yes }> {};
    auto closedId = std::uint64_t {};
    {
        auto held = pool.Acquire();
        closedId = held->Connection().ConnectionId();
        held->Connection().Close();
        REQUIRE_FALSE(held->Connection().IsAlive());
    }
    auto next = pool.Acquire(10s);
    REQUIRE(next.has_value());
    auto& connection = next.value()->Connection();
    CHECK(connection.IsAlive());
    CHECK(connection.ConnectionId() != closedId);
    CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>("SELECT 1").value_or(-1) == 1);
}
