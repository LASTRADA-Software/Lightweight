// SPDX-License-Identifier: Apache-2.0
//
// The on-disk proof: a value written through one driver reads back the same through the other, and is stored the
// same whichever driver wrote it. Built only when both the ODBC and the SQLite3 driver are enabled.

#include "CrossDriverSupport.hpp"

#include <Lightweight/DataBinder/BasicStringBinder.hpp>
#include <Lightweight/DataBinder/Primitives.hpp>
#include <Lightweight/DataBinder/SqlBinary.hpp>
#include <Lightweight/DataBinder/SqlDateTime.hpp>
#include <Lightweight/DataBinder/SqlDynamicBinary.hpp>
#include <Lightweight/DataBinder/SqlDynamicNumeric.hpp>
#include <Lightweight/DataBinder/SqlDynamicString.hpp>
#include <Lightweight/DataBinder/SqlFixedString.hpp>
#include <Lightweight/DataBinder/SqlGuid.hpp>
#include <Lightweight/DataBinder/SqlNumeric.hpp>
#include <Lightweight/DataBinder/SqlText.hpp>
#include <Lightweight/DataBinder/SqlVariant.hpp>
#include <Lightweight/DataBinder/StdOptional.hpp>
#include <Lightweight/DataBinder/StdString.hpp>
#include <Lightweight/DataBinder/StdStringView.hpp>
#include <Lightweight/DataBinder/StringLiteral.hpp>
#include <Lightweight/SqlColumnTypeDefinitions.hpp>
#include <Lightweight/SqlTransaction.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

using namespace Lightweight;

TEST_CASE("CrossDriver: arithmetic types", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    CheckCrossDriverRoundTrip(Bool {}, true);
    CheckCrossDriverRoundTrip(Bool {}, false);
    CheckCrossDriverRoundTrip(Char { 1 }, 'x');
    CheckCrossDriverRoundTrip(Tinyint {}, std::int8_t { 127 });
    CheckCrossDriverRoundTrip(Tinyint {}, std::int8_t { 0 });
    CheckCrossDriverRoundTrip(Tinyint {}, std::uint8_t { 255 });
    CheckCrossDriverRoundTrip(Smallint {}, (std::numeric_limits<std::int16_t>::min)());
    CheckCrossDriverRoundTrip(Integer {}, std::uint16_t { 65535 });
    CheckCrossDriverRoundTrip(Integer {}, (std::numeric_limits<std::int32_t>::min)());
    CheckCrossDriverRoundTrip(Bigint {}, std::uint32_t { 1 });
    CheckCrossDriverRoundTrip(Bigint {}, std::uint32_t { 2147483647 });
    CheckCrossDriverRoundTrip(Bigint {}, (std::numeric_limits<std::int64_t>::min)());
    CheckCrossDriverRoundTrip(Bigint {}, (std::numeric_limits<std::int64_t>::max)());
    CheckCrossDriverRoundTrip(Bigint {}, std::uint64_t { 0x8000'0000'0000'0001 });
    CheckCrossDriverRoundTrip(Bigint {}, (std::numeric_limits<std::uint64_t>::max)());
    CheckCrossDriverRoundTrip(Real { .precision = 24 }, 1.5F);
    CheckCrossDriverRoundTrip(Real { .precision = 53 }, 0.1);
    CheckCrossDriverRoundTrip(Real { .precision = 53 }, -1e308);
    CheckCrossDriverRoundTrip(Integer {}, std::optional<int> {});
    CheckCrossDriverRoundTrip(Integer {}, std::optional<int> { 42 });
}

// A negative std::int8_t and a std::uint32_t above INT32_MAX are stored as the value bound by both drivers: the ODBC
// binders stage them through 64 bits on SQLite (whose driver does not convert SQL_C_STINYINT and SQL_C_ULONG over
// their range), the native driver binds the value itself.
TEST_CASE("CrossDriver: int8_t and uint32_t are stored as bound by both drivers", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    auto const stored = [](SqlColumnTypeDefinition const& type, auto value, std::string_view expected) {
        auto const forms = StoredFormsOf(type, value);
        INFO(expected);
        CHECK(forms.writtenByOdbc == expected);
        CHECK(forms.writtenByNative == expected);
    };
    stored(Tinyint {}, std::int8_t { -128 }, "integer:-128");
    stored(Tinyint {}, std::int8_t { -1 }, "integer:-1");
    stored(Bigint {}, std::uint32_t { 2147483648U }, "integer:2147483648");
    stored(Bigint {}, (std::numeric_limits<std::uint32_t>::max)(), "integer:4294967295");
}

// The rows earlier versions stored through the SQLite ODBC driver (an int8_t -128..-1 as 128..255, a uint32_t above
// INT32_MAX as its negative 32-bit pattern) read back as written on both drivers, through ODBC per row and from the
// block prefetch alike; a value in neither range fails with 22003.
TEST_CASE("CrossDriver: int8_t and uint32_t read the rows earlier versions stored", "[CrossDriver]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "i8" INTEGER, "u32" INTEGER);
           INSERT INTO "t" VALUES (1, 128, -2147483648), (2, 255, -1), (3, -128, 4294967295), (4, 256, 4294967296);)"
    };
    struct Outcome
    {
        std::string int8;
        std::string uint32;
        auto operator<=>(Outcome const&) const = default;
    };
    auto const outcomeOf = [&](SqlDriverId driver, std::size_t prefetchDepth, int id) {
        auto connection = database.Open(driver);
        connection.SetDefaultPrefetchDepth(prefetchDepth);
        auto stmt = SqlStatement { connection };
        auto const read = [&]<typename T>(std::string_view column) -> std::string {
            try
            {
                auto cursor = stmt.ExecuteDirect(std::format(R"(SELECT "{}" FROM "t" WHERE "id" = {})", column, id));
                REQUIRE(cursor.FetchRow());
                return std::to_string(cursor.GetColumn<T>(1));
            }
            catch (SqlException const& error)
            {
                return "error " + error.info().sqlState;
            }
        };
        return Outcome { .int8 = read.template operator()<std::int8_t>("i8"),
                         .uint32 = read.template operator()<std::uint32_t>("u32") };
    };
    auto const expected = std::array {
        Outcome { .int8 = "-128", .uint32 = "2147483648" },
        Outcome { .int8 = "-1", .uint32 = "4294967295" },
        Outcome { .int8 = "-128", .uint32 = "4294967295" },
        Outcome { .int8 = "error 22003", .uint32 = "error 22003" },
    };
    for (auto const id: { 1, 2, 3, 4 })
    {
        INFO(std::format("row {}", id));
        auto const& want = expected[static_cast<std::size_t>(id - 1)];
        CHECK(outcomeOf(SqlDriverId::Sqlite3, 1, id) == want);
        CHECK(outcomeOf(SqlDriverId::Odbc, 1, id) == want);
        CHECK(outcomeOf(SqlDriverId::Odbc, PrefetchDepthDefault, id) == want);
    }
}

// A NULL read through GetColumn(index, T*) makes the target its empty value whatever it held before: through ODBC on
// the block-prefetched path (on for ODBC SQLite) as on the per-row one, and on the native driver, which has no block
// prefetch. Nullable targets reset to nullopt / NULL, any other target to T {}.
TEST_CASE("CrossDriver: GetColumn(index, T*) makes the target its empty value on NULL, on both drivers", "[CrossDriver]")
{
    auto const database =
        TemporaryDatabase { R"(CREATE TABLE "t"("v" INTEGER, "s" TEXT); INSERT INTO "t" VALUES (NULL, NULL))" };
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("driver {}", Driver::NameOf(driver)));
        auto connection = database.Open(driver);
        if (driver == SqlDriverId::Odbc)
            REQUIRE(connection.SupportsNativeRowArrayFetch()); // the block-prefetched path is covered too
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(R"(SELECT "v", "v", "v", "s" FROM "t")");
        REQUIRE(cursor.FetchRow());
        auto optional = std::optional<int> { 1 };
        CHECK_FALSE(cursor.GetColumn(1, &optional));
        CHECK(optional == std::nullopt);
        auto variant = SqlVariant { 1 };
        CHECK_FALSE(cursor.GetColumn(2, &variant));
        CHECK(variant.IsNull());
        auto integer = 42;
        CHECK_FALSE(cursor.GetColumn(3, &integer));
        CHECK(integer == 0);
        auto text = std::string { "stale" };
        CHECK_FALSE(cursor.GetColumn(4, &text));
        CHECK(text.empty());
    }
}

TEST_CASE("CrossDriver: dates and times", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    using namespace std::chrono;
    auto const otherDate = SqlDate { 2024y, February, 1d };
    auto const otherTime = SqlTime { 1h, 2min, 3s };
    auto const otherDateTime = SqlDateTime { 2000y, May, 5d, 5h, 5min, 5s };
    CheckCrossDriverRoundTrip(Date {}, SqlDate { 2025y, March, 14d }, otherDate);
    CheckCrossDriverRoundTrip(Date {}, SqlDate { 1y, January, 1d }, otherDate);
    CheckCrossDriverRoundTrip(Date {}, SqlDate { 9999y, December, 31d }, otherDate);
    CheckCrossDriverRoundTrip(Time {}, SqlTime { 13h, 59min, 26s }, otherTime);
    CheckCrossDriverRoundTrip(Time {}, SqlTime { 0h, 0min, 0s }, otherTime);
    CheckCrossDriverRoundTrip(DateTime {}, SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s }, otherDateTime);
    CheckCrossDriverRoundTrip(DateTime {}, SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 123ms }, otherDateTime);
    CheckCrossDriverRoundTrip(Timestamp {}, SqlDateTime { 1970y, January, 1d, 0h, 0min, 0s }, otherDateTime);
    CheckCrossDriverRoundTrip(DateTime {}, std::optional<SqlDateTime> {}, std::optional<SqlDateTime> { otherDateTime });
    CheckCrossDriverRoundTrip(Date {}, std::optional<SqlDate> { SqlDate { 2025y, March, 14d } }, std::optional<SqlDate> {});
    CheckCrossDriverRoundTrip(Time {}, std::optional<SqlTime> {}, std::optional<SqlTime> { otherTime });
    // Years the stored text spells with other than four digits: the ODBC SQLite driver writes and reads them the same.
    CheckCrossDriverRoundTrip(Date {}, SqlDate { 0y, March, 14d }, otherDate);
    CheckCrossDriverRoundTrip(Date {}, SqlDate { 10000y, March, 14d }, otherDate);
    CheckCrossDriverRoundTrip(Date {}, SqlDate { 32767y, December, 31d }, otherDate);
    CheckCrossDriverRoundTrip(DateTime {}, SqlDateTime { 10000y, March, 14d, 1h, 1min, 1s }, otherDateTime);
}

// The time_point binder only reads (it has no parameter or output-column binder): a timestamp written through either
// driver reads back as the same time point through the native driver, via GetColumn. Not read through ODBC: on the
// ODBC SQLite driver GetColumn<time_point> returns the epoch whichever driver wrote the cell (a defect of the ODBC
// binder that predates the native driver, reported separately).
TEST_CASE("CrossDriver: a stored timestamp reads back as a std::chrono time_point", "[CrossDriver]")
{
    using namespace std::chrono;
    CrossDriverDetail::RequireOdbcSqlite();
    auto const expected = system_clock::time_point { sys_days { 2025y / March / 14d } + 13h + 59min + 26s + 123ms };
    for (auto const writer: CrossDriverDetail::Drivers)
    {
        auto const reader = SqlDriverId::Sqlite3;
        INFO(std::format("written by {}, read by {}", Driver::NameOf(writer), Driver::NameOf(reader)));
        auto const database = TemporaryDatabase {};
        CrossDriverDetail::Write(
            database, writer, SqlColumnTypeDefinitions::DateTime {}, SqlDateTime { SqlDateTime { expected } });
        auto connection = database.Open(reader);
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(R"(SELECT "value" FROM "cross_driver")");
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<system_clock::time_point>(1) == expected);
    }
}

// Finer than the stored precision: both drivers must store the same text; what is read back is that text's value.
TEST_CASE("CrossDriver: sub-millisecond timestamps are stored identically", "[CrossDriver]")
{
    using namespace std::chrono;
    auto const value = SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 123'456'789ns };
    auto const forms = StoredFormsOf(SqlColumnTypeDefinitions::DateTime {}, value);
    CHECK(forms.writtenByNative == forms.writtenByOdbc);
    CHECK(forms.writtenByOdbc.starts_with("text:'2025-03-14"));
}

