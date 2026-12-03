// SPDX-License-Identifier: Apache-2.0

// The coexistence tests: an ODBC and a native DataMapper used side by side on the same record types, and one SQLite
// file written and read through both drivers in turn. Needs both drivers, so it is built only in a dual build.

#include "CapturingWarningLogger.hpp"
#include "CrossDriverSupport.hpp"

#include <Lightweight/DataBinder/SqlDateTime.hpp>
#include <Lightweight/DataBinder/SqlFixedString.hpp>
#include <Lightweight/DataBinder/SqlGuid.hpp>
#include <Lightweight/DataBinder/StdOptional.hpp>
#include <Lightweight/DataMapper/DataMapper.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

using namespace Lightweight;

/// An owner record, written through both drivers.
struct CoexistOwner
{
    Field<int64_t, PrimaryKey::ServerSideAutoIncrement> id;
    Field<SqlAnsiString<30>> name;
    Field<SqlGuid> tag;
    Field<std::optional<SqlDateTime>> seen;
    Field<double> score;
};

/// An item of an owner; its relation is loaded through the connection of the mapper that read the item.
struct CoexistItem
{
    Field<int64_t, PrimaryKey::ServerSideAutoIncrement> id;
    Field<SqlAnsiString<30>> label;
    BelongsTo<Member(CoexistOwner::id), SqlRealName { "owner_id" }> owner;
};

namespace
{

/// 2025-03-14 13:59:30.123 — millisecond precision, which the SQLite ODBC driver keeps.
inline constexpr auto CoexistSeen =
    SqlDateTime { std::chrono::year { 2025 },       std::chrono::March,          std::chrono::day { 14 },
                  std::chrono::hours { 13 },        std::chrono::minutes { 59 }, std::chrono::seconds { 30 },
                  std::chrono::milliseconds { 123 } };

} // namespace

TEST_CASE("Coexistence: an ODBC and a native DataMapper interleave the same record types", "[Coexistence]")
{
    auto const online = TemporaryDatabase {};
    auto const offline = TemporaryDatabase {};
    auto odbc = DataMapper { online.Open(SqlDriverId::Odbc) }; // SKIPs without a sqlite3 entry
    auto native = DataMapper { offline.Open(SqlDriverId::Sqlite3) };
    CHECK(odbc.Connection().DriverId() == SqlDriverId::Odbc);
    CHECK(native.Connection().DriverId() == SqlDriverId::Sqlite3);
    odbc.CreateTables<CoexistOwner, CoexistItem>();
    native.CreateTables<CoexistOwner, CoexistItem>();

    auto onlineOwner =
        CoexistOwner { .id = {}, .name = "online", .tag = SqlGuid::Create(), .seen = CoexistSeen, .score = 1.0 };
    auto offlineOwner =
        CoexistOwner { .id = {}, .name = "offline", .tag = SqlGuid::Create(), .seen = std::nullopt, .score = 2.0 };
    odbc.Create(onlineOwner); // interleaved: ODBC, native, ODBC, native
    native.Create(offlineOwner);
    auto onlineItem = CoexistItem { .id = {}, .label = "a", .owner = onlineOwner };
    auto offlineItem = CoexistItem { .id = {}, .label = "b", .owner = offlineOwner };
    odbc.Create(onlineItem);
    native.Create(offlineItem);
    onlineOwner.score = 1.5;
    odbc.Update(onlineOwner);

    auto const readOnline = odbc.QuerySingle<CoexistItem>(onlineItem.id.Value());
    auto const readOffline = native.QuerySingle<CoexistItem>(offlineItem.id.Value());
    auto const& onlineRead = UnwrapOptional(readOnline);
    auto const& offlineRead = UnwrapOptional(readOffline);
    // Each lazy load is routed to its own database and driver: it connects through the driver of the mapper that read
    // the record.
    {
        auto const opened = CapturingWarningLogger {};
        CHECK(onlineRead.owner->name.Value() == "online");
        CHECK(opened.DriversOpened() == std::vector { SqlDriverId::Odbc });
    }
    {
        auto const opened = CapturingWarningLogger {};
        CHECK(offlineRead.owner->name.Value() == "offline");
        CHECK(opened.DriversOpened() == std::vector { SqlDriverId::Sqlite3 });
    }
    CHECK(onlineRead.owner->score.Value() == 1.5);
    CHECK(offlineRead.owner->score.Value() == 2.0);
    CHECK(odbc.Query<CoexistOwner>().Count() == 1);
    CHECK(native.Query<CoexistOwner>().Count() == 1);
    CHECK(native.Delete(offlineItem) == 1);
    CHECK(odbc.Query<CoexistItem>().Count() == 1);
    CHECK(native.Query<CoexistItem>().Count() == 0);
}

TEST_CASE("Coexistence: going offline and back — one file written and read through both drivers", "[Coexistence]")
{
    auto const database = TemporaryDatabase {};
    auto const tag = SqlGuid::Create();
    auto itemId = std::int64_t {};
    {
        auto odbc = DataMapper { database.Open(SqlDriverId::Odbc) };
        odbc.CreateTables<CoexistOwner, CoexistItem>();
        auto owner = CoexistOwner { .id = {}, .name = "online", .tag = tag, .seen = CoexistSeen, .score = 1.5 };
        odbc.Create(owner);
        auto item = CoexistItem { .id = {}, .label = "a", .owner = owner };
        odbc.Create(item);
        itemId = item.id.Value();
    } // closed before the native side opens the file
    {
        auto native = DataMapper { SqliteConnectInfo { .database = Utf8Path(database.Path()) } };
        auto const item = native.QuerySingle<CoexistItem>(itemId);
        auto owner = *UnwrapOptional(item).owner;
        CHECK(owner.name.Value() == "online");
        CHECK(owner.tag.Value() == tag);
        CHECK(owner.seen.Value() == CoexistSeen);
        CHECK(owner.score.Value() == 1.5);
        owner.name = "offline";
        native.Update(owner);
    }
    {
        auto odbc = DataMapper { database.Open(SqlDriverId::Odbc) };
        auto const item = odbc.QuerySingle<CoexistItem>(itemId);
        CHECK(UnwrapOptional(item).owner->name.Value() == "offline");
    }
}
