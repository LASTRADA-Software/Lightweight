// SPDX-License-Identifier: Apache-2.0

// Where a lazy relation load runs (#584, #619). A loader borrows a mapper of its own from the source
// its record was read through - the record's pool, or its mapper's connect info - for the
// duration of one load, instead of running on a thread-local mapper built from the default
// connect info and sharing that mapper's one statement with every other load on the thread.

#include "../CapturingWarningLogger.hpp"
#include "../UniqueTempPath.hpp"
#include "../Utils.hpp"

#include <Lightweight/DataMapper/Pool.hpp>
#include <Lightweight/Driver/Dispatch.hpp>
#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace Lightweight;
using namespace std::string_view_literals;

struct RoutingOwner
{
    Field<int64_t, PrimaryKey::ServerSideAutoIncrement> id;
    Field<SqlAnsiString<30>> name;
};

struct RoutingItem
{
    Field<int64_t, PrimaryKey::ServerSideAutoIncrement> id;
    Field<SqlAnsiString<30>> label;
    BelongsTo<Member(RoutingOwner::id), SqlRealName { "owner_id" }> owner;
};

struct RoutingChild;

struct RoutingParent
{
    Field<int64_t, PrimaryKey::ServerSideAutoIncrement> id;
    Field<SqlAnsiString<30>> name;
    HasMany<RoutingChild> children;
};

struct RoutingChild
{
    Field<int64_t, PrimaryKey::ServerSideAutoIncrement> id;
    Field<SqlAnsiString<30>> label;
    BelongsTo<Member(RoutingParent::id), SqlRealName { "parent_id" }> parent;
};