// The ODBC SQLite driver stores a time of day without its fraction (the SQL_TIME_STRUCT it binds has none); the native
// driver stores the same text, so a SqlTime with microseconds loses them on both. Pinned, so a change on either side
// is noticed; whether to keep the fraction is the owner's decision.
TEST_CASE("CrossDriver: the fraction of a time of day is not stored by either driver", "[CrossDriver]")
{
    using namespace std::chrono;
    auto const forms = StoredFormsOf(SqlColumnTypeDefinitions::Time {}, SqlTime { 13h, 59min, 26s, 123'456us });
    CHECK(forms.writtenByOdbc == "text:'13:59:26'");
    CHECK(forms.writtenByNative == forms.writtenByOdbc);
}

// The fraction is TRUNCATED to milliseconds by the ODBC SQLite driver, not rounded, and does not carry into the
// seconds: .1239 s is .123 (rounding would give .124), .9999 s is .999 (rounding would carry into the next second,
// minute, hour, day, month). The native driver stores exactly the same text; read off the ODBC path.
TEST_CASE("CrossDriver: the millisecond is truncated, never rounded or carried", "[CrossDriver]")
{
    using namespace std::chrono;
    using namespace SqlColumnTypeDefinitions;
    auto const check = [](SqlDateTime const& value, std::string_view expected) {
        INFO(expected);
        auto const forms = StoredFormsOf(DateTime {}, value);
        CHECK(forms.writtenByOdbc == expected);
        CHECK(forms.writtenByNative == forms.writtenByOdbc);
    };
    check(SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 123'900'000ns }, "text:'2025-03-14 13:59:26.123'");
    check(SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 999'900'000ns }, "text:'2025-03-14 13:59:26.999'");
    check(SqlDateTime { 2025y, March, 31d, 23h, 59min, 59s, 999'900'000ns }, "text:'2025-03-31 23:59:59.999'");
    check(SqlDateTime { 2025y, March, 31d, 23h, 59min, 59s, 999'500'000ns }, "text:'2025-03-31 23:59:59.999'");
    check(SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s, 100'000ns }, "text:'2025-03-14 13:59:26.000'");
}

TEST_CASE("CrossDriver: numerics and GUIDs", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    using Money = SqlNumeric<10, 2>;
    auto const money = Decimal { .precision = 10, .scale = 2 };
    CheckCrossDriverRoundTrip(money, Money { 12345.67 }, Money { 1.0 });
    CheckCrossDriverRoundTrip(money, Money { -0.01 }, Money { 1.0 });
    CheckCrossDriverRoundTrip(money, std::optional<Money> {}, std::optional<Money> { Money { 1.0 } });
    auto const dynamic = [](std::string_view text) {
        return UnwrapOptional(SqlDynamicNumeric::FromString(text, 10, 2));
    };
    // SqlDynamicNumeric has no bound output column on ODBC (only GetColumn): that one read is skipped.
    CheckCrossDriverRoundTrip(money, dynamic("-1.50"), dynamic("1.00"), false);
    // stored by SQLite as an INTEGER (NUMERIC affinity), read back as "42" at the declared scale
    CheckCrossDriverRoundTrip(money, dynamic("42"), dynamic("1.00"), false);
    CheckCrossDriverRoundTrip(money, std::optional<SqlDynamicNumeric> {}, std::optional { dynamic("1.00") }, false);
    auto const guid = UnwrapOptional(SqlGuid::TryParse("1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F"));
    auto const otherGuid = UnwrapOptional(SqlGuid::TryParse("00000000-0000-0000-0000-000000000001"));
    CheckCrossDriverRoundTrip(Guid {}, guid, otherGuid);
    CheckCrossDriverRoundTrip(Guid {}, SqlGuid {}, otherGuid);
    CheckCrossDriverRoundTrip(Guid {}, std::optional<SqlGuid> {}, std::optional<SqlGuid> { otherGuid });
}

// A DECIMAL column has NUMERIC affinity: SQLite turns a 19-digit literal into a REAL (15 significant digits)
// whichever driver wrote it, so the value cannot round-trip — but both drivers must leave the same cell. (19 digits is
// the widest SqlDynamicNumeric holds: its unscaled value is a 64-bit integer.)
TEST_CASE("CrossDriver: a numeric wider than a double is stored identically", "[CrossDriver]")
{
    auto const forms = StoredFormsOf(SqlColumnTypeDefinitions::Decimal { .precision = 19, .scale = 4 },
                                     UnwrapOptional(SqlDynamicNumeric::FromString("123456789012345.6789", 19, 4)));
    CHECK(forms.writtenByNative == forms.writtenByOdbc);
    // the stated intent: a REAL (15 significant digits), not an exact integer or text
    CHECK(forms.writtenByNative.starts_with("real:"));
}

// SqlNumeric travels as a double on both drivers (the SQLite ODBC driver has no SQL_NUMERIC_STRUCT): a value at the
// edge of double precision comes back as the same double it was stored as, whichever driver reads it.
TEST_CASE("CrossDriver: a SqlNumeric at the edge of double precision", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    using Wide = SqlNumeric<18, 4>;
    // 15 significant digits, which a double always holds and which the ODBC driver, which reads a REAL as text of 15
    // digits, returns unchanged.
    CheckCrossDriverRoundTrip(Decimal { .precision = 18, .scale = 4 }, Wide { 12345678901234.5 }, Wide { 1.0 });
    // 12345678901234.5678 has 18 significant digits: both drivers store the nearest double.
    auto const forms = StoredFormsOf(Decimal { .precision = 18, .scale = 4 }, Wide { 12345678901234.5678 });
    CHECK(forms.writtenByNative == forms.writtenByOdbc);
}

namespace
{

/// Reads the one cell of the cross-driver table of @p database as a @p Numeric through @p driver.
template <typename Numeric>
Numeric ReadNumeric(TemporaryDatabase const& database, SqlDriverId driver)
{
    auto connection = database.Open(driver);
    auto stmt = SqlStatement { connection };
    auto cursor = stmt.ExecuteDirect(
        std::format(R"(SELECT "{}" FROM "{}")", CrossDriverDetail::ColumnName, CrossDriverDetail::TableName));
    REQUIRE(cursor.FetchRow());
    auto value = Numeric { 1.0 };
    REQUIRE(cursor.GetColumn(1, &value));
    return value;
}

/// @return @p value rounded to 15 significant decimal digits, the way the ODBC SQLite driver hands a REAL to
/// SQLGetData(SQL_C_DOUBLE).
double RoundedTo15Digits(double value)
{
    auto text = std::array<char, 64> {};
    auto const written = std::to_chars(text.data(), text.data() + text.size(), value, std::chars_format::general, 15);
    auto rounded = 0.0;
    (void) std::from_chars(text.data(), written.ptr, rounded);
    return rounded;
}

} // namespace

// SqlNumeric::operator== compares ToFloat() (about 7 digits), so the round-trip checks cannot see a read that rounds
// or snaps: here the double a read produced is compared bit for bit. The native read returns the stored double
// exactly; the ODBC SQLite driver hands it over rounded to 15 significant digits (a documented difference: 1.0 / 3.0
// reads as 0.333333333333333, 12345678901234.5678 as 12345678901234.6), whoever wrote the cell.
TEST_CASE("CrossDriver: a SqlNumeric reads the stored double exactly natively, rounded to 15 digits through ODBC",
          "[CrossDriver]")
{
    using Wide = SqlNumeric<18, 4>;
    CrossDriverDetail::RequireOdbcSqlite();
    auto const column = SqlColumnTypeDefinitions::Decimal { .precision = 18, .scale = 4 };
    for (auto const written: { 12345678901234.5678, 0.1 + 0.2, -0.0001, 1.0 / 3.0, 99999999999999.9999, 0.0 })
        for (auto const writer: CrossDriverDetail::Drivers)
            for (auto const reader: CrossDriverDetail::Drivers)
            {
                INFO(std::format(
                    "{:.17g} written by {}, read by {}", written, Driver::NameOf(writer), Driver::NameOf(reader)));
                auto const database = TemporaryDatabase {};
                CrossDriverDetail::Write(database, writer, column, Wide { written });
                auto const read = ReadNumeric<Wide>(database, reader).nativeValue;
                auto const expected = reader == SqlDriverId::Odbc ? RoundedTo15Digits(written) : written;
                CHECK(std::bit_cast<std::uint64_t>(read) == std::bit_cast<std::uint64_t>(expected));
            }
}

namespace
{

/// What writing @p value into a column of @p columnType through @p driver leaves: the stored form, or "ERROR" and the
/// SQLSTATE when the write throws.
template <typename T>
std::string WriteOutcome(SqlDriverId driver, SqlColumnTypeDefinition const& columnType, T const& value)
{
    CrossDriverDetail::RequireOdbcSqlite();
    auto const database = TemporaryDatabase {};
    try
    {
        CrossDriverDetail::Write(database, driver, columnType, value);
    }
    catch (SqlException const& e)
    {
        return std::format("ERROR {}", e.info().sqlState);
    }
    return CrossDriverDetail::StoredForm(database);
}

} // namespace

// A documented difference: a date or time field outside its range is refused by the native driver on write (22008),
// where the ODBC SQLite driver stores the text as formatted (month 13, minute 75, 30 February), which the native
// reader then refuses with 22007.
TEST_CASE("CrossDriver: a date or time field outside its range", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    auto date = SqlDate {};
    date.sqlValue = SqlDateStorage { .year = 2025, .month = 13, .day = 1 };
    auto time = SqlTime {};
    time.sqlValue.hour = 13;
    time.sqlValue.minute = 75;
    auto timestamp = SqlDateTime {};
    timestamp.sqlValue =
        SqlTimestampStorage { .year = 2025, .month = 2, .day = 30, .hour = 1, .minute = 2, .second = 3, .fraction = 0 };
    CHECK(WriteOutcome(SqlDriverId::Odbc, Date {}, date) == "text:'2025-13-01'");
    CHECK(WriteOutcome(SqlDriverId::Odbc, Time {}, time) == "text:'13:75:00'");
    CHECK(WriteOutcome(SqlDriverId::Odbc, DateTime {}, timestamp) == "text:'2025-02-30 01:02:03.000'");
    CHECK(WriteOutcome(SqlDriverId::Sqlite3, Date {}, date) == "ERROR 22008");
    CHECK(WriteOutcome(SqlDriverId::Sqlite3, Time {}, time) == "ERROR 22008");
    CHECK(WriteOutcome(SqlDriverId::Sqlite3, DateTime {}, timestamp) == "ERROR 22008");
}

// What each driver leaves in the cell, pinned (the cross-driver checks above prove the two agree).
TEST_CASE("CrossDriver: stored forms of numerics and GUIDs", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    auto const money = Decimal { .precision = 10, .scale = 2 };
    auto const expectStored = [](StoredForms const& forms, std::string_view expected) {
        CHECK(forms.writtenByOdbc == expected);
        CHECK(forms.writtenByNative == expected);
    };
    expectStored(StoredFormsOf(money, SqlNumeric<10, 2> { 12345.67 }), "real:12345.67");
    expectStored(StoredFormsOf(money, UnwrapOptional(SqlDynamicNumeric::FromString("-1.50", 10, 2))), "real:-1.5");
    expectStored(StoredFormsOf(money, UnwrapOptional(SqlDynamicNumeric::FromString("42", 10, 2))), "integer:42");
    expectStored(StoredFormsOf(Guid {}, UnwrapOptional(SqlGuid::TryParse("1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F"))),
                 "text:'1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F'");
}

namespace
{

/// What reading a SqlDynamicNumeric from the first column of @p sql gives through @p driver, as text: the value
/// without trailing fraction zeros (a matter of scale metadata), "NULL (..)" when GetColumn reports NULL, "ERROR"
/// and the SQLSTATE when the read throws.
std::string ReadDynamicNumeric(SqlDriverId driver, std::string const& sql)
{
    auto const database = TemporaryDatabase { R"(CREATE TABLE "unused"("id" INTEGER))" };
    auto connection = database.Open(driver);
    auto stmt = SqlStatement { connection };
    try
    {
        auto cursor = stmt.ExecuteDirect(sql);
        REQUIRE(cursor.FetchRow());
        auto value = UnwrapOptional(SqlDynamicNumeric::FromString("99", 1, 0));
        if (!cursor.GetColumn(1, &value))
            return std::format("NULL ({})", value.ToString());
        auto text = value.ToString();
        if (text.contains('.'))
        {
            while (text.ends_with('0'))
                text.pop_back();
            if (text.ends_with('.'))
                text.pop_back();
        }
        return text;
    }
    catch (SqlException const& e)
    {
        return std::format("ERROR {}", e.info().sqlState);
    }
}

} // namespace

// (Each expression is selected with a text column next to it, which keeps the ODBC result set off the block
// prefetch: on the prefetch path an expression column of unknown type reads as 0 through ODBC, whatever it holds. A
// property of the ODBC path, not of the reads compared here.)
// What a REAL, INTEGER or text cell reads as: the ODBC SQLite driver renders a REAL with 15 significant digits, so the
// native read does the same (no float noise, no int64 overflow from it); a REAL that needs an exponent is refused on
// both paths, never mis-scaled.
TEST_CASE("CrossDriver: SqlDynamicNumeric reads the same from REAL, INTEGER and text cells on both drivers",
          "[CrossDriver][SqlDynamicNumeric]")
{
    CrossDriverDetail::RequireOdbcSqlite();
    struct Cell
    {
        std::string_view sql;
        std::string_view expected;
    };
    for (auto const& [cell, expected]: {
             Cell { .sql = "0.1 + 0.2", .expected = "0.3" },
             Cell { .sql = "1234.5600000000002", .expected = "1234.56" },
             Cell { .sql = "123456789012345.678", .expected = "123456789012346" },
             Cell { .sql = "0.5", .expected = "0.5" },
             Cell { .sql = "-2.5e3", .expected = "-2500" },
             Cell { .sql = "9223372036854775807", .expected = "9223372036854775807" },
             Cell { .sql = "'1.50'", .expected = "1.5" },
             Cell { .sql = "1e20", .expected = "ERROR 22003" },
             Cell { .sql = "1e-5", .expected = "ERROR 22003" },
             Cell { .sql = "'1e3'", .expected = "ERROR 22003" },
             Cell { .sql = "'abc'", .expected = "ERROR 22003" },
             Cell { .sql = "1e15", .expected = "ERROR 22003" },
             Cell { .sql = "123456789012345678.0", .expected = "ERROR 22003" },
             Cell { .sql = "9.2e18", .expected = "ERROR 22003" },
             Cell { .sql = "-0.0", .expected = "0" },
             Cell { .sql = "NULL", .expected = "NULL (0)" },
         })
        for (auto const driver: CrossDriverDetail::Drivers)
        {
            INFO(std::format("SELECT {} through {}", cell, Driver::NameOf(driver)));
            CHECK(ReadDynamicNumeric(driver, std::format("SELECT {}, typeof({})", cell, cell)) == expected);
        }
}

// A documented difference: the ODBC SQLite driver reads empty text as 0, which hides a corrupt cell as a plausible
// number; the native driver refuses it (22003).
TEST_CASE("CrossDriver: empty text reads as zero on ODBC and is refused natively", "[CrossDriver][SqlDynamicNumeric]")
{
    CrossDriverDetail::RequireOdbcSqlite();
    CHECK(ReadDynamicNumeric(SqlDriverId::Odbc, "SELECT '', typeof('')") == "0");
    CHECK(ReadDynamicNumeric(SqlDriverId::Sqlite3, "SELECT '', typeof('')") == "ERROR 22003");
}

TEST_CASE("Sqlite3Driver: DeclaredPrecisionAndScale", "[Sqlite3Driver][SqlDynamicNumeric]")
{
    using Digits = std::pair<std::uint8_t, std::uint8_t>;
    CHECK(detail::DeclaredPrecisionAndScale("DECIMAL(10,2)") == Digits { 10, 2 });
    CHECK(detail::DeclaredPrecisionAndScale("DECIMAL(10)") == Digits { 10, 0 });
    CHECK(detail::DeclaredPrecisionAndScale("NUMERIC(10, 2)") == Digits { 10, 2 });
    CHECK(detail::DeclaredPrecisionAndScale("DECIMAL") == Digits { 0, 0 });
    CHECK(detail::DeclaredPrecisionAndScale("") == Digits { 0, 0 });
    CHECK(detail::DeclaredPrecisionAndScale("DECIMAL(10,2") == Digits { 0, 0 });
    CHECK(detail::DeclaredPrecisionAndScale("DECIMAL(x,y)") == Digits { 0, 0 });
    CHECK(detail::DeclaredPrecisionAndScale("DECIMAL(40, 30)") == Digits { 19, 19 });
}

TEST_CASE("Sqlite3Driver: SqlDynamicNumeric reads any storage class", "[Sqlite3Driver][SqlDynamicNumeric]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "v" DECIMAL(10,2));
           INSERT INTO "t" VALUES (1, '12.50'), (2, 2.5), (3, 7), (4, 'abc'), (5, 1e20), (6, NULL), (7, 0.1), (8, 1e-5);)"
    };
    auto connection = database.Open(SqlDriverId::Sqlite3);
    auto stmt = SqlStatement { connection };
    auto cursor = stmt.ExecuteDirect(R"(SELECT "v" FROM "t" ORDER BY "id")");
    auto const expectValue = [&](std::string_view expected) {
        REQUIRE(cursor.FetchRow());
        auto value = UnwrapOptional(SqlDynamicNumeric::FromString("99", 1, 0));
        REQUIRE(cursor.GetColumn(1, &value));
        CHECK(value.ToString() == expected);
        CHECK(value.precision == 10);
    };
    expectValue("12.50"); // text '12.50': NUMERIC affinity stored REAL 12.5, widened to the declared scale
    expectValue("2.50");  // REAL, widened to the declared scale 2
    expectValue("7.00");  // INTEGER
    REQUIRE(cursor.FetchRow());
    auto value = SqlDynamicNumeric {};
    CHECK_THROWS_AS(cursor.GetColumn(1, &value), SqlException); // 'abc'
    REQUIRE(cursor.FetchRow());
    CHECK_THROWS_AS(cursor.GetColumn(1, &value), SqlException); // 1e20: renders with an exponent
    REQUIRE(cursor.FetchRow());
    auto nullable = std::optional { UnwrapOptional(SqlDynamicNumeric::FromString("99", 1, 0)) };
    CHECK_FALSE(cursor.GetColumn(1, &nullable));
    expectValue("0.10"); // 0.1: 15 significant digits, not 0.1000000000000000055
    REQUIRE(cursor.FetchRow());
    CHECK_THROWS_AS(cursor.GetColumn(1, &value), SqlException); // 1e-5 renders as "1e-05"

    // A text cell (an expression has no affinity, so it stays text) is parsed as it is; no declared type: precision 0.
    auto textStmt = SqlStatement { connection };
    auto textCursor = textStmt.ExecuteDirect("SELECT '-12.340'");
    REQUIRE(textCursor.FetchRow());
    auto text = SqlDynamicNumeric {};
    REQUIRE(textCursor.GetColumn(1, &text));
    CHECK(text.ToString() == "-12.340");
    CHECK(text.precision == 0);
}

