// SPDX-License-Identifier: Apache-2.0
//
// Statement-level and DataMapper comparison of the two ways Lightweight talks to SQLite: the ODBC driver with the
// SQLite ODBC driver behind it, and the native SQLite3 driver. Every case of bind_fetch_cases.hpp runs on both,
// with the same code, and the report prints both minima and their ratio `native / odbc`.
//
//     LightweightSqliteDriverBenchmark [--rows N] [--runs N] [--warmup N] [--json FILE]
//                                      [--odbc-driver NAME] [--case SUBSTRING]... [--exclude-case SUBSTRING]...
//                                      [--driver-defaults] [--odbc-synchronous off|normal|full]
//                                      [--native-synchronous off|normal|full]
//
// Fair-comparison rules (see how_to.md):
//  - a fresh database per case, driver and run (a deleted file, or a new `:memory:` database — ODBC:
//    `Database=:memory:`), set up untimed with the same DDL (the DataMapper's) and the same rows;
//  - the same `PRAGMA synchronous=OFF` and `PRAGMA journal_mode=MEMORY` on both connections right after
//    connecting, so neither driver's defaults decide what a commit costs (`--driver-defaults` skips them, to
//    measure each driver as a user gets it; the report prints the settings each driver connects and runs with);
//  - the two drivers of one case run back to back, the order alternating per run, and the minimum over
//    the runs is compared (the machine need not be quiet for the ratio to mean something);
//  - `stmt_select_bound_columns` binds its output columns again before every fetch, as the shared case of
//    LightweightBindFetchBenchmark does; `stmt_select_bound_columns_bind_once` binds them once, which both
//    drivers serve (a bound column keeps its post-fetch fix-ups for every row on ODBC too).
//
// `--rows` (default 20000) sizes the single-row, `stmt_execute_batch_*` and unsuffixed `mapper_*` cases; the
// `stmt_bulk_*`, `mapper_create_all@N` and `mapper_query_all@N` cases always run at 1000 and 100000 rows. `--case` keeps
// only the cases whose name contains the substring (repeatable); filters that keep no case list the case names and exit
// with 2. `--odbc-driver` names the registered SQLite ODBC driver (default: the test suite's, `SQLite3 ODBC Driver` on
// Windows, `SQLite3` elsewhere).
//
// Every case connection reads back `PRAGMA synchronous` and `journal_mode` after the settings were applied; a
// failed read, a value other than the one set, or a value that differs from an earlier connection's fails the run.
// `--odbc-synchronous` / `--native-synchronous` set `PRAGMA synchronous` on one driver's connections after the
// setup pragmas (or after connecting, with `--driver-defaults`); `--exclude-case` drops cases by substring.
//
// JSON: {"sqlite_version": {"odbc": "…", "native": "…"}, "rows": N, "runs": N, "warmup": N,
//        "settings": {"mode": "equalised|driver-defaults", "odbc_synchronous": "…"|null,
//                     "native_synchronous": "…"|null, "read_back": {"<driver>@<storage>": "…"}},
//        "cases": {"<name>@file|memory": {"odbc_ns": […], "native_ns": […]}}}

#include "bind_fetch_cases.hpp"

#include <Lightweight/Lightweight.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <print>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace Lightweight;
using namespace BindFetchBench;

