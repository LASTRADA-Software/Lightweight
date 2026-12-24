// SPDX-License-Identifier: Apache-2.0

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <format>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Lightweight;
using namespace std::string_view_literals;

namespace
{

// Counts SqlStatement::Prepare() requests, so a test can relate the number of logical prepares to the
// number of driver round-trips the cache statistics report. Installs itself as the active logger for
// its lifetime, restoring the previous one on scope exit (see ScopedSqlNullLogger).
struct PrepareProbe: ScopedSqlNullLogger
{
    std::size_t prepares = 0;

    void OnPrepare(std::string_view const& /*query*/) override
    {
        ++prepares;
    }
};

// Creates the table the query-executing tests below read from, and returns a connection whose
// prepared-statement cache is enabled with freshly zeroed statistics. Table creation runs *before* the
// cache is enabled, so the DDL-triggered cache invalidation does not perturb the counters.
SqlConnection MakeSeededConnection(std::size_t capacity = 8)
{
    using namespace Lightweight::SqlColumnTypeDefinitions;

    auto connection = SqlConnection {};
    {
        auto stmt = SqlStatement { connection };
        stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
            migration.DropTableIfExists("stmt_cache");
            migration.CreateTable("stmt_cache").PrimaryKey("id", Integer {}).RequiredColumn("value", Integer {});
        });

        stmt.Prepare("INSERT INTO stmt_cache (id, value) VALUES (?, ?)");
        for (auto const id: { 1, 2, 3 })
            std::ignore = stmt.Execute(id, id * 10);
    }

    connection.SetPreparedStatementCacheCapacity(capacity);
    connection.PreparedStatementCache().ResetStatistics();
    return connection;
}

// Reads the single `value` of the row with the given id through a prepared (and thus cacheable) query.
int SelectValue(SqlStatement& stmt, int id)
{
    stmt.Prepare("SELECT value FROM stmt_cache WHERE id = ?");
    auto cursor = stmt.Execute(id);
    REQUIRE(cursor.FetchRow());
    return cursor.GetColumn<int>(1);
}

} // namespace

// A minimal record whose Create() re-prepares one and the same INSERT statement.
struct CachedThing
{
    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<SqlAnsiString<30>> name;
};

