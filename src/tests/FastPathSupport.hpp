// SPDX-License-Identifier: Apache-2.0
#pragma once

// Shared helpers for the fast-path pin tests (FastPathTests.cpp, FastPathHookTests.cpp).
//
// Everything here uses only the public API (SqlStatement, SqlLogger, SqlStatistics, DataMapper) so the
// very same tests compile against the library from before and after a binder refactoring, and must
// produce the same result on both: they pin, per column type, which execution or fetch path actually
// runs, so a type that silently stops qualifying for a fast path fails instead of just getting slower.

#include "Utils.hpp"

#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>

namespace FastPath
{

/// Rows inserted by every batch case: enough to tell one native execution from one execution per row.
inline constexpr std::size_t BatchRowCount = 8;

/// Which batch execution path a case expects.
enum class BatchPath : std::uint8_t
{
    Native, ///< One native ODBC parameter-array execution for the whole batch.
    Soft,   ///< One execution per row.
};

/// Counts the logger hooks that reveal which execution or fetch path ran.
struct Probe: Lightweight::SqlLogger::Null
{
    std::size_t nativeBatches = 0; ///< OnExecuteNativeBatch calls (not forwarded to OnExecuteBatch).
    std::size_t batchExecutes = 0; ///< OnExecuteBatch calls.
    std::size_t executes = 0;      ///< OnExecute calls.
    std::size_t fetchBlocks = 0;   ///< OnFetchBlock calls (transparent block prefetch).
    std::size_t fetchRows = 0;     ///< OnFetchRow calls.

    void OnExecuteNativeBatch(std::string_view /*query*/) override
    {
        ++nativeBatches;
    }
    void OnExecuteBatch() override
    {
        ++batchExecutes;
    }
    void OnExecute(std::string_view const& /*query*/) override
    {
        ++executes;
    }
    void OnFetchBlock(std::size_t /*rowsInBlock*/) override
    {
        ++fetchBlocks;
    }
    void OnFetchRow() override
    {
        ++fetchRows;
    }
};

/// Enables statistics collection with a zero baseline for its lifetime, restoring the prior state after.
struct StatisticsScope
{
    ScopedSqlStatisticsEnabled enabled {};

    StatisticsScope()
    {
        Lightweight::SqlStatistics::Instance().Reset();
    }
    ~StatisticsScope()
    {
        Lightweight::SqlStatistics::Instance().Reset();
    }
    StatisticsScope(StatisticsScope const&) = delete;
    StatisticsScope& operator=(StatisticsScope const&) = delete;
    StatisticsScope(StatisticsScope&&) = delete;
    StatisticsScope& operator=(StatisticsScope&&) = delete;

    /// @return The counters recorded since construction.
    [[nodiscard]] static Lightweight::SqlStatisticsSnapshot Snapshot() noexcept
    {
        return Lightweight::SqlStatistics::Instance().Snapshot();
    }
};

/// What one batch execution reported: the logger hook counts and the statistics counters.
struct BatchObservation
{
    Probe probe;                                 ///< Logger hook counts during the batch call.
    Lightweight::SqlStatisticsSnapshot stats {}; ///< Statistics recorded during the batch call.
    bool supportsNativeRowBatch = false;         ///< The connection's SupportsNativeRowBatch().

    /// @return Number of operations recorded under @p operation.
    [[nodiscard]] std::uint64_t Count(Lightweight::SqlStatisticsOperation operation) const noexcept
    {
        return stats[operation].Total();
    }
};

// {{{ Sample values per column type

/// Per-type sample data: the column type to create, the value for row @c i, and how it reads back.
///
/// A specialization provides @c Column and @c Make(i); it may provide @c Read (the type read back,
/// default: the value type itself) and @c Expected(i) (the read-back value, default: @c Make(i)).
template <typename T>
struct Sample;

template <>
struct Sample<int>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Integer {};
    static int Make(std::size_t i)
    {
        return (static_cast<int>(i) * 7) - 20;
    }
};

template <>
struct Sample<std::int64_t>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Bigint {};
    static std::int64_t Make(std::size_t i)
    {
        return (static_cast<std::int64_t>(i) + 1) * 3'000'000'000LL; // beyond the 32-bit range
    }
};

