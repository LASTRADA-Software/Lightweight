# Lightweight — Agent Guidelines

## Project Architecture

Lightweight is a thin, modern **C++23 SQL API** over ODBC, with a native SQLite3 driver beside it, for raw and high-level database access. It exposes a low-level layer (`SqlConnection`, `SqlStatement`, `SqlDataBinder<T>`) and a high-level `DataMapper` (record/relationship mapping). All public symbols live in the `Lightweight` namespace (alias `Light`).

Per-DBMS differences are funneled through a single dispatch point: `SqlQueryFormatter`. Business logic must be database-agnostic and let the formatter shape the SQL. Currently supported databases:

| Database | `SqlServerType` | Test env name (`.test-env.yml`) |
|----------|-----------------|---------------------------------|
| Microsoft SQL Server  | `MICROSOFT_SQL` | `mssql2017`, `mssql2019`, `mssql2022`, `mssql` |
| PostgreSQL            | `POSTGRESQL`    | `postgres`                       |
| SQLite3               | `SQLITE`        | `sqlite3`                        |
| SQLite3 (native driver) | `SQLITE`      | `sqlite3-native`                 |

The drivers a build has are chosen by the CMake variable `LIGHTWEIGHT_DRIVERS`: `ODBC` (the default), `ODBC;SQLITE3`
(the `-dual` presets) or `SQLITE3` (the `-sqlite3` presets). See `docs/drivers.md`.

Bundled tools (in `src/tools/`): `dbtool` (general DB CLI), `ddl2cpp` (schema → C++ records generator), `large-db-generator` (test data).

## Component Map

