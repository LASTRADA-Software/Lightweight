# Architecture deep-dive

## Layers

```
                ┌─────────────────────────────────────────────┐
 user code ──▶  │  DataMapper (Field, BelongsTo, HasMany,…)   │  high-level
                ├─────────────────────────────────────────────┤
                │  SqlQuery DSL (Select/Insert/Update/Delete) │
                │  SqlMigration / SqlScopedLock               │
                ├─────────────────────────────────────────────┤
                │  SqlStatement / SqlConnection               │  low-level
                │  SqlDataBinder<T> (per-type bind/fetch)     │
                ├─────────────────────────────────────────────┤
                │  SqlQueryFormatter — per-DBMS dispatch      │
                │   ├── SqlServerFormatter                    │
                │   ├── PostgreSqlFormatter                   │
                │   └── SQLiteFormatter                       │
                ├─────────────────────────────────────────────┤
                │  Driver seam — Driver::Visit / VisitDriver  │  driver
                │   ├── Driver::Odbc (src/Lightweight/        │
                │   │    Driver/Odbc/)                        │
                │   └── Driver::Sqlite3 (native SQLite3,      │
                │        optional, Driver/Sqlite3/)           │
                ├───────────────────────┬─────────────────────┤
                │  ODBC (unixODBC /     │  sqlite3 library    │
                │  Windows ODBC)        │                     │
                └───────────────────────┴─────────────────────┘
```

Anything that varies between DBMSes belongs in `SqlQueryFormatter`. Business logic above must be database-agnostic.
Anything that varies between *drivers* (the client API used to talk to the database) belongs in the driver seam below it.

## Canonical examples

### Per-DBMS formatter override
File: `src/Lightweight/QueryFormatter/PostgreSqlFormatter.hpp`

```cpp
class PostgreSqlFormatter final: public SQLiteQueryFormatter
{
  public:
    [[nodiscard]] std::string QueryLastInsertId(std::string_view) const override
    {
        return "SELECT lastval();";
    }

    [[nodiscard]] std::string_view DateFunction() const noexcept override
    {
        return "CURRENT_DATE";
    }
    // … BinaryLiteral, BuildColumnDefinition, DropTable (CASCADE) overrides …
};
```

To add a new dialect-sensitive primitive:
1. Add a `[[nodiscard]] virtual` method in `SqlQueryFormatter.hpp` with the most reasonable default.
2. Override it in any formatter where the default is wrong.
3. Have the caller request the SQL fragment from the formatter — never inline a `switch` on `SqlServerType`.

### Driver seam
Files: `src/Lightweight/Driver/Concept.hpp` (`SqlDriver` concept, `SqlDriverId`), `src/Lightweight/Driver/DriverSet.hpp`
(`Driver::StatementHandle`, `Driver::ConnectionHandle`, `Driver::Visit`), `src/Lightweight/Driver/Odbc/` (the ODBC driver),
`src/Lightweight/Driver/Sqlite3/` (the native SQLite3 driver).

The driver set is chosen at compile time (CMake `LIGHTWEIGHT_DRIVERS`, which defines `LIGHTWEIGHT_DRIVER_<NAME>`: `ODBC`, `SQLITE3` for the native SQLite3 driver in `src/Lightweight/Driver/Sqlite3/`, or both; see `docs/drivers.md`). `SqlStatement` and
`SqlConnection` hold a tagged handle; with one driver enabled it is just that driver's struct
(`Driver::Odbc::Statement { SQLHSTMT handle; }`) and `Driver::Visit` is a direct call, so the seam costs nothing.
- Library code reaches the driver through `Driver::Visit(handle, f)` or `SqlStatement::VisitDriver(f)`; `f` receives the
  driver's struct by reference (generic lambdas get one instantiation per enabled driver). The owning `SqlStatement` /
  `SqlConnection` is never copied; a handle struct may be, since a copy aliases the same native resource, so a driver
  keeps no mutable state in the struct (`SqlDriverHandleStruct`). `SqlStatement::DriverId()` /
  `SqlConnection::DriverId()` name the bound driver, also on a moved-from or closed object.
