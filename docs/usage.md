# Usage Examples

## Configure default connection information to the database

A connection is opened from a *connect info*. Through the ODBC driver that is an ODBC connection string
(`SqlConnectionString`) or a data source (`SqlConnectionDataSource`); through the native SQLite3 driver it is a
`SqliteConnectInfo`. Which drivers a build has is chosen when it is built (see [drivers.md](drivers.md)).

Set the default connect info once, and every connection constructed without one uses it. With an ODBC
connection string, and a check that the connection is alive:
```cpp
SqlConnection::SetDefaultConnectionString(SqlConnectionString { 
    .value = std::format("DRIVER=SQLite3;Database=test.sqlite")
});

auto sqlConnection = SqlConnection {};
if (!sqlConnection.IsAlive())
{
    std::println("Failed to connect to the database: {}",
                 sqlConnection.LastError());
    std::abort();
}
```

A `SqlConnectionDataSource` is flattened into that same syntax by `ToConnectionString()`. A user name or
password containing one of the connection-string metacharacters (`;`, `=`, `{`, `}`) is brace-quoted on
the way, with every embedded `}` doubled — `PWD={p;w}` — the quoting ODBC defines for attribute values,
which the driver managers and the SQL Server and PostgreSQL drivers read back, so such credentials reach
the driver intact. (The SQLite ODBC driver takes a braced `Database=` path literally, so keep SQLite file
names free of those characters.) When you assemble a raw `SqlConnectionString`
yourself, run each value through `FormatConnectionStringValue()` instead of splicing it in with
`std::format`; it returns plain values unchanged and quotes only the ones that need it.
`BuildConnectionString()` does this for every value of the map it is given, and `ParseConnectionString()`
reads the quoting back.