| Path | Purpose |
|------|---------|
| `src/Lightweight/SqlConnection.{hpp,cpp}` | Connection (driver, attrs, transaction, server-type detection) |
| `src/Lightweight/SqlConnectInfo.hpp`      | What a connection is opened from: `SqlConnectInfo` (ODBC connection string / data source, `SqliteConnectInfo`), SQLite settings |
| `src/Lightweight/SqlStatement.{hpp,cpp}`  | Prepared statement, bind/execute/fetch, batched execute |
| `src/Lightweight/SqlDataBinder.hpp`       | Generic `SqlDataBinder<T>` traits — specialize per type |
| `src/Lightweight/Driver/`                 | Compile-time driver seam: `SqlDriver` concept (`Concept.hpp`), tagged handles and the single `Driver::Visit` dispatch over the enabled drivers (`DriverSet.hpp`) |
| `src/Lightweight/Driver/Odbc/`            | The ODBC driver: handle structs, every ODBC call of statement/connection/transaction/catalog, diagnostics, `RowArrayCursor`, ODBC-only types and constants (`NativeColumnType.hpp`, `SqlServerTime2.hpp`) |
| `src/Lightweight/Driver/Sqlite3/`         | The native SQLite3 driver (`LIGHTWEIGHT_DRIVERS` contains `SQLITE3`): handle structs, connection/statement/transaction calls, SQLite result code → SQLSTATE mapping, the typed bind/read functions leaf binders call; its private `State.hpp` is not installed |
| `src/Lightweight/SqliteDeclaredTypes.hpp` | The one table mapping a SQLite declared type to a `SqlColumnTypeDefinition` (used by the native driver and `SqlSchema`) |
| `src/Lightweight/SqlColumnText.hpp`       | Driver-neutral helpers reading catalog/metadata text as UTF-8 and handing UTF-8 to UTF-16 driver calls |
| `src/Lightweight/DataBinder/`             | Binder specializations: strings, GUID, date/time, binary, numeric, variant, optional |
| `src/Lightweight/DataMapper/`             | High-level mapper: `Field`, `BelongsTo`, `HasMany`, `HasManyThrough`, `HasOneThrough`, connection pool, query builders |
| `src/Lightweight/Async/`                  | C++23 coroutine layer: `Task`, `SyncWait`, executors (thread-pool/strand/manual), offload backend, `AsyncSqlTransaction`. Async methods are added to `SqlConnection`/`DataMapper`/`Pool` — a first-class, always-built part of the library. See `docs/async.md` |
| `src/Lightweight/QueryFormatter/`         | Per-DBMS formatters: `SqlServerFormatter.hpp`, `PostgreSqlFormatter.hpp`, `SQLiteFormatter.hpp` |
| `src/Lightweight/SqlQuery/`               | DSL: `Select`, `Insert`, `Update`, `Delete`, `Migrate`, `MigrationPlan`, `Core` |
| `src/Lightweight/SqlMigration.{hpp,cpp}`  | Migration runner |
| `src/Lightweight/SqlScopedLock.{hpp,cpp}` | RAII cross-process advisory lock (used by migrations and by user code) |
| `src/Lightweight/SqlAdvisoryLock.hpp`     | Dialect-handler interface for the advisory lock; one impl per backend |
| `src/Lightweight/SqlBackup/` (+ `.hpp`)   | Schema/data backup framework |
| `src/Lightweight/Tools/`                  | Shared internal tools/utilities used by `src/tools/` binaries |
| `src/Lightweight/Zip/`                    | libzip wrapper used by backup |
| `src/Lightweight/Lightweight.cppm`        | C++20 module export aggregator (when `LIGHTWEIGHT_BUILD_MODULES=ON`) |
| `src/tests/`                              | Catch2 test suite (built as `LightweightTest`); `.test-env.yml` consumed via `--test-env=<name>` |
| `src/tools/`                              | `dbtool/`, `ddl2cpp.cpp`, `large-db-generator/`, `test_chinook.sh` |
| `src/tools/profiles/`                     | `Lightweight::Profiles` shared library: read/write `dbtool.yml` profiles from applications (`docs/profiles-library.md`) |
| `src/examples/`                           | Compilable usage samples + Chinook integration; `todo/` shows the async API driven through stdexec senders (`Async::AsSender`) |
| `src/benchmark/`                          | Performance benchmarks |
| `cmake/`                                  | `ClangTidy.cmake`, `Coverage.cmake`, `CoreCpp.cmake` (core-cpp for `dbtool`'s terminal output, fetched only with `LIGHTWEIGHT_BUILD_TOOLS`), `PedanticCompiler.cmake`, `Sanitizers.cmake`, `Version.cmake`, `Lightweight-config.cmake.in` |
| `docs/`                                   | User-facing documentation (`data-binder.md`, `dbtool.md`, `profiles-library.md`, `how-to.md`, `sql-migrations.md`, `sqlquery.md`, `usage.md`, `best-practices.md`, `sql-backup-format.md`) |
| `scripts/tests/docker-databases.py`       | Docker harness for MSSQL/Postgres test containers |
| `.github/workflows/build.yml`             | Authoritative CI matrix (presets × databases × sanitizers) |
| `.agent/`                                 | Agent deep-dives (architecture, databases, testing, C++ patterns) |

See `.agent/architecture.md` for a deeper structural walkthrough with canonical examples.

## Design Patterns & Principles

### Per-DBMS dispatch via `SqlQueryFormatter`
Never branch on `SqlServerType` in business logic. Instead, add a virtual method to `SqlQueryFormatter` and override it per DBMS in `QueryFormatter/{SqlServerFormatter,PostgreSqlFormatter,SQLiteFormatter}.hpp`. Canonical example: `PostgreSqlFormatter::QueryLastInsertId()` returns `"SELECT lastval();"` while the SQL Server override returns `"SELECT @@IDENTITY;"`.

### Per-driver dispatch via `Driver::Visit`
Driver types, constants, calls and headers (for ODBC: `SQLHSTMT`, `SQL_*`, `SQLFetch(`, `<sql.h>`, …) appear only in `src/Lightweight/Driver/<Name>/` and in the leaf binders' driver overloads (`DataBinder/`). Everything else reaches a driver through `Driver::Visit` / `SqlStatement::VisitDriver` or through the driver's free functions, and speaks the neutral vocabulary of `SqlBindingTypes.hpp` (`SqlColumnIndex`, `SqlIndicator`, `SqlNullData`, `SqlResult`, `SqlResultColumnType`); ODBC-only public API is declared under `#if defined(LIGHTWEIGHT_DRIVER_ODBC)` and spelled with `Driver::Odbc::` aliases. The owning object (`SqlStatement`, `SqlConnection`) is never copied and is reached through `Driver::Visit` / `VisitDriver`; a driver's handle structs may be copied (deferred binder callbacks capture them by value), because a copy aliases the same native resource — so a driver must keep no mutable state in the struct, only behind the native handle (see `SqlDriverHandleStruct` in `Driver/Concept.hpp`). New text-carrying ODBC calls follow the ANSI-only handle rule in `Driver/Odbc/SqlOdbcWide.hpp`. Enforced by `scripts/check-driver-confinement.py` (allowlist: `scripts/driver-confinement-allowlist.txt`, one reason per line) in the `check_docs` CI job.

### `SqlDataBinder<T>` specialization for new types
Bind/fetch/inspect for a new C++ type lives in a `SqlDataBinder<T>` specialization under `src/Lightweight/DataBinder/`. Reuse the shared helpers in `BasicStringBinder.hpp` (Unicode), `Core.hpp` (length indicators), and `UnicodeConverter.hpp` (u8/u16/wchar_t conversion) rather than re-implementing buffer growth or NULL handling.

### Error handling: `std::expected<T, SqlError>`
Prefer `std::expected<T, SqlError>` for fallible API surface. Chain monadically with `and_then`, `or_else`, `transform`, `transform_error` rather than nested `if`s. Reserve exceptions for programmer errors (precondition violation, misuse).

### Dependency injection
Tests must obtain a connection via the Catch2 fixture wired to `--test-env`, not by constructing one with hard-coded strings. Internally, anything that touches I/O, time, or randomness should be injectable so the unit tests in `src/tests/` can drive it.

### Data-driven design
Drive behaviour with descriptor tables, not scattered `switch (server)` ladders. The formatter dispatch is the canonical example; new dialect knobs should follow it.

### RAII for ODBC handles
`SQLHANDLE` resources (env, dbc, stmt) are owned by the Lightweight wrapper types and released via destructor. Do not allocate raw `SQLHANDLE` outside of those wrappers.

## C++ Coding Guidelines (self-contained — no external `cpp.md` required)

### Baseline (general C++23)
- **Data-driven design** — avoid hard-coded magic values; prefer tables/descriptors.
- **Dependency injection** — decouple components and improve testability.
- **Doxygen** on every new public function (params, return), class, struct, and member:
  ```cpp
  /// Short description.
  /// @param name Description.
  /// @return Description.
  ```
- **`const` correctness** throughout (refs, pointers, member functions).
- **C++23 features** — `constexpr`, `std::ranges`, `std::format`, `std::expected` and its monadic methods (`and_then`, `or_else`, `transform`, `transform_error`).
- **C-style loops are forbidden.** Use range-based `for`, `std::views::iota`, and other range views for generation/transformation.
- **`std::span`** for arrays and contiguous sequences.
- **`auto` type deduction** for readability; **structured bindings** for tuple-like returns.
- **`clang-format` after every change** — use the project `.clang-format`.
- **`clang-tidy` reports must be fixed at the source.** Never silence with `NOLINT` — address the underlying issue. The `clang-debug` preset enables `clang-tidy` automatically.
- **All changes covered by unit tests.** Aim to **increase** coverage with every PR.
- **No raw owning pointers.** Use `std::unique_ptr` / `std::shared_ptr` for ownership; RAII for resources.
- **No new third-party dependencies** without strong justification.

### Lightweight-specific additions
- Public headers must be **self-contained** (compile standalone, no PCH dependency).
- Public symbols live in the `Lightweight` namespace (alias `Light`).
- Mark builders, queries, and `std::expected`-returning APIs `[[nodiscard]]`.
- Prefer `std::expected<T, SqlError>` over throwing on the public API surface.
- Per-DBMS branching belongs only inside `SqlQueryFormatter` overrides — never in business logic.
- For Unicode-bearing data binders, follow the `BasicStringBinder.hpp` contract (u8/u16/wchar_t round-trip via `UnicodeConverter`); see `.agent/cpp-guidelines.md` for the contract.
- ODBC `SQLHANDLE` lifetimes are bound to the wrapper types; never leak them across abstraction boundaries.

## Building

CMake presets live in `CMakePresets.json`. Common entry points:

```sh
# Clang Debug with PEDANTIC + ASan + UBSan + clang-tidy (the default agent preset; Linux + macOS)
cmake --preset clang-debug
cmake --build --preset clang-debug
ctest --preset clang-debug

# Linux — GCC Debug
cmake --preset gcc-debug && cmake --build --preset gcc-debug

# Linux — Coverage (HTML in out/build/clang-coverage/)
cmake --preset clang-coverage
cmake --build --preset clang-coverage

# Linux — sanitizer-only presets
cmake --preset clang-asan-ubsan
cmake --preset clang-tsan

# Windows — MSVC CL Debug (requires VCPKG_ROOT in env)
cmake --preset cl-debug
cmake --build --preset cl-debug

# Windows — clang-cl Debug
cmake --preset clangcl-debug
cmake --build --preset clangcl-debug

# Both drivers (ODBC + native SQLite3), and the native SQLite3 driver alone
cmake --preset clangcl-release-dual && cmake --build --preset clangcl-release-dual       # Windows
cmake --preset clangcl-release-sqlite3 && cmake --build --preset clangcl-release-sqlite3 # Windows
cmake --preset gcc-release-dual && cmake --build --preset gcc-release-dual               # Linux
cmake --preset gcc-release-sqlite3 && cmake --build --preset gcc-release-sqlite3         # Linux
```

The `-dual` presets build `LIGHTWEIGHT_DRIVERS="ODBC;SQLITE3"` (also `cl-debug-dual`, `clang-debug-dual`,
`clang-asan-ubsan-dual`, `clang-tsan-dual`); the `-sqlite3` presets build `LIGHTWEIGHT_DRIVERS=SQLITE3` (also
`clang-debug-sqlite3`), without the tools, the backup engine and the profiles library. On Windows both set
`VCPKG_MANIFEST_FEATURES=sqlite3-driver`.

`PEDANTIC_COMPILER_WERROR=ON` is the default for Windows presets — warnings break the build, fix them at the source.

Compiles go through a compiler-cache launcher when one is found (`cmake/CompileCache.cmake`; `-DUSE_COMPILER_CACHE=OFF`
disables it). With clang-cl and ccache, header dependencies are tracked through `/showIncludes`, because ccache does
not restore clang-cl's `-clang:-MF` depfile on a cache hit — that left objects with no recorded header dependencies
(`ninja -t deps <obj>` showed `#deps 0`), so later header edits silently skipped them. If an incremental Windows build
ever looks stale, `ninja -t deps <obj>` in the build directory is the first thing to check.

## Testing

### ODBC driver prerequisite (one-time setup)

The tests connect through ODBC, so the **driver named in the connection string must be registered** with the
driver manager. The default connection string (used by `ctest` and by `LightweightTest` with no `--test-env`) is
`DRIVER=SQLite3;Database=test.db`, which requires a driver registered under the exact name **`SQLite3`** in
`odbcinst.ini`. Installing the driver package (e.g. `brew install sqliteodbc`) ships the shared library but does
**not** register that name — so a fresh checkout fails at connect with:

```
Failed to connect to the database: 01000 (0) - [unixODBC][Driver Manager]Can't open lib 'SQLite3' : file not found
```

Register it once (idempotent). On macOS / Homebrew:

```sh
# Locate the driver shared library (Apple Silicon shown; Intel uses /usr/local/lib)
SQLITE_ODBC=$(brew --prefix)/lib/libsqlite3odbc.dylib
printf '[SQLite3]\nDescription=SQLite3 ODBC Driver\nDriver=%s\nSetup=%s\nThreading=2\n' \
  "$SQLITE_ODBC" "$SQLITE_ODBC" > /tmp/sqlite3-odbc.ini
odbcinst -i -d -f /tmp/sqlite3-odbc.ini    # writes to $(odbcinst -j | grep DRIVERS)
odbcinst -q -d                              # verify: [SQLite3] now listed
```

On Debian/Ubuntu the `libsqliteodbc` package registers the `SQLite3` name automatically; if not, point `Driver=`
at `libsqlite3odbc.so` the same way. Verify with `odbcinst -q -d` — the `[SQLite3]` stanza must be present before
running `ctest --preset clang-debug`. (To bypass the registry entirely, set
`ODBC_CONNECTION_STRING="DRIVER=/full/path/to/libsqlite3odbc.dylib;Database=test.db"`, but registering the name is
preferred so the project default works unchanged.)

### Running the suite

Catch2 tests live in `src/tests/` and produce a single `LightweightTest` binary. Database selection is parameterised:

```sh
LightweightTest --test-env=<name>     # picks ODBC_CONNECTION_STRING.<name> from .test-env.yml
LightweightTest --trace-sql --trace-odbc   # for diagnosing dialect/driver issues
```

`.test-env.yml` schema:
```yaml
ODBC_CONNECTION_STRING:
  sqlite3:    "DRIVER=SQLite3;Database=test.db"
  mssql2022:  "Driver={ODBC Driver 18 for SQL Server};SERVER=localhost;PORT=1433;UID=SA;PWD=...;TrustServerCertificate=yes;DATABASE=LightweightTest"
  postgres:   "Driver={PostgreSQL Unicode};Server=localhost;Port=5432;Uid=...;Pwd=...;Database=test"
```

### Always test against every supported database before claiming done

This project's CI matrix runs the full suite against **SQLite3**, **MS SQL Server 2017/2019/2022**, and **PostgreSQL** (`.github/workflows/build.yml` → `dbms_test_matrix`). An agent that runs only `sqlite3` locally and reports green has **not** finished the work — Unicode, type, NULL, and migration semantics differ in non-obvious ways across drivers.

Required local flow (use the Docker harness for the non-SQLite DBs):

```sh
# 1. Start MSSQL 2022 + Postgres (idempotent)
python3 scripts/tests/docker-databases.py --start --wait mssql2022 postgres

# 2. Make sure .test-env.yml has entries for sqlite3, mssql2022, postgres
#    (see schema above; the docker harness uses these connection strings)

# 3. Run the full suite three times
LightweightTest --test-env=sqlite3
LightweightTest --test-env=mssql2022
LightweightTest --test-env=postgres

# 4. Run the dbtool integration suite per DB. The script needs the dbtool
#    binary and the directory holding the dummy_migration_plugin DLLs that
#    its test fixtures dlopen. Adjust paths to your build dir (the example
#    below is for the clangcl-debug preset).
DBTOOL=$PWD/out/build/clangcl-debug/target/dbtool.exe
PLUGINS=$PWD/out/build/clangcl-debug/tests/plugins
python3 src/tests/test_dbtool.py --dbtool "$DBTOOL" --plugins-dir "$PLUGINS" --test-env sqlite3
python3 src/tests/test_dbtool.py --dbtool "$DBTOOL" --plugins-dir "$PLUGINS" --test-env mssql2022
python3 src/tests/test_dbtool.py --dbtool "$DBTOOL" --plugins-dir "$PLUGINS" --test-env postgres
```

If a database is **deliberately** skipped (e.g., feature genuinely doesn't apply, container can't be started in the environment), call it out in the PR summary with the reason. The `UNSUPPORTED_DATABASE(stmt, dbType)` macro in `src/tests/Utils.hpp` is the in-test escape hatch for genuinely unsupported features per DBMS — use it only when the limitation is intrinsic, not as a way to dodge a failure.

**The native SQLite3 driver.** A dual build runs every environment above plus `sqlite3-native`, the native driver
(WHOLE-NATIVE: `LightweightTest --test-env=sqlite3-native`, the whole suite, `--order decl` and once in random order,
must report no failures other than the `failed as expected` of the `[!shouldfail]` placeholders). A SQLite3-only build runs `LightweightTest` without arguments (its default environment is
the native driver) and with `--test-env=sqlite3-native`. On Linux the SQLite3-only build is proven in an
`ubuntu:24.04` container without unixODBC (CI job `ubuntu_sqlite3_only`), so that nothing of ODBC is found by
accident. See `.agent/testing.md`.

When touching anything in `DataBinder/`, also exercise both `u8`/`u16`/`wchar_t` paths (the `WideChar` typedef in `Utils.hpp` selects the platform-appropriate UTF-16 code unit). See `.agent/testing.md` and `.agent/databases.md` for deeper guidance.

### Testing every database is not enough — test the compiler CI actually uses

The database legs in CI do **not** run the binary you built locally with `clang-debug`. `dbms_test_matrix`
downloads the `ubuntu2404-tests` artifact, which `ubuntu_build_cc_matrix` uploads only from the **GCC 14 /
`gcc-release`** leg (`.github/workflows/build.yml`). So every `Tests (SQLite3 | MS SQL Server … | PostgreSQL)`
job runs a **GCC release** build, while the documented local flow above runs a **Clang debug** build. Passing
all three databases under Clang therefore proves less than it looks.

That gap is not theoretical. It has produced a "green locally, red in CI" failure where every SQL Server leg
failed 106+ test cases while Clang passed all three databases:

```cpp
// Argument evaluation order is unspecified. GetColumn() maps onto SQLGetData, and the
// SQL Server driver rejects out-of-order retrieval — so this is fine under Clang
// (left-to-right) and raises 07009 Invalid Descriptor Index under GCC (right-to-left).
result.emplace_back(cursor.GetColumn<std::string>(1), cursor.GetColumn<std::string>(2));
```

Unspecified evaluation order, signed-overflow and aliasing assumptions, `-O2`-only warnings, and anything
guarded by `NDEBUG` all differ between the two. Before claiming done, build and run the suite at least once
with GCC:

```sh
cmake --preset gcc-release && cmake --build --preset gcc-release -j
./out/build/gcc-release/src/tests/LightweightTest --test-env=mssql2022   # and sqlite3, postgres
```

`gcc-debug` is an acceptable substitute when you need assertions, but it is not what CI ships — prefer
`gcc-release` for the final check. State in the PR summary which compilers you ran, not just which databases.

### Two build configurations no preset covers

Both are exercised by exactly one CI job each, and neither is reachable from any local `*-debug` preset — so
a change can be clean under `clang-debug` and still break the build:

- **C++20 modules** (`ddl2cpp` job): `cmake --preset gcc-release -D LIGHTWEIGHT_BUILD_MODULES=ON`, building the
  `chinook` target. A module interface may not export or reference an entity with **internal linkage**, so a
  namespace-scope `constexpr` in a public header must be `inline constexpr` — plain `constexpr` implies `const`
  implies internal linkage, and the module build rejects it. Run this configuration whenever you add a
  namespace-scope constant, variable template, or non-`inline` function to a public header.
- **C++26 reflection** (`C++26 reflection implementation` job): builds with `LIGHTWEIGHT_CXX26_REFLECTION`. The
  reflection and non-reflection branches of `DataMapper` diverge, so a guard added to one is not automatically
  present in the other — check both when editing any member-enumeration code path.

### Documentation code snippets must stay test-backed

`docs/sql-to-lightweight.md` tags each C++ example with `<!-- snippet: <id> -->`; the identical code lives in `src/tests/DocExampleTests.cpp` between `//! [<id>]` markers, where it is compiled and executed against every DBMS. `scripts/check-doc-snippets.py` (run in the `check_docs` CI job) fails if the two drift. When you change such an example, edit the `//! [<id>]` region first, copy the same lines into the doc block, then run `python3 scripts/check-doc-snippets.py`. Prefer this snippet-backed pattern for any new SQL/DataMapper usage examples you add to `docs/`.

## Adding Features

### New `SqlDataBinder<T>` specialization
1. Create `src/Lightweight/DataBinder/<Type>.hpp` with `template <> struct SqlDataBinder<T> { … }`.
2. Implement `InputParameter`, `OutputColumn`, `GetColumn`, and (if needed) `Inspect`.
3. Reuse helpers from `BasicStringBinder.hpp` / `Core.hpp` / `UnicodeConverter.hpp`.
4. Add tests in `src/tests/DataBinderTests.cpp` covering bind, fetch, NULL, and (for strings) Unicode round-trip.
5. **Run the suite against all three databases.**

### New SQL surface (DSL / migration / query primitive)
1. Extend the relevant header in `src/Lightweight/SqlQuery/` (`Select`, `Insert`, `Update`, `Delete`, `Migrate`, `MigrationPlan`, `Core`).
2. If the SQL text differs by DBMS, add a virtual hook to `SqlQueryFormatter` and override per-DBMS in `QueryFormatter/`.
3. Update or add tests in `src/tests/QueryBuilderTests.cpp` / `MigrationTests.cpp`.
4. If user-visible: update the matching `docs/*.md` page.
5. **Run the suite against all three databases.**

### New tool or `dbtool` subcommand
1. Add the source under `src/tools/<tool>/` and register in `src/tools/CMakeLists.txt`.
2. Drive it by descriptors / config tables, not hard-coded option ladders.
3. Add coverage in `src/tests/test_dbtool.py` (or its peers).
4. Document in `docs/dbtool.md` (or a new file).

### New per-DBMS feature gate
Add the capability check to `SqlQueryFormatter` (e.g., `bool SupportsX() const`); use it in callers. Do **not** use `if (server == SqlServerType::X)` in non-formatter code.

## Workflow (post-implementation checklist)

1. Run `clang-format` on every changed `.hpp` / `.cpp` (project `.clang-format`).
2. Build the relevant preset (`clang-debug` for full coverage of warnings + clang-tidy + ASan/UBSan; `clangcl-debug` if Windows-side changes). Resolve all warnings — `PEDANTIC_COMPILER_WERROR` is on.
3. **Run the full test suite against every supported database.** At minimum: `sqlite3`, `mssql2022`, `postgres`. Use `scripts/tests/docker-databases.py --start --wait mssql2022 postgres` to spin up the non-SQLite containers. Document any DB skipped with the reason.
   Then **repeat at least one database run under `gcc-release`** — that is the binary CI's database legs actually
   execute, and Clang-only validation has shipped MSSQL-wide failures before. See "Testing every database is not
   enough" above. If you added a namespace-scope entity to a public header, also build
   `gcc-release -D LIGHTWEIGHT_BUILD_MODULES=ON`.
   Run `sqlite3-native` in a dual build (WHOLE-NATIVE). When a change touches public headers, includes, or the CMake
   driver logic, also build and run the SQLite3-only build (`clangcl-release-sqlite3` / `gcc-release-sqlite3`).
4. Run `clang-tidy` (it runs automatically under `clang-debug`); fix every finding at the source — never `NOLINT`.
   Run `python3 scripts/check-driver-confinement.py` — it must exit 0; move any ODBC-naming code it reports into
   `Driver/Odbc/` rather than extending the allowlist.
5. If touching public headers or user-visible behaviour, update `docs/` (`data-binder.md`, `sql-migrations.md`, `dbtool.md`, `usage.md`, `how-to.md`, `best-practices.md`, etc.).
6. Run the sanitizer presets when relevant (`clang-asan-ubsan`, `clang-tsan`) — required for changes touching pools, threading, or raw buffer arithmetic.
7. Execute `/simplify` to reduce duplication and code-quality issues. If the simplify pass surfaces issues out of scope, **ask** the user whether to address them in this PR; if yes, include them; if no, ignore and move on.
8. In the PR / commit summary include:
   - **Performance impact** — with measurements where possible (use `src/benchmark/` if applicable).
   - **Risk assessment** — what could break per DBMS, threading, ABI, ODBC version compatibility.
   - **Code coverage** — results from `clang-coverage` if coverage was a goal.
   - **Databases tested** — explicit list with versions (`sqlite3`, `mssql2022 (Docker)`, `postgres (Docker 16.4)`).
   - **Compilers tested** — explicit list (e.g. `clang-debug`, `gcc-release`). "All three databases" under one
     compiler is not full coverage; see step 3.