namespace
{

/// Row counts of the `stmt_bulk_*`, `mapper_create_all@N` and `mapper_query_all@N` cases, whatever `--rows` says.
constexpr auto BulkRowCounts = std::array<size_t, 2> { 1'000, 100'000 };

/// The settings applied to every connection right after connecting.
constexpr auto SetupPragmas = std::array<std::string_view, 2> { "PRAGMA synchronous=OFF", "PRAGMA journal_mode=MEMORY" };

/// The two drivers compared.
enum class DriverKind : uint8_t
{
    Odbc,
    Native,
};

/// Where the database lives.
enum class Storage : uint8_t
{
    File,
    Memory,
};

constexpr auto Storages = std::array { Storage::File, Storage::Memory };

[[nodiscard]] constexpr std::string_view StorageName(Storage storage) noexcept
{
    return storage == Storage::File ? "file" : "memory";
}

[[nodiscard]] constexpr std::string_view DriverName(DriverKind driver) noexcept
{
    return driver == DriverKind::Odbc ? "odbc" : "native";
}

struct Options
{
    size_t rows = 20'000;
    size_t runs = 10;
    size_t warmup = 1;
    std::string jsonFile;
    std::vector<std::string> caseFilters;
    /// `--exclude-case`: drop the cases whose name contains one of these substrings (after `--case`).
    std::vector<std::string> excludeFilters;
    /// `--driver-defaults`: skip @ref SetupPragmas, so each driver runs with the durability settings a user gets
    /// by default.
    bool driverDefaults = false;
    /// `--odbc-synchronous`: the `PRAGMA synchronous` level (0 off, 1 normal, 2 full) the ODBC connections are set
    /// to after the setup pragmas; std::nullopt keeps what they have.
    std::optional<int> odbcSynchronous;
    /// `--native-synchronous`: as @ref odbcSynchronous, for the native connections.
    std::optional<int> nativeSynchronous;
    // The test suite's default name (src/tests/Utils.hpp); a test header, so not shared from there.
#if defined(_WIN32) || defined(_WIN64)
    std::string odbcDriver = "SQLite3 ODBC Driver";
#else
    std::string odbcDriver = "SQLite3";
#endif
};

constexpr auto UsageText = "usage: LightweightSqliteDriverBenchmark [--rows N] [--runs N] [--warmup N] [--json FILE] "
                           "[--odbc-driver NAME] [--case SUBSTRING]... [--exclude-case SUBSTRING]... "
                           "[--driver-defaults] [--odbc-synchronous off|normal|full] "
                           "[--native-synchronous off|normal|full]";

/// Parses a non-negative decimal number; std::nullopt for anything else (empty, sign, trailing junk).
std::optional<size_t> ParseCount(std::string_view text)
{
    size_t value = 0;
    auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc {} || end != text.data() + text.size())
        return std::nullopt;
    return value;
}

/// The `PRAGMA synchronous` levels by name, at their numeric values.
constexpr auto SynchronousLevels = std::array<std::string_view, 3> { "off", "normal", "full" };

/// Parses a `PRAGMA synchronous` level name; std::nullopt for anything else.
std::optional<int> ParseSynchronous(std::string_view text)
{
    for (auto const level: std::views::iota(size_t { 0 }, SynchronousLevels.size()))
        if (SynchronousLevels[level] == text)
            return static_cast<int>(level);
    return std::nullopt;
}

/// Applies a counted option (`--rows`, `--runs`, `--warmup`) to @p options.
/// @return Whether @p value is a valid count for @p arg (`--rows` and `--runs` must not be 0).
bool ApplyCountOption(Options& options, std::string_view arg, std::string_view value)
{
    auto const count = ParseCount(value);
    if (!count || (arg != "--warmup" && *count == 0))
        return false;
    if (arg == "--rows")
        options.rows = *count;
    else if (arg == "--runs")
        options.runs = *count;
    else
        options.warmup = *count;
    return true;
}

/// Applies an option that takes a value to @p options.
/// @return Whether @p arg is such an option and @p value is valid for it.
bool ApplyValueOption(Options& options, std::string_view arg, std::string_view value)
{
    if (arg == "--json")
        options.jsonFile = value;
    else if (arg == "--odbc-driver")
        options.odbcDriver = value;
    else if (arg == "--case")
        options.caseFilters.emplace_back(value);
    else if (arg == "--exclude-case")
        options.excludeFilters.emplace_back(value);
    else if (arg == "--odbc-synchronous" || arg == "--native-synchronous")
    {
        auto& target = arg == "--odbc-synchronous" ? options.odbcSynchronous : options.nativeSynchronous;
        target = ParseSynchronous(value);
        return target.has_value();
    }
    else if (arg == "--rows" || arg == "--runs" || arg == "--warmup")
        return ApplyCountOption(options, arg, value);
    else
        return false;
    return true;
}

/// Parsed command line, or std::nullopt on a usage error (unknown option, missing or bad value).
std::optional<Options> ParseArguments(std::span<char* const> args)
{
    auto options = Options {};
    auto const rest = args | std::views::drop(1);
    auto next = std::ranges::begin(rest);
    auto const end = std::ranges::end(rest);
    while (next != end)
    {
        auto const arg = std::string_view { *next++ };
        if (arg == "--driver-defaults")
        {
            options.driverDefaults = true;
            continue;
        }
        if (next == end)
            return std::nullopt;
        if (!ApplyValueOption(options, arg, std::string_view { *next++ }))
            return std::nullopt;
    }
    return options;
}

