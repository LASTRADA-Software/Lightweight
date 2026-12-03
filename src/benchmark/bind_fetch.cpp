// SPDX-License-Identifier: Apache-2.0
//
// Runtime benchmark for the bind/fetch hot paths: single-row statements, column- and row-major
// batches, and the DataMapper on top. It exists so a large internal refactoring can prove it did not
// slow anything down: record a baseline JSON on the old build, a second one on the new build, and
// compare them with `scripts/bench-compare.py`.
//
//     LightweightBindFetchBenchmark [--rows N] [--runs N] [--warmup N] [--setup-sql SQL]...
//                                   [--json FILE] [--all-cases] [connectionString | sqlite3:<path>]
//
// The database is an ODBC connection string, or `sqlite3:<path>` for a file opened by the native SQLite3 driver
// (connect_arg.hpp); without ODBC in the library the default is `sqlite3:<temporary directory>/bench.db`.
//
// Every run recreates the tables, generates `--rows` rows deterministically and times only the
// measured loops. `--warmup` untimed runs precede the timed ones; each `--setup-sql` statement is
// executed once on the benchmark's connection right after connecting (e.g. SQLite PRAGMAs that take
// the disk out of the measurement). The case names are stable; later phases reuse them.
// `--all-cases` additionally runs the statement-level and DataMapper cases written for the SQLite driver
// comparison (`LightweightSqliteDriverBenchmark`), among them bulk cases of 100000 rows — without it exactly the
// eleven original cases run, so a gate run takes as long as before. The workloads live in
// bind_fetch_cases.hpp.
//
// A case that silently misses (a point lookup or update that finds no row) would benchmark the wrong
// thing, so every such case verifies it hit and the benchmark fails with exit code 1 otherwise.

#include "bind_fetch_cases.hpp"
#include "connect_arg.hpp"

#include <Lightweight/Lightweight.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <print>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

using namespace Lightweight;
using namespace BindFetchBench;

namespace
{

/// Row counts of the `stmt_bulk_*`, `mapper_create_all@N` and `mapper_query_all@N` cases, whatever `--rows` says.
constexpr auto BulkRowCounts = std::array<size_t, 2> { 1'000, 100'000 };

struct Options
{
    size_t rows = 20'000;
    size_t runs = 10;
    size_t warmup = 1;
    std::vector<std::string> setupSql;
    std::string jsonFile;
    bool allCases = false;
    std::string connectionString = BenchConnect::DefaultConnectArgument("DRIVER=SQLite3;Database=bench.db", "bench.db");
};

constexpr auto UsageText =
    "usage: LightweightBindFetchBenchmark [--rows N] [--runs N] [--warmup N] [--setup-sql SQL]... [--json FILE] "
    "[--all-cases] [connectionString | sqlite3:<path>]";

/// Parses a non-negative decimal number; std::nullopt for anything else (empty, sign, trailing junk).
std::optional<size_t> ParseCount(std::string_view text)
{
    size_t value = 0;
    auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc {} || end != text.data() + text.size())
        return std::nullopt;
    return value;
}

/// Parsed command line, or std::nullopt on a usage error (unknown option, missing or bad value).
std::optional<Options> ParseArguments(std::span<char* const> args)
{
    auto options = Options {};
    // An option consumes the argument after it, so walk the arguments (after the program name) with an
    // iterator rather than one element at a time.
    auto const rest = args | std::views::drop(1);
    auto next = std::ranges::begin(rest);
    auto const end = std::ranges::end(rest);
    while (next != end)
    {
        auto const arg = std::string_view { *next++ };
        if (!arg.starts_with("--"))
        {
            options.connectionString = std::string { arg };
            continue;
        }
        if (arg == "--all-cases")
        {
            options.allCases = true;
            continue;
        }
        if (next == end)
            return std::nullopt;
        auto const value = std::string_view { *next++ };
        if (arg == "--json")
            options.jsonFile = value;
        else if (arg == "--setup-sql")
            options.setupSql.emplace_back(value);
        else if (arg == "--rows" || arg == "--runs" || arg == "--warmup")
        {
            auto const count = ParseCount(value);
            if (!count || (arg != "--warmup" && *count == 0))
                return std::nullopt;
            if (arg == "--rows")
                options.rows = *count;
            else if (arg == "--runs")
                options.runs = *count;
            else
                options.warmup = *count;
        }
        else
            return std::nullopt;
    }
    return options;
}

