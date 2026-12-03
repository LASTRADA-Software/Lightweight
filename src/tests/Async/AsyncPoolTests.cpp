// SPDX-License-Identifier: Apache-2.0

// clang-format off
#include "../Utils.hpp" // must precede Entities.hpp, which uses the Member() macro defined there
#include "../DataMapper/Entities.hpp"
// clang-format on

#include "AsyncTestUtils.hpp"

#include <Lightweight/Async/ManualExecutor.hpp>
#include <Lightweight/Async/SyncWait.hpp>
#include <Lightweight/Async/Task.hpp>
#include <Lightweight/Async/ThreadPoolExecutor.hpp>
#include <Lightweight/DataMapper/DataMapper.hpp>
#include <Lightweight/DataMapper/Pool.hpp>
#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SqlLogger.hpp>
#include <Lightweight/SqlStatistics.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <thread>
#include <variant>
#include <vector>

using namespace Lightweight;
using namespace Lightweight::Async;
using namespace std::chrono_literals;

namespace
{

/// Counts SqlLogger::OnConnectionIdle / OnConnectionReuse invocations, leaving every other hook a no-op.
class CapturingConnectionLogger: public SqlLogger::Null
{
  public:
    int idleCount = 0;
    int reuseCount = 0;

    void OnConnectionIdle(SqlConnection const& /*connection*/) override
    {
        ++idleCount;
    }
    void OnConnectionReuse(SqlConnection const& /*connection*/) override
    {
        ++reuseCount;
    }
};

} // namespace

/// A record the multi-threaded pool stress test inserts and reads back.
struct AsyncStressRecord
{
    Field<int64_t, PrimaryKey::ServerSideAutoIncrement> id;
    Field<int> value;
};

namespace
{

using StressClock = std::chrono::steady_clock;

/// What the application threads of the pool stress test report back to the main thread (Catch2 assertions are not
/// thread-safe, so the threads only count).
struct StressCounters
{
    /// Coroutines that ran up to their first suspension.
    std::atomic<int> started { 0 };
    /// Coroutines that read back another value, or threw.
    std::atomic<int> mismatches { 0 };
    /// Coroutines that had not completed when the deadline passed (a lost hand-off).
    std::atomic<int> timedOut { 0 };
    /// Application threads that are done.
    std::atomic<int> finishedThreads { 0 };
};

/// Borrows a mapper of @p pool, inserts an @c AsyncStressRecord with @p value and reads it back.
/// @param pool The pool to borrow from.
/// @param dbWorkers The worker threads the connection's strand runs on.
/// @param appLoop The run loop the coroutine resumes on.
/// @param value The value to insert.
/// @param acquired Set once the coroutine holds a connection, i.e. may be suspended in a database call.
/// @return The value read back, or -1 when the record was not found.
template <typename PoolType>
Task<int> InsertAndReadBack(
    PoolType* pool, ThreadPoolExecutor* dbWorkers, ManualExecutor* appLoop, int value, bool* acquired)
{
    auto dm = co_await pool->AcquireAsync(*dbWorkers, *appLoop);
    *acquired = true; // resumed on appLoop, the thread that drives this coroutine and reads the flag
    auto record = AsyncStressRecord { .id = {}, .value = value };
    auto const id = co_await dm->CreateAsync(record);
    auto const back = co_await dm->template QuerySingleAsync<AsyncStressRecord>(id);
    co_return back ? back->value.Value() : -1;
}

/// Drives @p count coroutines in turn on the calling thread (see @ref InsertAndReadBack), with values from
/// @p firstValue on, pumping @p appLoop. Gives up when @p deadline passes, counting the coroutine that has not
/// completed as timed out and starting no further one. A coroutine still parked in @c AcquireAsync (the hang the
/// deadline is there for) is then destroyed, which de-registers it from the pool. A coroutine that already holds a
/// connection may be suspended in a database call whose closure writes into its frame, so it is not destroyed but
/// driven to completion: a database call that never returns therefore hangs the test instead of failing it.
/// @param pool The pool the coroutines borrow from.
/// @param dbWorkers The worker threads the connections' strands run on.
/// @param appLoop This thread's run loop; the main thread posts to it now and then, so the deadline is re-checked.
/// @param firstValue The value of the first record.
/// @param count The number of coroutines.
/// @param deadline When to give up.
/// @param counters Where the outcome is counted.
template <typename PoolType>
void DriveStressCoroutines(PoolType& pool,
                           ThreadPoolExecutor& dbWorkers,
                           ManualExecutor& appLoop,
                           int firstValue,
                           int count,
                           StressClock::time_point deadline,
                           StressCounters& counters)
{
    for (auto const i: std::views::iota(0, count))
    {
        auto const value = firstValue + i;
        try
        {
            auto acquired = false; // only written and read on this thread (see InsertAndReadBack)
            auto task = InsertAndReadBack(&pool, &dbWorkers, &appLoop, value, &acquired);
            task.GetHandle().resume(); // up to the first suspension: parked on the pool, or on the database
            ++counters.started;
            appLoop.RunUntil([&] { return task.IsReady() || StressClock::now() >= deadline; });
            if (!task.IsReady())
            {
                ++counters.timedOut;
                if (acquired)
                    appLoop.RunUntil([&] { return task.IsReady(); }); // destroying it mid-call is undefined
                return;                                               // the task is destroyed here
            }
            if (task.GetHandle().promise().Take() != value)
                ++counters.mismatches;
        }
        catch (...)
        {
            ++counters.mismatches; // an exception escaping a thread would end the process
        }
    }
}

} // namespace