namespace
{
constexpr auto SingleConnectionPoolConfig = PoolConfig {
    .initialSize = 1,
    .maxSize = 1,
    .growthStrategy = GrowthStrategy::BoundedWait,
};

constexpr auto OverflowOfTwoConfig = PoolConfig {
    .initialSize = 0,
    .maxSize = 2,
    .growthStrategy = GrowthStrategy::BoundedOverflow,
};

// Checks that loading the owner of @p item is refused by the unshared in-memory source: QueryFailed, exactly one
// warning saying why, and no connection opened for it.
void CheckLoadRefusedWithoutConnecting(RoutingItem const& item)
{
    auto const capture = CapturingWarningLogger {};
    auto const owner = item.owner.Record();
    REQUIRE_FALSE(owner.has_value());
    if (owner.has_value())
        return;
    CHECK(owner.error() == RelationError::QueryFailed);
    CHECK(capture.CountWarningsContaining(detail::UnsharedInMemoryLoadMessage) == 1);
    CHECK(capture.ConnectionsOpened() == 0);
}

// Seeds one owner and one item referencing it, returning the item's id.
int64_t SeedOwnerAndItem(DataMapper& dm, std::string_view ownerName)
{
    dm.CreateTables<RoutingOwner, RoutingItem>();
    auto owner = RoutingOwner { .id = {}, .name = SqlAnsiString<30> { ownerName } };
    dm.Create(owner);
    auto item = RoutingItem { .id = {}, .label = "item", .owner = owner };
    dm.Create(item);
    return item.id.Value();
}
} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a record read through a second database loads its relations from there",
                 "[DataMapper][BelongsTo]")
{
    auto const otherFile = ScopedDatabaseFile { "relation-routing-other.db" }; // before the mappers: removed after them
    auto const other = DefaultConnectInfoOnDatabase(otherFile.Path());
    if (!other)
    {
        SKIP("needs a second, independent database; trivially a second SQLite file");
        return; // SKIP throws; the return makes the check visible to the optional-access analysis
    }

    auto dmDefault = DataMapper {};
    std::ignore = SeedOwnerAndItem(dmDefault, "from-default");

    auto dmOther = DataMapper { other };
    auto const itemId = SeedOwnerAndItem(dmOther, "from-other");

    auto item = dmOther.QuerySingle<RoutingItem>(itemId);
    REQUIRE(item.has_value());
    if (!item.has_value())
        return;
    auto again = *item; // a second record with its relation still unloaded, for after the switch below
    CHECK(item->owner->name.Value() == "from-other");

    // A mapper with a connect info of its own does not follow the default, so switching the
    // default does not concern its records.
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    SqlConnection::SetDefaultConnectInfo(AnotherConnectInfoForTheSameDatabase(SqlConnection::DefaultConnectInfo()));
    CHECK(again.owner->name.Value() == "from-other");
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a second database that can no longer be reached reports QueryFailed",
                 "[DataMapper][BelongsTo]")
{
    auto const otherDirectory = std::filesystem::path { "relation-routing-unreachable" };
    auto const other = DefaultConnectInfoOnDatabase(otherDirectory / "other.db");
    if (!other)
    {
        SKIP("needs a second database that can be made unreachable; trivially a SQLite file in a removed directory");
        return; // SKIP throws; the return makes the check visible to the optional-access analysis
    }

    std::filesystem::remove_all(otherDirectory);
    std::filesystem::create_directory(otherDirectory);
    auto const removeDirectory = detail::Finally([&] { std::filesystem::remove_all(otherDirectory); });

    auto item = std::optional<RoutingItem> {};
    {
        auto dmOther = DataMapper { other };
        item = dmOther.QuerySingle<RoutingItem>(SeedOwnerAndItem(dmOther, "from-other"));
    } // disconnects, so the file can be removed on every platform
    REQUIRE(item.has_value());
    if (!item.has_value())
        return;

    // Without its directory, SQLite cannot open (or create) the file, so connecting for the load fails.
    std::filesystem::remove_all(otherDirectory);
    CHECK(item->owner.Record().error() == RelationError::QueryFailed);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a pooled record borrows its load connection from the pool",
                 "[DataMapper][BelongsTo][Pool]")
{
    auto dm = DataMapper {};
    auto const itemId = SeedOwnerAndItem(dm, "owner");

    auto pool = Pool<OverflowOfTwoConfig> {};
    auto item = pool.Acquire()->QuerySingle<RoutingItem>(itemId); // its connection goes back to the pool
    REQUIRE(item.has_value());
    if (!item.has_value())
        return;

    // Take that connection out again, so the pool is empty when the relation is touched: a load that
    // borrows from this pool has to make the pool's second connection, and leaves it idle there. Any
    // other connection a load could run on - a thread-local, a one-off - leaves the pool empty.
    auto const held = pool.Acquire();
    REQUIRE(pool.IdleCount() == 0);
    CHECK(item->owner->name.Value() == "owner");
    CHECK(pool.IdleCount() == 1);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a pooled record outliving its pool loads on a connection of its own",
                 "[DataMapper][BelongsTo][Pool]")
{
    auto dm = DataMapper {};
    auto const itemId = SeedOwnerAndItem(dm, "owner");

    auto item = [&] {
        auto pool = Pool<OverflowOfTwoConfig> {};
        return pool.Acquire()->QuerySingle<RoutingItem>(itemId);
    }();
    REQUIRE(item.has_value());
    if (!item.has_value())
        return;

    CHECK(item->owner->name.Value() == "owner");
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a load does not wait for a pool its caller keeps exhausted",
                 "[DataMapper][BelongsTo][Pool]")
{
    auto dm = DataMapper {};
    auto const itemId = SeedOwnerAndItem(dm, "owner");

    auto pool = Pool<SingleConnectionPoolConfig> {};
    auto const held = pool.Acquire(); // the pool's only connection, kept for the whole test
    auto item = held->QuerySingle<RoutingItem>(itemId);
    REQUIRE(item.has_value());
    if (!item.has_value())
        return;

    // Waiting for a pooled connection here would wait for `held` - forever. The load runs on a
    // one-off connection instead.
    CHECK(item->owner->name.Value() == "owner");
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a load inside HasMany::Each runs on a connection of its own",
                 "[DataMapper][HasMany]")
{
    auto dm = DataMapper {};
    dm.CreateTables<RoutingParent, RoutingChild>();
    auto parent = RoutingParent { .id = {}, .name = "parent", .children = {} };
    dm.Create(parent);
    for (auto const label: { "a"sv, "b"sv, "c"sv })
    {
        auto child = RoutingChild { .id = {}, .label = SqlAnsiString<30> { label }, .parent = parent };
        dm.Create(child);
    }

    auto loaded = dm.QuerySingle<RoutingParent>(parent.id.Value());
    REQUIRE(loaded.has_value());
    if (!loaded.has_value())
        return;

    // Each() keeps its cursor open while calling back. A relation touched from the callback used to
    // run on that same connection - which SQL Server rejects without MARS ("Connection is busy with
    // results for another command") - and to be installed before the row was fetched, so it loaded
    // with a default-constructed key.
    SECTION("BelongsTo of each child")
    {
        auto parentNames = std::vector<std::string> {};
        CHECK(loaded->children
                  .Each([&](RoutingChild const& child) {
                      parentNames.emplace_back(std::string { child.parent->name.Value() });
                  })
                  .has_value());
        CHECK(parentNames == std::vector<std::string> { "parent", "parent", "parent" });
    }

    SECTION("HasMany::Count of the same relation")
    {
        auto counts = std::vector<size_t> {};
        CHECK(loaded->children
                  .Each([&](RoutingChild const& /*child*/) {
                      auto again = dm.QuerySingle<RoutingParent>(parent.id.Value());
                      REQUIRE(again.has_value());
                      if (!again.has_value())
                          return;
                      counts.push_back(again->children.Count().value_or(0));
                  })
                  .has_value());
        CHECK(counts == std::vector<size_t> { 3, 3, 3 });
    }
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a record read before the default connection string changed does not load",
                 "[DataMapper][BelongsTo][Pool]")
{
    auto dm = DataMapper {};
    auto const itemId = SeedOwnerAndItem(dm, "owner");

    auto pool = Pool<SingleConnectionPoolConfig> {};
    auto fromPlain = dm.QuerySingle<RoutingItem>(itemId);
    auto fromPool = pool.Acquire()->QuerySingle<RoutingItem>(itemId);
    REQUIRE(fromPlain.has_value());
    REQUIRE(fromPool.has_value());
    if (!fromPlain.has_value() || !fromPool.has_value())
        return;
    auto const fromPlainAfterReturn = *fromPlain; // copies with their relations still unloaded
    auto const fromPoolAfterReturn = *fromPool;

    // Another connect info for the same database: the switch is what matters, not where it points. The
    // loads below are not attempted: the relations are marked outdated without connecting anywhere.
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    auto const previous = SqlConnectInfo { SqlConnection::DefaultConnectInfo() };
    SqlConnection::SetDefaultConnectInfo(AnotherConnectInfoForTheSameDatabase(previous));

    SECTION("a record read through a plain mapper")
    {
        auto const owner = fromPlain->owner.Record();
        REQUIRE_FALSE(owner.has_value());
        CHECK(owner.error() == RelationError::Outdated);
    }
    SECTION("a record read through a pooled mapper")
    {
        auto const owner = fromPool->owner.Record();
        REQUIRE_FALSE(owner.has_value());
        CHECK(owner.error() == RelationError::Outdated);
    }
    SECTION("an outdated relation stays outdated, even once the default is switched back")
    {
        REQUIRE(fromPlain->owner.Record().error() == RelationError::Outdated);
        SqlConnection::SetDefaultConnectInfo(previous);
        auto const owner = fromPlain->owner.Record();
        REQUIRE_FALSE(owner.has_value());
        CHECK(owner.error() == RelationError::Outdated);
    }
    SECTION("the -> shortcut reports it as SqlRequireLoadedError")
    {
        try
        {
            std::ignore = fromPlain->owner->name;
            FAIL("expected SqlRequireLoadedError");
        }
        catch (SqlRequireLoadedError const& error)
        {
            CHECK(error.Error() == RelationError::Outdated);
        }
    }
    SECTION("switching back to the connect info the records were read with loads again")
    {
        SqlConnection::SetDefaultConnectInfo(previous);
        CHECK(fromPlainAfterReturn.owner->name.Value() == "owner");
        CHECK(fromPoolAfterReturn.owner->name.Value() == "owner");
    }
}

TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a mapper on a non-default connect info loads from its own database",
                 "[DataMapper][BelongsTo]")
{
    auto const otherFile = ScopedDatabaseFile { UniqueTempPath("relation-routing-own", ".db") }; // removed last
    auto const other = DefaultConnectInfoOnDatabase(otherFile.Path());
    if (!other)
    {
        SKIP("the default is not SQLite: a second database is a second SQLite file here");
        return; // SKIP throws; the return makes the check visible to the optional-access analysis
    }
    auto dmDefault = DataMapper {};
    std::ignore = SeedOwnerAndItem(dmDefault, "from-default");
    auto item = std::optional<RoutingItem> {};
    {
        auto dmOther = DataMapper { other };
        item = dmOther.QuerySingle<RoutingItem>(SeedOwnerAndItem(dmOther, "from-other"));
    } // the mapper is gone; its records still load
    REQUIRE(item.has_value());
    if (!item.has_value())
        return;
    CHECK(item->owner->name.Value() == "from-other");
}

// Review Focus 1: the default itself is a private in-memory database, and a pooled connection holds rows of its own
TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a private in-memory database never loads another database's rows",
                 "[DataMapper][BelongsTo]")
{
    if (SqlConnection {}.DriverId() != SqlDriverId::Sqlite3)
        SKIP("runs on sqlite3-native"); // before any SqliteConnectInfo is connected
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    SqlConnection::SetDefaultConnectInfo(SqliteConnectInfo { .database = ":memory:" });
    auto pool = Pool<SingleConnectionPoolConfig> {};
    auto pooledItem = std::optional<RoutingItem> {};
    {
        auto pooled = pool.Acquire();
        pooledItem = pooled->QuerySingle<RoutingItem>(SeedOwnerAndItem(pooled.Get(), "pool-db"));
    }
    auto dm = DataMapper {}; // another private database, same connect info
    auto const item = dm.QuerySingle<RoutingItem>(SeedOwnerAndItem(dm, "mapper-db"));
    REQUIRE(item.has_value());
    REQUIRE(pooledItem.has_value());
    if (!item.has_value() || !pooledItem.has_value())
        return;
    SECTION("a record read through a plain mapper")
    {
        CheckLoadRefusedWithoutConnecting(*item);
    }
    SECTION("a record read through a pooled mapper")
    {
        CheckLoadRefusedWithoutConnecting(*pooledItem);
    }
    CHECK(pool.IdleCount() == 1);
}

