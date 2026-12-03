# Testing deep-dive

## Layout

| Path | Purpose |
|------|---------|
| `src/tests/CoreTests.cpp` | Core SQL API |
| `src/tests/DataBinderTests.cpp` | `SqlDataBinder<T>` specializations (start here for new types) |
| `src/tests/DataMapper/` | High-level mapper, relations, query builders |
| `src/tests/QueryBuilderTests.cpp` | DSL surface |
| `src/tests/MigrationTests.cpp`, `MigrationReflectionTests.cpp` | Migrations & reflection |
| `src/tests/CxxModelPrinterTests.cpp` | `ddl2cpp` output shape |
| `src/tests/UnicodeConverterTests.cpp` | u8/u16/wchar_t conversion |
| `src/tests/UtilsTests.cpp` | Internal utilities |
| `src/tests/SqlBackup/` | Backup framework |
| `src/tests/Zip/` | libzip wrapper |
| `src/tests/dbtool/` + `test_dbtool.py` | `dbtool` integration (Python driver) |
| `src/tests/Utils.{hpp,cpp}` | Shared fixture, `UNSUPPORTED_DATABASE` / `UNSUPPORTED_DRIVER` / `PENDING_ON_DRIVER` macros, `WideChar` typedef |
| `src/tests/Sqlite3DriverTests.cpp` | The native SQLite3 driver (`[Sqlite3Driver]`) |
| `src/tests/Sqlite3SchemaTests.cpp` | `SqlSchema` through the native driver's SQL catalog (`[Sqlite3Driver][SqlSchema]`) |
| `src/tests/CrossDriverTests.cpp`, `ClassifierParityTests.cpp` | One database through both SQLite paths (dual build) |
| `src/tests/CrossDriverSchemaTests.cpp` | `SqlSchema` of one database through both drivers, each difference pinned with its reason (dual build) |
| `src/tests/CoexistenceTests.cpp` | An ODBC and a native `DataMapper` side by side, one file through both drivers in turn (`[Coexistence]`, dual build) |
| `src/tests/SplitFileWriterTests.cpp` | The code generator's file splitting (`tools_shared`); built with the tools, so with ODBC only |
| `src/tests/LargeTestDatabase/` | Generators for large-DB perf tests |
| `src/tests/dummy_migration_plugin*` | Plugin integration fixtures |

The test binary is `LightweightTest` (Catch2 single-binary). Filter with Catch2 tags / patterns:

```sh
LightweightTest "[model]"                    # all model tests
LightweightTest "SqlVariant: SqlGuid"        # one test
LightweightTest --reporter compact           # condensed output
LightweightTest --trace-sql --trace-odbc     # diagnose driver behaviour
```

## `.test-env.yml`

The connection-string registry consumed by `--test-env=<name>`:

```yaml
ODBC_CONNECTION_STRING:
  sqlite3:    "DRIVER=SQLite3;Database=test.db"
  mssql2017:  "Driver={ODBC Driver 17 for SQL Server};SERVER=localhost;PORT=1432;UID=SA;PWD=Lightweight!Test42;TrustServerCertificate=yes;DATABASE=LightweightTest"
  mssql2019:  "Driver={ODBC Driver 18 for SQL Server};SERVER=localhost;PORT=1434;UID=SA;PWD=Lightweight!Test42;TrustServerCertificate=yes;DATABASE=LightweightTest"
  mssql2022:  "Driver={ODBC Driver 18 for SQL Server};SERVER=localhost;PORT=1433;UID=SA;PWD=Lightweight!Test42;TrustServerCertificate=yes;DATABASE=LightweightTest"
  postgres:   "Driver={PostgreSQL Unicode};Server=localhost;Port=5432;Uid=postgres;Pwd=Lightweight!Test42;Database=test"
```

Add new test-env entries here — never hard-code connection strings inside test sources.

A second key, `NATIVE_SQLITE3`, maps an environment name to a database file that the native SQLite3 driver
opens (no ODBC involved):

```yaml
NATIVE_SQLITE3:
  sqlite3-native: "test-native.db"
```

`--test-env=sqlite3-native` needs a build with the SQLite3 driver (see below) and uses its own file, never the
`sqlite3` environment's `test.db`. A `.test-env.local.yml` replaces `.test-env.yml` as a whole, so it must
carry `NATIVE_SQLITE3` as well when native runs are wanted.

## Two drivers: builds, environments, triage

The default build has only the ODBC driver (`LIGHTWEIGHT_DRIVERS=ODBC`). The `*-dual` presets build the
native SQLite3 driver beside it (`LIGHTWEIGHT_DRIVERS="ODBC;SQLITE3"`): `clangcl-release-dual` on Windows,
`gcc-release-dual`, `clang-debug-dual` and `clang-asan-ubsan-dual` on Linux. A dual build runs every
environment of the ODBC-only build plus `sqlite3-native`:

```sh
cmake --preset gcc-release-dual && cmake --build --preset gcc-release-dual
./out/build/gcc-release-dual/src/tests/LightweightTest --test-env=sqlite3          # ODBC, as before
./out/build/gcc-release-dual/src/tests/LightweightTest --test-env=sqlite3-native   # the native driver
```

A dual build also compiles the tests that need both drivers at once. `[CrossDriver]`, `[Coexistence]` and
`[ClassifierParity]` open one database file through each driver and compare what they store, read and report;
`[CrossDriver][SqlSchema]` does so for `SqlSchema` (parity of every column type Lightweight creates, the awkward
schema, attached and temporary schemas, unusual names), with each difference pinned in a list that gives its
reason. Never open one SQLite file through both drivers at the same time: a cross-driver test closes one side
before it opens the other.
Their ODBC side takes its connection string from the `sqlite3` entry of `ODBC_CONNECTION_STRING` (with the
database replaced), so the driver *named there* must be registered. The tracked `scripts/tests/.test-env.yml`
names it `SQLite3 ODBC Driver`; on Linux and macOS that name must be in `odbcinst.ini` in addition to
`SQLite3` (the name the default connection string uses), as CI registers both. With only `SQLite3`
registered, the cross-driver cases of a dual run fail with `Can't open lib 'SQLite3 ODBC Driver'`. Register the
second name the way the "ODBC driver prerequisite" section of `AGENT.md` registers the first, with a
`[SQLite3 ODBC Driver]` stanza pointing at the same library. Without a `sqlite3` entry at all, those tests skip.

A test that fails on `sqlite3-native` is triaged with one of three macros from `src/tests/Utils.hpp`, never to
hide a driver defect (fix that instead):