// Every driver: four application threads, each driving 16 coroutines in turn against one pool of two connections, so
// coroutines wait for a connection and get it handed over from another thread. The connection's rule is that it, its
// statements and their destruction are used by one thread at a time; the async layer keeps it by running each operation
// as one closure on the connection's strand, handing the connection between the application threads only through the
// pool. A lost hand-off fails the test at the deadline instead of hanging it.
TEST_CASE_METHOD(SqlTestFixture, "Async.Pool: four threads drive coroutines on a few pooled connections", "[Async][Pool]")
{
    constexpr auto Threads = 4;
    constexpr auto CoroutinesPerThread = 16;
    constexpr auto Deadline = std::chrono::seconds { 120 };

    auto const restoreDefault = ScopedDefaultConnectInfo {};
    if (auto const* native = std::get_if<SqliteConnectInfo>(&SqlConnection::DefaultConnectInfo()))
    {
        auto shorter = *native; // a stuck lock fails in 2 s, not after 60 s
        auto settings = shorter.settings.value_or(SqlConnection::DefaultSqliteSettings()); // keep the other settings
        settings.busyTimeout = std::chrono::milliseconds { 2000 };
        shorter.settings = settings;
        SqlConnection::SetDefaultConnectInfo(shorter);
    }
    DataMapper {}.CreateTable<AsyncStressRecord>();
    ThreadPoolExecutor dbWorkers { 4 };
    auto pool = Pool<PoolConfig { .initialSize = 0, .maxSize = 2, .growthStrategy = GrowthStrategy::BoundedWait }>();
    auto appLoops = std::array<ManualExecutor, Threads> {}; // outlive the threads, so the main thread can post to them
    auto counters = StressCounters {};
    auto const deadline = StressClock::now() + Deadline;
    auto everyThreadParked = false;
    {
        // Joined when the scope ends. Declared before held, so that when an emplace_back throws, held releases both
        // connections to the parked coroutines before the threads are joined.
        auto threads = std::vector<std::jthread> {};
        // Both connections are held until each thread's first coroutine has parked on the exhausted pool: the
        // hand-off to a waiter is then taken for certain, not only when the threads happen to collide.
        auto held = std::array { std::optional { pool.Acquire() }, std::optional { pool.Acquire() } };
        for (auto const t: std::views::iota(0, Threads))
            threads.emplace_back([&, t] {
                DriveStressCoroutines(pool,
                                      dbWorkers,
                                      appLoops.at(static_cast<std::size_t>(t)),
                                      t * CoroutinesPerThread,
                                      CoroutinesPerThread,
                                      deadline,
                                      counters);
                ++counters.finishedThreads;
            });
        while (counters.started < Threads && StressClock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds { 1 });
        everyThreadParked = counters.started >= Threads;
        for (auto& connection: held)
            connection.reset(); // hand both connections to the parked coroutines
        // Wake the run loops now and then, so a thread whose coroutine waits for ever sees the deadline pass.
        while (counters.finishedThreads < Threads)
        {
            for (auto& appLoop: appLoops)
                appLoop.Post([] {});
            std::this_thread::sleep_for(std::chrono::milliseconds { 50 });
        }
    }
    CHECK(everyThreadParked);
    CHECK(counters.timedOut == 0);
    CHECK(counters.mismatches == 0);
    CHECK(DataMapper {}.Query<AsyncStressRecord>().Count() == 64);
    CHECK(SqlStatement {}.ExecuteDirectScalar<int>(R"(SELECT SUM("value") FROM "AsyncStressRecord")").value_or(-1) == 2016);
}