template <>
struct Sample<double>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Real {};
    static double Make(std::size_t i)
    {
        return static_cast<double>(i) + 0.5; // exactly representable even in single precision
    }
};

template <>
struct Sample<bool>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Bool {};
    static bool Make(std::size_t i)
    {
        return i % 2 == 0;
    }
};

template <>
struct Sample<std::string>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 20 };
    static std::string Make(std::size_t i)
    {
        return std::format("str-{}", i);
    }
};

template <>
struct Sample<std::string_view>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 20 };
    using Read = std::string;
    static constexpr std::array<std::string_view, BatchRowCount> Words {
        "view-0", "view-1", "view-2", "view-3", "view-4", "view-5", "view-6", "view-7",
    };
    static std::string_view Make(std::size_t i)
    {
        return Words.at(i);
    }
    static std::string Expected(std::size_t i)
    {
        return std::string { Words.at(i) };
    }
};

template <std::size_t N, typename CharT, Lightweight::SqlFixedStringMode Mode>
struct Sample<Lightweight::SqlFixedString<N, CharT, Mode>>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Varchar { .size = N };
    using Read = std::string;
    static Lightweight::SqlFixedString<N, CharT, Mode> Make(std::size_t i)
    {
        return Lightweight::SqlFixedString<N, CharT, Mode> { Expected(i) };
    }
    static std::string Expected(std::size_t i)
    {
        return std::format("fix-{}", i);
    }
};

template <>
struct Sample<Lightweight::SqlDateTime>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::DateTime {};
    static Lightweight::SqlDateTime Make(std::size_t i)
    {
        using namespace std::chrono_literals;
        return Lightweight::SqlDateTime { 2026y,
                                          std::chrono::March,
                                          std::chrono::day { static_cast<unsigned>(i) + 1 },
                                          std::chrono::hours { 10 },
                                          std::chrono::minutes { static_cast<int>(i) },
                                          std::chrono::seconds { 30 } };
    }
};

template <>
struct Sample<Lightweight::SqlDate>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Date {};
    static Lightweight::SqlDate Make(std::size_t i)
    {
        using namespace std::chrono_literals;
        return Lightweight::SqlDate { 2026y, std::chrono::April, std::chrono::day { static_cast<unsigned>(i) + 1 } };
    }
};

template <>
struct Sample<Lightweight::SqlTime>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Time {};
    static Lightweight::SqlTime Make(std::size_t i)
    {
        return Lightweight::SqlTime { std::chrono::hours { static_cast<int>(i) + 1 },
                                      std::chrono::minutes { 15 },
                                      std::chrono::seconds { 30 } };
    }
};

template <>
struct Sample<Lightweight::SqlGuid>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Guid {};
    static Lightweight::SqlGuid Make(std::size_t i)
    {
        return Lightweight::SqlGuid::UnsafeParse(std::format("12345678-1234-4234-8234-{:012}", i + 1));
    }
};

template <>
struct Sample<Lightweight::SqlNumeric<10, 2>>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::Decimal { .precision = 10, .scale = 2 };
    using Read = double;
    static Lightweight::SqlNumeric<10, 2> Make(std::size_t i)
    {
        return Lightweight::SqlNumeric<10, 2> { Expected(i) };
    }
    static double Expected(std::size_t i)
    {
        return static_cast<double>(i) + 0.25; // exact in binary floating point and in DECIMAL(10, 2)
    }
};

template <>
struct Sample<Lightweight::SqlDynamicBinary<16>>
{
    static constexpr auto Column = Lightweight::SqlColumnTypeDefinitions::VarBinary { .size = 16 };
    static Lightweight::SqlDynamicBinary<16> Make(std::size_t i)
    {
        auto const byte = static_cast<std::uint8_t>(i);
        return Lightweight::SqlDynamicBinary<16> { { byte, 0x00, 0xFF, byte } };
    }
};

/// The type a sample value of type @p T is read back as.
template <typename T>
struct ReadTypeOf
{
    using type = T;
};

template <typename T>
    requires requires { typename Sample<T>::Read; }
struct ReadTypeOf<T>
{
    using type = Sample<T>::Read;
};