// Text that is not a GUID fails a SqlGuid read with 22018 on both drivers, through GetColumn and through a bound
// output column (which fails the fetch), instead of reading as the all-zero GUID; NULL stays NULL.
TEST_CASE("CrossDriver: SqlGuid reads GUID text, and text that is not one fails with 22018", "[CrossDriver][SqlGuid]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "v" TEXT);
           INSERT INTO "t" VALUES (1, '1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F'), (2, 'not a guid'), (3, NULL);)"
    };
    auto const expected = UnwrapOptional(SqlGuid::TryParse("1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F"));
    auto const sqlStateOf = [](auto&& action) -> std::string {
        try
        {
            action();
            return "no error";
        }
        catch (SqlException const& error)
        {
            return error.info().sqlState;
        }
    };
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("driver {}", Driver::NameOf(driver)));
        auto connection = database.Open(driver);
        {
            auto stmt = SqlStatement { connection };
            auto cursor = stmt.ExecuteDirect(R"(SELECT "v" FROM "t" ORDER BY "id")");
            auto guid = SqlGuid::Create();
            REQUIRE(cursor.FetchRow());
            REQUIRE(cursor.GetColumn(1, &guid));
            CHECK(guid == expected);
            REQUIRE(cursor.FetchRow());
            CHECK(sqlStateOf([&] { (void) cursor.GetColumn(1, &guid); }) == "22018");
            REQUIRE(cursor.FetchRow());
            CHECK_FALSE(cursor.GetColumn(1, &guid));
        }
        {
            auto stmt = SqlStatement { connection };
            auto cursor = stmt.ExecuteDirect(R"(SELECT "v" FROM "t" ORDER BY "id")");
            auto guid = std::optional<SqlGuid> {};
            cursor.BindOutputColumns(&guid);
            REQUIRE(cursor.FetchRow());
            CHECK(guid == expected);
            CHECK(sqlStateOf([&] { (void) cursor.FetchRow(); }) == "22018");
        }
    }
}

// {{{ Text and binary

TEST_CASE("CrossDriver: text and binary", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    using namespace std::string_literals;
    // The "other" values (what a read target holds before the read) include ones exactly as long as the value: a
    // bound growable string of the value's length reads the value in full on ODBC too, and a bound SqlBinary is
    // bound with its own size.
    CheckCrossDriverRoundTrip(Varchar { .size = 50 }, "plain ASCII"s, "other"s);
    CheckCrossDriverRoundTrip(Varchar { .size = 50 }, "same length"s, "other value"s);
    CheckCrossDriverRoundTrip(Varchar { .size = 50 }, ""s, "other"s); // empty, not NULL
    CheckCrossDriverRoundTrip(NVarchar { .size = 50 }, u8"Grüße 世界 \U0001F600"s, u8"other"s);
    CheckCrossDriverRoundTrip(NVarchar { .size = 50 }, u"Grüße 世界 \U0001F600"s, u"other"s);
    CheckCrossDriverRoundTrip(NVarchar { .size = 50 }, U"Grüße 世界 \U0001F600"s, U"other"s);
    CheckCrossDriverRoundTrip(NVarchar { .size = 50 }, L"Grüße 世界"s, L"other"s);
    CheckCrossDriverRoundTrip(Char { 8 },
                              SqlFixedString<8, char, SqlFixedStringMode::FIXED_SIZE_RIGHT_TRIMMED> { "abc" },
                              SqlFixedString<8, char, SqlFixedStringMode::FIXED_SIZE_RIGHT_TRIMMED> { "xyz12" });
    CheckCrossDriverRoundTrip(Varchar { .size = 8 }, SqlAnsiString<8> { "abc" }, SqlAnsiString<8> { "zz" });
    CheckCrossDriverRoundTrip(NVarchar { .size = 8 }, SqlUtf16String<8> { u"äbc" }, SqlUtf16String<8> { u"zz" });
    CheckCrossDriverRoundTrip(NVarchar { .size = 8 }, SqlUtf32String<8> { U"äbc" }, SqlUtf32String<8> { U"zz" });
    CheckCrossDriverRoundTrip(
        Varchar { .size = 30 }, SqlDynamicAnsiString<30> { "dynamic" }, SqlDynamicAnsiString<30> { "x" });
    CheckCrossDriverRoundTrip(
        NVarchar { .size = 30 }, SqlDynamicUtf16String<30> { u"Grüße" }, SqlDynamicUtf16String<30> { u"x" });
    CheckCrossDriverRoundTrip(Text {}, SqlText { std::string(5000, 'x') }, SqlText { "y" });
    CheckCrossDriverRoundTrip(Text {}, std::optional<std::string> {}, std::optional<std::string> { "x" });
    CheckCrossDriverRoundTrip(Text {}, std::optional<std::string> { "engaged" }, std::optional<std::string> {});
    CheckCrossDriverRoundTrip(Binary { 16 }, SqlBinary { 0x00, 0x01, 0xFF, 0x00 }, SqlBinary {});
    CheckCrossDriverRoundTrip(Binary { 16 }, SqlBinary {}, SqlBinary(255, 0x7F));
    CheckCrossDriverRoundTrip(Binary { 16 }, SqlBinary { 0x01, 0x02, 0x03 }, SqlBinary { 0x7F, 0x7F, 0x7F });
    CheckCrossDriverRoundTrip(Binary { 16 }, SqlBinary { 0x01, 0x02, 0x03 }, SqlBinary(300, 0x7F));
    CheckCrossDriverRoundTrip(
        VarBinary { .size = 16 }, SqlDynamicBinary<16> { { 0xDE, 0xAD, 0x00, 0xBE, 0xEF } }, SqlDynamicBinary<16> {});
}

// Input-only string types (views and literals) store the same cell as the owning strings, on both drivers.
TEST_CASE("CrossDriver: string views and literals are stored like strings", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    using namespace std::string_view_literals;
    auto const expected = std::string { "text:'Grüße'" };
    CHECK(StoredFormsOf(NVarchar { .size = 20 }, "Grüße"sv).writtenByNative == expected);
    CHECK(StoredFormsOf(NVarchar { .size = 20 }, u8"Grüße"sv).writtenByNative == expected);
    for (auto const& forms: {
             StoredFormsOf(NVarchar { .size = 20 }, u"Grüße"sv),
             StoredFormsOf(NVarchar { .size = 20 }, U"Grüße"sv),
             StoredFormsOf(NVarchar { .size = 20 }, L"Grüße"sv),
         })
    {
        CHECK(forms.writtenByNative == expected);
        CHECK(forms.writtenByOdbc == forms.writtenByNative);
    }
    auto const literal = StoredFormsOf(Varchar { .size = 20 }, "plain");
    CHECK(literal.writtenByNative == "text:'plain'");
    CHECK(literal.writtenByOdbc == literal.writtenByNative);
    auto const wideLiteral = StoredFormsOf(NVarchar { .size = 20 }, u"Grüße");
    CHECK(wideLiteral.writtenByNative == expected);
    CHECK(wideLiteral.writtenByOdbc == wideLiteral.writtenByNative);
}

namespace
{

/// @p text with every code unit outside printable ASCII spelled as `\xHH`, so that a CHECK shows the exact units.
template <typename CharT>
std::string Escaped(std::basic_string_view<CharT> text)
{
    auto result = std::string {};
    for (auto const c: text)
    {
        auto const unit = static_cast<std::uint32_t>(static_cast<std::make_unsigned_t<CharT>>(c));
        if (unit >= 0x20 && unit < 0x7F)
            result += static_cast<char>(unit);
        else
            result += std::format("\\x{:02X}", unit);
    }
    return result;
}

/// What reading the first column of @p sql into a @p T through GetColumn(index, T*) on @p driver gives: the escaped
/// value, "NULL" when GetColumn reports NULL, "ERROR <sqlstate>" when the read throws.
template <typename T>
std::string ReadEscaped(SqlDriverId driver, std::string const& sql, T poison = {})
{
    auto const database = TemporaryDatabase { R"(CREATE TABLE "unused"("id" INTEGER))" };
    auto connection = database.Open(driver);
    auto stmt = SqlStatement { connection };
    try
    {
        auto cursor = stmt.ExecuteDirect(sql);
        REQUIRE(cursor.FetchRow());
        auto value = std::move(poison);
        if (!cursor.GetColumn(1, &value))
            return "NULL";
        if constexpr (std::same_as<T, SqlBinary>)
            return Escaped(std::string_view { reinterpret_cast<char const*>(value.data()), value.size() });
        else if constexpr (requires { value.str(); })
            return Escaped(value.str());
        else
            return Escaped(std::basic_string_view { value });
    }
    catch (SqlException const& e)
    {
        return "ERROR " + e.info().sqlState;
    }
}

} // namespace

// Review Focus 4. The native driver stores and returns the full length. SQLite's quote() stops at a NUL, so the
// stored forms cannot tell the lengths apart: hex() can. The ODBC SQLite driver writes narrow text with all three
// bytes, but cuts UTF-16 text at the NUL, and reads text only up to the NUL — its artefacts, pinned here (the list of
// differences between the two drivers is in docs/drivers.md), so the native-written value is read back natively only.
TEST_CASE("CrossDriver: text and binary with an embedded NUL", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    using namespace std::string_literals;
    auto const narrow = StoredFormsOf(Varchar { .size = 50 }, "a\0b"s);
    auto const wide = StoredFormsOf(NVarchar { .size = 50 }, u"a\0b"s);
    CHECK(wide.writtenByNative == narrow.writtenByNative); // UTF-8 and UTF-16 input leave the same cell
    {
        auto file = TemporaryDatabase { "CREATE TABLE t(c TEXT)" };
        auto connection = file.Open(SqlDriverId::Sqlite3);
        auto stmt = SqlStatement { connection };
        stmt.Prepare("INSERT INTO t VALUES (?)");
        (void) stmt.Execute("a\0b"s);
        CHECK(stmt.ExecuteDirectScalar<std::string>("SELECT hex(c) FROM t") == "610062"); // three bytes on disk
    }
    auto const query = [](std::string_view select) {
        return std::format(R"(SELECT {} FROM "{}")", select, CrossDriverDetail::TableName);
    };
    auto const storedHex = [&](SqlDriverId writer, auto const& value) {
        auto const database = TemporaryDatabase {};
        CrossDriverDetail::Write(database, writer, NVarchar { .size = 50 }, value);
        auto connection = database.Open(SqlDriverId::Sqlite3);
        auto stmt = SqlStatement { connection };
        return stmt.ExecuteDirectScalar<std::string>(query(std::format(R"(hex("{}"))", CrossDriverDetail::ColumnName)))
            .value_or("NULL");
    };
    CHECK(storedHex(SqlDriverId::Sqlite3, "a\0b"s) == "610062");
    CHECK(storedHex(SqlDriverId::Sqlite3, u"a\0b"s) == "610062");
    CHECK(storedHex(SqlDriverId::Odbc, "a\0b"s) == "610062");
    CHECK(storedHex(SqlDriverId::Odbc, u"a\0b"s) == "61");              // the ODBC artefact: UTF-16 text cut at the NUL
    CHECK(NativeRoundTrip(Varchar { .size = 50 }, "a\0b"s) == "a\0b"s); // write native, read native: 3 bytes back
    CHECK(NativeRoundTrip(NVarchar { .size = 50 }, u"a\0b"s) == u"a\0b"s);
    CHECK(NativeRoundTrip(VarBinary { .size = 16 }, SqlBinary { 0x01, 0x00, 0x02 }) == SqlBinary { 0x01, 0x00, 0x02 });

    auto const database = TemporaryDatabase {};
    CrossDriverDetail::Write(database, SqlDriverId::Sqlite3, Varchar { .size = 50 }, "a\0b"s);
    auto connection = database.Open(SqlDriverId::Odbc);
    auto stmt = SqlStatement { connection };
    auto const readByOdbc =
        stmt.ExecuteDirectScalar<std::string>(query(std::format(R"("{}")", CrossDriverDetail::ColumnName))).value_or("NULL");
    if (readByOdbc != "a\0b"s)
        WARN("ODBC SQLite driver artefact (docs/drivers.md, The differences): text with an embedded NUL reads as "
             + Escaped(std::string_view { readByOdbc }));
    CHECK(readByOdbc == "a"s); // the artefact, pinned: a change of the ODBC driver is noticed
}

// Narrow `char` text is UTF-8 to the native driver. The Windows ODBC driver may transcode it through the ANSI
// code page instead; then the two paths legitimately differ for non-ASCII `char` text, and only for that.
TEST_CASE("CrossDriver: non-ASCII text in a narrow string", "[CrossDriver]")
{
    using namespace std::string_literals;
    auto const forms = StoredFormsOf(SqlColumnTypeDefinitions::Varchar { .size = 20 }, "\xC3\x84rger"s);
    CHECK(forms.writtenByNative == "text:'\xC3\x84rger'");
    if (forms.writtenByOdbc != forms.writtenByNative)
        SKIP("the ODBC SQLite driver transcodes narrow text on this platform: " + forms.writtenByOdbc);
    CheckCrossDriverRoundTrip(SqlColumnTypeDefinitions::Varchar { .size = 20 }, "\xC3\x84rger"s, "other"s);
}