/// The cases added for the driver comparison (`--all-cases`): statement-level ones, then `mapper_update`,
/// `mapper_delete`, `mapper_create_all@N` and `mapper_query_all@N`; after the eleven original ones so those
/// run exactly as before. Each starts from tables in a known state.
void RunAdditionalCases(DataMapper& dm, Recorder& recorder, std::span<BenchRow const> rows)
{
    auto& connection = dm.Connection();

    RecreateTable(dm);
    StmtInsertSingle(connection, rows, recorder, TransactionMode::Autocommit);
    StmtUpdateByKey(connection, rows, recorder, TransactionMode::Autocommit);
    StmtExecuteDirectAdhoc(connection, rows.size(), recorder);
    StmtDeleteByKey(connection, rows.size(), recorder, TransactionMode::Autocommit);

    RecreateTable(dm);
    PopulateBenchRows(connection, rows);
    StmtDeleteByKey(connection, rows.size(), recorder);

    auto const bulkRows = GenerateRows(BulkRowCounts.back());
    for (auto const count: BulkRowCounts)
    {
        auto const slice = std::span<BenchRow const> { bulkRows }.first(count);
        StmtExecuteBatchColumnMajor(connection, slice, recorder, std::format("stmt_bulk_insert_column_major@{}", count));
        StmtBulkFetchAll(connection, count, recorder, std::format("stmt_bulk_fetch_all@{}", count));
        StmtExecuteBatchRowMajor(connection, slice, recorder, std::format("stmt_bulk_insert_row_major@{}", count));
    }

    // --- DataMapper cases of the driver comparison -----------------------------------------------
    RecreateTable(dm);
    PopulateBenchRows(connection, rows);
    MapperUpdate(dm, rows.size(), recorder);
    MapperDelete(dm, rows.size(), recorder);
    for (auto const count: BulkRowCounts)
    {
        auto const slice = std::span<BenchRow const> { bulkRows }.first(count);
        MapperCreateAll(dm, slice, recorder, std::format("mapper_create_all@{}", count));
        MapperQueryAll(dm, count, recorder, std::format("mapper_query_all@{}", count));
    }
}

void RunOnce(DataMapper& dm, Recorder& recorder, size_t rowCount, bool allCases)
{
    auto const rows = GenerateRows(rowCount);
    RecreateTable(dm);
    auto& connection = dm.Connection();

    // --- raw statement cases -------------------------------------------------------------------
    StmtInsertSingle(connection, rows, recorder);
    StmtUpdateByKey(connection, rows, recorder);
    StmtSelectPoint(connection, rowCount, recorder);
    StmtSelectBoundColumns(connection, recorder);
    StmtSelectGetColumn(connection, recorder);

    // --- batch cases (own data, own table state) -----------------------------------------------
    StmtExecuteBatchColumnMajor(connection, rows, recorder);
    StmtExecuteBatchColumnMajorNative(connection, rows, recorder);
    StmtExecuteBatchRowMajor(connection, rows, recorder);

    // --- DataMapper cases ----------------------------------------------------------------------
    MapperCases(dm, rowCount, recorder);

    if (allCases)
        RunAdditionalCases(dm, recorder, rows);
}

void WriteJson(std::string const& path, Recorder const& recorder)
{
    auto out = std::ofstream { path };
    out << R"({"cases": {)";
    auto firstCase = true;
    for (auto const& [name, samples]: recorder.Cases())
    {
        out << (firstCase ? "" : ", ") << '"' << name << R"(": {"runs_ns": [)";
        firstCase = false;
        for (auto const index: std::views::iota(size_t { 0 }, samples.size()))
            out << (index ? ", " : "") << samples[index];
        out << "]}";
    }
    out << "}}\n";
}

void PrintSummary(Recorder const& recorder)
{
    for (auto const& [name, samples]: recorder.Cases())
    {
        auto sorted = samples;
        std::ranges::sort(sorted);
        std::println("{:<40} median {:10.3f} ms   min {:10.3f} ms   runs={}",
                     name,
                     static_cast<double>(sorted[sorted.size() / 2]) / 1e6,
                     static_cast<double>(sorted.front()) / 1e6,
                     sorted.size());
    }
}

} // namespace

int main(int argc, char** argv)
{
    auto const options = ParseArguments(std::span<char* const> { argv, static_cast<size_t>(argc) });
    if (!options)
    {
        std::println(stderr, "{}", UsageText);
        return 2;
    }

    auto recorder = Recorder {};
    try
    {
        BenchConnect::SetDefaultConnection(options->connectionString);
        auto dm = DataMapper {};
        for (auto const& sql: options->setupSql)
            std::ignore = SqlStatement { dm.Connection() }.ExecuteDirect(sql);

        std::println("== {} rows x {} runs + {} warmup ({})",
                     options->rows,
                     options->runs,
                     options->warmup,
                     options->connectionString);
        auto discarded = Recorder {};
        for (auto const run: std::views::iota(size_t { 0 }, options->warmup + options->runs))
        {
            auto const warmingUp = run < options->warmup;
            std::print("{} {}\r", warmingUp ? "warmup" : "run", warmingUp ? run + 1 : run - options->warmup + 1);
            std::fflush(stdout);
            RunOnce(dm, warmingUp ? discarded : recorder, options->rows, options->allCases);
        }
        std::println("");
    }
    catch (std::exception const& e)
    {
        std::println(stderr, "error: {}", e.what());
        return 1;
    }

    PrintSummary(recorder);
    if (!options->jsonFile.empty())
        WriteJson(options->jsonFile, recorder);
    return 0;
}