/// Shorthand for @ref ReadTypeOf.
template <typename T>
using ReadType = ReadTypeOf<T>::type;

/// @return The value a sample of type @p T written for row @p i reads back as.
template <typename T>
ReadType<T> ExpectedOf(std::size_t i)
{
    if constexpr (requires { Sample<T>::Expected(i); })
        return Sample<T>::Expected(i);
    else
        return Sample<T>::Make(i);
}

/// Nullable variant of any sample type: every third row (starting with the first) is NULL.
template <typename T>
struct Sample<std::optional<T>>
{
    static constexpr auto Column = Sample<T>::Column;
    using Read = std::optional<ReadType<T>>;
    static std::optional<T> Make(std::size_t i)
    {
        if (i % 3 == 0)
            return std::nullopt;
        return Sample<T>::Make(i);
    }
    static Read Expected(std::size_t i)
    {
        if (i % 3 == 0)
            return std::nullopt;
        return ExpectedOf<T>(i);
    }
};

// }}}

/// Name of the table every batch case writes to; the fixture drops it between cases.
inline constexpr std::string_view BatchTable = "FastPathBatch";

/// Creates the batch table: an integer key plus one value column of @p T's sample column type.
template <typename T>
void CreateBatchTable(Lightweight::SqlStatement& stmt)
{
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        migration.CreateTable(BatchTable)
            .PrimaryKey("Id", Lightweight::SqlColumnTypeDefinitions::Integer {})
            .Column("Value", Sample<T>::Column);
    });
    stmt.Prepare(stmt.Query(BatchTable).Insert().Set("Id", Lightweight::SqlWildcard).Set("Value", Lightweight::SqlWildcard));
}

/// Reads the batch table back and checks every row against the sample values of @p T.
template <typename T>
void CheckBatchRoundTrip(Lightweight::SqlStatement& stmt)
{
    auto cursor = stmt.ExecuteDirect(R"(SELECT "Id", "Value" FROM "FastPathBatch" ORDER BY "Id")");
    for (auto const i: std::views::iota(std::size_t { 0 }, BatchRowCount))
    {
        REQUIRE(cursor.FetchRow());
        // Sequenced reads in column order: MS SQL requires per-row SQLGetData left to right.
        auto const id = cursor.GetColumn<int>(1);
        auto const value = cursor.GetColumn<ReadType<T>>(2);
        CHECK(id == static_cast<int>(i) + 1);
        auto const context = [&] {
            if constexpr (std::formattable<ReadType<T>, char>)
                return std::format("row {}: read {}, expected {}", i, value, ExpectedOf<T>(i));
            else
                return std::format("row {}", i);
        }();
        INFO(context);
        CHECK(value == ExpectedOf<T>(i));
    }
    CHECK_FALSE(cursor.FetchRow());
}

/// Inserts @ref BatchRowCount rows through the column-major @c ExecuteBatch (an @c int key column and a
/// column of @p T) and checks the data round-trips.
/// @return The hooks and statistics observed during the @c ExecuteBatch call alone.
template <typename T>
BatchObservation RunColumnMajorBatch()
{
    auto stmt = Lightweight::SqlStatement {};
    CreateBatchTable<T>(stmt);

    auto ids = std::array<int, BatchRowCount> {};
    auto values = std::array<T, BatchRowCount> {};
    for (auto const i: std::views::iota(std::size_t { 0 }, BatchRowCount))
    {
        ids.at(i) = static_cast<int>(i) + 1;
        values.at(i) = Sample<T>::Make(i);
    }

    auto observation = BatchObservation {};
    observation.supportsNativeRowBatch = stmt.Connection().SupportsNativeRowBatch();
    {
        auto const statistics = StatisticsScope {};
        auto const swap = ScopedSqlLogger { observation.probe };
        (void) stmt.ExecuteBatch(ids, values);
        observation.stats = StatisticsScope::Snapshot();
    }

    CheckBatchRoundTrip<T>(stmt);
    return observation;
}

/// A row of a row-major batch: an @c int key and one value of @p T. Over-aligned to a multiple of
/// 8 bytes (the size of the driver's per-row length indicator) so that the indicator-alignment
/// precondition of the native row-wise path holds and only the value type decides the path.
template <typename T>
struct alignas(alignof(std::int64_t)) AlignedRow
{
    int key {};
    T value {};
};