// The remedy UnsharedInMemoryLoadMessage recommends: a shared-cache in-memory database is one database for every
// connection of the process, so a relation of a record read through one mapper loads on another connection.
TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a shared-cache in-memory database loads on a connection of its own",
                 "[DataMapper][BelongsTo]")
{
    if (SqlConnection {}.DriverId() != SqlDriverId::Sqlite3)
        SKIP("runs on sqlite3-native");
    auto const shared = SqliteConnectInfo {
        .database = "file::memory:?cache=shared",
        .flags = SqliteOpenFlags::ReadWrite | SqliteOpenFlags::Create | SqliteOpenFlags::Uri,
    };
    CHECK_FALSE(IsPrivateInMemoryDatabase(shared));

    auto dm = DataMapper { shared }; // keeps the database alive: it lives as long as one connection to it
    auto const itemId = SeedOwnerAndItem(dm, "shared-owner");

    auto other = SqlConnection { shared };
    auto stmt = SqlStatement { other };
    CHECK(stmt.ExecuteDirectScalar<int64_t>(R"(SELECT COUNT(*) FROM "RoutingOwner")").value_or(0) == 1);

    auto const capture = CapturingWarningLogger {};
    auto const item = dm.QuerySingle<RoutingItem>(itemId);
    REQUIRE(item.has_value());
    if (!item.has_value())
        return;
    auto const owner = item->owner.Record();
    REQUIRE(owner.has_value());
    if (!owner.has_value())
        return;
    CHECK(owner->get().name.Value() == "shared-owner");
    CHECK(capture.ConnectionsOpened() == 1); // the load connected for itself, to the same database
}