/// The table state a case starts from (set up untimed, after the tables were created).
enum class Setup : uint8_t
{
    /// Empty tables.
    Empty,
    /// BenchRow holds the `--rows` rows, ids 1 to N.
    BenchRows,
    /// BenchBatchRow holds @ref CaseSpec::batchRows rows.
    BatchRows,
    /// BenchRow holds the first @ref CaseSpec::batchRows of the bulk rows, ids 1 to N.
    BulkBenchRows,
};

/// One comparison case: its name (for `--case` and progress), its setup and its workload. Exactly one of
/// @ref run and @ref runMapper is set.
struct CaseSpec
{
    /// The case name, equal to the name its workload records under.
    std::string name;
    /// The table state the case starts from.
    Setup setup = Setup::Empty;
    /// The row count of @ref Setup::BatchRows and @ref Setup::BulkBenchRows.
    size_t batchRows = 0;
    /// A statement-level workload, run on the fresh connection.
    std::function<void(SqlConnection&, Recorder&)> run {};
    /// A DataMapper workload, run on the mapper that wraps the fresh connection.
    std::function<void(DataMapper&, Recorder&)> runMapper {};
};

/// Appends the DataMapper cases to @p cases: `mapper_create`, `mapper_query_single`, `mapper_query_all`,
/// `mapper_update`, `mapper_delete` at `--rows`, and `mapper_create_all@N`, `mapper_query_all@N` at the bulk
/// row counts.
void AddMapperCases(std::vector<CaseSpec>& cases, std::span<BenchRow const> rows, std::span<BenchRow const> bulkRows)
{
    auto const rowCount = rows.size();
    cases.push_back({ .name = "mapper_create", .runMapper = [rowCount](DataMapper& dm, Recorder& r) {
                         std::ignore = MapperCreate(dm, rowCount, r);
                     } });
    cases.push_back(
        { .name = "mapper_query_single", .setup = Setup::BenchRows, .runMapper = [rowCount](DataMapper& dm, Recorder& r) {
             auto ids = std::vector<uint64_t> {};
             for (auto const id: std::views::iota(uint64_t { 1 }, uint64_t { rowCount } + 1))
                 ids.push_back(id);
             MapperQuerySingle(dm, ids, r);
         } });
    cases.push_back({ .name = "mapper_query_all",
                      .setup = Setup::BenchRows,
                      .runMapper = [rowCount](DataMapper& dm, Recorder& r) { MapperQueryAll(dm, rowCount, r); } });
    cases.push_back({ .name = "mapper_update",
                      .setup = Setup::BenchRows,
                      .runMapper = [rowCount](DataMapper& dm, Recorder& r) { MapperUpdate(dm, rowCount, r); } });
    cases.push_back({ .name = "mapper_delete",
                      .setup = Setup::BenchRows,
                      .runMapper = [rowCount](DataMapper& dm, Recorder& r) { MapperDelete(dm, rowCount, r); } });
    for (auto const count: BulkRowCounts)
    {
        auto const slice = bulkRows.first(count);
        auto const createAll = std::format("mapper_create_all@{}", count);
        auto const queryAll = std::format("mapper_query_all@{}", count);
        cases.push_back({ .name = createAll, .runMapper = [slice, createAll](DataMapper& dm, Recorder& r) {
                             MapperCreateAll(dm, slice, r, createAll);
                         } });
        cases.push_back(
            { .name = queryAll,
              .setup = Setup::BulkBenchRows,
              .batchRows = count,
              .runMapper = [count, queryAll](DataMapper& dm, Recorder& r) { MapperQueryAll(dm, count, r, queryAll); } });
    }
}