- ODBC-only callers get the native handle with `Driver::Odbc::NativeHandle(stmt)` / `Driver::Odbc::NativeHandle(connection)`
  (these replace the removed `NativeHandle()` members).
- ODBC names (`SQLHSTMT`, `SQL_*`, `SQLFetch(`, `<sql.h>`, …) appear only under `Driver/Odbc/` and in the leaf binders'
  driver overloads in `DataBinder/`; everything else uses the neutral vocabulary of `SqlBindingTypes.hpp`
  (`SqlColumnIndex`, `SqlIndicator`, `SqlNullData`, `SqlResult` + `Succeeded()`, `SqlResultColumnType`, `SqlIsolationMode`).
  `scripts/check-driver-confinement.py` enforces this (see `AGENT.md`, "Per-driver dispatch via `Driver::Visit`").
- **Neutral operations.** Code that every build runs (`SqlStatement.cpp`, `SqlConnection.cpp`, `SqlSchema.cpp`,
  `DataMapper/*.cpp`, ...) calls only the operations of the `SqlDriver` concept (`Driver/Concept.hpp`), through
  `Driver/Dispatch.hpp`. An operation a driver has no data for is still implemented by it, with the "not supported"
  error (`IM001`) or a stated neutral value, so shared code calls every operation unconditionally and holds no
  `#if defined(LIGHTWEIGHT_DRIVER_...)` and no `if (driver == ...)`.
- **ODBC regions.** A build without ODBC is possible because every ODBC name outside the ODBC-only files lies in an
  ODBC region: an `#if defined(LIGHTWEIGHT_DRIVER_ODBC)` group of a public header (around ODBC-only declarations,
  with a neutral fallback where shared templates need one) or of a leaf binder (its ODBC overloads). ODBC-only member
  functions are declared in such a region and defined in ODBC-only TUs (`Driver/Odbc/SqlConnectionOdbc.cpp`,
  `SqlStatementOdbc.cpp`, `ConnectInfo.cpp`). The confinement script checks the region rule; an allowlist line
  `odbc-only: <prefix>` names files CMake compiles only with ODBC, which the region rule does not apply to. Prefer
  moving code into `Driver/Odbc/` over adding a line.
- Diagnostics (`Diagnose`, `RequireSuccess`, `ClassifyResult`, the test seams) live in `Driver/Odbc/Diagnostics.hpp`.
- **Catalog capability.** A driver states `HasCatalogFunctions` (part of the `SqlDriver` concept, read through
  `Driver::HasCatalogFunctions(id)`): `true` for ODBC, which reads a database's structure with `SQLTables`,
  `SQLColumns` and the like (`Driver/Odbc/Catalog.hpp`), `false` for the native SQLite3 driver. For a driver
  without catalog functions `SqlSchema` asks the formatter: `SqlQueryFormatter::CatalogQueries()` returns the SQL
  texts of the dialect (`SqlCatalogQueries`, for SQLite over `sqlite_schema` and the table-valued pragmas, in
  `QueryFormatter/SQLiteFormatter.hpp`), and `CatalogColumnType()` maps a declared type to a column type (for SQLite
  the one table in `SqliteDeclaredTypes.hpp`). Library code asks the capability first and only then the formatter,
  which is null on MySQL and unknown servers; `SqlSchema.cpp` holds no `if (driver == ...)`. See
  `docs/schema-introspection.md`.

### `SqlDataBinder<T>` specialization shape
Files: `src/Lightweight/SqlDataBinder.hpp` (primary template), `src/Lightweight/DataBinder/*.hpp` (specializations).
The user-facing contract is in `docs/data-binder.md`.