TEST_CASE_METHOD(SqlTestFixture, "Async.Pool: AcquireAsync acquires, queries and returns", "[Async][Pool]")
{
    ThreadPoolExecutor dbWorkers { 2 };
    ManualExecutor appLoop;
    auto pool = Pool<PoolConfig { .initialSize = 2, .maxSize = 4, .growthStrategy = GrowthStrategy::BoundedOverflow }>();

    auto const id = SqlGuid::Create();
    {
        DataMapper dm;
        dm.CreateTables<Person>();
        auto person = Person { .id = id, .name = "Bob", .age = 42 };
        dm.Create(person);
    }

    auto const result = RunPumped(
        [&]() -> Task<std::optional<Person>> {
            auto dm = co_await pool.AcquireAsync(dbWorkers, appLoop);
            co_return co_await dm->QuerySingleAsync<Person>(id);
        },
        appLoop);
    REQUIRE(result.has_value());
    CHECK(pool.IdleCount() == 2); // the acquired mapper was returned to the pool
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Async.Pool: AcquireAsync claims a BoundedWait slot for the connection it creates",
                 "[Async][Pool]")
{
    ThreadPoolExecutor dbWorkers { 2 };
    ManualExecutor appLoop;
    // BoundedWait is the only strategy that accounts for checked-out connections, and the claim
    // happens *after* the connection stands up — a slot claimed earlier would never be released if
    // connecting threw, permanently shrinking the pool. initialSize = 0 forces that path.
    auto pool = Pool<PoolConfig { .initialSize = 0, .maxSize = 2, .growthStrategy = GrowthStrategy::BoundedWait }>();

    auto const alive = RunPumped(
        [&]() -> Task<bool> {
            auto dm = co_await pool.AcquireAsync(dbWorkers, appLoop);
            co_return dm->Connection().IsAlive();
        },
        appLoop);

    CHECK(alive);
    // Returned, so the slot it claimed is free again and the pool is back to full capacity.
    CHECK(pool.IdleCount() == 1);
    CHECK(pool.WaiterCount() == 0);

    // The accounting really was balanced: two more acquires must both succeed without blocking.
    auto const first = pool.Acquire(50ms);
    auto const second = pool.Acquire(50ms);
    CHECK(first.has_value());
    CHECK(second.has_value());
}

TEST_CASE_METHOD(SqlTestFixture, "Async.Pool: AcquireAsync records a connection it creates", "[Async][Pool][SqlStatistics]")
{
    // Collection is runtime-toggled and off by default; enable it for the duration of this test only.
    auto const statisticsEnabled = ScopedSqlStatisticsEnabled {};
    SqlStatistics::Instance().Reset();

    ThreadPoolExecutor dbWorkers { 2 };
    ManualExecutor appLoop;
    // initialSize = 0, so the awaitable creates the connection itself rather than handing out an
    // idle one — the coroutine's own creation path, which has to account for the acquisition just
    // like the synchronous one does.
    auto pool = Pool<PoolConfig { .initialSize = 0, .maxSize = 4, .growthStrategy = GrowthStrategy::BoundedOverflow }>();

    auto const alive = RunPumped(
        [&]() -> Task<bool> {
            auto dm = co_await pool.AcquireAsync(dbWorkers, appLoop);
            co_return dm->Connection().IsAlive();
        },
        appLoop);
    CHECK(alive);

    auto const snapshot = SqlStatistics::Instance().Snapshot();
    CHECK(snapshot.pool.acquired == 1);
    CHECK(snapshot.pool.reused == 0); // created, not recycled
    CHECK(snapshot.pool.released == 1);

    SqlStatistics::Instance().Reset();
}