/// Builds the case table. The workloads record under their own names, which equal @ref CaseSpec::name.
std::vector<CaseSpec> MakeCases(std::span<BenchRow const> rows, std::span<BenchRow const> bulkRows)
{
    auto cases = std::vector<CaseSpec> {};
    for (auto const mode: { TransactionMode::OneTransaction, TransactionMode::Autocommit })
    {
        cases.push_back({ .name = CaseName("stmt_insert_single", mode),
                          .run = [rows, mode](SqlConnection& c, Recorder& r) { StmtInsertSingle(c, rows, r, mode); } });
        cases.push_back({ .name = CaseName("stmt_update_by_key", mode),
                          .setup = Setup::BenchRows,
                          .run = [rows, mode](SqlConnection& c, Recorder& r) { StmtUpdateByKey(c, rows, r, mode); } });
        cases.push_back(
            { .name = CaseName("stmt_delete_by_key", mode),
              .setup = Setup::BenchRows,
              .run = [rows, mode](SqlConnection& c, Recorder& r) { StmtDeleteByKey(c, rows.size(), r, mode); } });
    }
    cases.push_back({ .name = "stmt_select_point", .setup = Setup::BenchRows, .run = [rows](SqlConnection& c, Recorder& r) {
                         StmtSelectPoint(c, rows.size(), r);
                     } });
    cases.push_back({ .name = "stmt_select_bound_columns",
                      .setup = Setup::BenchRows,
                      .run = [](SqlConnection& c, Recorder& r) { StmtSelectBoundColumns(c, r); } });
    cases.push_back({ .name = "stmt_select_bound_columns_bind_once",
                      .setup = Setup::BenchRows,
                      .run = [](SqlConnection& c, Recorder& r) { StmtSelectBoundColumnsBindOnce(c, r); } });
    cases.push_back({ .name = "stmt_select_get_column", .setup = Setup::BenchRows, .run = [](SqlConnection& c, Recorder& r) {
                         StmtSelectGetColumn(c, r);
                     } });
    cases.push_back({ .name = "stmt_execute_direct_adhoc",
                      .setup = Setup::BenchRows,
                      .run = [rows](SqlConnection& c, Recorder& r) { StmtExecuteDirectAdhoc(c, rows.size(), r); } });
    cases.push_back({ .name = "stmt_execute_batch_column_major",
                      .run = [rows](SqlConnection& c, Recorder& r) { StmtExecuteBatchColumnMajor(c, rows, r); } });
    cases.push_back({ .name = "stmt_execute_batch_column_major_native",
                      .run = [rows](SqlConnection& c, Recorder& r) { StmtExecuteBatchColumnMajorNative(c, rows, r); } });
    cases.push_back({ .name = "stmt_execute_batch_row_major",
                      .run = [rows](SqlConnection& c, Recorder& r) { StmtExecuteBatchRowMajor(c, rows, r); } });
    for (auto const count: BulkRowCounts)
    {
        auto const slice = bulkRows.first(count);
        auto const columnMajor = std::format("stmt_bulk_insert_column_major@{}", count);
        auto const rowMajor = std::format("stmt_bulk_insert_row_major@{}", count);
        auto const fetchAll = std::format("stmt_bulk_fetch_all@{}", count);
        cases.push_back({ .name = columnMajor, .run = [slice, columnMajor](SqlConnection& c, Recorder& r) {
                             StmtExecuteBatchColumnMajor(c, slice, r, columnMajor);
                         } });
        cases.push_back({ .name = rowMajor, .run = [slice, rowMajor](SqlConnection& c, Recorder& r) {
                             StmtExecuteBatchRowMajor(c, slice, r, rowMajor);
                         } });
        cases.push_back(
            { .name = fetchAll,
              .setup = Setup::BatchRows,
              .batchRows = count,
              .run = [count, fetchAll](SqlConnection& c, Recorder& r) { StmtBulkFetchAll(c, count, r, fetchAll); } });
    }
    AddMapperCases(cases, rows, bulkRows);
    for (auto const& spec: cases)
        if (static_cast<bool>(spec.run) == static_cast<bool>(spec.runMapper))
            throw std::logic_error { std::format("case {} must set exactly one of run and runMapper", spec.name) };
    return cases;
}

/// @return Whether @p spec passes the `--case` filters (no filter: every case) and no `--exclude-case` filter.
bool Selected(CaseSpec const& spec, Options const& options)
{
    auto const matches = [&spec](std::string const& f) {
        return spec.name.contains(f);
    };
    return (options.caseFilters.empty() || std::ranges::any_of(options.caseFilters, matches))
           && std::ranges::none_of(options.excludeFilters, matches);
}

/// The file a file-backed database of @p driver lives in (in the working directory).
std::string DatabaseFile(DriverKind driver)
{
    return std::format("sqlite-drivers-{}.db", DriverName(driver));
}