- `UNSUPPORTED_DRIVER(stmt, SqlDriverId::Sqlite3)` — the test exercises something only the ODBC driver has
  (raw ODBC handles, row-array cursors, native parameter batches, the fault seam, ODBC connection strings, the
  ODBC driver's type codes). It skips the test (or the SECTION or generated value it is in), reported as skipped
  with its reason. Prefer guarding only the ODBC-specific assertions (for example block-fetch counts behind
  `SupportsNativeRowArrayFetch()`) so the rest of the test still runs on the native driver. **The reason goes in a comment on the macro's line or directly above it**, so
  that a reader sees why the test does not run natively.
- `REQUIRES_ODBC_DRIVER()` — for the tests of `SqlBackup`, the `dbtool` backup commands and profiles, which
  connect through ODBC only by design. It is the first statement of the test and skips the test when the default
  connection is the native driver.
- `PENDING_ON_DRIVER(stmt, SqlDriverId::Sqlite3, "<reason>")` — something that is planned but not there yet. It
  skips the test (reported as skipped); the reason names the task or phase that brings it.

All three report the test as skipped; its skipped count holds the ODBC-only tests as well as the planned work (each
skip names its reason). Two things keep a native run's "passed" from counting only tests that ran: the older
`UNSUPPORTED_DATABASE` still warns and returns, so a test it ends early counts as passed; and Catch2 reports a test
case with one skipped SECTION (or generated value) as skipped as a whole, although its other SECTIONs ran.

The standing target is WHOLE-NATIVE at zero failures: `LightweightTest --test-env=sqlite3-native` in a dual build,
the whole suite without a tag filter, in declaration order (`--order decl`) and once more in random order, ends
with `0 failed`. Its "failed as expected" are the `[!shouldfail]` placeholders that a clang-cl build declares in
place of tests it cannot compile: "CompositeForeignKey is miscompiled by clang-cl" and "Self-referential BelongsTo is
miscompiled by clang-cl". A new test that fails there is triaged with one of the macros above, or the defect is
fixed; it is not left failing. A run on the `sqlite3` environment has the same two.

The tools (`dbtool`, `ddl2cpp`, `large-db-generator`) connect through ODBC connection strings by design and are
tested only that way (`test_dbtool.py`); no test runs them against a native connection.

### The SQLite3-only build

A build with `LIGHTWEIGHT_DRIVERS=SQLITE3` (`clangcl-release-sqlite3`, `gcc-release-sqlite3`, `clang-debug-sqlite3`)
has no ODBC at all. `LightweightTest` without arguments tests the native driver on the file `test-native.db`
(`DefaultTestConnectInfo` in `Utils.hpp`); `--test-env=sqlite3-native` works as in a dual build. An ODBC test
environment (`--test-env=sqlite3`, `mssql2022`, ...) or an `ODBC_CONNECTION_STRING` in the environment is refused
before any test case runs ("needs a build with ODBC"); two ctest entries pin that refusal.

The test TUs that need ODBC are listed in `ODBC_ONLY_TEST_SOURCES` in `src/tests/CMakeLists.txt`, grouped by the
reason (the backup engine, Zip, the tools and profiles, the ODBC driver itself); a build without ODBC removes them
from the sources. A new TU that cannot compile without ODBC goes into that list under its reason; a TU that compiles
without ODBC but has ODBC-only cases fences whole `TEST_CASE`s with `#if defined(LIGHTWEIGHT_DRIVER_ODBC)`, never
lines inside a test body. The native driver's own TUs (`Sqlite3DriverTests.cpp`, `Sqlite3SchemaTests.cpp`) are added
only when `SQLITE3` is built, and the cross-driver TUs only when both drivers are. On Linux, CI proves the SQLite3-only
build in an `ubuntu:24.04` container without unixODBC (job `ubuntu_sqlite3_only`).

## Required local flow

```sh
# 1. Start non-SQLite DBs
python3 scripts/tests/docker-databases.py --start --wait mssql2022 postgres

# 2. Run Catch2 tests against each
LightweightTest --test-env=sqlite3
LightweightTest --test-env=mssql2022
LightweightTest --test-env=postgres

# 3. Run dbtool integration tests against each
python3 src/tests/test_dbtool.py --dbtool ./out/build/<preset>/target/dbtool \
    --plugins-dir ./out/build/<preset>/target/plugins \
    --test-env sqlite3
python3 src/tests/test_dbtool.py --dbtool … --test-env mssql2022
python3 src/tests/test_dbtool.py --dbtool … --test-env postgres
```

## Sharing the database containers

The SQL Server and PostgreSQL containers hold one test database each, and a suite recreates its tables, so suites
that share one database server must not run at the same time.

## Sanitizers & valgrind

| Preset | What it gives you |
|--------|-------------------|
| `clang-debug` | ASan + UBSan + clang-tidy + pedantic warnings |
| `clang-asan-ubsan` | ASan + UBSan, no tidy (faster build for repro) |
| `clang-tsan` | ThreadSanitizer (use for pool/migration-lock changes) |
| `clang-coverage` / `gcc-coverage` | LCOV / gcov |

CI runs valgrind on the SQLite3 matrix entry only:

```sh
valgrind --error-exitcode=1 --leak-check=full --leak-resolution=high --num-callers=64 \
    LightweightTest --test-env=sqlite3
```

ASan/UBSan environment used in CI:

```sh
ASAN_OPTIONS="detect_leaks=1:detect_stack_use_after_return=1:check_initialization_order=1:strict_init_order=1"
UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1:suppressions=.github/ubsan.suppressions"
TSAN_OPTIONS="second_deadlock_stack=1"
```

## clang-tidy on Linux

The `clang-debug` preset runs clang-tidy against libstdc++, which warns about things a Windows build does not.
Write test code that passes it the first time, without `NOLINT`:

- Dereference an optional only where a check on it is visible in the same function (`if (!x.has_value()) return;`,
  or `value_or`); a `REQUIRE` in another function, or a check that a `SKIP` may bypass, does not count.
- Put a `return` after `SKIP(...)`: the analyzer does not know that `SKIP` leaves the test.
- Pass an optional to a parameter that takes an optional as it is (`SqlConnection { other }`) instead of
  dereferencing it first.
- Do not keep a named iterator from `std::ranges::find` over a `std::array`; use a range-based `for` or
  `std::ranges::any_of`.
- Fix a finding at its source; never silence it with `NOLINT`.

## Catch2 conventions

- Test files end in `*Tests.cpp` (note the trailing `s`). New test files must be added to `src/tests/CMakeLists.txt`.
- Tag conventions used in this repo: `[model]`, `[TableFilter]`, `[migration]`, `[binder]`, `[unicode]`. Reuse existing tags before inventing new ones.
- The `WideChar` typedef in `src/tests/Utils.hpp` selects the platform-appropriate UTF-16 code unit (`wchar_t` on Windows, `char16_t` on Linux). Use it (and the `WTEXT(x)` literal macro) for any portable UTF-16 test data.
- The `Member(x)` macro abstracts over C++20 member pointers vs. C++26 reflection (`^^x`). Use it in test code that should compile under both reflection modes.
- The `UNSUPPORTED_DATABASE(stmt, dbType)` macro is the only sanctioned way to skip a test for a specific DBMS. Use it sparingly and only for genuinely unsupported features.

## When tests fail on Windows

The harness suppresses Windows blocking error dialogs (commit `bd5cd8ae`). If a test crash brings up a Watson dialog, set `MSVC_DISABLE_WATSON=1 _NO_DEBUG_HEAP=1` in the env. The `test_dbtool.py` runner decodes stdout as UTF-8 and disables Python output buffering (commit `6d8c360f`) so `dbtool` log output remains intact across the bridge.