// What a cell of each storage class reads as into a string or binary target. (Each expression is selected with its
// typeof() next to it, which keeps the ODBC result set off the block prefetch, as in the SqlDynamicNumeric test
// above.) Where the two drivers differ, the difference is pinned and listed in the task report.
TEST_CASE("CrossDriver: cells of every storage class read into strings and binaries", "[CrossDriver]")
{
    CrossDriverDetail::RequireOdbcSqlite();
    struct Cell
    {
        std::string_view sql;
        std::string_view asString;
        std::string_view asBinary;
    };
    for (auto const& [cell, asString, asBinary]: {
             Cell { .sql = "42", .asString = "42", .asBinary = "42" },
             Cell { .sql = "-7", .asString = "-7", .asBinary = "-7" },
             Cell { .sql = "1.5", .asString = "1.5", .asBinary = "1.5" },
             Cell { .sql = "0.1", .asString = "0.1", .asBinary = "0.1" },
             Cell { .sql = "'text'", .asString = "text", .asBinary = "text" },
             Cell { .sql = "x'4142'",
                    .asString = "X'4142'",
                    .asBinary = "AB" }, // a blob read as text is its SQL literal, as on ODBC
             Cell { .sql = "x'00FF'", .asString = "X'00FF'", .asBinary = "\\x00\\xFF" },
             Cell { .sql = "x''", .asString = "X''", .asBinary = "" },
             Cell { .sql = "NULL", .asString = "NULL", .asBinary = "NULL" },
         })
    {
        auto const sql = std::format("SELECT {0}, typeof({0})", cell);
        for (auto const driver: CrossDriverDetail::Drivers)
        {
            INFO(std::format("{} through {}", sql, Driver::NameOf(driver)));
            CHECK(ReadEscaped<std::string>(driver, sql) == asString);
            CHECK(ReadEscaped<std::u16string>(driver, sql) == asString);
            CHECK(ReadEscaped<SqlBinary>(driver, sql) == asBinary);
        }
    }
}

// SqlFixedString truncates to its capacity and applies its post-retrieval mode exactly as the ODBC overload's
// post-processing does: a longer value is cut to N code units, FIXED_SIZE_RIGHT_TRIMMED strips trailing blanks and
// NULs, the other modes strip trailing NULs only. Narrow strings on both drivers, through GetColumn and through a
// bound output column (each target starts out holding another value).
TEST_CASE("CrossDriver: fixed-capacity strings truncate and trim as on ODBC", "[CrossDriver][SqlFixedString]")
{
    CrossDriverDetail::RequireOdbcSqlite();
    using Fixed = SqlFixedString<8, char, SqlFixedStringMode::FIXED_SIZE>;
    using Trimmed = SqlFixedString<8, char, SqlFixedStringMode::FIXED_SIZE_RIGHT_TRIMMED>;
    using Variable = SqlFixedString<8, char, SqlFixedStringMode::VARIABLE_SIZE>;
    struct Case
    {
        std::string_view stored;
        std::string_view fixed;
        std::string_view trimmed;
        std::string_view variable;
    };
    for (auto const& [stored, fixed, trimmed, variable]: {
             Case { .stored = "abcdefghij",
                    .fixed = "abcdefgh",
                    .trimmed = "abcdefgh",
                    .variable = "abcdefgh" }, // longer than the capacity
             Case { .stored = "abcdefgh",
                    .fixed = "abcdefgh",
                    .trimmed = "abcdefgh",
                    .variable = "abcdefgh" }, // as long as the capacity
             Case { .stored = "abc  ",
                    .fixed = "abc  ",
                    .trimmed = "abc",
                    .variable = "abc  " }, // shorter, with trailing blanks
             Case { .stored = "ab\t ",
                    .fixed = "ab\\x09 ",
                    .trimmed = "ab",
                    .variable = "ab\\x09 " }, // a trailing tab and blank
         })
    {
        auto const sql = std::format("SELECT '{}', typeof(1)", stored);
        for (auto const driver: CrossDriverDetail::Drivers)
        {
            INFO(std::format("{} through {}", sql, Driver::NameOf(driver)));
            CHECK(ReadEscaped<Fixed>(driver, sql, Fixed { "zz" }) == fixed);
            CHECK(ReadEscaped<Trimmed>(driver, sql, Trimmed { "zz" }) == trimmed);
            CHECK(ReadEscaped<Variable>(driver, sql, Variable { "zz" }) == variable);
        }
    }
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("bound output columns through {}", Driver::NameOf(driver)));
        auto const database = TemporaryDatabase { R"(CREATE TABLE "unused"("id" INTEGER))" };
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect("SELECT 'abcdefghij', 'abc  ', 'abc  ', 'abcdefgh'");
        auto longer = Fixed { "zz" };
        auto trimmed = Trimmed { "zz" };
        auto blanks = Variable { "zz" };
        auto exact = Variable { "zz" };
        cursor.BindOutputColumns(&longer, &trimmed, &blanks, &exact);
        REQUIRE(cursor.FetchRow());
        CHECK(longer.str() == "abcdefgh");
        CHECK(trimmed.str() == "abc");
        CHECK(blanks.str() == "abc  ");
        CHECK(exact.str() == "abcdefgh");
    }
    // A trailing NUL is stripped in every mode (the ODBC read already ends at the NUL).
    auto const trailingNul = std::string { "SELECT 'abc' || char(0), typeof(1)" };
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("{} through {}", trailingNul, Driver::NameOf(driver)));
        CHECK(ReadEscaped<Fixed>(driver, trailingNul, Fixed { "zz" }) == "abc");
        CHECK(ReadEscaped<Trimmed>(driver, trailingNul, Trimmed { "zz" }) == "abc");
        CHECK(ReadEscaped<Variable>(driver, trailingNul, Variable { "zz" }) == "abc");
    }
    // A documented oddity, kept for parity with the ODBC SQLite driver: a blob read into a fixed-capacity string is
    // its SQL literal cut to the capacity.
    auto const blob = std::string { "SELECT x'41424344', typeof(1)" };
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("{} through {}", blob, Driver::NameOf(driver)));
        CHECK(ReadEscaped<SqlAnsiString<4>>(driver, blob) == "X'41");
    }
}

// A UTF-8 value longer than a narrow fixed capacity is cut after N bytes, whether or not that is inside a code point;
// pinned on the native driver, and compared with the ODBC read where the ODBC driver hands out the UTF-8 bytes.
TEST_CASE("CrossDriver: a narrow fixed-capacity string cuts UTF-8 after N bytes", "[CrossDriver][SqlFixedString]")
{
    CrossDriverDetail::RequireOdbcSqlite();
    auto const sql = std::string { "SELECT 'a\xC3\x84\xC3\x84\xC3\x84', typeof(1)" };
    auto const native = ReadEscaped<SqlAnsiString<4>>(SqlDriverId::Sqlite3, sql);
    CHECK(native == "a\\xC3\\x84\\xC3");
    auto const odbc = ReadEscaped<SqlAnsiString<4>>(SqlDriverId::Odbc, sql);
    WARN("the ODBC SQLite driver reads it as " + odbc);
    if (odbc.starts_with("a\\xC3"))
        CHECK(odbc == native);
}

// Wide fixed-capacity strings on the native driver: the same truncation (in code units: UTF-16 for char16_t, code
// points for char32_t) and the same trimming rules.
TEST_CASE("Sqlite3Driver: wide fixed-capacity strings truncate and trim", "[CrossDriver][SqlFixedString]")
{
    auto const database = TemporaryDatabase { R"(CREATE TABLE "unused"("id" INTEGER))" };
    auto connection = database.Open(SqlDriverId::Sqlite3);
    auto const read = [&]<typename T>(std::string const& sql, T poison) {
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(sql);
        REQUIRE(cursor.FetchRow());
        REQUIRE(cursor.GetColumn(1, &poison));
        return poison;
    };
    using Trimmed16 = SqlFixedString<4, char16_t, SqlFixedStringMode::FIXED_SIZE_RIGHT_TRIMMED>;
    using Variable16 = SqlUtf16String<4>;
    using Trimmed32 = SqlFixedString<4, char32_t, SqlFixedStringMode::FIXED_SIZE_RIGHT_TRIMMED>;
    using Variable32 = SqlUtf32String<4>;
    CHECK(read("SELECT 'äöüßx'", Variable16 { u"z" }).str() == u"äöüß");
    CHECK(read("SELECT 'ä  '", Trimmed16 { u"z" }).str() == u"ä");
    CHECK(read("SELECT 'ä  '", Variable16 { u"z" }).str() == u"ä  ");
    CHECK(read("SELECT '\U0001F600\U0001F600\U0001F600'", Variable16 { u"z" }).str() == u"\U0001F600\U0001F600");
    CHECK(read("SELECT '\U0001F600\U0001F600\U0001F600\U0001F600\U0001F600'", Variable32 { U"z" }).str()
          == U"\U0001F600\U0001F600\U0001F600\U0001F600");
    CHECK(read("SELECT 'ä  '", Trimmed32 { U"z" }).str() == U"ä");
    CHECK(read("SELECT 'ä  '", Variable32 { U"z" }).str() == U"ä  ");
    using Fixed16 = SqlFixedString<4, char16_t, SqlFixedStringMode::FIXED_SIZE>;
    CHECK(read("SELECT 'ä  '", Fixed16 { u"z" }).str() == u"ä  ");
    CHECK(read("SELECT 'äöüßx'", Fixed16 { u"z" }).str() == u"äöüß");
    CHECK(read("SELECT 'ab' || char(0)", Fixed16 { u"z" }).str() == u"ab");
    CHECK(read("SELECT 'ab' || char(0)", Trimmed16 { u"z" }).str() == u"ab");
    CHECK(read("SELECT 'ab' || char(0)", Variable32 { U"z" }).str() == U"ab");
}

// {{{ SqlVariant

// The alternative a SqlVariant reads is chosen from the column's type: on ODBC from the type the SQLite ODBC driver
// reports for the declared type, natively from the declared-type table (Driver/Sqlite3/Statement.cpp). Both paths must
// yield the SAME alternative, and it must be the EXPECTED one: two paths falling back to the same wrong alternative
// must not pass.
TEST_CASE("CrossDriver: SqlVariant yields the same alternative on both SQLite paths", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    using namespace std::chrono;
    auto const yields = [](SqlColumnTypeDefinition const& type, auto const& value, std::size_t expected) {
        auto const indexes = VariantIndexesOf(type, value);
        INFO(std::format("column type {}", type.index()));
        CHECK(indexes.odbc == expected);
        CHECK(indexes.odbcPrefetched == expected);
        CHECK(indexes.native == expected);
    };
    yields(Bigint {}, std::int64_t { 1 }, VariantIndex<long long>);
    yields(Integer {}, 1, VariantIndex<int>);
    yields(Smallint {}, std::int16_t { 1 }, VariantIndex<short>);
    yields(Tinyint {}, std::int8_t { 1 }, VariantIndex<short>);
    yields(Bool {}, true, VariantIndex<bool>);
    // REAL is SQL_DOUBLE to the ODBC driver, whatever the precision the column was declared with.
    yields(Real { .precision = 24 }, 1.5F, VariantIndex<double>);
    yields(Real { .precision = 53 }, 1.5, VariantIndex<double>);
    // DECIMAL is SQL_WVARCHAR to the ODBC driver: the stored REAL 1.5 reads as the text "1.5".
    yields(Decimal { .precision = 10, .scale = 2 }, SqlNumeric<10, 2> { 1.5 }, VariantIndex<std::string>);
    yields(Char { .size = 4 }, std::string { "abcd" }, VariantIndex<std::string>);
    yields(NChar { .size = 4 }, std::u16string { u"abcd" }, VariantIndex<std::string>);
    yields(Varchar { .size = 20 }, std::string { "text" }, VariantIndex<std::string>);
    yields(NVarchar { .size = 20 }, std::u16string { u"text" }, VariantIndex<std::string>);
    yields(Text {}, std::string { "text" }, VariantIndex<std::string>);
    yields(Binary { .size = 8 }, SqlBinary { 0x01, 0x02 }, VariantIndex<SqlBinary>);
    yields(VarBinary { .size = 8 }, SqlBinary { 0x01, 0x02 }, VariantIndex<SqlBinary>);
    yields(Date {}, SqlDate { 2025y, March, 14d }, VariantIndex<SqlDate>);
    yields(Time {}, SqlTime { 13h, 59min, 26s }, VariantIndex<SqlTime>);
    yields(DateTime {}, SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s }, VariantIndex<SqlDateTime>);
    yields(Timestamp {}, SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s }, VariantIndex<SqlDateTime>);
    yields(Guid {}, SqlGuid::TryParse("1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F").value_or(SqlGuid {}), VariantIndex<SqlGuid>);
    yields(Integer {}, std::optional<int> {}, VariantIndex<SqlNullType>);
}
static_assert(std::variant_size_v<SqlColumnTypeDefinition> == 19,
              "a column type was added: add it to the SqlVariant parity test above and to the declared-type table");

// A SqlVariant written through one driver reads back as the same value through the other. ODBC has no bound output
// column for SqlVariant: that one read is skipped on ODBC.
TEST_CASE("CrossDriver: SqlVariant values round-trip", "[CrossDriver]")
{
    using namespace SqlColumnTypeDefinitions;
    using namespace std::chrono;
    auto const other = SqlVariant { 12345 };
    CheckCrossDriverRoundTrip(Integer {}, SqlVariant { 42 }, other, false);
    CheckCrossDriverRoundTrip(Bigint {}, SqlVariant { 1LL << 40 }, other, false);
    CheckCrossDriverRoundTrip(Real {}, SqlVariant { 2.5 }, other, false);
    CheckCrossDriverRoundTrip(Varchar { .size = 20 }, SqlVariant { std::string { "text" } }, other, false);
    CheckCrossDriverRoundTrip(Date {}, SqlVariant { SqlDate { 2025y, March, 14d } }, other, false);
    CheckCrossDriverRoundTrip(Time {}, SqlVariant { SqlTime { 13h, 59min, 26s } }, other, false);
    CheckCrossDriverRoundTrip(DateTime {}, SqlVariant { SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s } }, other, false);
    CheckCrossDriverRoundTrip(Guid {},
                              SqlVariant { SqlGuid::TryParse("1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F").value_or(SqlGuid {}) },
                              other,
                              false);
    CheckCrossDriverRoundTrip(Integer {}, SqlVariant { SqlNullValue }, other, false);
    CheckCrossDriverRoundTrip(VarBinary { .size = 8 }, SqlVariant { SqlBinary { 0x00, 0x01, 0xFF } }, other, false);
}

