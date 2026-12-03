// SPDX-License-Identifier: Apache-2.0

// Pins, per column type, which batch-insert and fetch path actually runs, so that a type that silently
// stops qualifying for a fast path fails here instead of only getting slower. Public API only (see
// FastPathSupport.hpp), and no library hook that did not exist before the binder refactoring: the
// column-major batch is observed through SqlStatistics (one ExecuteBatch sample for the native path,
// one per row for the soft path), the row-major batch through OnExecuteNativeBatch / OnExecute, and
// the DataMapper fetch through OnFetchRow (one per block on the row-wise path, one per row otherwise).
//
// Every expectation is a literal in the tables below, combined only with the connection's capability
// queries where the library itself has a run-time capability check.

#include "FastPathSupport.hpp"
#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>

using namespace Lightweight;
using FastPath::BatchPath;

namespace
{

/// Checks that a column-major batch took @p expected, from the statistics it recorded.
/// @param label The column value type under test, for the failure message.
/// @param observed What the batch call reported.
/// @param expected The path the type must take.
void CheckColumnMajorPath(std::string_view label, FastPath::BatchObservation const& observed, BatchPath expected)
{
    INFO("column-major value type: " << label);
    auto const batchExecutions = observed.Count(SqlStatisticsOperation::ExecuteBatch);
    // The column-major paths emit no logger hook of their own; neither records a plain Execute.
    CHECK(observed.Count(SqlStatisticsOperation::Execute) == 0);
    if (expected == BatchPath::Native)
        CHECK(batchExecutions == 1);
    else
        CHECK(batchExecutions == FastPath::BatchRowCount);
}

/// Runs a column-major batch of an @c int key and a column of @p T and checks it took @p expected.
template <typename T>
void CheckColumnMajor(std::string_view label, BatchPath expected)
{
    CheckColumnMajorPath(label, FastPath::RunColumnMajorBatch<T>(), expected);
}

/// Checks that a row-major batch took @p expected, from both its logger hooks and its statistics.
/// @param label The member type under test, for the failure message.
/// @param observed What the batch call reported.
/// @param expected The path the type takes where the connection supports native row batches.
void CheckRowMajorPath(std::string_view label, FastPath::BatchObservation const& observed, BatchPath expected)
{
    INFO("row-major member type: " << label);
    auto const native = expected == BatchPath::Native && observed.supportsNativeRowBatch;
    if (native)
    {
        CHECK(observed.probe.nativeBatches == 1);
        CHECK(observed.probe.executes == 0);
        CHECK(observed.Count(SqlStatisticsOperation::ExecuteBatch) == 1);
        CHECK(observed.Count(SqlStatisticsOperation::Execute) == 0);
    }
    else
    {
        CHECK(observed.probe.nativeBatches == 0);
        CHECK(observed.probe.executes == FastPath::BatchRowCount);
        CHECK(observed.Count(SqlStatisticsOperation::ExecuteBatch) == 0);
        CHECK(observed.Count(SqlStatisticsOperation::Execute) == FastPath::BatchRowCount);
    }
}

/// Runs a row-major batch of records with an @c int key and one member of @p T (over-aligned so only
/// @p T decides) and checks it took @p expected.
template <typename T>
void CheckRowMajor(std::string_view label, BatchPath expected)
{
    CheckRowMajorPath(label, FastPath::RunRowMajorBatch<FastPath::AlignedRow<T>>(), expected);
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture,
                 "FastPath: every supported server advertises the native batch and fetch paths",
                 "[FastPath]")
{
    // The path tables below combine their literals with these capability queries; pin the queries themselves,
    // so a capability that wrongly turns false cannot make a path test pass by expecting the soft path.
    // This tests the capability table, so naming the server types is the point here.
    auto stmt = SqlStatement {};
    UNSUPPORTED_DRIVER(stmt, SqlDriverId::Sqlite3); // no native batch or row-array fetch path
    auto const& connection = stmt.Connection();
    constexpr auto supportedServers =
        std::array { SqlServerType::SQLITE, SqlServerType::MICROSOFT_SQL, SqlServerType::POSTGRESQL };
    INFO("server type: " << static_cast<int>(connection.ServerType()));
    REQUIRE(std::ranges::contains(supportedServers, connection.ServerType()));
    CHECK(connection.SupportsNativeRowBatch());
    CHECK(connection.SupportsNativeRowArrayFetch());
    CHECK(SqlConnection::SupportsNativeRowArrayFetch(connection.ServerType()));
}

// {{{ Column-major ExecuteBatch(column, column...)

TEST_CASE_METHOD(SqlTestFixture, "FastPath: column-major batch insert path per value type", "[FastPath]")
{
    UNSUPPORTED_DRIVER(SqlConnection {}, SqlDriverId::Sqlite3); // no native batch: every row is bound, stepped and reset
    // The expectation table is FastPath::ColumnMajorCases (shared with FastPathHookTests.cpp).
    FastPath::ForEachColumnMajorCase([](auto const& row) {
        using T = std::remove_cvref_t<decltype(row)>::Type;
        DYNAMIC_SECTION(row.label)
        {
            CheckColumnMajor<T>(row.label, row.expected);
        }
    });
}

// }}}

// {{{ Row-major ExecuteBatch(rows, accessors...)

TEST_CASE_METHOD(SqlTestFixture, "FastPath: row-major batch insert path per member type", "[FastPath]")
{
    // Decided at compile time by SqlRowBindableColumn (plus reference-returning accessors and indicator
    // alignment), then at run time by SqlConnection::SupportsNativeRowBatch and the accessor stride check.
    // clang-format off
    SECTION("int")                                { CheckRowMajor<int>("int", BatchPath::Native); }
    SECTION("int64_t")                            { CheckRowMajor<std::int64_t>("int64_t", BatchPath::Native); }
    SECTION("double")                             { CheckRowMajor<double>("double", BatchPath::Native); }
    SECTION("bool")                               { CheckRowMajor<bool>("bool", BatchPath::Native); }
    SECTION("SqlAnsiString<20>")                  { CheckRowMajor<SqlAnsiString<20>>("SqlAnsiString<20>", BatchPath::Native); }
    SECTION("std::optional<int>")                 { CheckRowMajor<std::optional<int>>("std::optional<int>", BatchPath::Native); }
    SECTION("std::optional<SqlAnsiString<20>>")   { CheckRowMajor<std::optional<SqlAnsiString<20>>>("std::optional<SqlAnsiString<20>>", BatchPath::Native); }
    SECTION("SqlDateTime")                        { CheckRowMajor<SqlDateTime>("SqlDateTime", BatchPath::Native); }
    SECTION("SqlDate")                            { CheckRowMajor<SqlDate>("SqlDate", BatchPath::Native); }
    SECTION("SqlTime")                            { CheckRowMajor<SqlTime>("SqlTime", BatchPath::Native); }
    SECTION("SqlNumeric<10, 2>")                  { CheckRowMajor<SqlNumeric<10, 2>>("SqlNumeric<10, 2>", BatchPath::Native); }
    SECTION("SqlGuid")                            { CheckRowMajor<SqlGuid>("SqlGuid", BatchPath::Soft); }
    SECTION("std::optional<SqlNumeric<10, 2>>")   { CheckRowMajor<std::optional<SqlNumeric<10, 2>>>("std::optional<SqlNumeric<10, 2>>", BatchPath::Soft); }
    SECTION("std::string")                        { CheckRowMajor<std::string>("std::string", BatchPath::Soft); }
    SECTION("std::optional<std::string>")         { CheckRowMajor<std::optional<std::string>>("std::optional<std::string>", BatchPath::Soft); }
    SECTION("SqlDynamicBinary<16>")               { CheckRowMajor<SqlDynamicBinary<16>>("SqlDynamicBinary<16>", BatchPath::Soft); }
    // clang-format on
}

TEST_CASE_METHOD(SqlTestFixture,
                 "FastPath: row-major batch falls back when the indicator stride is misaligned",
                 "[FastPath]")
{
    // An optional needs a row-strided length indicator, which the native path can only address when the
    // row size is a multiple of the indicator's alignment. {int, std::optional<int>} is 12 bytes.
    using Row = FastPath::NaturalRow<std::optional<int>>;
    static_assert(sizeof(Row) % alignof(std::int64_t) != 0);
    CheckRowMajorPath("NaturalRow<std::optional<int>>", FastPath::RunRowMajorBatch<Row>(), BatchPath::Soft);
}

// }}}

// {{{ DataMapper Query<Record>().All()

// Record types need linkage (not an anonymous namespace) for reflection.

/// Fixed-width columns only: row-wise fetchable on every backend that supports row-array fetch.
struct FastPathNumericRecord
{
    Field<int, PrimaryKey::AutoAssign> id;
    Field<int> number;
    Field<double> ratio;
    Field<std::optional<int>> maybe;
};

/// The brief's reference record: fixed-width columns plus an inline char string.
struct FastPathFixedStringRecord
{
    Field<int, PrimaryKey::AutoAssign> id;
    Field<int> number;
    Field<double> ratio;
    Field<SqlAnsiString<20>> name;
    Field<std::optional<int>> maybe;
};

/// As @ref FastPathFixedStringRecord plus one growable string: must take the per-row path.
struct FastPathGrowableStringRecord
{
    Field<int, PrimaryKey::AutoAssign> id;
    Field<int> number;
    Field<double> ratio;
    Field<SqlAnsiString<20>> name;
    Field<std::optional<int>> maybe;
    Field<std::string> text;
};

/// A GUID column is not row-bindable: must take the per-row path.
struct FastPathGuidRecord
{
    Field<int, PrimaryKey::AutoAssign> id;
    Field<int> number;
    Field<SqlGuid> uid;
};

namespace
{

/// Which fetch path a DataMapper query is expected to take.
enum class FetchPath : std::uint8_t
{
    RowWise, ///< One SQLFetchScroll per row block, straight into the records.
    PerRow,  ///< One SQLFetch per row.
};

/// Whether a record carries a char fixed-capacity string column. Such records take the row-wise path
/// only where SqlConnection::RoundTripsNarrowTextByteExact holds.
enum class NarrowFixedString : std::uint8_t
{
    No,
    Yes,
};

/// Rows seeded and fetched by every DataMapper case: fits in a single row-wise block.
constexpr int FetchRowCount = 20;

/// @return The seed record for row @p i.
template <typename Record>
Record MakeRecord(int i);

template <>
FastPathNumericRecord MakeRecord<FastPathNumericRecord>(int i)
{
    return { .id = i, .number = i * 10, .ratio = i + 0.5, .maybe = i % 3 == 0 ? std::nullopt : std::optional { i } };
}

template <>
FastPathFixedStringRecord MakeRecord<FastPathFixedStringRecord>(int i)
{
    return { .id = i,
             .number = i * 10,
             .ratio = i + 0.5,
             .name = SqlAnsiString<20> { std::format("name-{}", i) },
             .maybe = i % 3 == 0 ? std::nullopt : std::optional { i } };
}

template <>
FastPathGrowableStringRecord MakeRecord<FastPathGrowableStringRecord>(int i)
{
    return { .id = i,
             .number = i * 10,
             .ratio = i + 0.5,
             .name = SqlAnsiString<20> { std::format("name-{}", i) },
             .maybe = i % 3 == 0 ? std::nullopt : std::optional { i },
             .text = std::format("text-{}", i) };
}

template <>
FastPathGuidRecord MakeRecord<FastPathGuidRecord>(int i)
{
    return { .id = i, .number = i * 10, .uid = SqlGuid::UnsafeParse(std::format("87654321-4321-4321-8321-{:012}", i)) };
}

/// @return The column values of @p record, for comparison.
auto Values(FastPathNumericRecord const& record)
{
    return std::tuple { record.id.Value(), record.number.Value(), record.ratio.Value(), record.maybe.Value() };
}

/// @return The column values of @p record, for comparison.
auto Values(FastPathFixedStringRecord const& record)
{
    return std::tuple { record.id.Value(),
                        record.number.Value(),
                        record.ratio.Value(),
                        std::string { record.name.Value().ToStringView() },
                        record.maybe.Value() };
}

/// @return The column values of @p record, for comparison.
auto Values(FastPathGrowableStringRecord const& record)
{
    return std::tuple { record.id.Value(),    record.number.Value(),
                        record.ratio.Value(), std::string { record.name.Value().ToStringView() },
                        record.maybe.Value(), record.text.Value() };
}

/// @return The column values of @p record, for comparison.
auto Values(FastPathGuidRecord const& record)
{
    return std::tuple { record.id.Value(), record.number.Value(), record.uid.Value() };
}

/// Seeds @ref FetchRowCount records, queries them all back through the DataMapper and checks both the
/// fetch path taken and that every record round-trips.
/// @param label The record type under test, for the failure message.
/// @param expected The path the record takes where the connection supports row-array fetch.
/// @param narrow Whether the record carries a char fixed-capacity string column.
template <typename Record>
void CheckDataMapperFetch(std::string_view label, FetchPath expected, NarrowFixedString narrow)
{
    INFO("record: " << label);

    auto dm = DataMapper {};
    dm.CreateTable<Record>();
    auto seed = std::vector<Record> {};
    for (auto const i: std::views::iota(1, FetchRowCount + 1))
        seed.push_back(MakeRecord<Record>(i));
    dm.CreateAll(seed);

    auto const& connection = dm.Connection();
    auto const rowWise =
        expected == FetchPath::RowWise && connection.SupportsNativeRowArrayFetch()
        && (narrow == NarrowFixedString::No || SqlConnection::RoundTripsNarrowTextByteExact(connection.ServerType()));

    auto probe = FastPath::Probe {};
    auto records = std::vector<Record> {};
    auto stats = SqlStatisticsSnapshot {};
    {
        auto const statistics = FastPath::StatisticsScope {};
        auto const swap = ScopedSqlLogger { probe };
        records = dm.Query<Record>().All();
        stats = FastPath::StatisticsScope::Snapshot();
    }

    CHECK(stats.rowsFetched == FetchRowCount);
    if (rowWise)
    {
        // FetchAllRowWise reports each SQLFetchScroll block through OnFetchRow. The literal 1 is coupled to
        // DataMapper's hard-coded row-array depth (detail::kDefaultRowArrayFetchDepth, 1024): all 20 rows
        // must fit in one block. If that depth ever drops below FetchRowCount, adjust this expectation.
        INFO("row-wise fetch reports one OnFetchRow per block; expects all 20 rows in one block (depth 1024)");
        CHECK(probe.fetchRows == 1);
        CHECK(probe.fetchBlocks == 0);
        CHECK(stats.blockFetches == 1);
    }
    else
    {
        CHECK(probe.fetchRows == FetchRowCount);
    }

    REQUIRE(records.size() == seed.size());
    std::ranges::sort(records, {}, [](Record const& record) { return record.id.Value(); });
    for (auto const& [actual, wanted]: std::views::zip(records, seed))
    {
        // Compared outside the assertion macro: Clang 19 with libstdc++ 14 cannot decompose a tuple comparison
        // (Catch's decomposer meets std::tuple's constrained operator<=>).
        auto const sameValues = Values(actual) == Values(wanted);
        CHECK(sameValues);
    }
}

} // namespace

TEST_CASE_METHOD(SqlTestFixture, "FastPath: DataMapper query fetch path per record shape", "[FastPath]")
{
    // Decided at compile time by detail::CanRowWiseFetchRecord (SqlRowWiseFetchableColumn on every
    // column), then at run time by SupportsNativeRowArrayFetch and, for char fixed strings,
    // RoundTripsNarrowTextByteExact.
    // clang-format off
    SECTION("int, double, optional<int>") {
        CheckDataMapperFetch<FastPathNumericRecord>("FastPathNumericRecord", FetchPath::RowWise, NarrowFixedString::No);
    }
    SECTION("int, double, SqlAnsiString<20>, optional<int>") {
        CheckDataMapperFetch<FastPathFixedStringRecord>("FastPathFixedStringRecord", FetchPath::RowWise, NarrowFixedString::Yes);
    }
    SECTION("... plus std::string") {
        CheckDataMapperFetch<FastPathGrowableStringRecord>("FastPathGrowableStringRecord", FetchPath::PerRow, NarrowFixedString::Yes);
    }
    SECTION("int, SqlGuid") {
        CheckDataMapperFetch<FastPathGuidRecord>("FastPathGuidRecord", FetchPath::PerRow, NarrowFixedString::No);
    }
    // clang-format on
}

// }}}