TEST_CASE_METHOD(SqlTestFixture, "Async.Pool: AcquireAsync creates a connection when none is idle", "[Async][Pool]")
{
    ThreadPoolExecutor dbWorkers { 2 };
    ManualExecutor appLoop;
    // initialSize = 0, so the awaitable cannot hand out a pre-created entry and must build one
    // itself. The synchronous Acquire() has its own creation path; this is the coroutine's.
    auto pool = Pool<PoolConfig { .initialSize = 0, .maxSize = 4, .growthStrategy = GrowthStrategy::BoundedOverflow }>();
    REQUIRE(pool.IdleCount() == 0);

    auto const alive = RunPumped(
        [&]() -> Task<bool> {
            auto dm = co_await pool.AcquireAsync(dbWorkers, appLoop);
            co_return dm->Connection().IsAlive();
        },
        appLoop);

    CHECK(alive);
    CHECK(pool.IdleCount() == 1); // the freshly created connection was returned to the pool
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Async.Pool: AcquireAsync applies the pool's prepared-statement cache capacity",
                 "[Async][Pool][SqlPreparedStatementCache]")
{
    ThreadPoolExecutor dbWorkers { 2 };
    ManualExecutor appLoop;

    // initialSize = 0, so the awaitable has no idle entry to hand out and must create the connection
    // itself — a creation path of its own, which has to configure the connection like the others do.
    constexpr auto CachingPoolConfig = PoolConfig {
        .initialSize = 0,
        .maxSize = 4,
        .growthStrategy = GrowthStrategy::BoundedOverflow,
        .preparedStatementCacheCapacity = PreparedStatementCacheCapacitySuggested,
    };
    auto pool = Pool<CachingPoolConfig>();
    REQUIRE(pool.IdleCount() == 0);

    auto const capacity = RunPumped(
        [&]() -> Task<std::size_t> {
            auto dm = co_await pool.AcquireAsync(dbWorkers, appLoop);
            co_return dm->Connection().PreparedStatementCacheCapacity();
        },
        appLoop);

    CHECK(capacity == PreparedStatementCacheCapacitySuggested);
    CHECK(pool.IdleCount() == 1);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Async.Pool: SetAsyncExecutors lets the no-argument AcquireAsync wire mappers",
                 "[Async][Pool]")
{
    ThreadPoolExecutor dbWorkers { 2 };
    ManualExecutor appLoop;
    auto pool = Pool<PoolConfig { .initialSize = 2, .maxSize = 4, .growthStrategy = GrowthStrategy::BoundedOverflow }>();

    // Configure the executors once; callers then use the no-argument AcquireAsync().
    pool.SetAsyncExecutors(dbWorkers, appLoop);

    auto const id = SqlGuid::Create();
    {
        DataMapper dm;
        dm.CreateTables<Person>();
        auto person = Person { .id = id, .name = "Carol", .age = 41 };
        dm.Create(person);
    }

    auto const result = RunPumped(
        [&]() -> Task<std::optional<Person>> {
            auto dm = co_await pool.AcquireAsync(); // uses the pool's configured executors
            CHECK(dm->Connection().IsAsyncEnabled());
            co_return co_await dm->QuerySingleAsync<Person>(id);
        },
        appLoop);
    REQUIRE(result.has_value());
    CHECK(pool.IdleCount() == 2); // the acquired mapper was returned to the pool
}

TEST_CASE_METHOD(SqlTestFixture, "Async.Pool: no-argument AcquireAsync without SetAsyncExecutors throws", "[Async][Pool]")
{
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 2, .growthStrategy = GrowthStrategy::BoundedOverflow }>();

    // The no-argument overload is a precondition-checking factory: it throws before producing a Task
    // when no executors have been configured, rather than handing back an unusable coroutine.
    CHECK_THROWS_AS((void) pool.AcquireAsync(), std::logic_error);
}

TEST_CASE_METHOD(SqlTestFixture, "Async.Pool: AcquireAsync suspends until a mapper is returned", "[Async][Pool]")
{
    ThreadPoolExecutor dbWorkers { 1 };
    ManualExecutor appLoop;
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }>();

    // Check out the only mapper synchronously, exhausting the pool.
    std::optional holder { pool.Acquire() };
    CHECK(pool.IdleCount() == 0);

    bool acquired = false;

    // Releasing the held mapper while the coroutine is suspended hands it straight to the waiter.
    appLoop.Post([&holder] { holder.reset(); });

    RunPumped(
        [&]() -> Task<void> {
            auto dm = co_await pool.AcquireAsync(dbWorkers, appLoop);
            acquired = true;
            co_return;
        },
        appLoop);
    CHECK(acquired);
    CHECK(pool.IdleCount() == 1);
}

