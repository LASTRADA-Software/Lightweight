# Compilation-time benchmark

This benchmark measures **compile time** (not runtime) for the pathological case
that matters in practice: an entity (`Table99`) with a deep graph of
foreign-key relationships, which forces the `DataMapper` to recursively
instantiate templates (`ConfigureRelationAutoLoading`, `LoadBelongsTo`,
`QuerySingle`, `CallOnPrimaryKey`, …) for every reachable table.

The whole point is **reproducibility**: to know whether a change made
instantiation cheaper, you must compile the *same* entity graph before and
after and compare. The schema generator is therefore stdlib-only and seeded.

## 1. Generate the schema (deterministic, no SQLAlchemy)

```sh
python ./src/benchmark/CreateDatabase.py            # 100 tables, seed 42
# scale it: python ./src/benchmark/CreateDatabase.py --num-tables 50 --seed 7
```

## 2. Build a SQLite database from the schema

```sh
sqlite3 test.sqlite < schema.sql
```

## 3. Generate the C++ entity headers

```sh
ddl2cpp --connection-string 'DRIVER=SQLite3;Database=test.sqlite' \
        --output src/benchmark/entities --make-aliases --naming-convention camelCase \
        --generate-instantiations
```

(`ddl2cpp` is built by any normal preset, e.g. `out/build/clang-debug/src/tools/ddl2cpp`.)

`ddl2cpp` always emits a `Lightweight::Description<>` specialization per record so the
DataMapper reads pre-baked metadata instead of evaluating reflection. With
`--generate-instantiations` it additionally emits, per record, an `extern template`
declaration in the header plus a `.cpp` that instantiates the heavy relation machinery once,
and a `CMakeLists.txt` defining a `LightweightEntities` library target. Consuming translation
units then link that library instead of re-instantiating the machinery — so the closure is
compiled once (in the library) rather than in every translation unit that queries the records.
The benchmark's `CMakeLists.txt` picks this up automatically (`add_subdirectory(entities)`).

## 4. Configure with the benchmark enabled

```sh
cmake --preset clang-debug -DLIGHTWEIGHT_BUILD_BENCHMARK=ON
```

You can now build `LightweightBenchmark` normally, but for **precise numbers**
use the measurement harness instead of a plain build.

## 5. Measure compile time precisely

```sh
python src/benchmark/measure_compile_time.py --runs 3
```

This recompiles `benchmark.cpp` in isolation (using the exact flags from
`compile_commands.json`), reports the median wall-clock time, and — via Clang's
`-ftime-trace` — breaks the time down into frontend/backend and the hottest
individual template instantiations. Example output:

```
== Wall-clock compile time ==
  median :   61909.4 ms
== Compiler activity (from -ftime-trace) ==
  Frontend                         61273.8 ms
  Backend                              7.8 ms
== Top template instantiations (by total time) ==
  56263.3 ms       1   ...  InstantiateFunction: DataMapper::ConfigureRelationAutoLoading<Table99>
  12740.2 ms       1   ...  InstantiateFunction: DataMapper::LoadBelongsTo<BelongsTo<&Table52::id, ...>>
  ...
```

Re-run it after a change and compare the median and the per-template lines to
see exactly which recursive instantiation got cheaper.

Useful flags:
- `--build-dir DIR`   point at a different (Clang) build dir.
- `--runs N`          number of timed runs; the median is reported.
- `--top N`           how many hottest template instantiations to list.
- `--json-out FILE`   dump the aggregated result as JSON for diffing.

> `-ftime-trace` is Clang-specific. The harness requires a Clang build dir; GCC
> builds are rejected with a clear message.

To enable the trace inside a normal CMake build instead, configure with
`-DLIGHTWEIGHT_BENCHMARK_TIME_TRACE=ON`; each build then writes
`benchmark.cpp.json` next to the object file.

## 6. Runtime bind/fetch benchmark and comparison

`LightweightBindFetchBenchmark` times the bind/fetch hot paths (single-row statements, column- and
row-major batches, `DataMapper`) and writes every run's wall-clock time as JSON. Use it to prove that an
internal refactoring did not make anything slower.