/// Opens a fresh database of @p driver on @p storage with the driver's own settings.
SqlConnection OpenUntuned(DriverKind driver, Storage storage, Options const& options)
{
    auto const database = storage == Storage::Memory ? std::string { ":memory:" } : DatabaseFile(driver);
    if (storage == Storage::File)
        std::filesystem::remove(database);
    return driver == DriverKind::Odbc ? SqlConnection { SqlConnectionString {
                                            std::format("DRIVER={{{}}};Database={}", options.odbcDriver, database) } }
                                      : SqlConnection { SqliteConnectInfo { .database = database } };
}

/// @return The `--odbc-synchronous` / `--native-synchronous` level of @p driver, if one was given.
std::optional<int> SynchronousOverride(DriverKind driver, Options const& options)
{
    return driver == DriverKind::Odbc ? options.odbcSynchronous : options.nativeSynchronous;
}

/// The settings a case connection must report, as `PRAGMA` reports them; std::nullopt where the driver's own
/// value is kept.
struct ExpectedSettings
{
    /// The expected `PRAGMA synchronous`.
    std::optional<std::string> synchronous;
    /// The expected `PRAGMA journal_mode`.
    std::optional<std::string> journalMode;
};

/// @return What @ref ApplySettings leaves on a connection of @p driver.
ExpectedSettings ExpectedSettingsOf(DriverKind driver, Options const& options)
{
    auto expected = options.driverDefaults
                        ? ExpectedSettings {}
                        : ExpectedSettings { .synchronous = std::string { "0" }, .journalMode = std::string { "memory" } };
    if (auto const level = SynchronousOverride(driver, options); level.has_value())
        expected.synchronous = std::to_string(*level);
    return expected;
}

/// Applies @ref SetupPragmas to @p connection, unless `--driver-defaults` asks to keep each driver's own, then the
/// `--odbc-synchronous` / `--native-synchronous` level of @p driver, if given.
void ApplySettings(SqlConnection& connection, DriverKind driver, Options const& options)
{
    if (!options.driverDefaults)
        for (auto const pragma: SetupPragmas)
            std::ignore = SqlStatement { connection }.ExecuteDirect(pragma);
    if (auto const level = SynchronousOverride(driver, options); level.has_value())
        std::ignore = SqlStatement { connection }.ExecuteDirect(std::format("PRAGMA synchronous={}", *level));
}

/// @return The value `PRAGMA <name>` reports on @p connection; throws when it cannot be read.
std::string ReadPragma(SqlConnection& connection, std::string_view name)
{
    auto value = SqlStatement { connection }.ExecuteDirectScalar<std::string>(std::format("PRAGMA {}", name));
    if (!value.has_value())
        throw std::runtime_error { std::format("PRAGMA {} could not be read back", name) };
    return *value;
}

/// Reads back the settings of a case connection of @p driver and requires those the benchmark set.
/// @return The settings as read, `synchronous=<n> journal_mode=<mode>`; throws on a mismatch.
std::string VerifySettings(SqlConnection& connection, DriverKind driver, Options const& options)
{
    auto const synchronous = ReadPragma(connection, "synchronous");
    auto const journalMode = ReadPragma(connection, "journal_mode");
    auto const expected = ExpectedSettingsOf(driver, options);
    if (expected.synchronous.value_or(synchronous) != synchronous
        || expected.journalMode.value_or(journalMode) != journalMode)
        throw std::runtime_error { std::format("{} connection runs with synchronous={} journal_mode={}, expected {} and {}",
                                               DriverName(driver),
                                               synchronous,
                                               journalMode,
                                               expected.synchronous.value_or("any"),
                                               expected.journalMode.value_or("any")) };
    return std::format("synchronous={} journal_mode={}", synchronous, journalMode);
}

/// The settings read back on the case connections, per driver and storage (equal over every case and run).
using SettingsLog = std::map<std::pair<DriverKind, Storage>, std::string>;

/// Opens a fresh database of @p driver on @p storage, applies the settings (see @ref ApplySettings) and verifies
/// them; records what it read in @p log and throws when it differs from what an earlier connection read.
SqlConnection OpenFresh(DriverKind driver, Storage storage, Options const& options, SettingsLog& log)
{
    auto connection = OpenUntuned(driver, storage, options);
    ApplySettings(connection, driver, options);
    auto settings = VerifySettings(connection, driver, options);
    auto const [it, inserted] = log.try_emplace({ driver, storage }, settings);
    if (!inserted && it->second != settings)
        throw std::runtime_error { std::format("{} {} connection runs with {}, an earlier one with {}",
                                               DriverName(driver),
                                               StorageName(storage),
                                               settings,
                                               it->second) };
    return connection;
}