// A value whose storage class contradicts the declared type is read natively by its storage class, never changed:
// the declared type's alternative would silently cut it (1.5 to 1, text to 0, 'yes' to false, 1 << 40 to an error).
// The ODBC path, read per row, now reads the same for text in a typed column and for a wide integer; what it still
// yields differently is pinned, one named flag per difference.
TEST_CASE("CrossDriver: a SqlVariant follows a stored value that contradicts the declared type", "[CrossDriver]")
{
    // odbcPrefetched: what ODBC reads from the block prefetch, given for every cell, so a cell the block drops fails.
    auto const check = [](std::string_view setupSql,
                          SqlVariant const& native,
                          bool odbcDiffers,
                          SqlVariant const& odbcToday,
                          SqlVariant const& odbcPrefetched) {
        INFO(setupSql);
        auto const variants = VariantsOf(setupSql);
        INFO(std::format("ODBC prefetched: alternative {}, value {}",
                         variants.odbcPrefetched.value.index(),
                         variants.odbcPrefetched.ToString()));
        CHECK(SameVariant(variants.native, native));
        CHECK(SameVariant(variants.odbc, odbcDiffers ? odbcToday : native));
        // A cell the block reads through the driver's typed conversion of text (NULL there) is measured on the
        // Windows build only; every other cell is bound as text or is a well-formed number, the same on any build.
        if (!odbcPrefetched.IsNull())
            CHECK(SameVariant(variants.odbcPrefetched, odbcPrefetched));
        else
            CheckWindowsMeasuredOdbcOutcome("ODBC prefetched", variants.odbcPrefetched.ToString(), "NULL");
    };
    // A cell the block prefetch cannot read again as text: NULL (the documented ODBC limit), else the text.
    auto const droppedByBlock = [](SqlVariant const& text) {
        return CrossDriverDetail::OdbcSqliteRawPrefetchedVariantReadsUnconvertibleCellAsNull ? SqlVariant { SqlNullValue }
                                                                                             : text;
    };
    using CrossDriverDetail::OdbcSqliteVariantReadsBlobInTextColumnAsLiteralText;
    auto const null = SqlVariant { SqlNullValue };
    {
        // The real 1.5 in an INTEGER column (OdbcSqliteVariantReadsRealInIntegerColumnAsTextOrInt): what ODBC yields
        // depends on the SQLite ODBC driver's build. The Windows build reports the cell as NULL, which the variant reads
        // again as its text "1.5"; the Linux build (sqliteodbc as packaged by Debian/Ubuntu) converts it, expected on
        // Linux: int 1 (unverified; the INFO reports the actual value). Either is accepted here, the native read is
        // asserted.
        static_assert(CrossDriverDetail::OdbcSqliteVariantReadsRealInIntegerColumnAsTextOrInt);
        char const* const setupSql = R"(CREATE TABLE "t"("c" INTEGER); INSERT INTO "t" VALUES (1.5))";
        INFO(setupSql);
        auto const variants = VariantsOf(setupSql);
        // Reports the ODBC outcome, so a build yielding neither accepted value shows the one it yields.
        INFO(std::format("ODBC variant: alternative {}, value {}", variants.odbc.value.index(), variants.odbc.ToString()));
        CHECK(SameVariant(variants.native, SqlVariant { 1.5 }));
        CHECK((SameVariant(variants.odbc, SqlVariant { std::string { "1.5" } })
               || SameVariant(variants.odbc, SqlVariant { 1 })));
        // From the block prefetch the cell cannot be read again as text: what SQL_C_SBIGINT gives
        // (OdbcSqliteSbigintConversionDependsOnDriverBuild), NULL or the int 1.
        INFO(std::format("ODBC prefetched variant: alternative {}, value {}",
                         variants.odbcPrefetched.value.index(),
                         variants.odbcPrefetched.ToString()));
        CHECK(IsOdbcSqliteSbigintConversion(variants.odbcPrefetched, SqlVariant { 1 }));
    }
    {
        // The real 1.5 in a BOOLEAN column (OdbcSqliteVariantReadsRealInBooleanColumnAsTextOrBool): the native driver
        // reads it by its storage class, double 1.5. The Windows build of the SQLite ODBC driver reports the bool read
        // as NULL, which the variant reads again as the text "1.5" (measured); the Linux build is expected to convert it
        // to 1, true (unverified; the INFO reports the actual value). Either is accepted.
        static_assert(CrossDriverDetail::OdbcSqliteVariantReadsRealInBooleanColumnAsTextOrBool);
        char const* const setupSql = R"(CREATE TABLE "t"("c" BOOLEAN); INSERT INTO "t" VALUES (1.5))";
        INFO(setupSql);
        auto const variants = VariantsOf(setupSql);
        INFO(std::format("ODBC variant: alternative {}, value {}; prefetched: alternative {}, value {}",
                         variants.odbc.value.index(),
                         variants.odbc.ToString(),
                         variants.odbcPrefetched.value.index(),
                         variants.odbcPrefetched.ToString()));
        CHECK(SameVariant(variants.native, SqlVariant { 1.5 }));
        CHECK((SameVariant(variants.odbc, SqlVariant { std::string { "1.5" } })
               || SameVariant(variants.odbc, SqlVariant { true })));
        // From the block prefetch: what SQL_C_SBIGINT gives (OdbcSqliteSbigintConversionDependsOnDriverBuild).
        CHECK(IsOdbcSqliteSbigintConversion(variants.odbcPrefetched, SqlVariant { true }));
    }
    // Not a difference any more: text in an INTEGER or BOOLEAN column, and an integer beyond the int range.
    check(R"(CREATE TABLE "t"("c" INTEGER); INSERT INTO "t" VALUES ('abc'))",
          SqlVariant { std::string { "abc" } },
          false,
          null,
          droppedByBlock(SqlVariant { std::string { "abc" } }));
    check(R"(CREATE TABLE "t"("c" BOOLEAN); INSERT INTO "t" VALUES ('yes'))",
          SqlVariant { std::string { "yes" } },
          false,
          null,
          droppedByBlock(SqlVariant { std::string { "yes" } }));
    check(R"(CREATE TABLE "t"("c" INTEGER); INSERT INTO "t" VALUES (1099511627776))",
          SqlVariant { 1LL << 40 },
          false,
          null,
          SqlVariant { 1LL << 40 });
    check(R"(CREATE TABLE "t"("c" INTEGER PRIMARY KEY); INSERT INTO "t" VALUES (1099511627776))",
          SqlVariant { 1LL << 40 },
          false,
          null,
          SqlVariant { 1LL << 40 });
    check(R"(CREATE TABLE "t"("c" VARCHAR(20)); INSERT INTO "t" VALUES (x'0102'))",
          SqlVariant { SqlBinary { 0x01, 0x02 } },
          OdbcSqliteVariantReadsBlobInTextColumnAsLiteralText,
          SqlVariant { std::string { "X'0102'" } },
          SqlVariant { std::string { "X'0102'" } });
    // Not a difference: a DECIMAL column stores a number, read as its text on both paths, the same text.
    check(R"(CREATE TABLE "t"("c" DECIMAL(38, 2)); INSERT INTO "t" VALUES (1e20))",
          SqlVariant { std::string { "1.0e+20" } },
          false,
          null,
          SqlVariant { std::string { "1.0e+20" } });
    check(R"(CREATE TABLE "t"("c" DECIMAL(38, 2)); INSERT INTO "t" VALUES (1234567890123456.5))",
          SqlVariant { std::string { "1.23456789012346e+15" } },
          false,
          null,
          SqlVariant { std::string { "1.23456789012346e+15" } });
    // Not a difference any more: text in a date, time or timestamp column that is not one reads as that text.
    // From the block prefetch a DATE or TIMESTAMP column is bound as a date or timestamp, which such text is not: it is
    // dropped; a TIME column keeps it.
    for (auto const* const type: { "DATE", "TIME", "TIMESTAMP" })
        for (auto const* const text: { "n/a", "" })
        {
            auto const asText = SqlVariant { std::string { text } };
            check(std::format(R"(CREATE TABLE "t"("c" {}); INSERT INTO "t" VALUES ('{}'))", type, text),
                  asText,
                  false,
                  null,
                  std::string_view { type } == "TIME" ? asText : droppedByBlock(asText));
        }
    // A type name outside the declared-type table (here INT): natively the storage class decides.
    check(R"(CREATE TABLE "t"("c" INT); INSERT INTO "t" VALUES (5))",
          SqlVariant { 5LL },
          CrossDriverDetail::UnlistedDeclaredTypeReadsByStorageClassNatively,
          SqlVariant { 5 },
          SqlVariant { 5 });
    // Not a difference: a GUID column is text to both paths, so text that is no GUID reads as that text.
    check(R"(CREATE TABLE "t"("c" GUID); INSERT INTO "t" VALUES ('n/a'))",
          SqlVariant { std::string { "n/a" } },
          false,
          null,
          SqlVariant { std::string { "n/a" } });
}

// A number other than 0 or 1 in a BOOLEAN column fails a SqlVariant read with 22003 on both drivers, as a bool read
// of it does: the variant takes the column's alternative, bool, and no bool stands for 2.
TEST_CASE("CrossDriver: a SqlVariant of a BOOLEAN holding 2 fails with 22003 on both drivers", "[CrossDriver]")
{
    CrossDriverDetail::RequireOdbcSqlite();
    auto const database = TemporaryDatabase { R"(CREATE TABLE "t"("c" BOOLEAN); INSERT INTO "t" VALUES (2))" };
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("driver {}", Driver::NameOf(driver)));
        auto const sqlState = [&]() -> std::string {
            try
            {
                (void) CrossDriverDetail::ReadVariant(database, driver, R"(SELECT "c" FROM "t")");
                return "no error";
            }
            catch (SqlException const& error)
            {
                return error.info().sqlState;
            }
        }();
        CHECK(sqlState == "22003");
    }
}

// A BLOB column reads as SqlVariant into its bytes on both drivers. Through ODBC per row, and from a block-prefetched
// result set too: a BLOB column keeps the per-row path.
TEST_CASE("CrossDriver: a BLOB reads as SqlVariant into its bytes on both drivers", "[CrossDriver]")
{
    CrossDriverDetail::RequireOdbcSqlite();
    auto const database = TemporaryDatabase { R"(CREATE TABLE "t"("c" BLOB); INSERT INTO "t" VALUES (x'0102'))" };
    auto const read = [&](SqlDriverId driver) {
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(R"(SELECT "c" FROM "t")");
        REQUIRE(cursor.FetchRow());
        return cursor.GetColumn<SqlVariant>(1);
    };
    auto const native = read(SqlDriverId::Sqlite3);
    REQUIRE(std::holds_alternative<SqlBinary>(native.value));
    CHECK(std::get<SqlBinary>(native.value) == SqlBinary { 0x01, 0x02 });
    CHECK(SameVariant(read(SqlDriverId::Odbc), native));
}

// The documented ODBC limit: a raw GetColumn<SqlVariant> of a SQLite cell its column type cannot convert, on a result
// set that is already block-prefetched, reads NULL, since the block cannot be read again as text. Per row (above)
// both drivers read the text; the native driver has no block prefetch.
TEST_CASE("CrossDriver: a raw SqlVariant read of a block-prefetched SQLite cell its type cannot convert is NULL on ODBC",
          "[CrossDriver]")
{
    CrossDriverDetail::RequireOdbcSqlite();
    auto const database = TemporaryDatabase { R"(CREATE TABLE "t"("c" INTEGER); INSERT INTO "t" VALUES ('abc'))" };
    auto const read = [&](SqlDriverId driver) {
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(R"(SELECT "c" FROM "t")");
        REQUIRE(cursor.FetchRow());
        return cursor.GetColumn<SqlVariant>(1);
    };
    CHECK(SameVariant(read(SqlDriverId::Sqlite3), SqlVariant { std::string { "abc" } }));
    CHECK(read(SqlDriverId::Odbc).IsNull() == CrossDriverDetail::OdbcSqliteRawPrefetchedVariantReadsUnconvertibleCellAsNull);
}

// }}}

// A UTF-16 fixed capacity that ends inside a surrogate pair cuts the pair, leaving its high surrogate, as the ODBC
// overload does (read here through a bound output column).
TEST_CASE("CrossDriver: a UTF-16 fixed capacity cut inside a surrogate pair", "[CrossDriver][SqlFixedString]")
{
    CrossDriverDetail::RequireOdbcSqlite();
    auto const readBound = [](SqlDriverId driver) {
        auto const database = TemporaryDatabase { R"(CREATE TABLE "unused"("id" INTEGER))" };
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect("SELECT 'a' || char(128512), typeof(1)");
        auto value = SqlUtf16String<2> { u"z" };
        cursor.BindOutputColumns(&value);
        REQUIRE(cursor.FetchRow());
        return Escaped(value.str());
    };
    auto const native = readBound(SqlDriverId::Sqlite3);
    CHECK(native == "a\\xD83D");
    CHECK(ReadEscaped<SqlUtf16String<2>>(SqlDriverId::Sqlite3, "SELECT 'a' || char(128512), typeof(1)") == native);
    CHECK(readBound(SqlDriverId::Odbc) == native);
}

namespace CrossDriverDetail
{
/// What reading cell @p id of column @p column as @p T gives on @p driver at prefetch depth @p depth: the value,
/// "NULL", or "error <SQLSTATE>".
template <typename T>
std::string NullableReadOutcome(
    TemporaryDatabase const& database, SqlDriverId driver, std::size_t depth, std::string_view column, int id)
{
    auto connection = database.Open(driver);
    connection.SetDefaultPrefetchDepth(depth);
    auto stmt = SqlStatement { connection };
    try
    {
        auto cursor = stmt.ExecuteDirect(std::format(R"(SELECT "{}" FROM "t" WHERE "id" = {})", column, id));
        REQUIRE(cursor.FetchRow());
        auto const value = cursor.GetNullableColumn<T>(1);
        return value ? std::format("{}", *value) : "NULL";
    }
    catch (SqlException const& error)
    {
        return "error " + error.info().sqlState;
    }
}
} // namespace CrossDriverDetail

namespace CrossDriverDetail
{
/// A cell of the number-read test's table and what the native driver reads from it.
struct NumberTextCell
{
    int id;                    //!< The row.
    std::string_view column;   //!< "i" (INTEGER) or "s" (TEXT).
    std::string_view asInt;    //!< The native read as @c int.
    std::string_view asDouble; //!< The native read as @c double.
};

/// Checks the ODBC reads, as @c int and as @c double, per row and from the block prefetch, of @p cell: what the native
/// driver reads, except where the ODBC driver reads the number at the start of text
/// (OdbcSqliteReadsNumberAtStartOfText) and where the block prefetch of the INTEGER column converts a cell through
/// @c SQL_C_SBIGINT (OdbcSqliteSbigintConversionDependsOnDriverBuild).
/// @param database The database.
/// @param cell The cell.
inline void CheckOdbcNumberReadsOfTextCell(TemporaryDatabase const& database, NumberTextCell const& cell)
{
    static_assert(OdbcSqliteReadsNumberAtStartOfText && OdbcSqliteSbigintConversionDependsOnDriverBuild);
    auto const [id, column, asInt, asDouble] = cell;
    // Per row: '12abc' reads as 12, and '1e3' in the TEXT column as the int 1.
    auto perRowInt = asInt;
    if (id == 4)
        perRowInt = "12";
    else if (id == 5 && column == "s")
        perRowInt = "1";
    auto const perRowDouble = id == 4 ? std::string_view { "12" } : asDouble;
    // The driver's conversions of text: measured on the Windows build only. The INTEGER column stores '12' and '1e3'
    // as integers, which every build reads alike: exact everywhere.
    auto const storedInteger = column == "i" && (id == 2 || id == 5);
    auto const where = std::format("row {} column {}", id, column);
    auto const check = [&](std::string const& what, std::string_view actual, std::string_view expected) {
        if (storedInteger)
        {
            INFO(what);
            CHECK(actual == expected);
        }
        else
            CheckWindowsMeasuredOdbcOutcome(what, actual, expected);
    };
    check(where + " as int per row", NullableReadOutcome<int>(database, SqlDriverId::Odbc, 1, column, id), perRowInt);
    check(
        where + " as double per row", NullableReadOutcome<double>(database, SqlDriverId::Odbc, 1, column, id), perRowDouble);

    // Only the INTEGER column is block-prefetched, through SQL_C_SBIGINT: what the per-row read gives, but '12abc'
    // and 1.5 are what the driver's build converts them to (NULL, or 12 and 1).
    auto const prefetchedInt = NullableReadOutcome<int>(database, SqlDriverId::Odbc, PrefetchDepthDefault, column, id);
    auto const prefetchedDouble = NullableReadOutcome<double>(database, SqlDriverId::Odbc, PrefetchDepthDefault, column, id);
    INFO(std::format("ODBC prefetched: int {}, double {}", prefetchedInt, prefetchedDouble));
    if (column == "i" && (id == 4 || id == 6))
    {
        auto const truncated = std::string_view { id == 4 ? "12" : "1" };
        CHECK(IsOdbcSqliteSbigintConversion(prefetchedInt, truncated));
        CHECK(IsOdbcSqliteSbigintConversion(prefetchedDouble, truncated));
        return;
    }
    check(where + " as int prefetched", prefetchedInt, perRowInt);
    check(where + " as double prefetched", prefetchedDouble, perRowDouble);
}
} // namespace CrossDriverDetail