TEST_CASE_METHOD(SqlTestFixture, "Async.Pool: a returned mapper is async-disabled", "[Async][Pool]")
{
    ThreadPoolExecutor dbWorkers { 1 };
    ManualExecutor appLoop;
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 2, .growthStrategy = GrowthStrategy::BoundedOverflow }>();

    RunPumped(
        [&]() -> Task<void> {
            auto dm = co_await pool.AcquireAsync(dbWorkers, appLoop);
            CHECK(dm->Connection().IsAsyncEnabled());
            co_return;
        },
        appLoop);

    // On return, the pool must clear the backend so the recycled connection does not retain
    // references to executors that may later be destroyed.
    auto reused = pool.Acquire();
    CHECK_FALSE(reused.Get().Connection().IsAsyncEnabled());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Async.Pool: destroying a parked AcquireAsync task de-registers its waiter",
                 "[Async][Pool]")
{
    ThreadPoolExecutor dbWorkers { 1 };
    ManualExecutor appLoop;
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }>();

    std::optional holder { pool.Acquire() }; // exhaust the pool
    CHECK(pool.IdleCount() == 0);

    {
        // Drive an AcquireAsync to its parked (suspended) state, then drop it without ever
        // returning a mapper. The awaitable destructor must remove the waiter, so the Return()
        // below does not write through a dangling slot / resume a destroyed coroutine.
        auto task = pool.AcquireAsync(dbWorkers, appLoop);
        task.GetHandle().resume();     // run the body until it parks on the exhausted pool
        REQUIRE_FALSE(task.IsReady()); // still suspended (parked), not completed
    } // task destroyed here -> waiter de-registered

    holder.reset(); // with the waiter gone, this just idles the mapper
    CHECK(pool.IdleCount() == 1);

    // The pool is still fully usable.
    {
        auto reused = pool.Acquire();
        CHECK(pool.IdleCount() == 0);
    }
    CHECK(pool.IdleCount() == 1);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Async.Pool: dropping a parked task after hand-off reclaims its mapper (no capacity leak)",
                 "[Async][Pool]")
{
    ThreadPoolExecutor dbWorkers { 1 };
    ManualExecutor appLoop;
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }>();

    std::optional holder { pool.Acquire() }; // exhaust the pool (checked-out == maxSize)
    CHECK(pool.IdleCount() == 0);

    {
        auto task = pool.AcquireAsync(dbWorkers, appLoop);
        task.GetHandle().resume();     // park on the exhausted pool
        REQUIRE_FALSE(task.IsReady()); // suspended (parked)

        // Hand the mapper to the parked waiter. Return() schedules the resumption on appLoop but we
        // deliberately do NOT pump it, so await_resume never runs: the task is dropped while it has
        // already been handed (but not consumed) a mapper.
        holder.reset();
        REQUIRE_FALSE(task.IsReady()); // resumption still queued, not executed
    } // task destroyed while "fulfilled" -> destructor must reclaim the handed-off mapper

    // The handed-off mapper is reclaimed and the BoundedWait checked-out count released, so the pool
    // is usable again. (Before the fix the count leaked and the Acquire() below would block forever.)
    REQUIRE(pool.IdleCount() == 1);
    {
        auto reused = pool.Acquire();
        CHECK(pool.IdleCount() == 0);
    }
    CHECK(pool.IdleCount() == 1);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Async.Pool: a blocking Acquire parked before an async waiter is served first (FIFO fairness)",
                 "[Async][Pool]")
{
    // Regression for async-over-sync starvation: a sync Acquire() parked BEFORE an AcquireAsync() waiter
    // must be served first (FIFO). Before the fix async waiters were always preferred and the blocked
    // Acquire() was never notified, so it could wait forever.
    ThreadPoolExecutor dbWorkers { 1 };
    ManualExecutor appLoop;
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }>();

    std::optional holder { pool.Acquire() }; // exhaust the pool (checked-out == maxSize)
    CHECK(pool.IdleCount() == 0);

    // (1) A synchronous Acquire() on a background thread parks FIRST.
    std::atomic<bool> syncAcquired { false };
    std::thread blocking { [&] {
        auto mapper = pool.Acquire(); // blocks until a mapper is handed to it
        syncAcquired.store(true, std::memory_order_release);
        // `mapper` is returned to the pool at scope exit, which then fulfills the async waiter below.
    } };
    while (pool.WaiterCount() < 1) // deterministically wait until the sync Acquire() has parked
        std::this_thread::yield();

    // (2) An AcquireAsync() waiter parks SECOND, so the FIFO order is [sync, async].
    auto asyncTask = pool.AcquireAsync(dbWorkers, appLoop);
    asyncTask.GetHandle().resume();     // run the body until it parks on the exhausted pool
    REQUIRE_FALSE(asyncTask.IsReady()); // suspended (parked)
    REQUIRE(pool.WaiterCount() == 2);

    // (3) Return the held mapper. FIFO hands it to the EARLIER (synchronous) waiter, not the async one.
    holder.reset();
    blocking.join(); // returns only once the synchronous Acquire() was actually served
    CHECK(syncAcquired.load(std::memory_order_acquire));

    // The sync waiter's released mapper fulfilled the async waiter; drive its resumption to finish cleanly.
    appLoop.Drain();
    REQUIRE(asyncTask.IsReady());
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: Return() reports an idled mapper via SqlLogger::OnConnectionIdle", "[Pool]")
{
    CapturingConnectionLogger capture;
    ScopedSqlLogger const swap { capture };

    // initialSize = 0 so Acquire() below constructs a fresh mapper rather than reusing a pre-populated one.
    auto pool = Pool<PoolConfig { .initialSize = 0, .maxSize = 4, .growthStrategy = GrowthStrategy::BoundedOverflow }>();
    CHECK(capture.idleCount == 0);

    {
        auto mapper = pool.Acquire();
        CHECK(capture.idleCount == 0);
        CHECK(capture.reuseCount == 0); // fresh construction, not a reuse
    } // returned here -> parked back into the idle list (no waiter to hand off to)

    CHECK(capture.idleCount == 1);
    CHECK(capture.reuseCount == 0);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Pool: Acquire() reports handing back an idle mapper via SqlLogger::OnConnectionReuse",
                 "[Pool]")
{
    CapturingConnectionLogger capture;
    ScopedSqlLogger const swap { capture };

    // initialSize = 1 pre-populates one idle mapper, so this first Acquire() is already a reuse.
    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 4, .growthStrategy = GrowthStrategy::BoundedOverflow }>();

    {
        auto mapper = pool.Acquire();
    } // reuses the pre-populated mapper, then idles it again on return
    CHECK(capture.idleCount == 1);
    CHECK(capture.reuseCount == 1);

    {
        auto mapper = pool.Acquire();
    } // reuses it again
    CHECK(capture.reuseCount == 2);
    CHECK(capture.idleCount == 2); // returned again -> idled a second time
}