TEST_CASE_METHOD(SqlTestFixture, "PreparedStatementCache: disabled by default", "[SqlPreparedStatementCache]")
{
    auto connection = SqlConnection {};
    CHECK(connection.PreparedStatementCacheCapacity() == PreparedStatementCacheCapacityDefault);
    CHECK(connection.PreparedStatementCacheCapacity() == 0);

    auto stmt = SqlStatement { connection };
    for ([[maybe_unused]] auto const _: std::views::iota(0, 3))
        stmt.Prepare("SELECT 1");

    auto const& stats = connection.PreparedStatementCache().Stats();
    CHECK(stats.hits == 0);
    CHECK(stats.misses == 0);
    CHECK(connection.PreparedStatementCache().Size() == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "PreparedStatementCache: repeated prepare hits the cache", "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();
    auto probe = PrepareProbe {};

    auto stmt = SqlStatement { connection };
    for ([[maybe_unused]] auto const _: std::views::iota(0, 5))
        CHECK(SelectValue(stmt, 2) == 20);

    // One statement repeating one query text is served from the handle it already holds, so the four
    // repeats never reach the pool - they are counted as direct reuses rather than as hits.
    auto const& stats = connection.PreparedStatementCache().Stats();
    CHECK(probe.prepares == 5); // five logical prepares ...
    CHECK(stats.misses == 1);   // ... but only the first one reached the driver
    CHECK(stats.directReuses == 4);
    CHECK(stats.hits == 0);
    CHECK(stats.evictions == 0);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: a second statement reuses a pooled handle",
                 "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();

    {
        auto first = SqlStatement { connection };
        CHECK(SelectValue(first, 1) == 10);
    }

    // The destroyed statement handed its prepared handle to the pool rather than freeing it.
    CHECK(connection.PreparedStatementCache().Size() == 1);
    CHECK(connection.PreparedStatementCache().Stats().misses == 1);

    {
        auto second = SqlStatement { connection };
        CHECK(SelectValue(second, 3) == 30);
        CHECK(connection.PreparedStatementCache().Stats().hits == 1);
        CHECK(connection.PreparedStatementCache().Size() == 0); // checked out while in use
    }

    CHECK(connection.PreparedStatementCache().Size() == 1);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: concurrent statements each get their own handle",
                 "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();

    auto first = SqlStatement { connection };
    auto second = SqlStatement { connection };

    CHECK(SelectValue(first, 1) == 10);
    CHECK(SelectValue(second, 2) == 20); // same query text, but `first` still holds its handle

    auto const& stats = connection.PreparedStatementCache().Stats();
    CHECK(stats.misses == 2);
    CHECK(stats.hits == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "PreparedStatementCache: bounded LRU evicts", "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection(1);
    REQUIRE(connection.PreparedStatementCacheCapacity() == 1);

    auto stmt = SqlStatement { connection };
    stmt.Prepare("SELECT value FROM stmt_cache WHERE id = 1");
    stmt.Prepare("SELECT value FROM stmt_cache WHERE id = 2");
    stmt.Prepare("SELECT value FROM stmt_cache WHERE id = 3");

    auto const& stats = connection.PreparedStatementCache().Stats();
    CHECK(stats.misses == 3);
    CHECK(stats.hits == 0);
    CHECK(stats.evictions == 1);
    CHECK(connection.PreparedStatementCache().Size() <= 1);
}

TEST_CASE_METHOD(SqlTestFixture, "PreparedStatementCache: a statement can opt out", "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();

    auto stmt = SqlStatement { connection };
    stmt.SetPreparedStatementCaching(SqlPreparedStatementCaching::Disabled);
    CHECK(stmt.PreparedStatementCaching() == SqlPreparedStatementCaching::Disabled);

    for ([[maybe_unused]] auto const _: std::views::iota(0, 3))
        CHECK(SelectValue(stmt, 1) == 10);

    auto const& stats = connection.PreparedStatementCache().Stats();
    CHECK(stats.hits == 0);
    CHECK(stats.misses == 0);
    CHECK(connection.PreparedStatementCache().Size() == 0);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: a hand-bound statement pools the real parameter count",
                 "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();

    {
        // BindInputParameter() replaces the expected parameter count with the "unknown" sentinel. That
        // sentinel must not reach the pool: a cache hit adopts the pooled count verbatim (no
        // SQLNumParams round-trip), and Execute() would then reject a perfectly valid argument list.
        // Releasing therefore pools the count SQLPrepare reported, not the sentinel.
        auto stmt = SqlStatement { connection };
        stmt.Prepare("SELECT value FROM stmt_cache WHERE id = ?");
        auto const id = 1;
        stmt.BindInputParameter(1, id);
        auto cursor = stmt.Execute();
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 10);
    }

    REQUIRE(connection.PreparedStatementCache().Size() == 1);

    auto stmt = SqlStatement { connection };
    CHECK(SelectValue(stmt, 2) == 20); // reuses the pooled handle, passing its argument through Execute()
    CHECK(connection.PreparedStatementCache().Stats().hits == 1);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: reused handles keep returning correct results",
                 "[SqlPreparedStatementCache]")
{
    auto cached = std::vector<int> {};
    auto uncached = std::vector<int> {};

    {
        auto connection = MakeSeededConnection();
        auto stmt = SqlStatement { connection };
        for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
            for (auto const id: { 1, 2, 3 })
                cached.push_back(SelectValue(stmt, id));
        // One statement, one query text: every repeat is served from the handle it already holds, so
        // the reuse shows up as a direct reuse and only the very first prepare reached the driver.
        auto const& stats = connection.PreparedStatementCache().Stats();
        CHECK(stats.directReuses > 0);
        CHECK(stats.misses == 1);
    }

    {
        auto connection = SqlConnection {};
        auto stmt = SqlStatement { connection };
        for ([[maybe_unused]] auto const _: std::views::iota(0, 4))
            for (auto const id: { 1, 2, 3 })
                uncached.push_back(SelectValue(stmt, id));
        auto const& stats = connection.PreparedStatementCache().Stats();
        CHECK(stats.hits == 0);
        CHECK(stats.directReuses == 0);
    }

    CHECK(cached == uncached);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: pooled handles survive interleaved query texts",
                 "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();
    auto stmt = SqlStatement { connection };

    for ([[maybe_unused]] auto const _: std::views::iota(0, 3))
    {
        CHECK(SelectValue(stmt, 1) == 10);

        stmt.Prepare("SELECT COUNT(*) FROM stmt_cache");
        auto cursor = stmt.Execute();
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 3);
    }

    auto const& stats = connection.PreparedStatementCache().Stats();
    CHECK(stats.misses == 2); // one per distinct query text
    CHECK(stats.hits == 4);
    CHECK(stats.evictions == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "PreparedStatementCache: MigrateDirect drops cached plans", "[SqlPreparedStatementCache]")
{
    using namespace Lightweight::SqlColumnTypeDefinitions;

    auto connection = MakeSeededConnection();
    {
        auto stmt = SqlStatement { connection };
        CHECK(SelectValue(stmt, 1) == 10);
    }
    REQUIRE(connection.PreparedStatementCache().Size() == 1);

    auto stmt = SqlStatement { connection };
    stmt.MigrateDirect([](SqlMigrationQueryBuilder& migration) {
        migration.DropTableIfExists("stmt_cache_other");
        migration.CreateTable("stmt_cache_other").PrimaryKey("id", Integer {});
    });

    CHECK(connection.PreparedStatementCache().Size() == 0);
}

TEST_CASE_METHOD(SqlTestFixture, "PreparedStatementCache: shrinking the capacity evicts", "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();

    {
        auto stmt = SqlStatement { connection };
        stmt.Prepare("SELECT value FROM stmt_cache WHERE id = 1");
        stmt.Prepare("SELECT value FROM stmt_cache WHERE id = 2");
    }
    REQUIRE(connection.PreparedStatementCache().Size() == 2);

    connection.SetPreparedStatementCacheCapacity(0);
    CHECK(connection.PreparedStatementCache().Size() == 0);
    CHECK(connection.PreparedStatementCacheCapacity() == 0);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: DataMapper benefits without call-site changes",
                 "[SqlPreparedStatementCache][DataMapper]")
{
    auto dm = DataMapper {};
    dm.CreateTable<CachedThing>();

    dm.Connection().SetPreparedStatementCacheCapacity(PreparedStatementCacheCapacitySuggested);
    dm.Connection().PreparedStatementCache().ResetStatistics();

    for (auto const i: std::views::iota(0, 5))
    {
        auto thing = CachedThing { .name = std::format("Thing {}", i) };
        dm.Create(thing);
    }

    // Five DataMapper::Create() calls prepare the identical INSERT: only the first reached the driver. The
    // others found the statement in the cache, or still on the mapper's own handle where the INSERT returns the key itself.
    auto const& stats = dm.Connection().PreparedStatementCache().Stats();
    CHECK(stats.misses == 1);
    CHECK(stats.hits + stats.directReuses == 4);

    CHECK(dm.Query<CachedThing>().All().size() == 5);
}

// Pool configurations used by the tests below. `preparedStatementCacheCapacity` is a compile-time
// policy like the other three fields, so each variant is its own pool type.
namespace
{
constexpr auto UnconfiguredPoolConfig = PoolConfig {
    .initialSize = 1,
    .maxSize = 2,
    .growthStrategy = GrowthStrategy::BoundedOverflow,
};

constexpr auto CachingPoolConfig = PoolConfig {
    .initialSize = 1,
    .maxSize = 2,
    .growthStrategy = GrowthStrategy::BoundedOverflow,
    .preparedStatementCacheCapacity = PreparedStatementCacheCapacitySuggested,
};

// BoundedWait has its own below-capacity creation path, separate from the non-blocking strategies'.
// initialSize = 0 forces the very first Acquire() through it.
constexpr auto CachingWaitPoolConfig = PoolConfig {
    .initialSize = 0,
    .maxSize = 2,
    .growthStrategy = GrowthStrategy::BoundedWait,
    .preparedStatementCacheCapacity = PreparedStatementCacheCapacitySuggested,
};
} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: a pool leaves the cache disabled by default",
                 "[SqlPreparedStatementCache][ConnectionPool]")
{
    auto pool = Pool<UnconfiguredPoolConfig> {};

    auto const pooled = pool.Acquire();
    CHECK(pooled->Connection().PreparedStatementCacheCapacity() == 0);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: a pool configures every connection it creates",
                 "[SqlPreparedStatementCache][ConnectionPool]")
{
    auto pool = Pool<CachingPoolConfig> {};

    // The first acquire hands out a mapper the pool pre-created in its constructor, the second one
    // exceeds `initialSize` and is therefore created on demand by Acquire() — both creation paths must
    // apply the configured capacity.
    auto const preCreated = pool.Acquire();
    auto const createdOnDemand = pool.Acquire();

    CHECK(preCreated->Connection().PreparedStatementCacheCapacity() == PreparedStatementCacheCapacitySuggested);
    CHECK(createdOnDemand->Connection().PreparedStatementCacheCapacity() == PreparedStatementCacheCapacitySuggested);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: a pooled connection stays warm across acquires",
                 "[SqlPreparedStatementCache][ConnectionPool]")
{
    // The table must exist before the pool opens its connections, so that no pooled connection has to
    // survive DDL for this test to be meaningful.
    DataMapper {}.CreateTable<CachedThing>();

    auto pool = Pool<CachingPoolConfig> {};

    auto const CreateOne = [](DataMapper& dm, int index) {
        auto thing = CachedThing { .name = std::format("Thing {}", index) };
        dm.Create(thing);
    };

    {
        auto pooled = pool.Acquire();
        pooled->Connection().PreparedStatementCache().ResetStatistics();
        for (auto const index: { 0, 1, 2 })
            CreateOne(pooled.Get(), index);

        auto const& stats = pooled->Connection().PreparedStatementCache().Stats();
        CHECK(stats.misses == 1);
        CHECK(stats.hits + stats.directReuses == 2);
    } // returned to the pool, keeping its prepared handles alive

    {
        // BoundedOverflow keeps the returned mapper idle (the idle set is below maxSize), so this hands
        // back the very same connection — with its cache still warm: no further driver round-trip.
        auto pooled = pool.Acquire();
        for (auto const index: { 3, 4 })
            CreateOne(pooled.Get(), index);

        auto const& stats = pooled->Connection().PreparedStatementCache().Stats();
        CHECK(stats.misses == 1);
        CHECK(stats.hits + stats.directReuses == 4);
    }

    CHECK(DataMapper {}.Query<CachedThing>().All().size() == 5);
}