// A number read of a text cell is strict natively: text that is one number in full reads as it (under the range rules
// of the type), any other text as NULL, as a cell the ODBC driver cannot convert reads through ODBC. SQLite's own
// coercion ('abc' as 0, '12abc' as 12) is not used. The ODBC driver reads the number at the start of the text instead
// ('12abc' as 12, '1e3' as int 1), pinned as OdbcSqliteReadsNumberAtStartOfText. Text in an INTEGER column ("i") stays
// text only where it is no number ('12' and '1e3' are stored as integers there). A real in an INTEGER column reads
// through the ODBC block prefetch as the driver's build converts it (OdbcSqliteSbigintConversionDependsOnDriverBuild).
TEST_CASE("CrossDriver: number reads of text cells, per row and prefetched", "[CrossDriver]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "i" INTEGER, "s" TEXT);
           INSERT INTO "t" VALUES (1, 'abc', 'abc'), (2, '12', '12'), (3, '', ''), (4, '12abc', '12abc'), (5, '1e3', '1e3'),
                                  (6, 1.5, 1.5);)"
    };
    using Cell = CrossDriverDetail::NumberTextCell;
    constexpr auto cells = std::array {
        Cell { .id = 1, .column = "i", .asInt = "NULL", .asDouble = "NULL" },
        Cell { .id = 1, .column = "s", .asInt = "NULL", .asDouble = "NULL" },
        Cell { .id = 2, .column = "i", .asInt = "12", .asDouble = "12" },
        Cell { .id = 2, .column = "s", .asInt = "12", .asDouble = "12" },
        Cell { .id = 3, .column = "i", .asInt = "NULL", .asDouble = "NULL" },
        Cell { .id = 3, .column = "s", .asInt = "NULL", .asDouble = "NULL" },
        Cell { .id = 4, .column = "i", .asInt = "NULL", .asDouble = "NULL" },
        Cell { .id = 4, .column = "s", .asInt = "NULL", .asDouble = "NULL" },
        Cell { .id = 5, .column = "i", .asInt = "1000", .asDouble = "1000" },
        Cell { .id = 5, .column = "s", .asInt = "1000", .asDouble = "1000" },
        Cell { .id = 6, .column = "i", .asInt = "1", .asDouble = "1.5" },
        Cell { .id = 6, .column = "s", .asInt = "1", .asDouble = "1.5" },
    };
    using CrossDriverDetail::NullableReadOutcome;
    for (auto const& cell: cells)
    {
        auto const column = cell.column;
        INFO(std::format("row {} column {}", cell.id, column));
        CHECK(NullableReadOutcome<int>(database, SqlDriverId::Sqlite3, 1, column, cell.id) == cell.asInt);
        CHECK(NullableReadOutcome<double>(database, SqlDriverId::Sqlite3, 1, column, cell.id) == cell.asDouble);
        CrossDriverDetail::CheckOdbcNumberReadsOfTextCell(database, cell);
    }
}

// Natively, text reads as a number on every platform by one rule: it starts with a digit, '-' or '.', is no hexadecimal
// number, is read in full and is finite (Sqlite3ParseNumberText). So text that only some parsers take ('nan', 'INF',
// ' 5', '+5', '0x10', '1e400') reads as NULL. The ODBC driver reads such text by its own prefix parse; its outcomes, as
// measured on the Windows build of the driver, are pinned on Windows (OdbcSqliteReadsNumberAtStartOfText) and reported
// elsewhere when they differ (OdbcSqliteWindowsMeasurementsApply).
TEST_CASE("CrossDriver: number reads of text only some parsers take", "[CrossDriver]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "s" TEXT);
           INSERT INTO "t" VALUES (1, 'nan'), (2, 'INF'), (3, ' 5'), (4, '+5'), (5, '0x10'), (6, '.5'), (7, '-.5'), (8, '5.'),
                                  (9, '1e400');)"
    };
    struct Cell
    {
        int id;
        std::string_view nativeInt;
        std::string_view nativeDouble;
        std::string_view odbcInt;    //!< the Windows build of the ODBC driver
        std::string_view odbcDouble; //!< the Windows build of the ODBC driver
    };
    constexpr auto cells = std::array {
        Cell { .id = 1, .nativeInt = "NULL", .nativeDouble = "NULL", .odbcInt = "NULL", .odbcDouble = "-nan" },
        Cell { .id = 2, .nativeInt = "NULL", .nativeDouble = "NULL", .odbcInt = "NULL", .odbcDouble = "inf" },
        Cell { .id = 3, .nativeInt = "NULL", .nativeDouble = "NULL", .odbcInt = "5", .odbcDouble = "5" },
        Cell { .id = 4, .nativeInt = "NULL", .nativeDouble = "NULL", .odbcInt = "5", .odbcDouble = "5" },
        Cell { .id = 5, .nativeInt = "NULL", .nativeDouble = "NULL", .odbcInt = "16", .odbcDouble = "16" },
        Cell { .id = 6, .nativeInt = "0", .nativeDouble = "0.5", .odbcInt = "NULL", .odbcDouble = "0.5" },
        Cell { .id = 7, .nativeInt = "0", .nativeDouble = "-0.5", .odbcInt = "NULL", .odbcDouble = "-0.5" },
        Cell { .id = 8, .nativeInt = "5", .nativeDouble = "5", .odbcInt = "5", .odbcDouble = "5" },
        Cell { .id = 9, .nativeInt = "NULL", .nativeDouble = "NULL", .odbcInt = "1", .odbcDouble = "inf" },
    };
    static_assert(CrossDriverDetail::OdbcSqliteReadsNumberAtStartOfText);
    using CrossDriverDetail::NullableReadOutcome;
    for (auto const& cell: cells)
    {
        INFO(std::format("row {}", cell.id));
        CHECK(NullableReadOutcome<int>(database, SqlDriverId::Sqlite3, 1, "s", cell.id) == cell.nativeInt);
        CHECK(NullableReadOutcome<double>(database, SqlDriverId::Sqlite3, 1, "s", cell.id) == cell.nativeDouble);
        // A TEXT column is read per row from the block prefetch too, so both depths give the same.
        for (auto const depth: { std::size_t { 1 }, PrefetchDepthDefault })
        {
            auto const odbcInt = NullableReadOutcome<int>(database, SqlDriverId::Odbc, depth, "s", cell.id);
            auto const odbcDouble = NullableReadOutcome<double>(database, SqlDriverId::Odbc, depth, "s", cell.id);
            INFO(std::format("ODBC at depth {}: int {}, double {}", depth, odbcInt, odbcDouble));
            CheckWindowsMeasuredOdbcOutcome(std::format("row {} as int", cell.id), odbcInt, cell.odbcInt);
            CheckWindowsMeasuredOdbcOutcome(std::format("row {} as double", cell.id), odbcDouble, cell.odbcDouble);
        }
    }
}

// An INTEGER cell read as SqlDateTime: no date or time text, so natively refused with 22007 (invalid date or time
// value); the ODBC outcome is the SQLite ODBC driver's own conversion, measured on Windows.
TEST_CASE("CrossDriver: an INTEGER cell read as SqlDateTime", "[CrossDriver]")
{
    // ODBC: the SQLite ODBC driver's own conversion (measured on Windows); native: refused, 22007.
    CrossDriverDetail::RequireOdbcSqlite();
    auto const database = TemporaryDatabase { R"(CREATE TABLE "t"("id" INTEGER, "c" INT); INSERT INTO "t" VALUES (1, 1);)" };
    using CrossDriverDetail::NullableReadOutcome;
    CheckWindowsMeasuredOdbcOutcome(
        "INTEGER 1 as SqlDateTime", NullableReadOutcome<SqlDateTime>(database, SqlDriverId::Odbc, 1, "c", 1), "NULL");
    CHECK(NullableReadOutcome<SqlDateTime>(database, SqlDriverId::Sqlite3, 1, "c", 1) == "error 22007");
}

// SqlNumeric<P, S> reads text by the rule of every native number read: only text that is wholly one number, anything
// else as NULL (ODBC: '12abc' as 12.00, by its prefix parse). SqlDynamicNumeric parses the text as an exact decimal
// and refuses text that is none with 22003, as the ODBC path does; the one difference is '' (ODBC 0, natively 22003,
// as for any other text that is no number).
TEST_CASE("CrossDriver: SqlNumeric and SqlDynamicNumeric reads of text cells", "[CrossDriver][SqlNumeric]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "s" TEXT);
           INSERT INTO "t" VALUES (1, 'abc'), (2, '12'), (3, '12abc'), (4, 1.5), (5, '');)"
    };
    struct Cell
    {
        int id;
        std::string_view nativeNumeric;
        std::string_view odbcNumeric;
        std::string_view nativeDynamic;
        std::string_view odbcDynamic;
    };
    constexpr auto cells = std::array {
        Cell { .id = 1,
               .nativeNumeric = "NULL",
               .odbcNumeric = "NULL",
               .nativeDynamic = "error 22003",
               .odbcDynamic = "error 22003" },
        Cell { .id = 2, .nativeNumeric = "12.00", .odbcNumeric = "12.00", .nativeDynamic = "12", .odbcDynamic = "12" },
        Cell { .id = 3,
               .nativeNumeric = "NULL",
               .odbcNumeric = "12.00",
               .nativeDynamic = "error 22003",
               .odbcDynamic = "error 22003" },
        Cell { .id = 4, .nativeNumeric = "1.50", .odbcNumeric = "1.50", .nativeDynamic = "1.5", .odbcDynamic = "1.5" },
        Cell { .id = 5, .nativeNumeric = "NULL", .odbcNumeric = "NULL", .nativeDynamic = "error 22003", .odbcDynamic = "0" },
    };
    static_assert(CrossDriverDetail::OdbcSqliteReadsNumberAtStartOfText);
    using CrossDriverDetail::NullableReadOutcome;
    using Numeric = SqlNumeric<10, 2>;
    for (auto const& cell: cells)
    {
        INFO(std::format("row {}", cell.id));
        CHECK(NullableReadOutcome<Numeric>(database, SqlDriverId::Sqlite3, 1, "s", cell.id) == cell.nativeNumeric);
        CHECK(NullableReadOutcome<SqlDynamicNumeric>(database, SqlDriverId::Sqlite3, 1, "s", cell.id) == cell.nativeDynamic);
        for (auto const depth: { std::size_t { 1 }, PrefetchDepthDefault })
        {
            INFO(std::format("depth {}", depth));
            // SQL_C_DOUBLE: the driver's conversion of text, measured on the Windows build only.
            CheckWindowsMeasuredOdbcOutcome(std::format("row {} as SqlNumeric at depth {}", cell.id, depth),
                                            NullableReadOutcome<Numeric>(database, SqlDriverId::Odbc, depth, "s", cell.id),
                                            cell.odbcNumeric);
            CHECK(NullableReadOutcome<SqlDynamicNumeric>(database, SqlDriverId::Odbc, depth, "s", cell.id)
                  == cell.odbcDynamic);
        }
    }
}

// Text read as bool is NULL natively in every column. Through ODBC, text in a column described as text is parsed
// leniently through SQL_C_BIT ('true', 'T', 'Y' and '1'..'9' as true, any other text as false), which the native
// driver does not copy: OdbcSqliteReadsTextAsBoolLeniently.
TEST_CASE("CrossDriver: bool reads of text in a VARCHAR column", "[CrossDriver]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "v" VARCHAR(10));
           INSERT INTO "t" VALUES (1, 'Y'), (2, 'true'), (3, '1'), (4, '0'), (5, 'no'), (6, '');)"
    };
    constexpr auto odbcLenient = std::array<std::string_view, 6> { "true", "true", "true", "false", "false", "false" };
    using CrossDriverDetail::NullableReadOutcome;
    for (auto const id: std::views::iota(1, 7))
    {
        INFO(std::format("row {}", id));
        auto const odbc = CrossDriverDetail::OdbcSqliteReadsTextAsBoolLeniently
                              ? odbcLenient[static_cast<std::size_t>(id - 1)]
                              : std::string_view { "NULL" };
        CHECK(NullableReadOutcome<bool>(database, SqlDriverId::Sqlite3, 1, "v", id) == "NULL");
        // SQL_C_BIT: the driver's conversion of text, measured on the Windows build only.
        CheckWindowsMeasuredOdbcOutcome(
            std::format("row {} per row", id), NullableReadOutcome<bool>(database, SqlDriverId::Odbc, 1, "v", id), odbc);
        CheckWindowsMeasuredOdbcOutcome(
            std::format("row {} prefetched", id),
            NullableReadOutcome<bool>(database, SqlDriverId::Odbc, PrefetchDepthDefault, "v", id),
            odbc);
    }
}