/// @return The durability and locking settings @p connection runs with, as `PRAGMA` reports them.
std::string DescribeSettings(SqlConnection& connection)
{
    auto const synchronous = ReadPragma(connection, "synchronous");
    auto const journalMode = ReadPragma(connection, "journal_mode");
    auto const busyTimeout = ReadPragma(connection, "busy_timeout");
    return std::format("synchronous={} journal_mode={} busy_timeout={}", synchronous, journalMode, busyTimeout);
}

/// Prints the settings a fresh file-backed connection of @p driver has right after connecting, and those the
/// cases run with.
void PrintSettings(DriverKind driver, Options const& options)
{
    {
        auto connection = OpenUntuned(driver, Storage::File, options);
        auto const defaults = DescribeSettings(connection);
        ApplySettings(connection, driver, options);
        std::println(
            "   {:<6} file: connects with {}; runs with {}", DriverName(driver), defaults, DescribeSettings(connection));
    }
    std::filesystem::remove(DatabaseFile(driver));
}

/// Runs @p spec once on a fresh database of @p driver on @p storage, timing into @p recorder.
void RunCase(CaseSpec const& spec,
             DriverKind driver,
             Storage storage,
             Options const& options,
             std::span<BenchRow const> rows,
             std::span<BenchRow const> bulkRows,
             Recorder& recorder,
             SettingsLog& settings)
{
    {
        auto dm = DataMapper { OpenFresh(driver, storage, options, settings) };
        RecreateTable(dm);
        auto& connection = dm.Connection();
        auto setupRecorder = Recorder {};
        switch (spec.setup)
        {
            case Setup::Empty:
                break;
            case Setup::BenchRows:
                PopulateBenchRows(connection, rows);
                break;
            case Setup::BatchRows:
                StmtExecuteBatchColumnMajor(connection, bulkRows.first(spec.batchRows), setupRecorder);
                break;
            case Setup::BulkBenchRows:
                PopulateBenchRows(connection, bulkRows.first(spec.batchRows));
                break;
        }
        if (spec.runMapper)
            spec.runMapper(dm, recorder);
        else
            spec.run(connection, recorder);
    }
    if (storage == Storage::File)
        std::filesystem::remove(DatabaseFile(driver));
}

/// @return `SELECT sqlite_version()` as answered by a fresh in-memory connection of @p driver.
std::string QuerySqliteVersion(DriverKind driver, Options const& options, SettingsLog& settings)
{
    auto connection = OpenFresh(driver, Storage::Memory, options, settings);
    return SqlStatement { connection }.ExecuteDirectScalar<std::string>("SELECT sqlite_version()").value_or("?");
}

/// The samples of one driver, per storage.
using DriverRecorders = std::map<Storage, Recorder>;

/// @return The smallest sample, or std::nullopt when there is none.
[[nodiscard]] std::optional<int64_t> Minimum(std::vector<int64_t> const& samples)
{
    if (samples.empty())
        return std::nullopt;
    return std::ranges::min(samples);
}

/// @return The median sample (the upper one of an even count), or std::nullopt when there is none.
[[nodiscard]] std::optional<int64_t> Median(std::vector<int64_t> samples)
{
    if (samples.empty())
        return std::nullopt;
    auto const middle = samples.begin() + static_cast<std::ptrdiff_t>(samples.size() / 2);
    std::ranges::nth_element(samples, middle);
    return *middle;
}

/// Every recorded case name of one storage, over both drivers.
std::set<std::string> CaseNames(DriverRecorders const& odbc, DriverRecorders const& native, Storage storage)
{
    auto names = std::set<std::string> {};
    for (auto const* recorders: { &odbc, &native })
        if (auto const it = recorders->find(storage); it != recorders->end())
            for (auto const& name: it->second.Cases() | std::views::keys)
                names.insert(name);
    return names;
}

/// The samples of @p name, or an empty list.
std::vector<int64_t> const& SamplesOf(DriverRecorders const& recorders, Storage storage, std::string const& name)
{
    static auto const none = std::vector<int64_t> {};
    auto const it = recorders.find(storage);
    if (it == recorders.end())
        return none;
    auto const sample = it->second.Cases().find(name);
    return sample == it->second.Cases().end() ? none : sample->second;
}

