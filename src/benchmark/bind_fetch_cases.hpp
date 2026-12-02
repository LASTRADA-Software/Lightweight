// SPDX-License-Identifier: Apache-2.0
//
// The workloads of the bind/fetch benchmarks, shared by `LightweightBindFetchBenchmark` (bind_fetch.cpp,
// one connection given by its connection string) and `LightweightSqliteDriverBenchmark`
// (sqlite_drivers.cpp, the same workload on an ODBC SQLite connection and on a native one). Each case is
// a function taking the connection (or the DataMapper) to run on and the recorder its measured loop is
// timed into, so both benchmarks execute the same code.
//
// A case that silently misses (a point lookup or update that finds no row) would benchmark the wrong
// thing, so every such case verifies it hit and throws otherwise. A write case also counts the rows of its
// table after the timed region: a driver that wrote nothing must fail the case, not look fast.

#pragma once

#include <Lightweight/Lightweight.hpp>

#include <chrono>
#include <cstdint>
#include <format>
#include <map>
#include <optional>
#include <random>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace BindFetchBench
{

using namespace Lightweight;

struct BenchRow
{
    static constexpr std::string_view TableName = "BenchRow";
    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    Field<int> i32 { int {} };
    Field<double> f64 { double {} };
    Field<SqlAnsiString<30>> shortText { SqlAnsiString<30> {} };
    Field<std::string> longText { std::string {} }; // 200 characters
    Field<SqlDateTime> createdAt { SqlDateTime {} };
    Field<SqlGuid> guid { SqlGuid {} };
    Field<std::optional<int>> maybeInt {}; // every third row NULL
    Field<std::optional<std::string>> maybeText {};
};

/// Narrow table for the batch cases, so a batch need not supply every column of BenchRow.
struct BenchBatchRow
{
    /// The table's name.
    static constexpr std::string_view TableName = "BenchBatchRow";
    /// Server-assigned primary key.
    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    /// 32-bit integer column.
    Field<int> i32 { int {} };
    /// Double-precision column.
    Field<double> f64 { double {} };
    /// Unbounded text column.
    Field<std::string> longText { std::string {} };
};

/// Narrow table of primitive columns only, so a column-major batch takes the native (parameter-array) path.
struct BenchNativeBatchRow
{
    /// The table's name.
    static constexpr std::string_view TableName = "BenchNativeBatchRow";
    /// Server-assigned primary key.
    Field<uint64_t, PrimaryKey::ServerSideAutoIncrement> id {};
    /// 32-bit integer column.
    Field<int> i32 { int {} };
    /// 64-bit integer column.
    Field<int64_t> i64 { int64_t {} };
    /// Double-precision column.
    Field<double> f64 { double {} };
};

inline constexpr auto InsertSql =
    R"(INSERT INTO "BenchRow" ("i32", "f64", "shortText", "longText", "createdAt", "guid", "maybeInt", "maybeText") VALUES (?, ?, ?, ?, ?, ?, ?, ?))";
inline constexpr auto UpdateSql = R"(UPDATE "BenchRow" SET "i32" = ?, "longText" = ? WHERE "id" = ?)";
inline constexpr auto DeleteSql = R"(DELETE FROM "BenchRow" WHERE "id" = ?)";
inline constexpr auto PointSql = R"(SELECT "i32" FROM "BenchRow" WHERE "id" = ?)";
inline constexpr auto SelectAllSql =
    R"(SELECT "id", "i32", "f64", "shortText", "longText", "createdAt", "guid", "maybeInt", "maybeText" FROM "BenchRow" ORDER BY "id")";
inline constexpr auto SelectAllBatchSql = R"(SELECT "id", "i32", "f64", "longText" FROM "BenchBatchRow" ORDER BY "id")";
inline constexpr auto BatchInsertSql = R"(INSERT INTO "BenchBatchRow" ("i32", "f64", "longText") VALUES (?, ?, ?))";
inline constexpr auto NativeBatchInsertSql = R"(INSERT INTO "BenchNativeBatchRow" ("i32", "i64", "f64") VALUES (?, ?, ?))";

/// Whether a single-row write case runs all its statements in one transaction or each in its own.
enum class TransactionMode : uint8_t
{
    /// One transaction around the whole loop, committed at its end (the cases without a suffix).
    OneTransaction,
    /// No explicit transaction: every statement commits on its own (the `_autocommit` cases).
    Autocommit,
};

/// Throws when a benchmarked operation did not do what the case assumes.
/// @param condition What the case assumes.
/// @param what Describes the failed assumption.
inline void Require(bool condition, std::string_view what)
{
    if (!condition)
        throw std::runtime_error { std::format("benchmark case invalid: {}", what) };
}

/// Collects one wall-clock sample per case and run.
class Recorder
{
  public:
    /// Runs @p f and appends its duration to the samples of case @p name.
    /// @param name The case name.
    /// @param f The measured code.
    template <typename F>
    void Time(std::string const& name, F&& f)
    {
        auto const start = std::chrono::steady_clock::now();
        std::forward<F>(f)();
        _cases[name].push_back(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    }

    /// @return Every case recorded so far with its samples in nanoseconds, ordered by name.
    [[nodiscard]] std::map<std::string, std::vector<int64_t>> const& Cases() const noexcept
    {
        return _cases;
    }

  private:
    std::map<std::string, std::vector<int64_t>> _cases;
};

/// Generates @p count rows deterministically: the same seed gives the same rows.
/// @param count The number of rows.
/// @param seed The seed of the generator.
/// @return The rows, ids unset.
inline std::vector<BenchRow> GenerateRows(size_t count, uint64_t seed = 42)
{
    auto rng = std::mt19937_64 { seed };
    auto rows = std::vector<BenchRow>(count);
    for (auto const index: std::views::iota(size_t { 0 }, count))
    {
        auto& row = rows[index];
        row.i32 = static_cast<int>(rng() % 1'000'000);
        row.f64 = static_cast<double>(rng() % 1'000'000) / 7.0;
        row.shortText = SqlAnsiString<30> { std::format("short-{}", rng() % 100'000) };
        row.longText = std::string(200, static_cast<char>('a' + (rng() % 26)));
        row.createdAt = SqlDateTime { std::chrono::year { 2020 },
                                      std::chrono::month { static_cast<unsigned>(1 + (rng() % 12)) },
                                      std::chrono::day { static_cast<unsigned>(1 + (rng() % 28)) },
                                      std::chrono::hours { static_cast<int>(rng() % 24) },
                                      std::chrono::minutes { static_cast<int>(rng() % 60) },
                                      std::chrono::seconds { static_cast<int>(rng() % 60) } };
        auto guid = SqlGuid {};
        for (auto& byte: guid.data)
            byte = static_cast<uint8_t>(rng());
        row.guid = guid;
        row.maybeInt = index % 3 == 0 ? std::nullopt : std::optional<int> { static_cast<int>(rng() % 1000) };
        row.maybeText = index % 3 == 0 ? std::nullopt : std::optional<std::string> { std::format("maybe-{}", rng() % 1000) };
    }
    return rows;
}

/// Drops and creates the three benchmark tables through the DataMapper's DDL.
/// @param dm The mapper whose connection gets the tables.
inline void RecreateTable(DataMapper& dm)
{
    std::ignore = SqlStatement { dm.Connection() }.ExecuteDirect(R"(DROP TABLE IF EXISTS "BenchRow")");
    dm.CreateTable<BenchRow>();
    std::ignore = SqlStatement { dm.Connection() }.ExecuteDirect(R"(DROP TABLE IF EXISTS "BenchBatchRow")");
    dm.CreateTable<BenchBatchRow>();
    std::ignore = SqlStatement { dm.Connection() }.ExecuteDirect(R"(DROP TABLE IF EXISTS "BenchNativeBatchRow")");
    dm.CreateTable<BenchNativeBatchRow>();
}

/// Deletes every row of @p table.
/// @param connection The connection to run on.
/// @param table The table name.
inline void ClearTable(SqlConnection& connection, std::string_view table)
{
    std::ignore = SqlStatement { connection }.ExecuteDirect(std::format(R"(DELETE FROM "{}")", table));
}

/// Requires @p table to hold @p expected rows; run after a case's timed region, never inside it.
/// @param connection The connection to run on.
/// @param table The table name.
/// @param expected The number of rows the case must have left.
/// @param caseName The case, for the message.
inline void RequireRowCount(SqlConnection& connection, std::string_view table, size_t expected, std::string_view caseName)
{
    auto const actual = SqlStatement { connection }
                            .ExecuteDirectScalar<int64_t>(std::format(R"(SELECT COUNT(*) FROM "{}")", table))
                            .value_or(-1);
    Require(actual == static_cast<int64_t>(expected),
            std::format("{} left {} rows in {}, expected {}", caseName, actual, table, expected));
}

/// Consumes a value so the optimizer cannot discard the fetch.
/// @param value The value to consume.
inline void Sink(uint64_t value)
{
    static uint64_t volatile sink = 0;
    sink = sink + value;
}

/// Runs @p body in one transaction or in autocommit mode.
/// @param connection The connection to run on.
/// @param mode How to run it.
/// @param body The loop to run.
template <typename F>
void RunInMode(SqlConnection& connection, TransactionMode mode, F const& body)
{
    if (mode == TransactionMode::Autocommit)
    {
        body();
        return;
    }
    auto transaction = SqlTransaction { connection };
    body();
    transaction.Commit();
}

/// @return @p name for @ref TransactionMode::OneTransaction, @p name with the suffix `_autocommit` otherwise.
/// @param name The case name of the one-transaction variant.
/// @param mode The transaction mode.
[[nodiscard]] inline std::string CaseName(std::string_view name, TransactionMode mode)
{
    return mode == TransactionMode::Autocommit ? std::format("{}_autocommit", name) : std::string { name };
}

/// Inserts @p rows into BenchRow, outside any measurement (setup of the read, update and delete cases).
/// @param connection The connection to run on.
/// @param rows The rows to insert; on a fresh table they get the ids 1 to rows.size().
inline void PopulateBenchRows(SqlConnection& connection, std::span<BenchRow const> rows)
{
    auto stmt = SqlStatement { connection };
    stmt.Prepare(InsertSql);
    auto transaction = SqlTransaction { connection };
    for (auto const& row: rows)
        std::ignore = stmt.Execute(row.i32.Value(),
                                   row.f64.Value(),
                                   row.shortText.Value(),
                                   row.longText.Value(),
                                   row.createdAt.Value(),
                                   row.guid.Value(),
                                   row.maybeInt.Value(),
                                   row.maybeText.Value());
    transaction.Commit();
}

// --- raw statement cases ---------------------------------------------------------------------------

/// `stmt_insert_single[_autocommit]`: one prepared INSERT executed per row, into an empty BenchRow.
/// @param connection The connection to run on.
/// @param rows The rows to insert.
/// @param recorder Receives the sample.
/// @param mode One transaction around the loop, or one per row.
inline void StmtInsertSingle(SqlConnection& connection,
                             std::span<BenchRow const> rows,
                             Recorder& recorder,
                             TransactionMode mode = TransactionMode::OneTransaction)
{
    auto stmt = SqlStatement { connection };
    stmt.Prepare(InsertSql);
    recorder.Time(CaseName("stmt_insert_single", mode), [&] {
        RunInMode(connection, mode, [&] {
            for (auto const& row: rows)
                std::ignore = stmt.Execute(row.i32.Value(),
                                           row.f64.Value(),
                                           row.shortText.Value(),
                                           row.longText.Value(),
                                           row.createdAt.Value(),
                                           row.guid.Value(),
                                           row.maybeInt.Value(),
                                           row.maybeText.Value());
        });
    });
    RequireRowCount(connection, BenchRow::TableName, rows.size(), CaseName("stmt_insert_single", mode));
}

/// `stmt_update_by_key[_autocommit]`: one prepared UPDATE by primary key per row (ids 1 to rows.size()).
/// @param connection The connection to run on.
/// @param rows The rows whose texts are written.
/// @param recorder Receives the sample.
/// @param mode One transaction around the loop, or one per row.
inline void StmtUpdateByKey(SqlConnection& connection,
                            std::span<BenchRow const> rows,
                            Recorder& recorder,
                            TransactionMode mode = TransactionMode::OneTransaction)
{
    auto stmt = SqlStatement { connection };
    stmt.Prepare(UpdateSql);
    recorder.Time(CaseName("stmt_update_by_key", mode), [&] {
        RunInMode(connection, mode, [&] {
            for (auto const index: std::views::iota(size_t { 0 }, rows.size()))
            {
                auto cursor =
                    stmt.Execute(static_cast<int>(index), rows[index].longText.Value(), static_cast<uint64_t>(index + 1));
                Require(cursor.NumRowsAffected() == 1, "stmt_update_by_key matched no row");
            }
        });
    });
}

/// `stmt_delete_by_key[_autocommit]`: one prepared DELETE by primary key per row (ids 1 to @p rowCount, all
/// the rows of BenchRow).
/// @param connection The connection to run on.
/// @param rowCount The number of rows to delete.
/// @param recorder Receives the sample.
/// @param mode One transaction around the loop, or one per row.
inline void StmtDeleteByKey(SqlConnection& connection,
                            size_t rowCount,
                            Recorder& recorder,
                            TransactionMode mode = TransactionMode::OneTransaction)
{
    auto stmt = SqlStatement { connection };
    stmt.Prepare(DeleteSql);
    recorder.Time(CaseName("stmt_delete_by_key", mode), [&] {
        RunInMode(connection, mode, [&] {
            for (auto const index: std::views::iota(size_t { 0 }, rowCount))
            {
                auto cursor = stmt.Execute(static_cast<uint64_t>(index + 1));
                Require(cursor.NumRowsAffected() == 1, "stmt_delete_by_key matched no row");
            }
        });
    });
    RequireRowCount(connection, BenchRow::TableName, 0, CaseName("stmt_delete_by_key", mode));
}

/// `stmt_select_point`: one prepared single-column SELECT by primary key per row.
/// @param connection The connection to run on.
/// @param rowCount The number of lookups (ids 1 to @p rowCount).
/// @param recorder Receives the sample.
inline void StmtSelectPoint(SqlConnection& connection, size_t rowCount, Recorder& recorder)
{
    auto stmt = SqlStatement { connection };
    stmt.Prepare(PointSql);
    recorder.Time("stmt_select_point", [&] {
        for (auto const index: std::views::iota(size_t { 0 }, rowCount))
        {
            auto cursor = stmt.Execute(static_cast<uint64_t>(index + 1));
            Require(cursor.FetchRow(), "stmt_select_point found no row");
            Sink(static_cast<uint64_t>(cursor.template GetColumn<int>(1)));
        }
    });
}

/// `stmt_execute_direct_adhoc`: a new statement text per lookup, so every iteration prepares.
/// @param connection The connection to run on.
/// @param rowCount The number of lookups (ids 1 to @p rowCount).
/// @param recorder Receives the sample.
inline void StmtExecuteDirectAdhoc(SqlConnection& connection, size_t rowCount, Recorder& recorder)
{
    auto stmt = SqlStatement { connection };
    recorder.Time("stmt_execute_direct_adhoc", [&] {
        for (auto const index: std::views::iota(size_t { 0 }, rowCount))
        {
            auto cursor = stmt.ExecuteDirect(std::format(R"(SELECT "i32" FROM "BenchRow" WHERE "id" = {})", index + 1));
            Require(cursor.FetchRow(), "stmt_execute_direct_adhoc found no row");
            Sink(static_cast<uint64_t>(cursor.template GetColumn<int>(1)));
        }
    });
}

/// `stmt_select_bound_columns`: reads all of BenchRow through bound output columns, bound again before
/// every fetch (required on ODBC, see docs/best-practices.md).
/// @param connection The connection to run on.
/// @param recorder Receives the sample.
inline void StmtSelectBoundColumns(SqlConnection& connection, Recorder& recorder)
{
    auto stmt = SqlStatement { connection };
    recorder.Time("stmt_select_bound_columns", [&] {
        uint64_t id {};
        int i32 {};
        double f64 {};
        SqlAnsiString<30> shortText;
        std::string longText;
        SqlDateTime createdAt;
        SqlGuid guid;
        std::optional<int> maybeInt;
        std::optional<std::string> maybeText;
        auto cursor = stmt.ExecuteDirect(SelectAllSql);
        // Bound again before every fetch, as this case always has been: it is compared with earlier binaries.
        // Binding once is as correct (stmt_select_bound_columns_bind_once measures that).
        auto const bind = [&] {
            cursor.BindOutputColumns(&id, &i32, &f64, &shortText, &longText, &createdAt, &guid, &maybeInt, &maybeText);
        };
        bind();
        while (cursor.FetchRow())
        {
            Sink(id + static_cast<uint64_t>(i32) + longText.size());
            bind();
        }
    });
}

/// `stmt_select_bound_columns_bind_once`: as @ref StmtSelectBoundColumns, but bound once before the first
/// fetch, which every driver serves: the native SQLite3 driver's registered readers run on every fetch, and
/// the ODBC driver's binders keep their post-fetch fix-ups (and restore the bound buffers) for every row.
/// @param connection The connection to run on.
/// @param recorder Receives the sample.
inline void StmtSelectBoundColumnsBindOnce(SqlConnection& connection, Recorder& recorder)
{
    auto stmt = SqlStatement { connection };
    recorder.Time("stmt_select_bound_columns_bind_once", [&] {
        uint64_t id {};
        int i32 {};
        double f64 {};
        SqlAnsiString<30> shortText;
        std::string longText;
        SqlDateTime createdAt;
        SqlGuid guid;
        std::optional<int> maybeInt;
        std::optional<std::string> maybeText;
        auto cursor = stmt.ExecuteDirect(SelectAllSql);
        cursor.BindOutputColumns(&id, &i32, &f64, &shortText, &longText, &createdAt, &guid, &maybeInt, &maybeText);
        while (cursor.FetchRow())
            Sink(id + static_cast<uint64_t>(i32) + longText.size());
    });
}

/// `stmt_select_get_column`: reads all of BenchRow cell by cell with GetColumn.
/// @param connection The connection to run on.
/// @param recorder Receives the sample.
inline void StmtSelectGetColumn(SqlConnection& connection, Recorder& recorder)
{
    auto stmt = SqlStatement { connection };
    recorder.Time("stmt_select_get_column", [&] {
        auto cursor = stmt.ExecuteDirect(SelectAllSql);
        while (cursor.FetchRow())
        {
            auto const id = cursor.template GetColumn<uint64_t>(1);
            auto const i32 = cursor.template GetColumn<int>(2);
            std::ignore = cursor.template GetColumn<double>(3);
            std::ignore = cursor.template GetColumn<SqlAnsiString<30>>(4);
            auto const longText = cursor.template GetColumn<std::string>(5);
            std::ignore = cursor.template GetColumn<SqlDateTime>(6);
            std::ignore = cursor.template GetColumn<SqlGuid>(7);
            std::ignore = cursor.template GetColumn<std::optional<int>>(8);
            std::ignore = cursor.template GetColumn<std::optional<std::string>>(9);
            Sink(id + static_cast<uint64_t>(i32) + longText.size());
        }
    });
}

// --- batch cases (own data, own table state) -------------------------------------------------------

/// Column-major batch insert of @p rows into BenchBatchRow (cleared first): `stmt_execute_batch_column_major`
/// and the `stmt_bulk_insert_column_major@N` cases.
/// @param connection The connection to run on.
/// @param rows The rows to insert.
/// @param recorder Receives the sample.
/// @param name The case name.
inline void StmtExecuteBatchColumnMajor(SqlConnection& connection,
                                        std::span<BenchRow const> rows,
                                        Recorder& recorder,
                                        std::string const& name = "stmt_execute_batch_column_major")
{
    ClearTable(connection, BenchBatchRow::TableName);
    auto i32s = std::vector<int> {};
    auto f64s = std::vector<double> {};
    auto texts = std::vector<std::string_view> {};
    for (auto const& row: rows)
    {
        i32s.push_back(row.i32.Value());
        f64s.push_back(row.f64.Value());
        texts.push_back(std::string_view { row.longText.Value() });
    }
    auto stmt = SqlStatement { connection };
    stmt.Prepare(BatchInsertSql);
    recorder.Time(name, [&] {
        auto transaction = SqlTransaction { connection };
        std::ignore = stmt.ExecuteBatch(i32s, f64s, texts);
        transaction.Commit();
    });
    RequireRowCount(connection, BenchBatchRow::TableName, rows.size(), name);
}

/// `stmt_execute_batch_column_major_native`: column-major batch of primitive columns only, so ODBC takes
/// its parameter-array path.
/// @param connection The connection to run on.
/// @param rows The rows to derive the batch from.
/// @param recorder Receives the sample.
inline void StmtExecuteBatchColumnMajorNative(SqlConnection& connection, std::span<BenchRow const> rows, Recorder& recorder)
{
    ClearTable(connection, BenchNativeBatchRow::TableName);
    auto i32s = std::vector<int> {};
    auto i64s = std::vector<int64_t> {};
    auto f64s = std::vector<double> {};
    for (auto const& row: rows)
    {
        i32s.push_back(row.i32.Value());
        i64s.push_back(static_cast<int64_t>(row.i32.Value()) * 1'000'003);
        f64s.push_back(row.f64.Value());
    }
    // The point of this case: it must measure the native column-major path, not the soft one. A library without ODBC
    // has no parameter arrays (SqlNativeBatchable is false there), so the case runs the path that build has.
#if defined(LIGHTWEIGHT_DRIVER_ODBC) || !defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    static_assert(SqlNativeBatchable<decltype(i32s), decltype(i64s), decltype(f64s)>);
#endif
    auto stmt = SqlStatement { connection };
    stmt.Prepare(NativeBatchInsertSql);
    recorder.Time("stmt_execute_batch_column_major_native", [&] {
        auto transaction = SqlTransaction { connection };
        std::ignore = stmt.ExecuteBatch(i32s, i64s, f64s);
        transaction.Commit();
    });
    RequireRowCount(connection, BenchNativeBatchRow::TableName, rows.size(), "stmt_execute_batch_column_major_native");
}

/// Row-major batch insert of @p rows into BenchBatchRow (cleared first): `stmt_execute_batch_row_major` and
/// the `stmt_bulk_insert_row_major@N` cases.
/// @param connection The connection to run on.
/// @param rows The rows to insert.
/// @param recorder Receives the sample.
/// @param name The case name.
inline void StmtExecuteBatchRowMajor(SqlConnection& connection,
                                     std::span<BenchRow const> rows,
                                     Recorder& recorder,
                                     std::string const& name = "stmt_execute_batch_row_major")
{
    struct BatchRow
    {
        int i32;
        double f64;
        SqlAnsiString<200> text;
    };
    ClearTable(connection, BenchBatchRow::TableName);
    auto batch = std::vector<BatchRow> {};
    for (auto const& row: rows)
        batch.push_back(
            { .i32 = row.i32.Value(), .f64 = row.f64.Value(), .text = SqlAnsiString<200> { row.longText.Value() } });
    auto stmt = SqlStatement { connection };
    stmt.Prepare(BatchInsertSql);
    recorder.Time(name, [&] {
        auto transaction = SqlTransaction { connection };
        std::ignore = stmt.ExecuteBatch(
            std::span<BatchRow const> { batch },
            [](BatchRow const& r) -> auto const& { return r.i32; },
            [](BatchRow const& r) -> auto const& { return r.f64; },
            [](BatchRow const& r) -> auto const& { return r.text; });
        transaction.Commit();
    });
    RequireRowCount(connection, BenchBatchRow::TableName, rows.size(), name);
}

/// `stmt_bulk_fetch_all@N`: reads every row of BenchBatchRow through bound output columns, bound again
/// before every fetch (required on ODBC).
/// @param connection The connection to run on.
/// @param rowCount The number of rows BenchBatchRow holds (verified).
/// @param recorder Receives the sample.
/// @param name The case name.
inline void StmtBulkFetchAll(SqlConnection& connection, size_t rowCount, Recorder& recorder, std::string const& name)
{
    auto stmt = SqlStatement { connection };
    recorder.Time(name, [&] {
        uint64_t id {};
        int i32 {};
        double f64 {};
        std::string longText;
        auto fetched = size_t { 0 };
        auto cursor = stmt.ExecuteDirect(SelectAllBatchSql);
        auto const bind = [&] {
            cursor.BindOutputColumns(&id, &i32, &f64, &longText);
        };
        bind();
        while (cursor.FetchRow())
        {
            ++fetched;
            Sink(id + static_cast<uint64_t>(i32) + longText.size());
            bind();
        }
        Require(fetched == rowCount, "stmt_bulk_fetch_all returned an unexpected row count");
    });
}

// --- DataMapper cases ------------------------------------------------------------------------------

/// `mapper_create`: creates @p rowCount generated records one by one with Create(), in one transaction, into
/// BenchRow (cleared first).
/// @param dm The mapper to run on.
/// @param rowCount The number of records.
/// @param recorder Receives the sample.
/// @return The ids the mapper assigned, in creation order.
inline std::vector<uint64_t> MapperCreate(DataMapper& dm, size_t rowCount, Recorder& recorder)
{
    auto& connection = dm.Connection();
    ClearTable(connection, BenchRow::TableName);
    auto records = GenerateRows(rowCount);
    recorder.Time("mapper_create", [&] {
        auto transaction = SqlTransaction { connection };
        for (auto& record: records)
            dm.Create(record);
        transaction.Commit();
    });
    RequireRowCount(connection, BenchRow::TableName, rowCount, "mapper_create");
    // DELETE does not reset the auto-increment sequence, so look up the ids the mapper really assigned.
    auto ids = std::vector<uint64_t> {};
    for (auto const& record: records)
        ids.push_back(record.id.Value());
    return ids;
}

/// `mapper_query_single`: loads one record by primary key per id with QuerySingle().
/// @param dm The mapper to run on.
/// @param ids The ids to look up, each of which must exist.
/// @param recorder Receives the sample.
inline void MapperQuerySingle(DataMapper& dm, std::span<uint64_t const> ids, Recorder& recorder)
{
    recorder.Time("mapper_query_single", [&] {
        for (auto const id: ids)
        {
            auto const record = dm.QuerySingle<BenchRow>(id);
            Require(record.has_value(), "mapper_query_single found no row");
            Sink(record->id.Value());
        }
    });
}

/// `mapper_query_all` and the `mapper_query_all@N` cases: loads every record of BenchRow with
/// `Query<BenchRow>().All()`.
/// @param dm The mapper to run on.
/// @param rowCount The number of records BenchRow holds (verified).
/// @param recorder Receives the sample.
/// @param name The case name.
inline void MapperQueryAll(DataMapper& dm, size_t rowCount, Recorder& recorder, std::string const& name = "mapper_query_all")
{
    auto const failure = std::format("{} returned an unexpected row count", name);
    recorder.Time(name, [&] {
        auto const all = dm.Query<BenchRow>().All();
        Require(all.size() == rowCount, failure);
        Sink(all.size());
    });
}

/// `mapper_create`, `mapper_query_single`, `mapper_query_all` on a cleared BenchRow.
/// @param dm The mapper to run on.
/// @param rowCount The number of records.
/// @param recorder Receives the samples.
inline void MapperCases(DataMapper& dm, size_t rowCount, Recorder& recorder)
{
    auto const ids = MapperCreate(dm, rowCount, recorder);
    MapperQuerySingle(dm, ids, recorder);
    MapperQueryAll(dm, rowCount, recorder);
}

/// `mapper_update`: loads every record of BenchRow (untimed), changes two fields of each (`i32` to a negative
/// value, `longText`), then writes each back by primary key with Update(), in one transaction.
/// @param dm The mapper to run on.
/// @param rowCount The number of records BenchRow holds (verified).
/// @param recorder Receives the sample.
inline void MapperUpdate(DataMapper& dm, size_t rowCount, Recorder& recorder)
{
    auto& connection = dm.Connection();
    auto records = dm.Query<BenchRow>().All();
    Require(records.size() == rowCount, "mapper_update found an unexpected row count");
    for (auto const index: std::views::iota(size_t { 0 }, records.size()))
    {
        records[index].i32 = -1 - static_cast<int>(index);
        records[index].longText = std::string(200, static_cast<char>('A' + (index % 26)));
    }
    recorder.Time("mapper_update", [&] {
        auto transaction = SqlTransaction { connection };
        for (auto& record: records)
            dm.Update(record);
        transaction.Commit();
    });
    // Every record written: as many rows carry a negative i32 as there are records.
    auto const updated = SqlStatement { connection }
                             .ExecuteDirectScalar<int64_t>(R"(SELECT COUNT(*) FROM "BenchRow" WHERE "i32" < 0)")
                             .value_or(-1);
    Require(updated == static_cast<int64_t>(rowCount),
            std::format("mapper_update updated {} rows, expected {}", updated, rowCount));
}

/// `mapper_delete`: loads every record of BenchRow (untimed), then deletes each by primary key with Delete(),
/// in one transaction.
/// @param dm The mapper to run on.
/// @param rowCount The number of records BenchRow holds (verified).
/// @param recorder Receives the sample.
inline void MapperDelete(DataMapper& dm, size_t rowCount, Recorder& recorder)
{
    auto& connection = dm.Connection();
    auto const records = dm.Query<BenchRow>().All();
    Require(records.size() == rowCount, "mapper_delete found an unexpected row count");
    recorder.Time("mapper_delete", [&] {
        auto transaction = SqlTransaction { connection };
        for (auto const& record: records)
            Require(dm.Delete(record) == 1, "mapper_delete matched no row");
        transaction.Commit();
    });
    RequireRowCount(connection, BenchRow::TableName, 0, "mapper_delete");
}

/// `mapper_create_all@N`: inserts @p rows into BenchRow (cleared first) with one CreateAll(), in one
/// transaction.
/// @param dm The mapper to run on.
/// @param rows The records to insert.
/// @param recorder Receives the sample.
/// @param name The case name.
inline void MapperCreateAll(DataMapper& dm, std::span<BenchRow const> rows, Recorder& recorder, std::string const& name)
{
    auto& connection = dm.Connection();
    ClearTable(connection, BenchRow::TableName);
    recorder.Time(name, [&] {
        auto transaction = SqlTransaction { connection };
        dm.CreateAll(rows);
        transaction.Commit();
    });
    RequireRowCount(connection, BenchRow::TableName, rows.size(), name);
}

} // namespace BindFetchBench