// A bool read of a BOOLEAN column follows one rule on both drivers, through ODBC per row and from the block prefetch
// alike: 0 and 1, any other integer 22003; text reads as NULL (the SQLite ODBC driver reports a cell it cannot give as
// a number in a column described as integer or bit as NULL, and the native driver does the same rather than parse
// 'true'). ('1' is stored as the integer 1: a BOOLEAN column has numeric affinity.) A real in [0, 2) reads as its
// integral part natively, the rule of a bool read; through the Windows build of the ODBC driver it reads NULL, through
// the Linux build true (both measured), pinned as OdbcSqliteSbigintConversionDependsOnDriverBuild.
TEST_CASE("CrossDriver: bool reads of a BOOLEAN column, per row and prefetched", "[CrossDriver]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "v" BOOLEAN);
           INSERT INTO "t" VALUES (1, 0), (2, 1), (3, 2), (4, -1), (5, 1.5), (6, 'true'), (7, '1'), (8, NULL);)"
    };
    auto const outcomeOf = [&](SqlDriverId driver, std::size_t prefetchDepth, int id) -> std::string {
        auto connection = database.Open(driver);
        connection.SetDefaultPrefetchDepth(prefetchDepth);
        auto stmt = SqlStatement { connection };
        try
        {
            auto cursor = stmt.ExecuteDirect(std::format(R"(SELECT "v" FROM "t" WHERE "id" = {})", id));
            REQUIRE(cursor.FetchRow());
            auto const value = cursor.GetNullableColumn<bool>(1);
            if (!value)
                return "NULL";
            return *value ? "true" : "false";
        }
        catch (SqlException const& error)
        {
            return "error " + error.info().sqlState;
        }
    };
    auto const expected = std::array<std::string_view, 8> {
        "false", "true", "error 22003", "error 22003", "true", "NULL", "true", "NULL",
    };
    for (auto const id: std::views::iota(1, 9))
    {
        auto const native = outcomeOf(SqlDriverId::Sqlite3, 1, id);
        auto const odbcPerRow = outcomeOf(SqlDriverId::Odbc, 1, id);
        auto const odbcPrefetched = outcomeOf(SqlDriverId::Odbc, PrefetchDepthDefault, id);
        INFO(std::format("row {}: native {}, ODBC per row {}, ODBC prefetched {}", id, native, odbcPerRow, odbcPrefetched));
        auto const want = expected[static_cast<std::size_t>(id - 1)];
        CHECK(native == want);
        if (id == 5 && CrossDriverDetail::OdbcSqliteSbigintConversionDependsOnDriverBuild)
        {
            // The real 1.5, read through SQL_C_SBIGINT: NULL from the Windows build of the SQLite ODBC driver, true
            // from the Linux build, which truncates it to 1 (both measured, per row and prefetched).
            CHECK(IsMeasuredOdbcSqliteSbigintConversion(odbcPerRow, "true"));
            CHECK(IsMeasuredOdbcSqliteSbigintConversion(odbcPrefetched, "true"));
        }
        else
        {
            CHECK(odbcPerRow == want);
            CHECK(odbcPrefetched == want);
        }
    }
}

// A date or timestamp of a negative year is refused with 22008 before anything is bound, on both drivers: no supported
// database stores one so that it reads back.
TEST_CASE("CrossDriver: a negative year is refused on write with 22008 on both drivers", "[CrossDriver][SqlDate]")
{
    using namespace std::chrono;
    auto const database = TemporaryDatabase { R"(CREATE TABLE "t"("d" DATE, "dt" TIMESTAMP))" };
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("driver {}", Driver::NameOf(driver)));
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };
        auto const sqlStateOf = [&](auto const& value, std::string_view column) -> std::string {
            try
            {
                stmt.Prepare(std::format(R"(INSERT INTO "t" ("{}") VALUES (?))", column));
                (void) stmt.Execute(value);
                return "no error";
            }
            catch (SqlException const& error)
            {
                return error.info().sqlState;
            }
        };
        CHECK(sqlStateOf(SqlDate { year { -1 }, January, day { 2 } }, "d") == "22008");
        CHECK(sqlStateOf(SqlDateTime { year { -1 }, January, day { 2 }, 3h, 4min, 5s }, "dt") == "22008");
        CHECK(SqlStatement { connection }.ExecuteDirectScalar<int>(R"(SELECT COUNT(*) FROM "t")").value_or(-1) == 0);
    }
}

// A SqlDate read of timestamp text keeps its date, on the native driver as through ODBC per row and from the block
// prefetch. Text that starts with a date but is no timestamp fails natively with 22007; what ODBC yields for it is
// pinned (OdbcSqliteDateReadsMalformedTimestampTextAsItsDate).
TEST_CASE("CrossDriver: SqlDate reads of timestamp text, per row and prefetched", "[CrossDriver][SqlDate]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "v" TIMESTAMP);
           INSERT INTO "t" VALUES (1, '2025-03-14 13:59:26'), (2, '2025-03-14 13:59:26.123'),
                                  (3, '2025-03-14 x'), (4, '2025-03-14 13:5');)"
    };
    // What reading row @p id yields: "date <value>", "NULL" or "error <SQLSTATE>".
    auto const outcomeOf = [&](SqlDriverId driver, bool prefetch, int id) -> std::string {
        auto connection = database.Open(driver);
        if (!prefetch)
            connection.SetDefaultPrefetchDepth(1);
        auto stmt = SqlStatement { connection };
        try
        {
            auto cursor = stmt.ExecuteDirect(std::format(R"(SELECT "v" FROM "t" WHERE "id" = {})", id));
            if (!cursor.FetchRow())
                return "no row";
            auto date = SqlDate {};
            if (!cursor.GetColumn(1, &date))
                return "NULL";
            return std::format("date {}", date);
        }
        catch (SqlException const& error)
        {
            return "error " + error.info().sqlState;
        }
    };
    using CrossDriverDetail::OdbcSqliteDateReadsMalformedTimestampTextAsItsDate;
    auto const date = std::string { "date 2025-03-14" };
    for (auto const id: { 1, 2, 3, 4 })
    {
        auto const wellFormed = id <= 2;
        auto const native = outcomeOf(SqlDriverId::Sqlite3, false, id);
        auto const odbcPerRow = outcomeOf(SqlDriverId::Odbc, false, id);
        // The SQLite ODBC driver (libsqliteodbc 0.99991) reads one byte past the cell's NUL when it converts to
        // SQL_C_TYPE_TIMESTAMP text whose time has minutes but no seconds (row 4, '2025-03-14 13:5'): its timestamp
        // parser, reached here by the block prefetch. What that read yields depends on whichever byte follows the
        // value in memory - the date on one run, NULL on the next (#729) - and AddressSanitizer aborts the run on it.
        // There is nothing stable to assert, so that one read is left out on every platform. Well-formed timestamps
        // (row 1, and row 2 with its fraction) are not affected. It reproduces without Lightweight: through the driver
        // alone, bind a SQL_C_TYPE_TIMESTAMP column with SQLBindCol, run SELECT '2025-03-14 13:5' with SQLExecDirect
        // and SQLFetch it, in a program built with -fsanitize=address.
        auto const prefetchReadable = id != 4;
        auto const odbcPrefetched = prefetchReadable ? outcomeOf(SqlDriverId::Odbc, true, id) : std::string { "not read" };
        INFO(std::format("row {}: native {}, ODBC per row {}, ODBC prefetched {}", id, native, odbcPerRow, odbcPrefetched));
        CHECK(native == (wellFormed ? date : "error 22007"));
        auto const odbcExpected = wellFormed || OdbcSqliteDateReadsMalformedTimestampTextAsItsDate ? date : native;
        CHECK(odbcPerRow == odbcExpected);
        CHECK((!prefetchReadable || odbcPrefetched == odbcExpected));
    }
}

// }}}

// {{{ A bound column whose binder throws

/// A level, stored as its name. Its binder composes the string binder and refuses a name it does not know by
/// throwing, as a user's binder of an enumeration may: a @c SqlException (22018) for an unknown name, and other
/// exceptions for the names "invalid" and "oom", to see what each driver makes of them.
enum class CrossDriverLevel : std::uint8_t
{
    Low,
    High,
};

template <>
struct Lightweight::SqlDataBinder<CrossDriverLevel>
{
    static constexpr auto ColumnType = SqlDataBinder<std::string>::ColumnType;

    /// @return The level named @p text; throws for any other text.
    static CrossDriverLevel Parse(std::string_view text)
    {
        if (text == "Low")
            return CrossDriverLevel::Low;
        if (text == "High")
            return CrossDriverLevel::High;
        if (text == "invalid")
            throw std::invalid_argument("not a level: invalid");
        if (text == "oom")
            throw std::bad_alloc();
        throw SqlException(SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "22018", .message = "not a level" });
    }

    static SqlResult OutputColumn(
        auto& stmt, SqlColumnIndex column, CrossDriverLevel* result, SqlIndicator* indicator, SqlDataBinderCallback& cb)
        requires requires(std::string* text) { SqlDataBinder<std::string>::OutputColumn(stmt, column, text, indicator, cb); }
    {
        auto text = std::make_shared<std::string>();
        auto const bound = SqlDataBinder<std::string>::OutputColumn(stmt, column, text.get(), indicator, cb);
        cb.PlanPostProcessOutputColumn([text, result, indicator] {
            if (*indicator != SqlNullData)
                *result = Parse(*text);
        });
        return bound;
    }

    static SqlResult GetColumn(auto& stmt,
                               SqlColumnIndex column,
                               CrossDriverLevel* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& cb)
        requires requires(std::string* text) { SqlDataBinder<std::string>::GetColumn(stmt, column, text, indicator, cb); }
    {
        auto text = std::string {};
        auto const read = SqlDataBinder<std::string>::GetColumn(stmt, column, &text, indicator, cb);
        if (Succeeded(read) && *indicator != SqlNullData)
            *result = Parse(text);
        return read;
    }

    static std::string Inspect(CrossDriverLevel value)
    {
        return value == CrossDriverLevel::Low ? "Low" : "High";
    }
};

namespace
{

/// Fetches the rows of a table of level names through a @c std::optional<CrossDriverLevel> bound output column (on
/// the native driver the optional's reader runs the binder's GetColumn inside the driver's Fetch), then executes the
/// statement again and fetches its first row.
/// @return Per row "High", "Low", "NULL" or "error <SQLSTATE>: <message>", then "again <first row>".
std::string ThrowingReaderOutcome(TemporaryDatabase const& database, SqlDriverId driver)
{
    auto connection = database.Open(driver);
    auto stmt = SqlStatement { connection };
    stmt.Prepare(R"(SELECT "v" FROM "t" ORDER BY "id")");
    auto level = std::optional<CrossDriverLevel> {};
    auto outcome = std::string {};
    auto const describe = [&] {
        return level ? SqlDataBinder<CrossDriverLevel>::Inspect(*level) : std::string { "NULL" };
    };
    {
        auto cursor = stmt.Execute();
        cursor.BindOutputColumns(&level);
        while (true)
        {
            try
            {
                if (!cursor.FetchRow())
                    break;
                outcome += describe() + "; ";
            }
            catch (SqlException const& error)
            {
                outcome += std::format("error {}: {}; ", error.info().sqlState, error.info().message);
                break;
            }
        }
    } // the cursor is closed here, after the failed fetch
    auto cursor = stmt.Execute();
    cursor.BindOutputColumns(&level);
    outcome += cursor.FetchRow() ? "again " + describe() : std::string { "again no row" };
    return outcome;
}

} // namespace

// A binder that throws while a bound column is read fails the fetch with the exception's diagnostic, through either
// driver, and the statement stays usable. On the native driver the binder runs inside the driver's Fetch, below a
// noexcept dispatch: an exception there used to call std::terminate.
TEST_CASE("CrossDriver: a bound column whose binder throws fails the fetch, not the process", "[CrossDriver]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "v" TEXT); INSERT INTO "t" VALUES (1, 'High'), (2, 'bogus'), (3, 'Low');)"
    };
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("driver {}", Driver::NameOf(driver)));
        CHECK(ThrowingReaderOutcome(database, driver) == "High; error 22018: not a level; again High");
    }
}

// A binder that throws something other than a SqlException while a bound column is read: HY000 with the exception's
// message, or HY001 for std::bad_alloc, on both drivers.
TEST_CASE("CrossDriver: a bound column whose binder throws std::invalid_argument or std::bad_alloc", "[CrossDriver]")
{
    for (auto const* text: { "invalid", "oom" })
    {
        auto const database = TemporaryDatabase { std::format(
            R"(CREATE TABLE "t"("id" INTEGER, "v" TEXT); INSERT INTO "t" VALUES (1, 'High'), (2, '{}');)", text) };
        for (auto const driver: CrossDriverDetail::Drivers)
        {
            auto const outcome = ThrowingReaderOutcome(database, driver);
            INFO(std::format("{} through {}: {}", text, Driver::NameOf(driver), outcome));
            if (std::string_view { text } == "invalid")
                CHECK(outcome == "High; error HY000: not a level: invalid; again High");
            else
            {
                // The messages differ ("Memory allocation error" vs the driver's own); the SQLSTATE is the same.
                CHECK(outcome.starts_with("High; error HY001: "));
                CHECK(outcome.ends_with("; again High"));
            }
        }
    }
}

// }}}

// {{{ A transaction SQLite rolls back by itself

namespace
{

/// Runs, through @p driver, a SqlTransaction in which @p failingInsert makes SQLite roll the transaction back by
/// itself, then an insert, then the commit; afterwards one more insert outside any transaction.
/// @return The outcome of each step and the rows stored, as a second connection sees them.
std::string AutoRollbackOutcome(TemporaryDatabase const& database, SqlDriverId driver, std::string_view failingInsert)
{
    auto const run = [](SqlConnection& connection, std::string_view sql) -> std::string {
        try
        {
            (void) SqlStatement { connection }.ExecuteDirect(sql);
            return "ok";
        }
        catch (SqlException const& error)
        {
            return "error " + error.info().sqlState;
        }
    };
    auto outcome = std::string {};
    auto connection = database.Open(driver);
    {
        auto transaction = SqlTransaction { connection, SqlTransactionMode::ROLLBACK };
        outcome += "A " + run(connection, R"(INSERT INTO "t" VALUES (1, 1))");
        outcome += "; failing " + run(connection, failingInsert);
        outcome += std::format("; active {}", connection.TransactionActive());
        outcome += "; B " + run(connection, R"(INSERT INTO "t" VALUES (3, 3))");
        auto const commit = [&]() -> std::string {
            try
            {
                transaction.Commit();
                return "ok";
            }
            catch (SqlTransactionException const&)
            {
                auto const state = connection.LastError().sqlState;
                return "error " + (state.find_first_not_of(' ') == std::string::npos ? "(none)" : state);
            }
        };
        outcome += "; commit " + commit();
        outcome += "; commit again " + commit(); // a caller retrying the commit after the failure
    }
    outcome += std::format("; active after {}", connection.TransactionActive());
    outcome += "; C " + run(connection, R"(INSERT INTO "t" VALUES (4, 4))");
    auto other = database.Open(SqlDriverId::Sqlite3);
    outcome += "; stored";
    auto stmt = SqlStatement { other };
    auto cursor = stmt.ExecuteDirect(R"(SELECT "id" FROM "t" ORDER BY "id")");
    while (cursor.FetchRow())
        outcome += std::format(" {}", cursor.GetColumn<int>(1));
    return outcome;
}

} // namespace