/// Formats @p ns as milliseconds, or "-" for a driver that did not run the case.
std::string Millis(std::optional<int64_t> ns)
{
    return ns ? std::format("{:.3f}", static_cast<double>(*ns) / 1e6) : std::string { "-" };
}

/// Formats @p numerator / @p denominator, or "n/a" when either is missing.
std::string Ratio(std::optional<int64_t> numerator, std::optional<int64_t> denominator)
{
    if (!numerator || !denominator || *denominator == 0)
        return "n/a";
    return std::format("{:.3f}", static_cast<double>(*numerator) / static_cast<double>(*denominator));
}

/// Prints per case and storage both minima, `native / odbc` of the minima and of the medians.
void PrintReport(DriverRecorders const& odbc, DriverRecorders const& native)
{
    std::println(
        "{:<46} {:<7} {:>12} {:>12} {:>8} {:>8}", "case", "storage", "odbc min ms", "native min ms", "n/o min", "n/o med");
    for (auto const storage: Storages)
        for (auto const& name: CaseNames(odbc, native, storage))
        {
            auto const& odbcSamples = SamplesOf(odbc, storage, name);
            auto const& nativeSamples = SamplesOf(native, storage, name);
            std::println("{:<46} {:<7} {:>12} {:>12} {:>8} {:>8}",
                         name,
                         StorageName(storage),
                         Millis(Minimum(odbcSamples)),
                         Millis(Minimum(nativeSamples)),
                         Ratio(Minimum(nativeSamples), Minimum(odbcSamples)),
                         Ratio(Median(nativeSamples), Median(odbcSamples)));
        }
}

void WriteSamples(std::ofstream& out, std::vector<int64_t> const& samples)
{
    out << '[';
    for (auto const index: std::views::iota(size_t { 0 }, samples.size()))
        out << (index ? ", " : "") << samples[index];
    out << ']';
}

/// @return The `--odbc-synchronous` / `--native-synchronous` level as a JSON value: its name, or null.
std::string SynchronousJson(std::optional<int> level)
{
    if (!level.has_value())
        return "null";
    return std::format(R"("{}")", SynchronousLevels.at(static_cast<size_t>(*level)));
}

/// Writes the run's settings: the row and run counts, the settings mode, the synchronous overrides and the
/// settings read back on the case connections.
void WriteSettingsJson(std::ofstream& out, Options const& options, SettingsLog const& settings)
{
    out << std::format(R"("rows": {}, "runs": {}, "warmup": {}, "settings": {{"mode": "{}", )",
                       options.rows,
                       options.runs,
                       options.warmup,
                       options.driverDefaults ? "driver-defaults" : "equalised");
    out << std::format(R"("odbc_synchronous": {}, "native_synchronous": {}, "read_back": {{)",
                       SynchronousJson(options.odbcSynchronous),
                       SynchronousJson(options.nativeSynchronous));
    auto first = true;
    for (auto const& [key, value]: settings)
    {
        out << std::format(R"({}"{}@{}": "{}")", first ? "" : ", ", DriverName(key.first), StorageName(key.second), value);
        first = false;
    }
    out << "}}, ";
}

void WriteJson(std::string const& path,
               std::string_view odbcVersion,
               std::string_view nativeVersion,
               Options const& options,
               SettingsLog const& settings,
               DriverRecorders const& odbc,
               DriverRecorders const& native)
{
    auto out = std::ofstream { path };
    out << R"({"sqlite_version": {"odbc": ")" << odbcVersion << R"(", "native": ")" << nativeVersion << R"("}, )";
    WriteSettingsJson(out, options, settings);
    out << R"("cases": {)";
    auto first = true;
    for (auto const storage: Storages)
        for (auto const& name: CaseNames(odbc, native, storage))
        {
            out << (first ? "" : ", ") << '"' << name << '@' << StorageName(storage) << R"(": {"odbc_ns": )";
            first = false;
            WriteSamples(out, SamplesOf(odbc, storage, name));
            out << R"(, "native_ns": )";
            WriteSamples(out, SamplesOf(native, storage, name));
            out << '}';
        }
    out << "}}\n";
}