In a build with the native SQLite3 driver (`LIGHTWEIGHT_DRIVERS` contains `SQLITE3`),
`SqlConnection::SetDefaultConnectInfo(SqliteConnectInfo { .database = "test.sqlite" })` (or a connection
constructed from a `SqliteConnectInfo`) opens the file through SQLite itself, without ODBC. Such a connection
and every statement on it are used by one thread at a time, destroying a statement included; different
connections may be used on different threads at once. [drivers.md](drivers.md#opening-a-native-connection)
describes the native connect info, in-memory databases, and a build without ODBC, where a default that was never
set is refused.

## Connection encryption

By default Lightweight does not touch the driver's TLS configuration — whatever the ODBC driver, the
DSN, or the connection string already says stays in force. To take explicit control, set the
`encryption` field of `SqlConnectionDataSource`:

```cpp
SqlConnection::SetDefaultDataSource(SqlConnectionDataSource {
    .datasource = "MyServerDSN",
    .username = "user",
    .password = "password",
    .encryption = SqlEncryptionMode::Enabled,
});
```

`SqlEncryptionMode` has three values:

| Value | Meaning |
|-------|---------|
| `DriverDefault` | Do not touch the setting (the default). |
| `Disabled` | Request an unencrypted connection. |
| `Enabled` | Request an encrypted connection. |

This maps onto the Microsoft SQL Server ODBC attribute
[`SQL_COPT_SS_ENCRYPT`](https://learn.microsoft.com/en-us/sql/relational-databases/native-client-odbc-api/sqlsetconnectattr),
which has to be applied to the connection handle *before* connecting. Because the server type is not
yet known at that point, the setting is applied verbatim whenever you opt in — and if the driver
rejects it, the connection **fails** rather than silently falling back to an unencrypted channel.
Leave the field at `DriverDefault` on backends that configure TLS through their own keywords
(PostgreSQL's `sslmode`, for example).

When connecting with a raw `SqlConnectionString` instead, use the driver's own `Encrypt=` keyword —
it is what `SqlConnectionDataSource::ToConnectionString()` emits, and
`SqlConnectionDataSource::FromConnectionString()` reads it back:

```cpp
auto const connectionString = SqlConnectionString {
    .value = "Driver={ODBC Driver 18 for SQL Server};SERVER=db;UID=user;PWD=password;Encrypt=yes"
};
```

## SQLite busy timeout and journal mode

When a connection to a SQLite database is established, Lightweight sets SQLite's busy timeout — how
long a statement waits on a database file locked by another connection before it fails with
`database is locked` — and, if asked, the journal mode. Both come from `SqliteConnectionSettings`:

| Field | Default | Applied as |
|-------|---------|------------|
| `busyTimeout` | `SqliteBusyTimeoutDefault` (60 s) | the driver's `Timeout=<ms>` connection attribute, and `PRAGMA busy_timeout = <ms>` |
| `journalMode` | `SqliteJournalMode::Unchanged` | `PRAGMA journal_mode = <mode>`, unless `Unchanged` |

`SqliteJournalMode` offers `Unchanged`, `Delete`, `Truncate`, `Persist`, `Memory`, `Wal` and `Off`.

The SQLite ODBC driver waits on a locked database through its own busy handler, whose limit is the
`Timeout=` attribute of the connection string (100000 ms when absent), and it keeps that handler whatever
`PRAGMA busy_timeout` says. So Lightweight adds `Timeout=<busyTimeout in ms>` to the connection string it
connects with, unless the connection string names `Timeout` itself, in which case that value is the wait. A
busy timeout of 0 becomes 1 ms, the driver's shortest (it reads 0 as 1000000 ms). The driver is recognised by
its name or library path containing `sqlite` in any case (`SQLite3`, `sqlite3`, `/usr/lib/.../libsqlite3odbc.so`,
`sqlite3odbc.dll`), from the `DRIVER=` key or from the driver manager's entry for the `DSN=`; no extra connect
is made. A driver it does not recognise gets no attribute.
The driver reads the attribute only when connecting, and offers no way to change it afterwards:

- `SetSqliteSettings()` on an open connection applies the `PRAGMA`s at once, but a changed busy timeout governs
  the driver's own waits from the next `Connect()` on; it then returns
  `SqliteSettingsEffect::BusyTimeoutAtNextConnect` instead of `SqliteSettingsEffect::Applied`.
- A connect through `SqlConnectionDataSource` (a DSN with user and password, no connection string) passes no
  attribute: the DSN's own `Timeout` applies. So does a connection made by `SqlConnection::Borrow()`; on both, `SetSqliteSettings()`
  returns `SqliteSettingsEffect::Applied`, since no later connect of theirs passes the attribute either.
- The native SQLite3 driver (`SqliteConnectInfo`) has no connection attribute: its wait is `sqlite3_busy_timeout`,
  which the `PRAGMA busy_timeout` sets, when connecting (60 s by default, as on the ODBC path) and at once on a
  change, so `SetSqliteSettings()` returns `SqliteSettingsEffect::Applied`. A busy timeout of 0 means no wait there.

Set the process-wide default once at start-up. Every connection constructed afterwards takes a copy,
including those Lightweight creates on your behalf (a default-constructed `DataMapper`, the connection
pool, the migration manager):

```cpp
SqlConnection::SetDefaultSqliteSettings(SqliteConnectionSettings {
    .busyTimeout = std::chrono::seconds { 5 },
    .journalMode = SqliteJournalMode::Wal,
});
```

A single connection can be given its own settings at construction, or changed while open — in which
case they are applied immediately:

```cpp
auto connection = SqlConnection { connectionString, SqliteConnectionSettings { .busyTimeout = 500ms } };

if (auto const applied = connection.SetSqliteSettings({ .busyTimeout = 0ms }); !applied)
    std::println("could not apply: {}", applied.error());
```

A connection keeps its settings across a reconnect. If a setting cannot be applied while connecting,
the connect fails. Keep in mind:

- **WAL is a property of the database file.** Once a connection switches a file to WAL, every later
  connection to it uses WAL too, until one switches it back. WAL lets readers and writers proceed
  without blocking each other, but needs a file database on a local file system.
- **SQLite may decline a journal mode without an error.** An in-memory database can only use `MEMORY`
  or `OFF`; asking it for `Wal` leaves it in `MEMORY`. Read `PRAGMA journal_mode` back if you depend
  on the result.
- **The settings are inert on other databases.** No statement is issued for them on SQL Server or
  PostgreSQL, so the same start-up code runs against every backend.

## The two SQLite drivers

A SQLite database can be opened through the SQLite ODBC driver (a `SqlConnectionString` naming it) or, in a
build with the native SQLite3 driver, through `SqliteConnectInfo`. Where the two differ, including the durability
setting `synchronous` and how to change it, is listed in [drivers.md](drivers.md#the-differences).

## Retrying a connect that failed transiently

A database that is restarting, failing over or briefly unreachable makes `SqlConnection::Connect()`
fail. Lightweight can retry such a connect with exponential backoff, using the same `SqlRetrySettings`
as `SqlRetryPolicy`. It is off by default (`maxRetries` is zero), so a failed connect fails at once
unless you opt in.

Only failures that look transient are retried: SQLSTATE class `08` (the connection could not be
established, or was dropped) and the `HYT00` / `HYT01` timeouts. The server type is not known before a
connection exists, so the dialect-agnostic classifier decides. Anything else — rejected credentials, an
unknown driver or data source — fails on the first attempt. Each retry is reported through
`SqlLogger::OnWarning`.

Set the process-wide default once at start-up. Every connection constructed afterwards takes a copy,
including those Lightweight creates on your behalf (a default-constructed `DataMapper`, the connection
pool, the migration manager, backups):

```cpp
SqlConnection::SetDefaultConnectRetrySettings(SqlRetrySettings {
    .maxRetries = 5,
    .initialDelay = std::chrono::milliseconds { 500 },
    .backoffMultiplier = 2.0,
    .maxDelay = std::chrono::seconds { 10 },
    .totalDelayBudget = std::chrono::seconds { 30 },
});
```

A single connection can be configured with `SetConnectRetrySettings()`, which applies to its next
`Connect()`. Its optional second argument injects the `SqlRetrySleeper`, so a test can run the retry
loop without waiting out the delays.

### SQL Server: `ConnectRetryCount` and `ConnectRetryInterval`

Microsoft's ODBC Driver 17 and 18 have their own connection resiliency, configured in the connection
string. It transparently re-establishes an *idle* connection that was broken, which Lightweight's
connect retry does not do:

```
Driver={ODBC Driver 18 for SQL Server};Server=db;Database=app;ConnectRetryCount=3;ConnectRetryInterval=10
```

| Keyword | Accepted values | Meaning |
|---------|-----------------|---------|
| `ConnectRetryCount` | 0–255 | How many times the driver tries to reconnect a broken idle connection; 0 disables it |
| `ConnectRetryInterval` | 1–60 | Seconds between those attempts |

Lightweight passes the connection string to the driver unchanged, so nothing else is needed. Keep in
mind:

- **An out-of-range value fails the connect with SQLSTATE `08001`**, which is a transient SQLSTATE. With
  connect retry enabled, Lightweight would retry that configuration error until its budget is spent.
- **The two mechanisms multiply.** With both enabled, a database that stays down costs up to the
  driver's attempts for each of Lightweight's. Size them together, or rely on one.
- **PostgreSQL and SQLite drivers have no such keywords.** There, Lightweight's connect retry and the
  connection pool's `ValidateOnBorrow` (which replaces a dead pooled connection) are what is available.

## Running on a connection handle another component owns

When another data layer already holds a connected ODBC handle, `SqlConnection::Borrow` runs
Lightweight statements on it, in the same session and therefore inside any transaction the owner has
open:

```cpp
auto connection = SqlConnection::Borrow(otherLayerHandle);
auto stmt = SqlStatement { connection };
(void) stmt.ExecuteDirect("UPDATE \"Orders\" SET \"Shipped\" = 1");
```

A borrowed connection detects the server type like a connected one, but applies no session setting
(string-truncation mode, SQLite settings, post-connected hook); `StringTruncationMode()` reports the
mode the session already has. Closing or destroying it leaves the handle connected, and `Connect()` on
it fails. `HandleOwnership()` tells a borrowed connection (`SqlHandleOwnership::Borrowed`) from one
that owns its handles. The handle must stay valid until the borrowed connection is closed or
destroyed, since both free the statement handles cached on it.

## Raw SQL Queries

To directly make a call to the database use `ExecuteDirect` function, for example

<!-- snippet: usage-raw-select -->
```cpp
auto stmt = SqlStatement {};
auto cursor = stmt.ExecuteDirect(R"(SELECT "a", "b", "c" FROM "That" ORDER BY "That"."b" DESC)");
while (cursor.FetchRow())
{
    auto const a = cursor.GetColumn<int>(1);
    auto const b = cursor.GetColumn<int>(2);
    auto const c = cursor.GetColumn<int>(3);
    std::println("{}|{}|{}", a, b, c);
}
```

A NULL value: `GetColumn<T>(i)` of a non-nullable `T` throws `std::runtime_error` (every built-in type, with or
without block prefetch), `GetNullableColumn<T>(i)` and `GetColumn<std::optional<T>>(i)` return `std::nullopt`, and
`GetColumn(i, &value)` returns `false` and leaves `value` holding its empty value (`std::nullopt`, a NULL
`SqlVariant`, or `T {}`), whatever it held before.

## Transparent block-prefetch (fewer network round-trips)

Classic per-row fetch loops like the one above issue **one `SQLFetch` per row**, i.e. one network
round-trip per row. On TCP-backed drivers (Microsoft SQL Server, PostgreSQL) that latency dominates the
wall-clock time of large result sets.

Lightweight transparently reduces these round-trips: on the first `FetchRow()` of a result set it
inspects the columns and, when eligible, fetches whole **blocks** of rows per `SQLFetchScroll`
round-trip (ODBC row-array binding) and serves your `FetchRow()` / `GetColumn<T>()` calls from that
buffer. The loops above, `SqlRowIterator<T>`, `SqlVariantRowCursor` and the `DataMapper` benefit without
a code change. One exception: the block buffer holds each value as a built-in type, so `GetColumn<T>()` of
a type with a custom `SqlDataBinder` cannot be served from it. Where the type is known before the first
fetch (a bound output column, `ExecuteDirectScalar<T>()`, the members of a `SqlRowIterator<T>` record) the
result set keeps the per-row path; a raw `GetColumn<T>()` of such a type on a block-prefetched result set
throws a `SqlException` — bind that column before the first `FetchRow()`, or disable prefetch (see
[data-binder.md](data-binder.md#custom-types-and-block-prefetch)).

The depth is a connection-level setting (default `Lightweight::PrefetchDepthDefault`, 1000 rows). A
value `<= 1` disables prefetch and restores one `SQLFetch` per row:

```cpp
auto conn = SqlConnection {};
conn.SetDefaultPrefetchDepth(2000); // request up to 2000 rows per SQLFetchScroll round-trip
conn.SetDefaultPrefetchDepth(1);    // disable prefetch for this connection
```

Prefetch engages only for result sets whose columns are **fixed-width numeric, temporal, or `GUID`**
types (integers, floating point, `DATE`, `TIMESTAMP`/`DATETIME`, and native `GUID`/`uniqueidentifier`/
`uuid`) on drivers that support native row-array fetching (Microsoft SQL Server, PostgreSQL, SQLite).
Result sets that contain character/text, `NUMERIC`/`DECIMAL`, `TIME`, binary or LOB columns transparently
keep the per-row path: faithful block reconstruction of those is not achievable uniformly across backends
(e.g. Microsoft SQL Server returns narrow text in the client codepage rather than UTF-8, and SQLite's
dynamic typing reports text/`NUMERIC` columns with an unreliable, unenforced size), so the dedicated
single-row binders handle them. Memory is bounded to a few MB per active cursor (the depth is auto-clamped
to that budget), and prefetch reads ahead up to one block, so a loop that stops early over-reads at most
one block.

### Reading a column as another type under prefetch

On the per-row path, reading a column into a C++ type of another kind (an `INTEGER` column into a
`std::string`, a `TIMESTAMP` column into a `SqlDate`) is the driver's conversion, and where the ODBC rules
define none, its error. The block buffer cannot call the driver, so Lightweight decides per reader:

- **Bound output columns, `ExecuteDirectScalar<T>()` and `SqlRowIterator<T>` members.** The C++ type is
  known before the first fetch.
  When a column's SQL type is one the per-row path would read differently into it — a `std::string` over a
  floating-point, temporal or `GUID` column, a `SqlDate`/`SqlDateTime` over a non-temporal column, a
  `SqlGuid` over a non-`GUID` column, a number over a temporal or `GUID` column, a `SqlDynamicNumeric` over
  a non-integer column — the result set keeps the
  per-row path, so the value (or error) is exactly the driver's. `char` is read through its own binder (the
  column as text) and keeps the per-row path too.
- **Raw `GetColumn<T>()` on a block-prefetched result set.** The type is known only after the block was
  fetched. Lightweight applies the conversions the ODBC rules define: a `TIMESTAMP` read as `SqlDate` keeps
  its date, a `DATE` read as `SqlDateTime` is midnight of that day, a numeric column read as any arithmetic
  type is converted, and any column read as a string is rendered as text — integers exactly as the driver
  renders them, floating-point, temporal and `GUID` values through their `std::formatter` (so a `REAL` 0.1
  reads as `"0.10000000149011612"` where the driver gives `"0.1"`). A `SqlDynamicNumeric` reads an integer
  exactly, with the precision and scale the per-row read gives (asked of the driver once per result set and
  column, not per cell); a floating-point column read as
  `SqlDynamicNumeric` throws `07006`, since its value is the text the driver renders, which differs by driver
  (read through `ExecuteDirectScalar`, such a column keeps the per-row path). Any other pairing (e.g. a `DATE` column
  read as `double`, a `BIGINT` read as `SqlDateTime`) throws a `SqlException` with SQLSTATE `07006`
  ("Restricted data type attribute violation"), the error a driver that follows the ODBC rules raises on
  the per-row path; some drivers convert such a pair or report NULL instead. `GetColumn<char>()` and a type
  with a custom binder throw `HY000` (see [data-binder.md](data-binder.md#custom-types-and-block-prefetch)).

In both cases a number read from the block into an integer type that cannot hold it (a `BIGINT` 5000000000
read as `int`, -1 as a 32-bit or narrower unsigned type, a `DOUBLE` 1e10 as `int`) fails with SQLSTATE `22003`,
as SQL Server's driver fails the per-row read. The SQLite and PostgreSQL drivers wrap or clamp such a value on
the per-row path instead, so there the result depends on the prefetch depth, for values that do not fit. The
check is one compare per cell, made only where the target is narrower than the 64-bit cell: a `uint64_t` takes
the cell's bits, which is how SQLite stores an unsigned 64-bit value from 2^63 up. That makes SQL Server depend on
the depth as well for a negative `BIGINT` read as `uint64_t`: its driver fails the per-row read with `22003`,
while the block hands over the bits.

To get the driver's own conversion for such a read, read the column as its natural type, bind it before
the first `FetchRow()`, or disable prefetch with `SetDefaultPrefetchDepth(1)`.

The native SQLite3 driver (`SqliteConnectInfo`) has no block prefetch: every read is per row, so none of the
rules above apply to it, and reading a column as another type converts the stored value the way that driver
documents per binder.

## Prepared Statements

You can also use prepared statements to execute queries, for example
```cpp

struct Record { int a; int b; int c; };
auto conn = SqlConnection {};
auto stmt = SqlStatement { conn };
stmt.Prepare("SELECT a, b, c FROM That WHERE a = ? OR b = ?");
auto cursor = stmt.Execute(42, 43);

auto record = Record {};
cursor.BindOutputColumns(&record.a, &record.b, &record.c);
while (cursor.FetchRow())
    std::println("{}|{}|{}", record.a, record.b, record.c);
```

## Prepared-statement cache (fewer prepare round-trips)

Preparing a query costs a server-side parse and plan on Microsoft SQL Server and PostgreSQL, paid again
every time the same query text is prepared. Applications built on `DataMapper` or the query builders
re-prepare the same handful of statements constantly, because each call site creates its own short-lived
`SqlStatement`.

Both drivers *defer* that work rather than doing it inside `SQLPrepare`: measured, `Prepare()` on its own
costs about 1.2 µs on either backend and sends nothing. The parse is folded into the **first execute** of
a freshly prepared handle (`sp_prepexec` on the Microsoft driver, a Parse/Describe exchange on psqlODBC),
with a matching deallocate when the handle is freed. Re-executing a handle that is already prepared skips
all of it — which is what makes keeping the handle alive worth anything.

A connection can keep the already-prepared handles alive in a bounded LRU pool, so re-preparing a query
it has seen before skips `SQLPrepare` entirely:

```cpp
auto conn = SqlConnection {};
conn.SetPreparedStatementCacheCapacity(Lightweight::PreparedStatementCacheCapacitySuggested); // 64
```

The cache is **opt-in** (default capacity `Lightweight::PreparedStatementCacheCapacityDefault`, i.e. `0`
= disabled) but, once enabled, **transparent**: every `SqlStatement` on that connection participates, so
`DataMapper`, the `SqlQuery` DSL, and raw `Prepare()` call sites all benefit without a code change. It
can also be requested up-front via `SqlConnectionDataSource::preparedStatementCacheCapacity`.

For pooled applications, configure it on the pool rather than on each acquired connection.
`PoolConfig::preparedStatementCacheCapacity` is applied to every connection the pool creates, so no
call site has to remember to enable it:

```cpp
constexpr auto MyPoolConfig = Lightweight::PoolConfig {
    .initialSize = 4,
    .maxSize = 16,
    .growthStrategy = Lightweight::GrowthStrategy::BoundedOverflow,
    .preparedStatementCacheCapacity = Lightweight::PreparedStatementCacheCapacitySuggested,
};
auto pool = Lightweight::Pool<MyPoolConfig> {};
```

The global pool returned by `GlobalDataMapperPool()` takes the same setting from the CMake option
`LIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY` (default `0`, i.e. disabled), alongside the
existing `LIGHTWEIGHT_POOL_INITIAL_SIZE`, `LIGHTWEIGHT_POOL_MAX_SIZE` and
`LIGHTWEIGHT_POOL_GROWTH_STRATEGY`.

A pooled connection keeps its warmed handles across acquires, since the pool hands back the same live
connection rather than reconnecting it — but only for as long as the pool keeps that connection. Anything
that retires one discards its warmed cache with it: `PoolConfig::maxIdleTimeMs`, `maxLifetimeMs`, a failed
`validateOnBorrow` check, and `GrowthStrategy::BoundedOverflow` above the idle set. See
[connection-pool.md](connection-pool.md). Note that the capacity is **per connection**: the cache is a set
of ODBC statement handles owned by one connection's `SQLHDBC` and can never be shared with another
connection, so each pooled connection warms up separately and a fully warmed pool holds up to
`maxSize * preparedStatementCacheCapacity` prepared statements on the server.

How it works: a handle is *checked out* while a statement uses it and returned to the pool when that
statement is re-prepared or destroyed. Two statements preparing the same text at the same time therefore
each get their own handle. When the pool exceeds its capacity the least recently returned handle is
freed — a bound that matters because several backends cap the number of live prepared statements per
session. Statistics are available for diagnostics:

```cpp
auto const& stats = conn.PreparedStatementCache().Stats();
std::println("prepare hits={} misses={} evictions={} directReuses={}",
             stats.hits, stats.misses, stats.evictions, stats.directReuses);
```

`directReuses` counts prepares a statement served from the handle it was already holding — a repeat of
the query text it last prepared. Those cost no `SQLPrepare` either, but they never consult the pool:
parking the handle only to look that same text straight back up would be pure overhead.

**Schema changes invalidate cached plans.** A pooled handle carries the plan the driver derived from the
schema as it was at preparation time, so DDL must drop it:

```cpp
conn.ClearPreparedStatementCache();
```

Lightweight does this for you where it owns the DDL — `SqlStatement::MigrateDirect()` and the
`MigrationManager` executor clear the cache after applying a script — and disconnecting or reconnecting a
connection clears it as well. Raw DDL you send through `ExecuteDirect()` is your responsibility. A single
statement that must never reuse a plan opts out:

```cpp
auto stmt = SqlStatement { conn };
stmt.SetPreparedStatementCaching(SqlPreparedStatementCaching::Disabled);
```

The cache is active on Microsoft SQL Server, PostgreSQL and SQLite. On any other backend
`SqlConnection::SupportsPreparedStatementReuse()` is false and the requested capacity stays inactive, so
the same setup code is safe to run everywhere.

### What it is worth, measured

`src/benchmark/prepared_statement_cache.cpp` (target `LightweightPreparedStatementCacheBenchmark`) runs
each workload below with the cache off and on, alternating the two settings so a busy database host does
not favour either, and reports the fastest of eleven repetitions:

```sh
cmake --preset clang-release -D LIGHTWEIGHT_BUILD_BENCHMARK=ON
cmake --build --preset clang-release --target LightweightPreparedStatementCacheBenchmark
./out/build/clang-release/src/benchmark/LightweightPreparedStatementCacheBenchmark 1000 "<connection string>" 11
```

Speed-up with the cache enabled, 1000 iterations, Docker-local servers (so these are *lower* bounds — the
saving is a round-trip, and a real network is slower than a loopback one):

| workload | SQLite 3 | PostgreSQL 16.4 | MS SQL Server 2022 |
|---|---|---|---|
| fresh `SqlStatement` per call, prepare + execute + fetch | 1.4x | **4.2x** | **1.7x** |
| fresh `SqlStatement` per call, prepare only | 4.1x | 1.2x | 1.1x |
| one statement, 4 query texts interleaved | 1.3x | **4.0x** | 1.0x |
| `DataMapper::Query<>().Where().All()` | 1.1x | **3.8x** | **1.3x** |
| `DataMapper::Create()` | 0.9x | **1.9x** | **1.3x** |
| `DataMapper::QuerySingle()` by primary key | 1.0x | 1.0x | 1.0x |

Reading the table:

- **The gain is concentrated in the shape the high-level API produces**: a short-lived `SqlStatement` per
  call site re-preparing a query text the connection has already seen. That is what `DataMapper`'s query
  builders and every `SqlQuery` DSL call site do.
- **PostgreSQL benefits most.** psqlODBC prepares server-side, so a re-prepare is a real round-trip.
- **`QuerySingle()` gains nothing** — it prepares through the mapper's own long-lived statement, which
  already reuses its handle for a repeat of the same text whether or not the cache is enabled.
- **`DataMapper::Create()` on SQLite is ~8% slower.** Its last-insert-id query goes through
  `ExecuteDirect()`, which parks the prepared handle and allocates a fresh one; on an in-process engine
  that costs more than the `SQLPrepare` it saves. Enable the cache for network-backed engines.

#### Under a connection pool

A prepared handle belongs to one connection's `SQLHDBC` and can never be shared with another, so every
connection a pool hands out warms up on its own. The same benchmark measures that directly: worker
threads acquire a `DataMapper` from a `Pool`, run three distinct query shapes through it
(`QuerySingle()`, a `Query<>().Where().All()` and a `Count()`) and hand it back.

Speed-up with `PoolConfig::preparedStatementCacheCapacity` set, 500 operations (1500 queries), and the
`SQLPrepare` calls the whole pool issued — on the first pass over the workload (cold) and on a later one
(warm):

| pool shape | SQLite | PostgreSQL | MS SQL Server | `SQLPrepare` cold → warm |
|---|---|---|---|---|
| 1 connection, 1 worker | 1.14x | **2.79x** | **1.35x** | 3 → 0 |
| 1 connection, 4 workers (contended) | 1.17x | **2.71x** | **1.22x** | 3 → 0 |
| 4 connections, 4 workers | 1.13x | **2.53x** | **1.35x** | 12 → 0 |
| 2 idle connections, 8 workers (`BoundedOverflow`) | 1.01x | 1.41x | 1.13x | ~30 → ~24 |

Taken with `validateOnBorrow` at its default (`Yes`), so each acquire from the idle set also pays an
`IsAlive()` check — the configuration a pool has unless it opts out.

- **The warm-up is exactly `connections × distinct query texts`** — three texts over four connections is
  twelve `SQLPrepare` calls, not three. That is the price of the cache being per connection, and it is
  the whole of it: it is paid once, and a pool that keeps its connections converges to **zero**
  `SQLPrepare` no matter how many connections it holds.
- **Pool size does not dilute the steady-state win.** One connection and four reach much the same
  speed-up; adding connections adds warm-up, not per-query cost.
- **Short-lived work does dilute it.** With only 6 operations per connection the cold-pass speed-up on
  PostgreSQL falls from 2.35x to 1.69x, because the twelve prepares are still being paid off. Size the
  cache for a pool whose connections live across many requests.
- **`GrowthStrategy::BoundedOverflow` past the idle set never converges.** A connection created on
  overflow is destroyed when returned, and its warmed cache with it — the warm column above still shows
  ~24 `SQLPrepare` calls after many passes. The win drops from 2.5x to 1.4x on PostgreSQL and vanishes on
  SQLite. If the pool overflows, raising `maxSize` to cover the real concurrency is worth more than
  any cache capacity: in the same measurement the overflow shape spent most of its time *connecting*.
- **The pooled figures are lower than the single-connection ones** (2.5x rather than 3.8x on PostgreSQL)
  because the mix includes `QuerySingle()`, which gains nothing anywhere.

#### As network latency grows

Everything above is loopback Docker, which is the *least* favourable setting for the cache: what it
removes is network round-trips, and on loopback a round-trip is nearly free. `latency_proxy.py`, next to
the benchmark, puts the server behind a simulated WAN link so the same workload can be measured at a
realistic round-trip time:

```sh
python3 src/benchmark/latency_proxy.py --listen 15432 --target 127.0.0.1:5432 --delay-ms 25 &  # 50 ms RTT
./LightweightPreparedStatementCacheBenchmark 10 "Driver={PostgreSQL Unicode};...;Port=15432;..." 3 single 20
```

Time for **one** `DataMapper::Query<>().Where().All()` call, cache off versus on:

| round-trip time | PostgreSQL off | on | speedup | MS SQL Server off | on | speedup |
|---|---|---|---|---|---|---|
| 0 ms (loopback) | 0.14 ms | 0.04 ms | 3.8x | 0.16 ms | 0.12 ms | 1.3x |
| 5 ms | 25.3 ms | 7.6 ms | 3.3x | 12.8 ms | 6.5 ms | 2.0x |
| 10 ms | 41.4 ms | 12.4 ms | 3.3x | 20.9 ms | 10.5 ms | 2.0x |
| 25 ms | 113.5 ms | 34.1 ms | 3.3x | 57.1 ms | 28.6 ms | 2.0x |
| **50 ms** | **201.8 ms** | **60.5 ms** | **3.3x** | **101.8 ms** | **51.0 ms** | **2.0x** |

The ratio is flat, so the cost is purely round-trips and the table can be read as a count of them.
Dividing each column by the round-trip time gives what a query actually costs on the wire:

| | PostgreSQL | MS SQL Server |
|---|---|---|
| query-builder read, no cache | **≈4.0 round-trips** | **≈2.0 round-trips** |
| query-builder read, cached | ≈1.2 round-trips | ≈1.0 round-trip |
| saved per query | **≈2.8 round-trips** | **exactly 1 round-trip** |
| `QuerySingle()`, either way | 1.0 round-trip | 1.0 round-trip |
| `Prepare()` with no execute | **0** | **0** |

Three things fall out of this:

- **One round-trip is the floor**, and `QuerySingle()` already sits on it — measured at 1.01 round-trips
  at a 50 ms link with the cache on *or* off. That is why it never gains anything.
- **`Prepare()` costs no round-trip at all**, at any latency: 1000 prepares with no execute stay at
  ~1.2 µs each even behind a 50 ms link. The parse travels with the first execute, never with
  `SQLPrepare`.
- **The two backends save different things.** psqlODBC spends about three extra round-trips per freshly
  prepared statement (Parse/Describe plus the deallocate when the handle goes away); the Microsoft driver
  folds the prepare into `sp_prepexec` and so spends exactly one extra — the `sp_unprepare` that follows
  a short-lived handle. That single round-trip is the whole of the MS SQL Server win, which is also why
  reusing *one* statement across several query texts gains nothing there (1.10x): no handle is torn down,
  so there is no round-trip to save.

For a service talking to a database across an availability zone (~1–2 ms) or a region (~25–50 ms), the
cache is worth far more than the loopback numbers suggest: at 50 ms it takes a PostgreSQL query-builder
read from 202 ms to 61 ms.


## Query timeouts

`SqlStatement::SetQueryTimeout` bounds how long each later execution of one statement may run. It takes whole
seconds, and `0s` lifts the bound:

```cpp
auto stmt = SqlStatement { connection };
stmt.SetQueryTimeout(std::chrono::seconds { 5 });
try
{
    auto cursor = stmt.ExecuteDirect("SELECT ...");
}
catch (SqlException const& error)
{
    if (!IsQueryTimeoutError(error.info()))
        throw;
    // The query was cancelled; the statement and the connection can be used again.
}
```

The timeout belongs to the statement: `Prepare()` and `ExecuteDirect()` keep it, also when the
[prepared-statement cache](#prepared-statement-cache-fewer-prepare-round-trips) gives the statement another
handle, and a statement that takes over its pooled handle does not inherit it. Neither `DataMapper` nor a lazily
loaded relation uses it, and it does not bound a sequence of statements.

What the driver does with it was measured on ODBC Driver 18 for SQL Server, psqlODBC and the SQLite ODBC driver:

| | MS SQL Server | PostgreSQL | SQLite |
|---|---|---|---|
| Enforced | yes | yes | **no**: accepted without a warning, and the query runs to completion |
| `QueryTimeout()` after setting 5 s | 5 s | 5 s | 0 s |
| SQLSTATE of the failure | `HYT00` | `57014` | |
| The enclosing transaction after a timeout | stays open | stays open | |
| `SqlRetryPolicy` retries the failure | **yes** | no | |

- Read `QueryTimeout()` back to learn whether the driver honours the timeout. Do not rely on it to stop a query
  on SQLite.
- Under `SqlRetryPolicy` on SQL Server, `HYT00` counts as transient, so a statement can run for
  `(maxRetries + 1) * timeout` plus the delays between attempts. Keep the timeout out of a retried operation, or
  pass the policy a `SqlRetryClassifier` that refuses `IsQueryTimeoutError`.
- `57014` also reports an explicit cancel, so `IsQueryTimeoutError` cannot tell the two apart on PostgreSQL.
- PostgreSQL keeps the transaction open because psqlODBC wraps statements in a savepoint by default; a connection
  string that sets `Protocol=7.4-0` turns that off, and then the failure aborts the transaction. `SqlTransaction::TryCommit()`
  returns `false` for such a transaction, and `Commit()` throws, because PostgreSQL answers the commit by rolling back.

## SQL Query Builder

Or construct statement using `SqlQueryBuilder`

<!-- snippet: usage-query-builder-select -->
```cpp
auto stmt = SqlStatement {};
auto const sqlQuery = stmt.Query("That")
                          .Select()
                          .Fields("a", "b")
                          .Field("c")
                          .OrderBy(SqlQualifiedTableColumnName { .tableName = "That", .columnName = "b" },
                                   SqlResultOrdering::DESCENDING)
                          .All();
stmt.Prepare(sqlQuery);
auto cursor = stmt.Execute();
while (cursor.FetchRow())
{
    auto const a = cursor.GetColumn<int>(1);
    auto const b = cursor.GetColumn<int>(2);
    auto const c = cursor.GetColumn<int>(3);
    std::println("{}|{}|{}", a, b, c);
}
```

For more info see `SqlQuery` and `SqlQueryFormatter` documentation

## High level Data Mapping

The `DataMapper` provides a higher-level abstraction for interacting with databases. It simplifies operations by automatically creating tables based on the specified type and enabling data retrieval through straightforward method calls.
For more info see `DataMapper` documentation
```cpp
// Define a person structure, mapping to a table
// The field members are mapped to the columns in the table,
// and the Field<> template parameter specifies the type of the column.
// Field<> is also used to track what fields are modified and need to be updated.
struct Person
{
    Field<SqlGuid, PrimaryKey::AutoAssign> id {};
    Field<SqlAnsiString<25>> name;          // NOT NULL without a default: required
    Field<bool> is_active { true };         // NOT NULL with a default
    Field<std::optional<int>> age {};       // nullable
};

void CRUD(DataMapper& dm)
{
    // Creates the table if it does not exist
    dm.CreateTable<Person>();

    // Create a new person
    auto person = Person { .name = "John Doe" };
    dm.Create(person);

    // Update the person
    person.age = 25;
    dm.Update(person);

    // Query the person
    if (auto const po = dm.QuerySingle<Person>(person.id); po)
        std::println("Person: {} ({})", po->name, DataMapper::Inspect(*po));

    // Query all persons
    auto const persons = dm.Query<Person>(); 

    // Iterate over all persons
    for (auto const& person: SqlRowIterator<Person>(dm.Connection()))
        std::println("|{}|{}|", person.name, person.age);

    // Iterate over a subset of the persons
    for (auto const& person: SqlRowIterator<Person>(dm.Connection(),
                                                    [](auto& query) { return query.Where("age", ">=", 18); }))
        std::println("|{}|{}|", person.name, person.age);

    // Delete the person
    dm.Delete(person);
}
```

### Required fields

A column that is `NOT NULL`, is not a primary key and is not a timestamp the mapper maintains is
**required**: the record cannot be created without a value for it. Leaving it out is a compile error
rather than a row that silently holds `''` or `0`:

```cpp
auto person = Person { .name = "John Doe" };   // OK
auto nobody = Person {};                       // error: `name` has no default constructor
Person someone;                                // error, for the same reason
```

A member is required when it is a `Field<T>` whose `T` is not a `std::optional`, or a `BelongsTo<>`
that is not `SqlNullable::Null`, and it is neither a primary key nor marked with a `FieldTimestamp`.
`Field<T>::IsRequired` and
`BelongsTo<...>::IsRequired` tell which it is.

| Member declaration | Required | Why |
|---|---|---|
| `Field<SqlAnsiString<25>> name;` | yes | `NOT NULL`, no default |
| `Field<bool> is_active { true };` | no | the default member initializer supplies the value |
| `Field<std::optional<int>> age {};` | no | nullable |
| `Field<SqlGuid, PrimaryKey::AutoAssign> id {};` | no | primary keys are assigned by the mapper, the database or - for `PrimaryKey::Manual` - explicitly |
| `Field<SqlDateTime, FieldTimestamp::CreatedAt> createdAt {};` | no | the mapper fills an unset timestamp |
| `BelongsTo<&User::id> user;` | yes | `NOT NULL` foreign key; initialize it from the record or its key: `.user = user` |
| `BelongsTo<&User::id, std::nullopt, SqlNullable::Null> user {};` | no | nullable foreign key |

Write a required member without an initializer (`Field<int> count;`): `Field<int> count {};` asks
for the very default constructor that does not exist. Give the members that may be left out an
empty initializer (`id {}`, `age {}`, `emails {}`), so that omitting them from a designated
initializer does not trip `-Wmissing-designated-field-initializers`.

A database-side `DEFAULT` does not make a column optional, because the data mapper always sends
every column of the record: mirror the default as a default member initializer if callers should be
able to leave the member out.

Reading is unaffected: `Query`, `QuerySingle`, `SqlRowIterator` and the relation loaders build
records on their own. Only code that creates a record has to name its required members. Where a
record with required members is read with only some of its columns selected, the members that were
not selected are value-initialized.

> **Migrating existing code.** `Person p; p.name = "John";` and `auto p = Person {};` stop
> compiling for a record with a required member - create the record with its required members
> instead, `Person { .name = "John" }`. A member that should keep working without a value needs a
> default member initializer (`Field<int> count { 0 };`) or a nullable type. Records generated by
> `ddl2cpp` follow the same rule: every `NOT NULL` column that is not a primary key is required,
> and every other member is generated with `{}`. Regenerate the models to pick that up.

### Batched insert and update

To insert or update many records efficiently, use `CreateAll` and `UpdateAll`. They prepare a single
statement once and submit the whole batch, preferring native ODBC row-wise array binding (one
`SQLExecute`, zero-copy) when every column is a fixed-width type — primitives, `SqlDate`/`SqlTime`/
`SqlDateTime`, `SqlNumeric`, inline fixed-capacity strings (`SqlAnsiString`/`SqlFixedString`), or
`std::optional` of a fixed non-numeric type (including nullable fixed-capacity strings) — and the driver
supports parameter arrays. Records with variable-length columns (e.g. `std::string`) or a single-character
`char` column (which ODBC binds as text, needing a per-row length) transparently fall back to a prepare-once + per-row execute, which is still far cheaper than calling `Create`/`CreateExplicit`
in a loop (those re-prepare per row).

```cpp
void BulkInsert(DataMapper& dm, std::vector<Person> const& people)
{
    dm.CreateTable<Person>();

    // Inserts all records with a single prepared statement (native batch when possible).
    dm.CreateAll(people); // accepts any contiguous range: std::vector, std::array, std::span, C array

    // UpdateAll writes all storable non-primary-key columns, matched on the primary key.
    dm.UpdateAll(people);
}
```

> Note: `CreateAll`/`UpdateAll` do not write primary keys, relations, or modified-state back onto the
> records (treat them as write-only inputs), and `UpdateAll` writes a uniform set of columns for every
> row rather than only the per-record modified ones. The range must be contiguous.

### Changing a primary key

`Update` writes a primary key that was changed, too. A key field remembers the value it was loaded with, and `Update`
finds the row by that value:

```cpp
auto country = dm.QuerySingle<Country>("DE").value();
country.code = "AT";
dm.Update(country); // UPDATE ... SET "code" = 'AT' WHERE "code" = 'DE'
```

When no row has the key, `Update` changes nothing and logs a warning.

### Automatic `created_at` / `updated_at` timestamps

Mark a `SqlDateTime` (or `std::optional<SqlDateTime>`) field with `FieldTimestamp::CreatedAt` or
`FieldTimestamp::UpdatedAt` and the `DataMapper` maintains it for you. The marker goes in either of
`Field`'s two option slots, so it combines with a column-name override:

```cpp
struct Article
{
    Field<SqlGuid, PrimaryKey::AutoAssign> id {};
    Field<SqlAnsiString<80>> title;
    Field<SqlDateTime, FieldTimestamp::CreatedAt, SqlRealName { "created_at" }> createdAt {};
    Field<SqlDateTime, FieldTimestamp::UpdatedAt, SqlRealName { "updated_at" }> updatedAt {};
};

void Publish(DataMapper& dm)
{
    auto article = Article { .title = "Hello" };
    dm.Create(article);   // createdAt == updatedAt == now, written back into `article`

    article.title = "Hello, world";
    dm.Update(article);   // updatedAt = now; createdAt untouched

    dm.Update(article);   // nothing modified: still a no-op, updatedAt does not move
}
```

The rules:

| Operation | `CreatedAt` | `UpdatedAt` |
|-----------|-------------|-------------|
| `Create` / `CreateAsync` | set to now if unset; written back | set to now if unset; written back |
| `CreateExplicit` / `CreateAll` | now is inserted if unset; the record is not changed | same |
| `CreateCopyOf` | now (the copy is a new row) | now |
| `Update` / `UpdateAsync` | never touched | set to now when any other column is written, unless you assigned it in this change; written back |
| `UpdateAll` | written as stored in the record | now, for every row; the records are not changed |

A timestamp is *unset* when an optional one holds no value, or when a plain `SqlDateTime` is
default-constructed (it has no date). A value you set yourself is never overwritten, which lets you
import historical rows with their original timestamps.

"Now" comes from the client, not the database server, and is read once per operation, so `createdAt` and
`updatedAt` are identical after `Create`, and every row of one `CreateAll` gets the same value. By default
it is the system clock in UTC. Inject another clock, e.g. a fixed one in tests, with
`dm.SetTimestampClock([] { return SqlDateTime { … }; })`; an empty function restores the default.
Mappers borrowed from a `Pool` start with the default clock: one you set on a borrowed mapper is put back to the
default when it goes back to the pool.

> Note: `CreateAll`/`UpdateAll` on a record type with timestamp fields copy the batch to carry the
> generated values, so such a record type must be copy-constructible. The copy still goes through the
> native batch path.

### Eager loading of relations (`With<>()`)

Accessing a relation on a query result loads it on demand — one query per record. Over a result set of
N records that is the N+1 problem: reading `album.tracks` for 1000 albums issues 1001 queries.
`With<&Record::relation>()` instead resolves the relation for the whole result set once it has been
materialized, using `WHERE <key> IN (...)`:

```cpp
// Two queries in total, whatever the number of albums: one for the albums, one for all their tracks.
auto albums = dm.Query<Album>()
                .With<&Album::tracks>()    // HasMany
                .With<&Album::artist>()    // BelongsTo
                .All();

for (auto& album: albums)
    for (auto const& track: album.tracks)  // already loaded, no query
        std::println("{} - {}", album.title, track->title);
```

- Supported for `BelongsTo` and `HasMany`. `HasOneThrough`, `HasManyThrough` and `CompositeForeignKey`
  still load on demand; naming one of them in `With<>()` is a compile error rather than a silent
  fallback.
- Naming several relations forms a **path**, which is what a nested relation needs — see below.
- Calls chain, one per relation to load. It applies to `All()`, `First()`, `First(n)` and `Range()`.
- The `IN` predicate is chunked (see `SqlQueryFormatter::MaxInPredicateValues`, 1000 by default), so a
  large batch costs one query per chunk — a constant number of queries per relation, never one per
  record.
- A `BelongsTo` whose foreign key is `NULL`, and an owner with no children, are handled without an
  extra query: the childless owner's relation is marked loaded-and-empty rather than left to query for
  a result already known.
- Relations that were *not* named keep their on-demand behaviour. Combining `With<>()` with
  `DataMapperOptions { .loadRelations = false }` therefore turns any unrequested relation access into a
  `RelationError::NotConfigured` instead of a silent query — useful to prove a code path issues no N+1.

#### Nested relations

Eager-loading one level is not enough for a chain. Every record holds its *own copy* of its
`BelongsTo` target, so reaching a relation of that copy runs the copy's own lazy loader — the N+1
simply moves one level down. Name the whole path instead:

```cpp
auto tracks = dm.Query<Track>()
                .With<&Track::album>()                   // 1 query for all albums
                .With<&Track::album, &Album::artist>()   // 1 query for all those albums' artists
                .All();

for (auto& track: tracks)
    std::println("{} - {}", track.album->title, track.album->artist->name);   // no queries here
```

Three queries in total, for any number of tracks. Each level is resolved for every record reached by
the level above it, at once. A path may also run through the "many" side
(`.With<&Album::tracks, &Track::genre>()`): the middle level fans out, and the level below it is
still one query rather than one per child.

Already-loaded relations are skipped, so overlapping paths (`.With<&A::b>()` next to
`.With<&A::b, &B::c>()`) do not fetch `b` twice.

#### Loading everything reachable

When a whole object graph is wanted rather than named paths, set a depth on the query instead:

```cpp
// Tracks, their albums and categories, and those albums' artists - a constant number of queries.
auto tracks = dm.Query<Track, DataMapperOptions { .eagerLoadDepth = 2 }>().All();
```

`eagerLoadDepth` batch-loads *every* `BelongsTo` and `HasMany` reachable within that many levels.
Prefer `With<>()` when only part of the graph is needed: the depth walk fetches more rows, and
instantiates the loader for the whole reachable relation graph, which costs compile time. The depth
is what bounds both — and what lets a cyclic graph (a self-referencing record, or `A → B → A`)
terminate, since the recursion is cut at a compile-time constant.

Measured on 1000 owners with 10 children each, comparing the on-demand path with `With<>()`:

| relation | queries before | queries after | SQLite3 | PostgreSQL | MS SQL Server |
|---|---:|---:|---:|---:|---:|
| `HasMany` | 1001 | 2 | 8.7x | 45x | 45x |
| `BelongsTo` | 10001 | 2 | 37x | 464x | 407x |

#### Accessing relations without exceptions

The relation accessors report an unavailable relation as a value, not an exception. They return
`RelationResult<T>`, which is `std::expected<T, RelationError>`:

| Accessor | Returns |
|---|---|
| `BelongsTo::Record()`, `CompositeForeignKey::Record()`, `HasOneThrough::Record()` | `RelationResult<std::reference_wrapper<Record>>` |
| `HasMany::All()`, `HasManyThrough::All()` | `RelationResult<std::reference_wrapper<List>>` |
| `HasMany::Count()`, `HasManyThrough::Count()` | `RelationResult<std::size_t>` |
| `HasMany::IsEmpty()`, `HasManyThrough::IsEmpty()` | `RelationResult<bool>` |
| `HasMany::Each()`, `HasManyThrough::Each()`, `HasManyThrough::Reload()` | `RelationResult<void>` |

`RelationError` says why the relation is unavailable:

- `NotConfigured` - no loader is installed: the record was built by hand, or read with
  `DataMapperOptions { .loadRelations = false }`.
- `NotFound` - there is nothing to load: the foreign key is NULL, or the referenced row does not exist.
- `Outdated` - the default connect info changed since the record was read (see below). The
  relation is marked outdated without a query being attempted.
- `QueryFailed` - the load query failed; the driver's diagnostic goes to `SqlLogger`. It is the only
  error not remembered: the next access retries. The others stick until the relation is re-pointed,
  emplaced, unloaded or reloaded.

```cpp
if (auto const owner = item.owner.Record())
    std::println("owner: {}", owner->get().name.Value());
else if (owner.error() == RelationError::NotFound)
    std::println("no owner");
```

The shortcuts that cannot return a value - `operator->`, `operator*`, `begin()`/`end()` (range-for),
`At()` and `operator[]` - throw `SqlRequireLoadedError` instead; its `Error()` names the
`RelationError`. Use them where the relation is known to be available.

> **Note:** `IsEmpty()` returns a `RelationResult<bool>`, so `if (rel.IsEmpty())` tests whether the call
> *succeeded*, not whether the relation is empty. Compare explicitly: `rel.IsEmpty() == true`, or
> `rel.IsEmpty().value_or(false)`.

#### Where an on-demand load runs

A relation that was not eager-loaded runs its query when first touched. That query does not run on the
mapper the record was read through - a record may outlive it, and a pooled mapper goes back to the pool
long before the record dies. Instead, each load borrows a mapper of its own for the duration of that one
query, from the place the record came from:

- a record read through a pooled mapper borrows from **that pool**, so the load counts against the
  pool's capacity and uses its per-connection settings;
- a record read through a plain `DataMapper` connected from the default connect info
  (`SqlConnection::DefaultConnectInfo()`) borrows from `GlobalDataMapperPool()`;
- a record read through a `DataMapper` connected from any other connect info - another connection
  string, another ODBC data source, another SQLite database - reconnects from **that** connect info, so
  a record from a second database resolves its relations in that database;
- a record read from a private in-memory SQLite database (`":memory:"`, an empty name, or a `file:` URI opened
  with `SqliteOpenFlags::Uri` that has `mode=memory` or the path `:memory:` and no `cache=shared`, or that has an
  empty path) cannot load: every other connection would open a new, empty database. Such a load reports
  `RelationError::QueryFailed` at once, connects nowhere, and says why through `SqlLogger`. Open the database as
  `file::memory:?cache=shared` with `SqliteOpenFlags::Uri` to share it between connections, or load the relations
  eagerly with `With<>()` or `LoadRelations()`.

No two loads share a statement or a connection, so a relation touched from inside `HasMany::Each()` -
which keeps its cursor open while calling back - works on every backend, including SQL Server without
MARS. A load never waits for a pooled connection either: when a `BoundedWait` pool is at capacity
(typically because the caller still holds the mapper the record was read through), the load runs on a
one-off connection instead.

Because the load runs on a connection of its own, it does **not** see rows the caller has written in an
uncommitted transaction, and on SQL Server it can block on that transaction's locks. Load the relations
inside the transaction on the caller's own mapper instead - with `With<>()` or `LoadRelations()`.

Records read through a pool or through a mapper on the default connect info belong to the database
the default pointed at when they were read. After `SqlConnection::SetDefaultConnectInfo()` (or
`SetDefaultConnectionString()`) switches databases, a relation of such a record that is not loaded yet is marked `RelationError::Outdated` - no
query is attempted - instead of being resolved in the new database. Load what you need before switching,
or re-read the records afterwards. Once marked outdated, a relation stays so, even if the default is
switched back. Records read through a mapper with a connect info of its own are not affected: they
do not follow the default.

## Simple row retrieval via structs

When only read access is needed, you can use a simple `struct` to represent the row,
and also do not need to wrap the fields into `Field<>` template.
The `struct` must have fields that match the columns in the query. The fields can be of any type that can be converted from the column type. The struct can have more fields than the columns in the query, but the fields that match the columns must be in the same order as the columns in the query.

```cpp
struct SimpleStruct
{
    uint64_t pkFromA;
    uint64_t pkFromB;
    SqlAnsiString<30> c1FromA;
    SqlAnsiString<30> c2FromA;
    SqlAnsiString<30> c1FromB;
    SqlAnsiString<30> c2FromB;
};

void SimpleStructExample(DataMapper& dm)
{
    auto const records = dm.Query<SimpleStruct>(
        "SELECT A.pk, B.pk, A.c1, A.c2, B.c1, B.c2 FROM A LEFT JOIN B ON A.pk = B.pk");

    for (auto const& obj: records)
        std::println("{}", DataMapper::Inspect(obj));
}
```

## Streaming a table with `SqlRowIterator`

`SqlRowIterator<T>` streams a table row by row, materializing one record at a time instead of
loading the whole result set into a `std::vector` as `DataMapper::Query<T>()` does. That makes it
the tool of choice for tables too large to hold in memory.

```cpp
for (auto const& person: SqlRowIterator<Person>(dm.Connection()))
    std::println("{}", DataMapper::Inspect(person));
```

Pass a callable as second argument to iterate over a **subset** of the rows. It receives the
underlying `SqlSelectQueryBuilder` with the projection for `T` already applied, so the full
`Where` / `OrWhere` / `OrderBy` / `Limit` surface of the [query builder](sqlquery.md) is available.
Whatever the callable returns is ignored, so the builder's chaining methods can be returned
directly:

```cpp
for (auto const& person: SqlRowIterator<Person>(dm.Connection(), [](auto& query) {
         return query.Where("age", ">=", 18).OrWhere([](auto& query) {
             return query.Where("age", 10).Where("name", "John");
         });
     }))
    std::println("{}", DataMapper::Inspect(person));
```

Both plain column names and `FieldNameOf<Member(Person::age)>` work as column arguments; the latter
keeps the condition in sync when a field is renamed.