namespace
{
// Seeds an owner and an item through @p dm, on a private in-memory database, and reads the item's owner three times,
// each read refused with QueryFailed.
void ReadAnOwnerThreeTimes(DataMapper& dm)
{
    auto const item = dm.QuerySingle<RoutingItem>(SeedOwnerAndItem(dm, "owner"));
    REQUIRE(item.has_value());
    if (!item.has_value())
        return;
    for ([[maybe_unused]] auto const read: std::views::iota(0, 3))
    {
        auto const owner = item->owner.Record();
        REQUIRE_FALSE(owner.has_value());
        if (!owner.has_value())
            CHECK(owner.error() == RelationError::QueryFailed);
    }
}
} // namespace

// Review Focus 5: iterating many records of a private in-memory mapper and touching a relation of each warns once per
// mapper, not once per access; every access still fails. Runs wherever the SQLite3 driver is built: the test sets its own
// native default, and restores the previous one.
TEST_CASE_METHOD(SqlTestFixture,
                 "Relation loading: a private in-memory mapper warns once however often a relation is read",
                 "[DataMapper]")
{
    if (!Driver::IsEnabled(SqlDriverId::Sqlite3))
        SKIP("needs the SQLite3 driver: the private in-memory database is a native one");
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    SqlConnection::SetDefaultConnectInfo(SqliteConnectInfo { .database = ":memory:" });
    auto const capture = CapturingWarningLogger {};
    auto const warnings = [&] {
        return capture.CountWarningsContaining("file::memory:?cache=shared");
    };
    SECTION("a plain mapper")
    {
        {
            auto dm = DataMapper {};
            ReadAnOwnerThreeTimes(dm);
        }
        CHECK(warnings() == 1);
        {
            auto dm = DataMapper {}; // a second mapper warns once more
            ReadAnOwnerThreeTimes(dm);
        }
        CHECK(warnings() == 2);
    }
    SECTION("a pooled mapper")
    {
        auto pool = Pool<SingleConnectionPoolConfig> {};
        {
            auto pooled = pool.Acquire();
            ReadAnOwnerThreeTimes(pooled.Get());
        }
        CHECK(warnings() == 1);
        {
            auto pooled = pool.Acquire(); // the same pooled mapper, so the same source: no second warning
            auto const item = pooled->QuerySingle<RoutingItem>(1);
            REQUIRE(item.has_value());
            if (item.has_value())
                CHECK_FALSE(item->owner.Record().has_value());
        }
        CHECK(warnings() == 1);
        CHECK(pool.IdleCount() == 1);
    }
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
// Decision 12: SetDefaultDataSource flattens the data source into a connection string, so the default is that string,
// not the data source. A mapper opened from the data source itself does not follow the default: its relation loads
// reconnect from the data source instead of going through the process-wide pool.
TEST_CASE("Relation routing: a mapper opened from the DSN of SetDefaultDataSource does not follow the default",
          "[DataMapper][SqlConnectInfo]")
{
    auto const restoreDefault = ScopedDefaultConnectInfo {};
    auto const dsn = SqlConnectionDataSource { .datasource = "RoutingDsn", .username = "user", .password = "secret" };
    SqlConnection::SetDefaultDataSource(dsn);
    CHECK_FALSE(detail::FollowsDefaultConnectInfo(SqlConnectInfo { dsn }));
    CHECK(detail::FollowsDefaultConnectInfo(SqlConnectInfo { dsn.ToConnectionString() }));
}
#endif