/// Runs the selected cases on both drivers, round by round, and keeps the samples of each driver.
class Runner
{
  public:
    /// @param options The command line.
    /// @param odbc Receives the samples of the ODBC connections.
    /// @param native Receives the samples of the native connections.
    /// @param settings Receives the settings read back on every case connection.
    Runner(Options const& options, DriverRecorders& odbc, DriverRecorders& native, SettingsLog& settings):
        _options { options },
        _rows { GenerateRows(options.rows) },
        _bulkRows { GenerateRows(BulkRowCounts.back()) },
        _cases { MakeCases(_rows, _bulkRows) },
        _odbc { odbc },
        _native { native },
        _settings { settings }
    {
    }

    /// @return Whether the `--case` filters keep at least one case.
    [[nodiscard]] bool SelectsAnyCase() const
    {
        return std::ranges::any_of(_cases, [this](CaseSpec const& c) { return Selected(c, _options); });
    }

    /// Prints the name of every case to @p out, one per line.
    /// @param out The stream to print to.
    void PrintCaseNames(std::FILE* out) const
    {
        for (auto const& spec: _cases)
            std::println(out, "  {}", spec.name);
    }

    /// Runs the warmup rounds (samples discarded), then the measured ones.
    void RunAll()
    {
        for (auto const run: std::views::iota(size_t { 0 }, _options.warmup + _options.runs))
            RunRound(run);
        std::println("");
    }

  private:
    void RunRound(size_t run)
    {
        auto const warmingUp = run < _options.warmup;
        // Alternate which driver goes first, so neither always runs on the warmer cache.
        auto const order = run % 2 == 0 ? std::array { DriverKind::Odbc, DriverKind::Native }
                                        : std::array { DriverKind::Native, DriverKind::Odbc };
        for (auto const& spec: _cases | std::views::filter([this](CaseSpec const& c) { return Selected(c, _options); }))
        {
            std::print(
                "{} {}: {:<46}\r", warmingUp ? "warmup" : "run", warmingUp ? run + 1 : run - _options.warmup + 1, spec.name);
            std::fflush(stdout);
            for (auto const storage: Storages)
                for (auto const driver: order)
                    RunCase(spec,
                            driver,
                            storage,
                            _options,
                            _rows,
                            _bulkRows,
                            RecorderFor(warmingUp, driver, storage),
                            _settings);
        }
    }

    Recorder& RecorderFor(bool warmingUp, DriverKind driver, Storage storage)
    {
        if (warmingUp)
            return _discarded;
        return (driver == DriverKind::Odbc ? _odbc : _native)[storage];
    }

    Options const& _options;
    std::vector<BenchRow> _rows;
    std::vector<BenchRow> _bulkRows;
    std::vector<CaseSpec> _cases;
    DriverRecorders& _odbc;
    DriverRecorders& _native;
    SettingsLog& _settings;
    Recorder _discarded;
};

} // namespace

int main(int argc, char** argv)
{
    auto const options = ParseArguments(std::span<char* const> { argv, static_cast<size_t>(argc) });
    if (!options)
    {
        std::println(stderr, "{}", UsageText);
        return 2;
    }

    try
    {
        auto odbc = DriverRecorders {};
        auto native = DriverRecorders {};
        auto settings = SettingsLog {};
        auto runner = Runner { *options, odbc, native, settings };
        if (!runner.SelectsAnyCase())
        {
            // An empty report would read as a successful run.
            std::println(stderr,
                         "error: no case is left after the --case and --exclude-case filters "
                         "(--exclude-case removes every case its substring matches); the cases are:");
            runner.PrintCaseNames(stderr);
            return 2;
        }

        auto const odbcVersion = QuerySqliteVersion(DriverKind::Odbc, *options, settings);
        auto const nativeVersion = QuerySqliteVersion(DriverKind::Native, *options, settings);
        std::println(R"(== SQLite: odbc {} (driver "{}"), native {}; {} rows x {} runs + {} warmup)",
                     odbcVersion,
                     options->odbcDriver,
                     nativeVersion,
                     options->rows,
                     options->runs,
                     options->warmup);
        PrintSettings(DriverKind::Odbc, *options);
        PrintSettings(DriverKind::Native, *options);

        runner.RunAll();
        PrintReport(odbc, native);
        if (!options->jsonFile.empty())
            WriteJson(options->jsonFile, odbcVersion, nativeVersion, *options, settings, odbc, native);
    }
    catch (std::exception const& e)
    {
        std::println(stderr, "error: {}", e.what());
        return 1;
    }
    return 0;
}