TEST_CASE_METHOD(SqlTestFixture, "PreparedStatementCache: releasing a null handle is a no-op", "[SqlPreparedStatementCache]")
{
    auto cache = SqlPreparedStatementCache { 4 };

    // A statement that never reached SQLPrepare (or was moved from) parks a null handle. Pooling it
    // would hand the next Acquire() of that query text an unusable handle instead of a prepared one.
    cache.Release("SELECT 1", SqlPreparedStatementCache::PreparedHandle {});

    CHECK(cache.Size() == 0);
    CHECK_FALSE(cache.Acquire("SELECT 1").has_value());
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: a disabled cache frees a released handle instead of pooling it",
                 "[SqlPreparedStatementCache]")
{
    auto connection = SqlConnection {};
    UNSUPPORTED_DRIVER(connection, SqlDriverId::Sqlite3); // allocates a raw ODBC statement handle

    // Allocated from the connection's own DBC so the handle the disabled cache frees is a real one:
    // the point of the test is that Release() takes ownership even when it keeps nothing.
    SQLHSTMT nativeHandle = SQL_NULL_HSTMT;
    REQUIRE(SQL_SUCCEEDED(SQLAllocHandle(SQL_HANDLE_STMT, Driver::Odbc::NativeHandle(connection), &nativeHandle)));

    auto cache = SqlPreparedStatementCache { 0 };
    REQUIRE_FALSE(cache.IsEnabled());

    cache.Release("SELECT 1",
                  SqlPreparedStatementCache::PreparedHandle {
                      .statement = Driver::StatementHandle { Driver::Odbc::Statement { .handle = nativeHandle } } });

    // Nothing pooled, and the handle is gone rather than leaked — a leak would otherwise accumulate
    // one statement handle per Release() on every connection whose cache is switched off.
    CHECK(cache.Size() == 0);
    CHECK_FALSE(cache.Acquire("SELECT 1").has_value());
}
#endif

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: a BoundedWait pool configures the connection it creates on demand",
                 "[SqlPreparedStatementCache][ConnectionPool]")
{
    auto pool = Pool<CachingWaitPoolConfig> {};

    // Nothing pre-created and the pool is below capacity, so this takes BoundedWait's own creation
    // path rather than handing out an idle entry — and that path must apply the capacity too.
    auto const pooled = pool.Acquire();

    CHECK(pooled->Connection().PreparedStatementCacheCapacity() == PreparedStatementCacheCapacitySuggested);
    CHECK(pooled->Connection().IsAlive());
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: move-assigning onto a statement releases the handle it held",
                 "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();
    auto const& cache = connection.PreparedStatementCache();

    auto stmt = SqlStatement { connection };
    CHECK(SelectValue(stmt, 1) == 10);
    REQUIRE(cache.Size() == 0);

    // The prepared handle the target held goes back to the cache, as it would on destruction, instead of
    // leaking until the connection closes.
    stmt = SqlStatement { connection };
    CHECK(cache.Size() == 1);

    // ... where the next prepare of that query text picks it up.
    auto probe = SqlStatement { connection };
    CHECK(SelectValue(probe, 2) == 20);
    CHECK(cache.Stats().hits == 1);

    // Self-assignment keeps the statement usable.
    auto& alias = stmt;
    stmt = std::move(alias);
    CHECK(SelectValue(stmt, 3) == 30);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: a handle that died with its session is not released into the next one",
                 "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();
    auto const& cache = connection.PreparedStatementCache();

    auto stmt = SqlStatement { connection };
    CHECK(SelectValue(stmt, 1) == 10);

    // Closing frees every statement handle of the session; the connection object then connects anew.
    connection.Close();
    REQUIRE(connection.Connect(SqlConnection::DefaultConnectInfo()));
    connection.SetPreparedStatementCacheCapacity(8);

    // The handle stmt held is gone: assigning over it must neither free it again nor pool it.
    stmt = SqlStatement { connection };
    CHECK(cache.Size() == 0);
    CHECK(SelectValue(stmt, 2) == 20);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "PreparedStatementCache: a statement used after its session ended gets a fresh handle",
                 "[SqlPreparedStatementCache]")
{
    auto connection = MakeSeededConnection();
    auto const& cache = connection.PreparedStatementCache();

    auto stmt = SqlStatement { connection };
    CHECK(SelectValue(stmt, 1) == 10);

    connection.Close();
    REQUIRE(connection.Connect(SqlConnection::DefaultConnectInfo()));
    connection.SetPreparedStatementCacheCapacity(8);

    SECTION("Preparing the same query again")
    {
        CHECK(SelectValue(stmt, 2) == 20);
    }

    SECTION("Preparing another query")
    {
        stmt.Prepare("SELECT id FROM stmt_cache WHERE value = ?");
        // The handle that died with the old session must not have been parked for the old query.
        CHECK(cache.Size() == 0);
        auto cursor = stmt.Execute(30);
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 3);
    }

    SECTION("Executing directly")
    {
        CHECK(stmt.ExecuteDirectScalar<int>("SELECT value FROM stmt_cache WHERE id = 3") == std::optional { 30 });
        CHECK(cache.Size() == 0);
    }
}