// SQLite rolls a transaction back by itself when a statement in it fails with a ROLLBACK conflict resolution. A
// commit after that does not report success on either driver, nor does a commit retried after that failure, and
// nothing the transaction wrote before the failure
// is stored. The statement run between the rollback and the commit (B) runs in autocommit mode and is stored on both
// drivers; the commit's failure is how the caller learns it was not part of a transaction. Natively the commit fails
// with 25000 and the connection is in autocommit mode afterwards; the SQLite ODBC driver sends COMMIT, which fails
// ("cannot commit - no transaction is active") with no diagnostic left for LastError(), and SqlTransaction's rollback
// then brings the driver back in line with the database (SqlQueryFormatter::ResyncEndedTransactionStatement), so its
// connection is in autocommit mode too once the transaction object is gone (measured on Windows).
TEST_CASE("CrossDriver: a commit after SQLite rolled the transaction back by itself", "[CrossDriver][SqlTransaction]")
{
    struct Case
    {
        std::string_view setup;
        std::string_view failingInsert;
        std::string_view nativeState;
    };
    auto const cases = std::array {
        Case { .setup = R"(CREATE TABLE "t"("id" INTEGER, "k" INTEGER UNIQUE ON CONFLICT ROLLBACK))",
               .failingInsert = R"(INSERT INTO "t" VALUES (2, 1))",
               .nativeState = "23505" },
        Case { .setup = R"(CREATE TABLE "t"("id" INTEGER, "k" INTEGER);
                           CREATE TRIGGER "refuse" BEFORE INSERT ON "t" WHEN NEW."k" < 0
                           BEGIN SELECT RAISE(ROLLBACK, 'refused'); END;)",
               .failingInsert = R"(INSERT INTO "t" VALUES (2, -1))",
               .nativeState = "23000" },
    };
    for (auto const& [setup, failingInsert, nativeState]: cases)
    {
        INFO(failingInsert);
        auto const nativeDatabase = TemporaryDatabase { setup };
        auto const native = AutoRollbackOutcome(nativeDatabase, SqlDriverId::Sqlite3, failingInsert);
        auto const odbcDatabase = TemporaryDatabase { setup };
        auto const odbc = AutoRollbackOutcome(odbcDatabase, SqlDriverId::Odbc, failingInsert);
        INFO(std::format("native: {}\nODBC: {}", native, odbc));
        CHECK(native
              == std::format(
                  "A ok; failing error {}; active false; B ok; commit error 25000; commit again error 25000; active "
                  "after false; C ok; stored 3 4",
                  nativeState));
        CHECK_FALSE(odbc.contains("commit ok"));
        CHECK_FALSE(odbc.contains("commit again ok"));
        CHECK(odbc.ends_with("; C ok; stored 3 4"));
        CheckWindowsMeasuredOdbcOutcome("a commit after an automatic rollback through ODBC",
                                        odbc,
                                        "A ok; failing error HY000; active true; B ok; commit error (none); commit again "
                                        "error (none); active after false; C ok; stored 3 4");
    }
}

// }}}

// {{{ A bound non-optional column on a NULL row

namespace
{

/// Reads a table of two rows, a value and then NULL, through a bound output column of @p T (not an optional), through
/// @p driver per row or block-prefetched.
/// @param first The value of the first row.
/// @return What the target holds after the NULL row: "empty" (@c T{}), "previous" (still @p first), "other", or
///         what went wrong.
template <typename T>
std::string BoundNullOutcome(TemporaryDatabase const& database, SqlDriverId driver, bool prefetch, T const& first)
{
    auto connection = database.Open(driver);
    if (!prefetch)
        connection.SetDefaultPrefetchDepth(1);
    auto stmt = SqlStatement { connection };
    try
    {
        auto cursor = stmt.ExecuteDirect(R"(SELECT "v" FROM "t" ORDER BY "id")");
        auto target = T {};
        cursor.BindOutputColumns(&target);
        if (!cursor.FetchRow() || !(target == first))
            return "first row not read";
        if (!cursor.FetchRow())
            return "no second row";
        if (target == T {})
            return "empty";
        return target == first ? "previous" : "other";
    }
    catch (SqlException const& error)
    {
        return "error " + error.info().sqlState;
    }
}

/// The outcomes of @ref BoundNullOutcome on one type, through the native driver and through ODBC per row and
/// block-prefetched.
struct BoundNullOutcomes
{
    std::string native;
    std::string odbcPerRow;
    std::string odbcPrefetched;
};

/// Measures @ref BoundNullOutcome for @p T in a column declared @p declaredType whose first row holds @p literal.
template <typename T>
BoundNullOutcomes MeasureBoundNull(std::string_view declaredType, std::string_view literal, T const& first)
{
    auto const database = TemporaryDatabase { std::format(
        R"(CREATE TABLE "t"("id" INTEGER, "v" {}); INSERT INTO "t" VALUES (1, {}), (2, NULL);)", declaredType, literal) };
    return BoundNullOutcomes {
        .native = BoundNullOutcome(database, SqlDriverId::Sqlite3, false, first),
        .odbcPerRow = BoundNullOutcome(database, SqlDriverId::Odbc, false, first),
        .odbcPrefetched = BoundNullOutcome(database, SqlDriverId::Odbc, true, first),
    };
}

/// CHECKs the measured outcomes of one type: @c T{} natively and through ODBC, per row and block-prefetched.
void CheckBoundNull(std::string_view what, BoundNullOutcomes const& outcomes)
{
    INFO(std::format("{}: native {}, ODBC per row {}, ODBC prefetched {}",
                     what,
                     outcomes.native,
                     outcomes.odbcPerRow,
                     outcomes.odbcPrefetched));
    CHECK(outcomes.native == "empty");
    CHECK(outcomes.odbcPerRow == "empty");
    CHECK(outcomes.odbcPrefetched == "empty");
}

} // namespace

// A bound output column of a type that is not an optional reads a NULL row as the type's empty value (T{}), not as
// what the row before held: on the native driver and through ODBC, per row and block-prefetched, for every type.
TEST_CASE("CrossDriver: a bound non-optional column reads a NULL row as T{}: integers", "[CrossDriver]")
{
    CheckBoundNull("int8_t", MeasureBoundNull("TINYINT", "7", std::int8_t { 7 }));
    CheckBoundNull("uint8_t", MeasureBoundNull("TINYINT", "7", std::uint8_t { 7 }));
    CheckBoundNull("int16_t", MeasureBoundNull("SMALLINT", "7", std::int16_t { 7 }));
    CheckBoundNull("uint16_t", MeasureBoundNull("SMALLINT", "7", std::uint16_t { 7 }));
    CheckBoundNull("int32_t", MeasureBoundNull("INTEGER", "7", std::int32_t { 7 }));
    CheckBoundNull("uint32_t", MeasureBoundNull("INTEGER", "7", std::uint32_t { 7 }));
    CheckBoundNull("int64_t", MeasureBoundNull("BIGINT", "7", std::int64_t { 7 }));
    CheckBoundNull("uint64_t", MeasureBoundNull("BIGINT", "7", std::uint64_t { 7 }));
}

TEST_CASE("CrossDriver: a bound non-optional column reads a NULL row as T{}: floating point, bool, char", "[CrossDriver]")
{
    CheckBoundNull("float", MeasureBoundNull("REAL", "1.5", 1.5F));
    CheckBoundNull("double", MeasureBoundNull("REAL", "1.5", 1.5));
    CheckBoundNull("bool", MeasureBoundNull("BOOLEAN", "1", true));
    CheckBoundNull("char", MeasureBoundNull("CHAR(1)", "'x'", 'x'));
}

TEST_CASE("CrossDriver: a bound non-optional column reads a NULL row as T{}: dates, times, GUIDs, numerics", "[CrossDriver]")
{
    using namespace std::chrono;
    CheckBoundNull("SqlDate", MeasureBoundNull("DATE", "'2025-03-14'", SqlDate { 2025y, March, 14d }));
    CheckBoundNull("SqlTime", MeasureBoundNull("TIME", "'13:59:26'", SqlTime { 13h, 59min, 26s }));
    CheckBoundNull(
        "SqlDateTime",
        MeasureBoundNull("TIMESTAMP", "'2025-03-14 13:59:26'", SqlDateTime { 2025y, March, 14d, 13h, 59min, 26s }));
    CheckBoundNull("SqlGuid",
                   MeasureBoundNull("GUID",
                                    "'1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F'",
                                    UnwrapOptional(SqlGuid::TryParse("1E2A9C8F-4B7D-4E6A-9F3C-0A1B2C3D4E5F"))));
    CheckBoundNull("SqlNumeric", MeasureBoundNull("DECIMAL(10, 2)", "1.5", SqlNumeric<10, 2> { 1.5 }));
}

TEST_CASE("CrossDriver: a bound non-optional column reads a NULL row as T{}: strings and binaries", "[CrossDriver]")
{
    CheckBoundNull("std::string", MeasureBoundNull("TEXT", "'abc'", std::string { "abc" }));
    CheckBoundNull("SqlFixedString", MeasureBoundNull("VARCHAR(8)", "'abc'", SqlFixedString<8> { "abc" }));
    CheckBoundNull("SqlBinary", MeasureBoundNull("BLOB", "X'0102'", SqlBinary { 0x01, 0x02 }));
}

// }}}

// {{{ A char read of a blob

// A char reads the first character of what a string binder reads from the same cell. For a blob that is the start of
// its SQL literal X'..', on both drivers (the SQLite ODBC driver converts a blob to that text).
TEST_CASE("CrossDriver: a char read of a blob is the first character of its literal", "[CrossDriver]")
{
    auto const database = TemporaryDatabase {
        R"(CREATE TABLE "t"("id" INTEGER, "v" BLOB); INSERT INTO "t" VALUES (1, X'4142'), (2, X''), (3, 'Z'), (4, 42);)"
    };
    // What reading row @p id as a char yields: "char <c>" (the code as a number when it is no printable ASCII),
    // "NULL" or "error <SQLSTATE>".
    auto const outcomeOf = [&](SqlDriverId driver, bool prefetch, int id) -> std::string {
        auto connection = database.Open(driver);
        if (!prefetch)
            connection.SetDefaultPrefetchDepth(1);
        auto stmt = SqlStatement { connection };
        try
        {
            auto cursor = stmt.ExecuteDirect(std::format(R"(SELECT "v" FROM "t" WHERE "id" = {})", id));
            if (!cursor.FetchRow())
                return "no row";
            auto value = '?';
            if (!cursor.GetColumn(1, &value))
                return "NULL";
            if (value > ' ' && value < '\x7F')
                return std::format("char {}", value);
            return std::format("char code {}", static_cast<int>(value));
        }
        catch (SqlException const& error)
        {
            return "error " + error.info().sqlState;
        }
    };
    auto const expected = std::array<std::string_view, 4> { "char X", "char X", "char Z", "char 4" };
    for (auto const id: { 1, 2, 3, 4 })
    {
        auto const native = outcomeOf(SqlDriverId::Sqlite3, false, id);
        auto const odbcPerRow = outcomeOf(SqlDriverId::Odbc, false, id);
        auto const odbcPrefetched = outcomeOf(SqlDriverId::Odbc, true, id);
        INFO(std::format("row {}: native {}, ODBC per row {}, ODBC prefetched {}", id, native, odbcPerRow, odbcPrefetched));
        auto const want = expected[static_cast<std::size_t>(id - 1)];
        CHECK(native == want);
        CHECK(odbcPerRow == want);
        CHECK(odbcPrefetched == want);
    }
}

// }}}

// {{{ A successful call clears the previous failure

// Natively the failure stays readable from LastError until the next call clears it. (Through ODBC the exception has
// already consumed the one diagnostic record, so LastError is empty before the next call as well: nothing to prove.)
TEST_CASE("Native: a successful Execute clears the previous failure from LastError", "[CrossDriver]")
{
    auto const database = TemporaryDatabase { R"(CREATE TABLE "t"("id" INTEGER PRIMARY KEY);)" };
    auto connection = database.Open(SqlDriverId::Sqlite3);
    auto stmt = SqlStatement { connection };
    stmt.Prepare(R"(INSERT INTO "t" ("id") VALUES (?))");
    (void) stmt.Execute(1);
    CHECK_THROWS_AS(stmt.Execute(1), SqlException); // UNIQUE violation
    CHECK_FALSE(IsNoError(stmt.LastError()));
    (void) stmt.Execute(2);
    CHECK(IsNoError(stmt.LastError())); // Execute cleared it
}

// }}}

// {{{ The durability a connection starts with

// The native driver leaves SQLite's default `synchronous` (FULL, 2) alone; the SQLite ODBC driver sets NORMAL (1) on
// every connection it opens (measured on Windows; docs/drivers.md, "The differences"). The native value is pinned
// exactly, the ODBC one where the Windows measurement applies.
TEST_CASE("ODBC SQLite: PRAGMA synchronous reads 1 by default", "[CrossDriver]")
{
    auto const database = TemporaryDatabase {};
    for (auto const driver: CrossDriverDetail::Drivers)
    {
        INFO(std::format("driver {}", Driver::NameOf(driver)));
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };
        auto const synchronous = stmt.ExecuteDirectScalar<int>("PRAGMA synchronous");
        REQUIRE(synchronous.has_value());
        if (driver == SqlDriverId::Sqlite3)
            CHECK(synchronous.value_or(-1) == 2);
        else
            CheckWindowsMeasuredOdbcOutcome(
                "PRAGMA synchronous through ODBC", std::to_string(synchronous.value_or(-1)), "1");
    }
}

// }}}

// {{{ A cross-driver loop where the ODBC side has no sqlite3 environment

namespace
{

/// Makes a fresh, empty directory the working directory for the lifetime of the scope: the test environment file is looked
/// up from the working directory upward, so none is found there.
class ScopedEmptyWorkingDirectory
{
  public:
    ScopedEmptyWorkingDirectory():
        m_previous { std::filesystem::current_path() },
        m_directory { UniqueTempPath("lightweight-no-test-env") }
    {
        std::filesystem::create_directories(m_directory);
        std::filesystem::current_path(m_directory);
    }

    ScopedEmptyWorkingDirectory(ScopedEmptyWorkingDirectory const&) = delete;
    ScopedEmptyWorkingDirectory(ScopedEmptyWorkingDirectory&&) = delete;
    ScopedEmptyWorkingDirectory& operator=(ScopedEmptyWorkingDirectory const&) = delete;
    ScopedEmptyWorkingDirectory& operator=(ScopedEmptyWorkingDirectory&&) = delete;

    ~ScopedEmptyWorkingDirectory()
    {
        auto ec = std::error_code {};
        std::filesystem::current_path(m_previous, ec);
        std::filesystem::remove_all(m_directory, ec);
    }

  private:
    std::filesystem::path m_previous;
    std::filesystem::path m_directory;
};

} // namespace

// A loop over CrossDriverDetail::Drivers must not lose its native leg where the environment file has no sqlite3 entry:
// the ODBC leg SKIPs the test (a SKIP ends the test), so the native leg must come first. The guards are that order,
// checked below as Drivers.front(), and the native leg's own CHECK, which runs before the loop reaches the ODBC leg. Here
// the loop stops where the ODBC leg would SKIP, so that this test itself passes.
TEST_CASE("CrossDriver: the native leg runs without an ODBC sqlite3 environment", "[CrossDriver]")
{
    auto const database = TemporaryDatabase { R"(CREATE TABLE "t"("v" INTEGER); INSERT INTO "t" VALUES (7);)" };
    auto const noEnvironment = ScopedEmptyWorkingDirectory {};
    if (SqlTestFixture::OdbcSqliteConnectionString(database.Path()).has_value())
    {
        WARN("an environment file is reachable from the temporary directory: the case this test is about cannot be made");
        return;
    }
    CHECK(CrossDriverDetail::Drivers.front() == SqlDriverId::Sqlite3);

    for (auto const driver: CrossDriverDetail::Drivers)
    {
        if (driver == SqlDriverId::Odbc)
            break; // the leg that SKIPs: whatever it would run is lost, and nothing after it
        auto connection = database.Open(driver);
        auto stmt = SqlStatement { connection };
        CHECK(stmt.ExecuteDirectScalar<int>(R"(SELECT "v" FROM "t")").value_or(-1) == 7);
    }
}

// }}}