/// A row with natural layout (no over-alignment); used to pin the indicator-alignment fallback.
template <typename T>
struct NaturalRow
{
    int key {};
    T value {};
};

/// Inserts @ref BatchRowCount rows of @p Row (an @c int @c key and a @c value member) through the
/// row-major @c ExecuteBatch and checks the data round-trips.
/// @return The hooks and statistics observed during the @c ExecuteBatch call alone.
template <typename Row>
BatchObservation RunRowMajorBatch()
{
    using T = decltype(Row::value);

    auto stmt = Lightweight::SqlStatement {};
    CreateBatchTable<T>(stmt);

    auto rows = std::array<Row, BatchRowCount> {};
    for (auto const i: std::views::iota(std::size_t { 0 }, BatchRowCount))
    {
        rows.at(i).key = static_cast<int>(i) + 1;
        rows.at(i).value = Sample<T>::Make(i);
    }

    auto observation = BatchObservation {};
    observation.supportsNativeRowBatch = stmt.Connection().SupportsNativeRowBatch();
    {
        auto const statistics = StatisticsScope {};
        auto const swap = ScopedSqlLogger { observation.probe };
        (void) stmt.ExecuteBatch(
            std::span<Row const> { rows },
            [](Row const& row) -> int const& { return row.key; },
            [](Row const& row) -> T const& { return row.value; });
        observation.stats = StatisticsScope::Snapshot();
    }

    CheckBatchRoundTrip<T>(stmt);
    return observation;
}

/// One row of the column-major expectation table: the batch path a column of @p T must take.
template <typename T>
struct ColumnMajorCase
{
    /// The column value type under test.
    using Type = T;

    std::string_view label; ///< The type's name, for section names and failure messages.
    BatchPath expected {};  ///< The path the type must take; every table row sets it.
};

/// The column-major expectation table, shared by the statistics-based (FastPathTests.cpp) and the
/// hook-based (FastPathHookTests.cpp) checks. Decided at compile time by SqlNativeBatchable
/// (SqlNativeContiguousValueConcept on every column).
inline constexpr auto ColumnMajorCases = std::tuple {
    ColumnMajorCase<int> { .label = "int", .expected = BatchPath::Native },
    ColumnMajorCase<std::int64_t> { .label = "int64_t", .expected = BatchPath::Native },
    ColumnMajorCase<double> { .label = "double", .expected = BatchPath::Native },
    ColumnMajorCase<bool> { .label = "bool", .expected = BatchPath::Native },
    ColumnMajorCase<Lightweight::SqlFixedString<20>> { .label = "SqlFixedString<20>", .expected = BatchPath::Native },
    ColumnMajorCase<Lightweight::SqlAnsiString<20>> { .label = "SqlAnsiString<20>", .expected = BatchPath::Native },
    ColumnMajorCase<Lightweight::SqlDateTime> { .label = "SqlDateTime", .expected = BatchPath::Native },
    ColumnMajorCase<Lightweight::SqlDate> { .label = "SqlDate", .expected = BatchPath::Native },
    ColumnMajorCase<Lightweight::SqlTime> { .label = "SqlTime", .expected = BatchPath::Soft },
    ColumnMajorCase<Lightweight::SqlGuid> { .label = "SqlGuid", .expected = BatchPath::Soft },
    ColumnMajorCase<std::string> { .label = "std::string", .expected = BatchPath::Soft },
    ColumnMajorCase<std::string_view> { .label = "std::string_view", .expected = BatchPath::Soft },
    ColumnMajorCase<std::optional<int>> { .label = "std::optional<int>", .expected = BatchPath::Soft },
};

/// Calls @p f once per row of @ref ColumnMajorCases, with the row (a @ref ColumnMajorCase).
/// @param f A generic callable; its argument's @c Type names the column value type.
template <typename F>
void ForEachColumnMajorCase(F const& f)
{
    std::apply([&](auto const&... rows) { (f(rows), ...); }, ColumnMajorCases);
}

} // namespace FastPath