```sh
cmake --preset clang-release -D LIGHTWEIGHT_BUILD_BENCHMARK=ON
cmake --build --preset clang-release --target LightweightBindFetchBenchmark
B=out/build/clang-release/src/benchmark/LightweightBindFetchBenchmark
# Windows: same with --preset clangcl-release; B=out/build/clangcl-release/target/LightweightBindFetchBenchmark.exe

# Options: [--rows N] [--runs N] [--warmup N] [--setup-sql SQL]... [--json FILE] [connectionString | sqlite3:<path>]
# (defaults: 20000 rows, 10 runs, 1 warmup run, SQLite)
# SQLite: take the disk (fsync on every commit) out of the measurement with
SQLITE=(--setup-sql "PRAGMA synchronous=OFF" --setup-sql "PRAGMA journal_mode=MEMORY")
mkdir -p out/bench
$B "${SQLITE[@]}" --json out/bench/base-a.json      # baseline build
$B "${SQLITE[@]}" --json out/bench/base-b.json      # baseline build again: measures run-to-run noise
# ... switch to the build under test ...
$B "${SQLITE[@]}" --json out/bench/new.json

python3 scripts/bench-compare.py out/bench/base-a.json out/bench/new.json \
    --self out/bench/base-b.json --tolerance-percent 2
```

The database argument is an ODBC connection string, or `sqlite3:<path>` for a database file opened by the native
SQLite3 driver (in a build with `SQLITE3` in `LIGHTWEIGHT_DRIVERS`). `LightweightRelationBenchmark` and
`LightweightPreparedStatementCacheBenchmark` take the same two forms (`connect_arg.hpp`). In a build without ODBC
an ODBC connection string is refused, and the default database is `sqlite3:<temporary directory>/bench.db`
(`lw-bench.sqlite` and `lw-prepared-cache-bench.sqlite` for the other two). Without ODBC there are no parameter
arrays, so `stmt_execute_batch_column_major_native` runs the batch the way that build executes it; the case names
stay the same.

The compare script exits 0 when the median of every case is within `max(tolerance, self-spread)` of the
baseline, 1 on a regression, and 2 when the inputs are unusable (fewer than 10 runs per case, differing
case sets, a non-numeric entry in `runs_ns`, or a baseline median of zero). `python3 scripts/bench-compare.py --self-test` runs its built-in checks.

On a noisy machine two runs of the *same* build can differ by more than the tolerance, so for a gate use
`scripts/bench-interleave.py`, which runs the base and the new build alternately in the same time window
and compares the minimum per case:
`python3 scripts/bench-interleave.py --base <old build dir> --new <new build dir> --connection "DRIVER=SQLite3" "${SQLITE[@]}" --rounds 15`.
It prints base min, new min and delta per case and exits 0, 1 when a case's new minimum exceeds the base
minimum by more than `--tolerance-percent` (default 2), or 2 on a usage or input error (a benchmark that
fails or writes no JSON file, unreadable output, a case only the base build has, a base minimum of zero);
run it once with `--base` = `--new` first — a
"regression" there means the method cannot resolve the tolerance for that case on this machine.

`LightweightBindFetchBenchmark --all-cases` additionally runs the cases written for the SQLite driver
comparison below (autocommit variants, deletes, ad-hoc `ExecuteDirect`, bulk cases of 1000 and 100000 rows,
and the `DataMapper` cases `mapper_update`, `mapper_delete`, `mapper_create_all@N`, `mapper_query_all@N`). Without the flag it runs exactly its eleven original cases, so a gate run is not slowed down.
The workloads of both benchmarks live in `bind_fetch_cases.hpp`.

## 7. Native SQLite3 driver vs ODBC + SQLite3

`LightweightSqliteDriverBenchmark` runs the statement-level and `DataMapper` workloads of `bind_fetch_cases.hpp` on an ODBC
connection to the SQLite ODBC driver and on a native SQLite3 connection, and prints both minima and
`native / odbc` per case (of the minima and of the medians). It is built only when both drivers are enabled:

```sh
cmake --preset clangcl-release-dual
cmake --build --preset clangcl-release-dual --target LightweightSqliteDriverBenchmark
cd out/bench   # the file-backed databases are created in the working directory
../build/clangcl-release-dual/target/LightweightSqliteDriverBenchmark.exe --runs 10 --json sqlite-drivers.json

# Options: [--rows N] [--runs N] [--warmup N] [--json FILE] [--odbc-driver NAME] [--case SUBSTRING]...
#          [--exclude-case SUBSTRING]... [--driver-defaults]
#          [--odbc-synchronous off|normal|full] [--native-synchronous off|normal|full]
# (--case keeps the cases whose name contains one of the substrings, --exclude-case then drops those that
#  contain one of its substrings; filters that keep no case print the case names and exit with 2;
#  --driver-defaults skips the two setup pragmas below, so each driver runs as a user gets it by default;
#  --odbc-synchronous / --native-synchronous then set PRAGMA synchronous on that driver's connections only,
#  to test a durability setting as the cause of a difference)
# (defaults: 20000 rows, 10 runs, 1 warmup run; the ODBC driver name the test suite uses:
#  "SQLite3 ODBC Driver" on Windows, "SQLite3" elsewhere)
```

The report starts with `SELECT sqlite_version()` as each connection answers it — the SQLite ODBC driver
usually links its own copy of SQLite, so the two can differ; compare only like with like — followed by the
`synchronous`, `journal_mode` and `busy_timeout` a fresh file-backed connection of each driver has right after
connecting, and those the cases run with. Every case connection reads `PRAGMA synchronous` and
`PRAGMA journal_mode` back after the settings were applied (file-backed and in memory); a failed read, a value
other than the one the benchmark set, or a value that differs from an earlier connection's fails the run. The
JSON file is
`{"sqlite_version": {"odbc": …, "native": …}, "rows": N, "runs": N, "warmup": N, "settings": {"mode":
"equalised"|"driver-defaults", "odbc_synchronous": …|null, "native_synchronous": …|null, "read_back":
{"<driver>@<storage>": "synchronous=… journal_mode=…"}}, "cases": {"<case>@file|memory": {"odbc_ns": […],
"native_ns": […]}}}`.

Fair-comparison rules the benchmark applies:

- **Same code.** Both drivers run the same workload function, every case.
- **Each driver as installed.** The SQLite ODBC driver runs with its own defaults (its fetch mode, its
  connection attributes), configured only through the `DRIVER=…;Database=…` connection string; the native
  driver with the library's. Nothing is tuned for one side beyond the two pragmas below.
- **Verified writes.** After its timed region every write case counts the rows of its table (the
  `stmt_update_by_key*`, `stmt_delete_by_key*` and `mapper_delete` cases also check that each statement hit one
  row; `mapper_update` — `DataMapper::Update()` returns no count — counts afterwards that every row carries
  the new, negative `i32`), so a driver that wrote nothing fails the run instead of looking fast.