TEST_CASE_METHOD(SqlTestFixture, "Pool: Acquire() creating a fresh mapper does not report a reuse", "[Pool]")
{
    CapturingConnectionLogger capture;
    ScopedSqlLogger const swap { capture };

    // initialSize = 0 so the very first Acquire() must construct a fresh DataMapper, not reuse one.
    auto pool = Pool<PoolConfig { .initialSize = 0, .maxSize = 4, .growthStrategy = GrowthStrategy::BoundedOverflow }>();

    auto mapper = pool.Acquire();
    CHECK(capture.reuseCount == 0);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Pool: BoundedWait idle-park path (ReturnLocked, no waiter) reports OnConnectionIdle",
                 "[Pool]")
{
    CapturingConnectionLogger capture;
    ScopedSqlLogger const swap { capture };

    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }>();

    {
        auto mapper = pool.Acquire();
    } // no parked waiter -> ReturnLocked idles it

    CHECK(capture.idleCount == 1);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Pool: BoundedWait hand-off to a parked waiter is a reuse, not an idle transition",
                 "[Pool]")
{
    ThreadPoolExecutor dbWorkers { 1 };
    ManualExecutor appLoop;
    CapturingConnectionLogger capture;
    ScopedSqlLogger const swap { capture };

    auto pool = Pool<PoolConfig { .initialSize = 1, .maxSize = 1, .growthStrategy = GrowthStrategy::BoundedWait }>();

    std::optional holder { pool.Acquire() }; // exhaust the pool: reuses the pre-populated mapper
    CHECK(capture.idleCount == 0);
    CHECK(capture.reuseCount == 1);

    auto task = pool.AcquireAsync(dbWorkers, appLoop);
    task.GetHandle().resume();     // park on the exhausted pool
    REQUIRE_FALSE(task.IsReady()); // suspended (parked)

    // Returning the held mapper hands it directly to the parked waiter (FIFO): a reuse, never an idle
    // transition, since the mapper is never placed into _idleDataMappers.
    holder.reset();
    CHECK(capture.idleCount == 0);
    CHECK(capture.reuseCount == 2);

    appLoop.Drain();
    REQUIRE(task.IsReady());
}