Each specialization typically provides (`Stmt` is `Driver::Odbc::Statement&` in a leaf binder that calls ODBC, `auto&` in
a binder that only composes other binders):
- `static SqlResult InputParameter(Stmt, SqlColumnIndex, T const&, SqlDataBinderCallback&)`
- `static SqlResult OutputColumn(Stmt, SqlColumnIndex, T*, SqlIndicator*, SqlDataBinderCallback&)`
- `static SqlResult GetColumn(Stmt, SqlColumnIndex, T*, SqlIndicator*, SqlDataBinderCallback const&)`
- `static std::string Inspect(T const&)` (optional — used by tracing and `DataMapper::Inspect`)

A composing binder (`auto&`) is driver-independent; a leaf binder needs one overload per driver it supports. Bound values
are referenced, not copied: the caller keeps them alive until `Execute()` returns (values bound with `BindInputParameter`
as long as the binding is executed: until the parameter is bound again or another query is prepared, on both drivers).
A copy a binder makes is handed to `SqlDataBinderCallback::KeepInputParameterAlive` (or `detail::KeepAliveIfBound`).

For Unicode-bearing strings, reuse `BasicStringBinder.hpp` helpers (`GetRawColumnArrayData`, `GetColumnUtf16`, `BindOutputColumnNonUtf16Unicode`) and `UnicodeConverter.hpp` rather than re-implementing buffer growth, NULL handling, or transcoding.

### `DataMapper` field & relationship primitives
- `Field<T, …Modifiers>` — one column with optional `PrimaryKey`, `SqlRealName`, default value.
- `BelongsTo<&Other::id, SqlRealName{"fk_col"}>` — many-to-one (lazy-loads via dereference).
- `HasMany<&Child::parent_id>` — one-to-many.
- `HasManyThrough<&Through::a_id, &Through::b_id>` — many-to-many via join table.
- `HasOneThrough<…>` — one-to-one via intermediate.

Records are plain aggregates of these field/relation types — there is no required base class. Reflection (C++20 member pointers, or C++26 reflection when `LIGHTWEIGHT_CXX26_REFLECTION`) drives column enumeration.

### Connection pool
File: `src/Lightweight/DataMapper/Pool.{hpp,cpp}`. The pool is the canonical way to share connections across threads — never store a `SqlConnection` as a long-lived bare member.

### Migrations
- DSL: `src/Lightweight/SqlQuery/Migrate.{hpp,cpp}`, `MigrationPlan.{hpp,cpp}`.
- Runner: `src/Lightweight/SqlMigration.{hpp,cpp}`.
- Cross-process lock: `src/Lightweight/SqlScopedLock.{hpp,cpp}` (the
  generic distributed-lock RAII wrapper) plus
  `src/Lightweight/SqlAdvisoryLock.hpp` (the per-dialect handler interface
  selected via `SqlQueryFormatter::AdvisoryLockOps()`).
- The `dbtool` subcommand lives in `src/tools/`.

## Where reflection lives

`Lightweight.cppm` exports the public surface as a C++20 module when `LIGHTWEIGHT_BUILD_MODULES=ON`. The `Member(x)` macro in `src/tests/Utils.hpp` (and similar in production headers) selects between C++20 member pointers (`&x`) and C++26 reflection (`^^x`) depending on `LIGHTWEIGHT_CXX26_REFLECTION`.

## Key types to recognise

| Type | Role |
|------|------|
| `SqlServerType` | Enum: `MICROSOFT_SQL`, `POSTGRESQL`, `SQLITE`, `MYSQL`, `UNKNOWN`. Derived from the connected driver |
| `SqlConnectInfo` | Parsed connection-string descriptor |
| `SqlError` / `SqlErrorDetection` | Error reporting; pair with `std::expected<T, SqlError>` in new APIs |
| `SqlScopedTraceLogger` (`Driver/Odbc/`) / `SqlLogger` | Tracing hooks (driven by `--trace-sql --trace-odbc`) |
| `Driver::StatementHandle` / `Driver::ConnectionHandle` | Tagged driver handles held by `SqlStatement` / `SqlConnection`; dispatch with `Driver::Visit` |
| `ThreadSafeQueue` | Internal MPMC queue used by the pool |