- **Fresh database per case, driver and run**, once file-backed (the file is deleted first) and once in
  memory (`:memory:`; on ODBC `Database=:memory:`). Tables are created with the same DDL (the
  `DataMapper`'s) and filled with the same rows, untimed.
- **Same durability settings.** `PRAGMA synchronous=OFF` and `PRAGMA journal_mode=MEMORY` on both
  connections right after connecting, so neither driver's defaults decide what a commit costs
  (`--driver-defaults` turns this off to measure what each driver costs as installed;
  `--odbc-synchronous` / `--native-synchronous` change one driver's `synchronous` only).
- **Interleaved.** For each case the two drivers run back to back and the order alternates per run; compare
  minima (and the ratio), not absolute numbers, on a machine that is not quiet.
- **Bound output columns:** `stmt_select_bound_columns` binds them again before every fetch, as the case
  shared with `LightweightBindFetchBenchmark` always has; `stmt_select_bound_columns_bind_once` binds them once
  before the first fetch, on both drivers (a bound column is served on every row on ODBC too).

Cases: `stmt_insert_single`, `stmt_update_by_key`, `stmt_delete_by_key` (no suffix) run all their statements
in one transaction, committed at the end; their `_autocommit` variants run one transaction per statement (no
explicit transaction, every statement commits on its own); `stmt_select_point`,
`stmt_select_bound_columns`, `stmt_select_get_column` and `stmt_execute_direct_adhoc` (a new statement text
per lookup, so the prepare is part of the cost) read `--rows` rows; `stmt_execute_batch_*` keep the meaning
they have in `LightweightBindFetchBenchmark`; `stmt_bulk_insert_column_major`, `stmt_bulk_insert_row_major`
and `stmt_bulk_fetch_all` run at 1000 and 100000 rows whatever `--rows` says.

`DataMapper` cases (a `DataMapper` wrapping the same fresh connection): `mapper_create` (`Create()` per record),
`mapper_update` (`Update()` of two changed fields per record, by key), `mapper_delete` (`Delete()` per record,
by key), each in one transaction; `mapper_query_single` (`QuerySingle()` by key per record) and
`mapper_query_all` (`Query<BenchRow>().All()`), all at `--rows`; `mapper_create_all@N` (one `CreateAll()` in
one transaction) and `mapper_query_all@N` at 1000 and 100000 rows whatever `--rows` says. The records of
`mapper_update` and `mapper_delete` are loaded untimed first.

### The comparison table

`scripts/bench-sqlite-drivers-table.py` turns two JSON files of the benchmark into the Markdown table of
`docs/drivers.md`. Measure on a quiet machine, twice, with the same options except `--driver-defaults`:

```sh
cd out/bench   # the file-backed databases are created in the working directory
B=../build/clangcl-release-dual/target/LightweightSqliteDriverBenchmark.exe
$B --runs 15 --json sqlite-drivers-equalised.json
$B --runs 15 --driver-defaults --json sqlite-drivers-defaults.json
python ../../scripts/bench-sqlite-drivers-table.py --equalised sqlite-drivers-equalised.json \
    --defaults sqlite-drivers-defaults.json --machine "CPU, RAM, OS" --preset clangcl-release-dual \
    [--commit "$(git rev-parse --short HEAD)"] [--cause "<case>/<storage>=<text>"]... > table.md
```

- **Equalised** is the default run: both drivers get `PRAGMA synchronous=OFF` and `journal_mode=MEMORY`, so the
  ratio shows what the drivers themselves cost. **Driver defaults** (`--driver-defaults`) skips those pragmas and
  shows each driver as a user gets it, durability settings included.
- The table lists per case and storage the minima of the equalised run (the two time columns are labelled
  "equalised") and `native / ODBC` of both runs. The row counts are those of the benchmark (`--rows`, and 1000 / 100000 for the `*_bulk_*` and `*_all@N` cases);
  the two files must have the same cases, `--rows`, `--runs`, `--warmup` and SQLite versions, or the script
  exits with 2 and names the difference.
- A dagger marks a ratio above 1, judged on the unrounded value: the native driver took longer there. A marked
  ratio that would print as 1.00 is printed with three decimals, so a marked ratio never reads
  1.00. Each marked row needs a cause that was measured, and pass it with `--cause`, otherwise the footnote reads
  "cause not given". For a durability setting as the suspected cause, repeat the marked case under driver
  defaults with the native driver at the ODBC driver's `synchronous` level (NORMAL for the SQLite ODBC driver),
  then compare the ratio:

  ```sh
  $B --runs 5 --driver-defaults --native-synchronous normal --case <case name> --json sqlite-drivers-cause.json
  ```

  Such a file is not an input of the table: the script refuses an explicit `synchronous` level in the
  driver-defaults column, and accepts only `off` in the equalised column (it prints an accepted level in the
  header). The JSON does not record the build preset, the commit or the date, so give `--preset` (`--date`
  defaults to today); `--commit` is optional, and without it the header has no commit line.
- `python scripts/bench-sqlite-drivers-table.py --self-test` checks the script without a measurement.
