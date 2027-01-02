# Database drivers

Lightweight reaches a database through a *driver*, chosen when the library is built. There are two:

- **ODBC** (the default). It talks to every supported database through an ODBC driver: SQL Server, PostgreSQL,
  and SQLite through the SQLite ODBC driver.
- **SQLite3** (the native SQLite3 driver). It links the SQLite library and opens SQLite databases without ODBC.

A build has one of them or both. The rest of the library does not change with the driver: `SqlConnection`,
`SqlStatement`, `DataMapper`, the query builder and the migrations are the same types in every build, and the
connect info a connection is opened from decides which driver it uses. This page covers how to select the drivers,
how to open a native connection, how both drivers share one process, and where the two SQLite paths behave
differently.

## Selecting drivers at build time

The CMake cache variable `LIGHTWEIGHT_DRIVERS` lists the drivers to build. Its values are case-sensitive:

| `LIGHTWEIGHT_DRIVERS` | Drivers in the build |
|-----------------------|----------------------|
| `ODBC` (the default) | ODBC only |
| `ODBC;SQLITE3` | both |
| `SQLITE3` | the native SQLite3 driver only |

Every enabled driver adds the compile definition `LIGHTWEIGHT_DRIVER_<NAME>=1` (`LIGHTWEIGHT_DRIVER_ODBC`,
`LIGHTWEIGHT_DRIVER_SQLITE3`) to the `Lightweight` target as a `PUBLIC` definition, so code that links the target
sees the same definitions as the library. An unknown name, or an empty list, fails the configure step.

The presets that select the drivers:

| Driver set | Presets |
|------------|---------|
| `ODBC` | every preset without a suffix (`clang-debug`, `gcc-release`, `clangcl-release`, `cl-debug`, ...) |
| `ODBC;SQLITE3` | `clangcl-release-dual`, `cl-debug-dual`, `gcc-release-dual`, `clang-debug-dual`, `clang-asan-ubsan-dual`, `clang-tsan-dual` |
| `SQLITE3` | `clangcl-release-sqlite3`, `gcc-release-sqlite3`, `clang-debug-sqlite3` |

### What a build without ODBC leaves out

The tools, the backup engine and the profiles library connect through ODBC only. A build whose
`LIGHTWEIGHT_DRIVERS` has no `ODBC` skips them and prints one `message(STATUS ...)` that says so; the options that
would build them (`LIGHTWEIGHT_BUILD_TOOLS` and the like) keep their values. Not built:

- the tools `dbtool`, `ddl2cpp`, `large-db-generator` and `dbtool-gui`;
- the profiles library `Lightweight::Profiles`;
- the `SqlBackup` engine and the libzip wrapper `Zip/` (libzip and nlohmann_json are not resolved either);
- the `chinook` example;
- the tests of all of these.

Not installed: `Driver/Odbc/`, `Zip/`, `SqlBackup.hpp`, `SqlBackup/` except `SqlBackup/Sha256.hpp` (migrations use
it), and `DataBinder/SqlRawColumn.hpp`.

The public API shrinks the same way. The ODBC connect infos `SqlConnectionString` and `SqlConnectionDataSource`,
and the functions that parse, build and format connection strings, exist only with ODBC. Without ODBC,
`SqlConnectInfo` holds `SqliteConnectInfo` alone.

### vcpkg

On Windows the SQLite library comes from vcpkg's manifest feature `sqlite3-driver`. The Windows `-dual` and
`-sqlite3` presets (`clangcl-release-dual`, `cl-debug-dual`, `clangcl-release-sqlite3`) set
`VCPKG_MANIFEST_FEATURES=sqlite3-driver`; a configure of your own adds the same. A SQLite3-only
configure through vcpkg still installs libzip, although nothing links it.

### How SQLite is found

`cmake/LightweightSqlite3.cmake` resolves SQLite only when `LIGHTWEIGHT_DRIVERS` contains `SQLITE3`:

1. `find_package(SQLite3 3.37.0)`: a system package, or vcpkg's.
2. Failing that, CPM downloads the SQLite 3.50.4 amalgamation and builds it as a static, position-independent
   library with hidden symbol visibility. Its `sqlite3_*` symbols are therefore not exported from a shared
   Lightweight, and cannot clash with the SQLite an ODBC SQLite driver loads into the same process.

SQLite 3.37.0 is the oldest version the driver accepts: `find_package` asks for it, and the driver does not compile
against an older `sqlite3.h`. For a package it finds, configure also links a test program that calls
`sqlite3_column_decltype`, `sqlite3_column_text16`, `sqlite3_column_bytes16`, `sqlite3_bind_text64` and
`sqlite3_expanded_sql`. A SQLite built with `SQLITE_OMIT_DECLTYPE`, `SQLITE_OMIT_UTF16` or `SQLITE_OMIT_TRACE` lacks
one of them, and configure fails with a message that names them. To use the downloaded SQLite instead, configure with
`-DCMAKE_DISABLE_FIND_PACKAGE_SQLite3=ON`.

The driver refuses to connect when the SQLite library was built single-threaded (`SQLITE_THREADSAFE=0`).

## Opening a native connection

A `SqliteConnectInfo` names the database a connection opens through the native driver:

| Field | Meaning |
|-------|---------|
| `database` | a file path in UTF-8, `":memory:"`, or a `file:` URI together with `SqliteOpenFlags::Uri` |
| `flags` | how the database is opened: `ReadOnly`, `ReadWrite`, `Create`, `Uri`; default `ReadWrite` and `Create` |
| `settings` | a `SqliteConnectionSettings` (busy timeout, journal mode) that replaces the connection's own when set |

A name that starts with `file:` is a URI only with `SqliteOpenFlags::Uri`. Without the flag it is opened as a plain
file of that name, on every SQLite build. The busy timeout and the journal mode are described in
[usage.md](usage.md#sqlite-busy-timeout-and-journal-mode).

<!-- snippet: doc-drivers-open-native -->
```cpp
auto connection = SqlConnection { SqliteConnectInfo {
    .database = "inventory.sqlite", // a UTF-8 path; created when missing (the default flags)
    .settings = SqliteConnectionSettings { .busyTimeout = std::chrono::seconds { 5 } },
} };
auto stmt = SqlStatement { connection };
(void) stmt.ExecuteDirect("CREATE TABLE IF NOT EXISTS items (id INTEGER PRIMARY KEY, name TEXT)");
stmt.Prepare("INSERT INTO items (name) VALUES (?)");
(void) stmt.Execute("bolt");
```

`SqliteConnectInfo` exists in every build. In a build without the SQLite3 driver, connecting from it fails with
SQLSTATE `IM001`.

### The default connect info

`SqlConnection::SetDefaultConnectInfo` takes a `SqliteConnectInfo` like any other connect info. Every connection
constructed without one then opens that database natively: a default-constructed `SqlConnection` or `DataMapper`,
the connection pool, the migration manager. A `DataMapper` can also be given its own connect info:

<!-- snippet: doc-drivers-default-native -->
```cpp
SqlConnection::SetDefaultConnectInfo(SqliteConnectInfo { .database = "inventory.sqlite" });

auto dm = DataMapper {};                                                          // the default: inventory.sqlite
auto archive = DataMapper { SqliteConnectInfo { .database = "archive.sqlite" } }; // its own database
```

In a build without ODBC, a default that was never set is refused. A default-constructed `SqlConnection` or
`DataMapper`, and the pool, throw `SqlException` with SQLSTATE `08001` and the message "no default connect info is
set (SqlConnection::SetDefaultConnectInfo)". They do not open the temporary database an empty `SqliteConnectInfo`
would name. In a build with ODBC, the unset default is an empty connection string, which the ODBC driver manager
refuses.

### In-memory databases

Every connection to `":memory:"` (or to an empty name) has a private database of its own, which ends when the
connection closes. A second connection never sees it. To share an in-memory database between connections, open a
`file:` URI with `cache=shared`, such as `file::memory:?cache=shared`, together with `SqliteOpenFlags::Uri`. A named
in-memory database keeps different databases apart:

<!-- snippet: doc-drivers-shared-memory -->
```cpp
auto const shared = SqliteConnectInfo {
    .database = "file:inventory?mode=memory&cache=shared",
    .flags = SqliteOpenFlags::ReadWrite | SqliteOpenFlags::Create | SqliteOpenFlags::Uri,
};
auto first = SqlConnection { shared };
auto second = SqlConnection { shared }; // the same database: it lives while one of them is open
(void) SqlStatement { first }.ExecuteDirect("CREATE TABLE seen (id INTEGER)");
(void) SqlStatement { second }.ExecuteDirect("INSERT INTO seen VALUES (1)");
```

A relation of a record read from a private in-memory database cannot be loaded on demand: the load would open
another connection, and with it a new, empty database. See [Relation loads](#relation-loads) below.

### Threads

A native connection and every statement on it are used by one thread at a time, destroying a statement included.
Different connections may be used on different threads at once. Nothing in the driver checks this rule.

## The caller contract for bound values

The rules for the lifetime of bound values are the same on every driver, and [data-binder.md](data-binder.md#the-binder-contract)
states them: a value passed to `Execute(args...)` must stay alive until that call returns, and a value bound with
`BindInputParameter()` as long as its binding is executed. [Mixing `Execute(args...)` and
`BindInputParameter()`](data-binder.md#mixing-executeargs-and-bindinputparameter) describes what a bind by hand
after `Execute(args...)` resets.

What the native driver adds:

- A parameter stays bound across executions, as through ODBC. When some parameters were bound by hand and another
  was never bound, `Execute()` fails with SQLSTATE `07002`, naming the parameter, instead of executing NULL. With no
  parameter bound at all, `Execute()` without arguments throws `std::invalid_argument` ("Invalid argument count") on
  every driver.
- A number is copied when it is bound. A variable changed after `BindInputParameter()` is seen only once it is bound
  again; through ODBC a number is bound by address, and the change is seen at the next `Execute()`.
- Numbered parameters count up to the highest number: `?3` alone is three parameters, and `?1` and `?2` must be
  bound as well.
- A parameter is bound to a prepared statement, so binding by hand before `ExecuteDirect()` does not work natively:
  on a statement that has prepared nothing, `BindInputParameter()` itself throws `SqlException` with `HY010` ("no
  statement is prepared"); after an earlier direct query the bind goes to that query's statement, and a parameter it
  does not have throws `std::invalid_argument` (`07009`). Through ODBC the parameters bound by hand are read by the
  direct query. Pass the values to `Prepare()` and `Execute(args...)` instead. (Parameters bound for a prepared query
  end with it on every driver when `ExecuteDirect()` replaces it.)

**Custom binders.** A binder composed from built-in binders (it takes `auto& stmt` and calls `SqlDataBinder<U>`
of other types) works with every driver of the build and names none. A binder that calls a driver's own API is a
*leaf* binder: it needs one overload per driver, each under its driver's switch (`#if defined(LIGHTWEIGHT_DRIVER_ODBC)`,
`#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)`). Binding a type through a driver it has no overload for throws
`SqlException` with SQLSTATE `IM001`. See [data-binder.md](data-binder.md#the-binder-contract).

## Both drivers in one process

A build with both drivers uses the same types and the same records for both. Which driver a connection uses is
decided by its connect info: `SqlConnectionString` and `SqlConnectionDataSource` connect through ODBC,
`SqliteConnectInfo` connects natively. `SqlConnection::DriverId()` tells which (`SqlDriverId::Odbc`,
`SqlDriverId::Sqlite3`). One process can hold ODBC connections, to any database, and native connections at the same
time:

<!-- snippet: doc-drivers-coexistence -->
```cpp
auto server = DataMapper {}; // the default connect info, for example an ODBC connection string
auto offline = DataMapper { SqliteConnectInfo { .database = "offline.sqlite" } };
offline.CreateTables<Note>();

auto note = Note { .id = {}, .text = "written offline" };
offline.Create(note);

// Back online: what was read through one driver is written through the other.
for (auto const& offlineNote: offline.Query<Note>().All())
{
    auto copy = Note { .id = {}, .text = offlineNote.text.Value() };
    server.Create(copy);
}
```

Here `Note` is an ordinary record with an id and a text field.

- **Relation loads stay on the mapper's database.** A relation loaded on demand is read from the database, and
  through the driver, of the mapper that read the record, never from the other driver's database. See
  [connection-pool.md](connection-pool.md#relation-loads) for where such a load connects.
- **One file, one driver at a time.** Do not open one SQLite file through both drivers at once. The SQLite ODBC
  driver may bring its own copy of SQLite, and two copies of SQLite in one process do not see each other's file
  locks on POSIX systems. Close the connections of one driver before the other opens the file.
- **The post-connected hook is one process-wide slot.** `SqlConnection::SetPostConnectedHook` replaces whatever
  hook is installed, for connections of both drivers; ask `connection.DriverId()` in the hook to act on one driver
  only. `MigrationManager::SetDefaultSchema` installs a hook of its own into the same slot. Installing yours after
  `SetDefaultSchema` therefore drops the default schema (on PostgreSQL, connections then run in `public`), and
  calling `SetDefaultSchema` after installing yours drops yours. Install the hook once at start-up, before any
  connection is opened on another thread: the slot is not synchronised, and the pool and worker threads read it when
  they connect. [`synchronous`](#durability-synchronous) below shows a hook that chains both.

## The differences

This is the one list of the places where a SQLite database behaves differently through the native driver and
through the SQLite ODBC driver. The pages it links to hold the details. "Measured on Windows" marks an outcome of
the SQLite ODBC driver that was measured with its Windows build; another build of that driver may answer
differently. "Not pinned" marks an ODBC outcome no test checks.

| Area | Native SQLite3 driver (`SqliteConnectInfo`) | SQLite ODBC driver |
|------|---------------------------------------------|--------------------|
| **Durability:** `PRAGMA synchronous` | `FULL`, SQLite's default; see [below](#durability-synchronous) | `NORMAL` (measured on Windows) |
| **Errors:** a failure of SQLite | `sqlState` is a SQLSTATE mapped from SQLite's result (`23505` for a unique violation, `40001` for a busy or locked database, `42S02` for a missing table), `nativeErrorCode` is SQLite's extended result code, `message` SQLite's text | `sqlState` is `HY000` (measured on Windows), with SQLite's message and its primary result code. Lightweight's error classifiers (`IsTransientError`, `SqlRetryPolicy`, unique and foreign-key violations, missing table) give the same answer on both |
| **Errors:** an unknown column, which the query builder writes as `"nmae"` | fails: "no such column" | the text ``'nmae'``, by a legacy rule of SQLite: a misspelled column gives no error, and its condition or order is the same for every row. A column with its table in front (`"Person"."nmae"`) fails. In a definition (`CREATE TABLE`) both drivers keep that rule |
| **Errors:** a type the driver cannot bind | `IM001`, "binding a value of type *T* is not supported by the SQLite3 driver" | the same, "... by the ODBC driver". On both, *T* is `typeid(T).name()`: a mangled name outside Windows (clang-cl and MSVC give the readable name) |
| **Errors:** a cached prepared statement whose table was dropped | the execute fails with `42S02`; one warning "Re-preparing statement after the server rejected the cached one (42S02)" is logged, and the statement is prepared again once | the execute fails with `HY000`, which is not a stale-statement state: no warning, no second prepare (not pinned) |
| **Errors:** the kept error of a statement | `LastError()` is reset at the start of `Prepare`, `ExecuteDirect`, `Execute`, `MoreResults`, and a `Fetch` before the end. Binding, reading a column, the metadata calls, closing the cursor and a `Fetch` past the end keep the error of an earlier call | every ODBC call on a handle clears its diagnostics |
| **Transactions:** `TransactionActive()` | a transaction is open in the database | autocommit is off |
| **Transactions:** the driver's `Commit` | ends the transaction; autocommit is on again | ends the transaction; autocommit stays off. `SqlTransaction` switches autocommit back on, so it behaves the same on both |
| **Transactions:** a raw `BEGIN` on a pooled connection | rolled back when the mapper goes back to the pool, see [connection-pool.md](connection-pool.md#returning-a-connection-inside-a-transaction) | not seen; stays open |
| **Transactions:** a commit after SQLite rolled the transaction back by itself (`ON CONFLICT ROLLBACK`, `RAISE(ROLLBACK, ...)`) | fails with `25000`, which the classifiers take as permanent; a commit retried fails again until `Rollback` | fails as well, and again when retried: `SqlTransaction::LastError()` holds `HY000` (pinned on Windows; also observed on Linux, with the message "[SQLite]cannot commit - no transaction is active"). `SqlConnection::LastError()` read afterwards is empty, because the driver hands its diagnostic out once. `TransactionActive()` stays `true` until the rollback (measured on Windows) |
| **Transactions:** a migration step SQLite rolls back by itself | the migration fails, nothing of it is recorded, the connection stays clean, nothing is logged | the same, except that the driver refuses the runner's rollback of the transaction SQLite already ended, which is logged (`HY000`, measured on Windows); `SqlTransaction` then brings the driver back in line |
| **Transactions:** `SetIsolation` | accepts the four modes and issues nothing (SQLite transactions are serializable); `ReadUncommitted` does not turn on `PRAGMA read_uncommitted`. A value outside the enum fails with `HY024` | sets `SQL_ATTR_TXN_ISOLATION`; the driver's own handling (not pinned) |
| **Statements:** several statements in one `ExecuteDirect` | run in order: statements without result columns at once, the first with result columns becomes the result set, the rest run on `MoreResults`, when the cursor is closed, or before the next `Prepare` or `ExecuteDirect`. A failing statement stops the text | the driver's own handling, which the library does not rely on (not pinned) |
| **Statements:** `Prepare` of several statements | `42000`, "Prepare() takes one statement" | the driver's own handling (not pinned) |
| **Statements:** a NUL character in the SQL text | `42000`, "the SQL text holds a NUL character"; nothing of the text runs | the driver's own handling (not pinned) |
| **Statements:** a number bound by hand, changed before the next `Execute()` | the value it had when bound (copied) | the changed value (bound by address; not pinned) |
| **Statements:** a parameter not bound while others were bound by hand (for example after `Execute(args...)` and a bind by hand) | `Execute()` fails with `07002`, "parameters are not bound (parameter N has no value): bind every parameter before Execute()" | `HY000` (measured on Windows, in the re-bind case of [data-binder.md](data-binder.md#mixing-executeargs-and-bindinputparameter)); SQL Server reports `07002` |
| **Statements:** parameters bound by hand on a statement with no prepared query, then `ExecuteDirect()` | the bind fails: `HY010` on a statement that has prepared nothing, `07009` (`std::invalid_argument`) for a parameter an earlier direct query's statement does not have | the direct query reads the bound parameters |
| **Statements:** numbered parameters with gaps (`?3` alone) | three parameters; each must be bound | not pinned |
| **Statements:** binding while a result set is open | the bind resets the statement: the result set ends | not pinned |
| **Statements:** rows affected of a statement with `RETURNING` | known once the last row is fetched: 0 before that, and 0 when the cursor is closed early, although SQLite wrote the rows | not pinned |
| **Values:** text with an embedded NUL | stored and returned in full | narrow text is written in full, UTF-16 text cut at the NUL; text is read only up to the NUL (measured on Windows) |
| **Values:** narrow text that is not UTF-8 | stored unchanged; a narrow read returns the bytes, a wide read one U+FFFD per ill-formed part | a wide read widens the bytes as Latin-1 |
| **Values:** UTF-16 text with an unpaired surrogate | stored as U+FFFD, as the same text written as UTF-32 | not pinned |
| **Values:** a REAL read as `double` or `float` | the stored double, exactly | 15 significant digits, because the driver formats the number before it converts it: `3.141592653589793` is written exactly and read as `3.14159265358979`. A record read back can therefore differ from the one written. Select ``printf('%!.17g', x)`` as text where every digit counts; `dbtool backup` does. The Windows build of the driver renders values close to the largest `double` imprecisely, so these can change in their last digit in a backup |
| **Values:** a REAL read as `SqlNumeric<P, S>` | the stored double, exactly | the double rounded to 15 significant digits |
| **Values:** empty text read as `SqlDynamicNumeric` | `22003` | 0 |
| **Values:** a date or time field out of range (month 13, minute 75, 30 February) | the write fails with `22008` | stored as text (``'2025-13-01'``), which a native read refuses with `22007` |
| **Values:** an INTEGER read as `SqlDateTime` | `22007` | NULL (measured on Windows) |
| **Values:** text read as a number (`ReadInt64`, `ReadDouble`, every integer type, `double`) | only text that is wholly one number reads as it; ``'12abc'``, ``' 5'``, ``'0x10'``, ``'nan'``, ``'INF'`` read as NULL | the driver's prefix parse: ``'12abc'`` is 12, ``'nan'`` a NaN, ``'INF'`` an infinity (measured on Windows). See [data-binder.md](data-binder.md#integer-types-full-range-on-every-database) |
| **Values:** text in a `TEXT` or `VARCHAR` column read as `bool` | NULL | parsed leniently: ``'true'``, ``'T'``, ``'Y'`` and ``'1'``..``'9'`` are `true`, any other text `false` (measured on Windows). See [data-binder.md](data-binder.md#bool) |
| **Values:** a real in an `INTEGER` or `BOOLEAN` column read as `SqlVariant` | the `double` | per row: the text of the real (measured on Windows); from the block prefetch, the default: NULL with the Windows build (measured); not pinned elsewhere |
| **Values:** `SqlVariant` of a column without a declared type (an expression) | the alternative of the value's storage class | the alternative of the type the driver describes the column with (not pinned) |
| **Schema:** `decimalDigits` | the digits the declaration states, else 0 | 10 for every column (the driver's radix; measured on Windows) |
| **Schema:** `size` of `INTEGER` | 10 | 9 (measured on Windows) |
| **Schema:** `size` of `DECIMAL(p, s)` | `p` | `s` (measured on Windows) |
| **Schema:** `INT`, `STRING` (names Lightweight does not declare) | `Bigint` of size 19, `Real` of precision 53, by SQLite's affinity rules | `Integer` of size 9, unsized text (measured on Windows) |
| **Schema:** other names, and an empty declared type | SQLite's affinity rules; an empty declared type is `NVarchar` of size 0 | the driver's guesses (measured on Windows) |
| **Schema:** two foreign keys between the same two tables | two constraints | merged into one: the driver reports no constraint name (measured on Windows) |
| **Schema:** generated columns | omitted | omitted |
| **Schema:** a schema that does not exist | `ReadAllTables` empty, `ReadTable` `std::nullopt`, the foreign-key reads empty | `ReadAllTables` empty and `ReadTable` `std::nullopt` too, but `AllForeignKeysFrom` throws and `AllForeignKeysTo` ignores the schema (measured on Windows) |
| **Schema:** a temporary table named like a table in `main` | `main`'s table is read | the temporary table is read under `main`'s name, and `main`'s foreign keys are lost (measured on Windows) |
| **Schema:** `%` in a table name | matched literally: `ReadTable` of `M%` does not find the table `Mixed` (a `_` matches only itself on both drivers) | not pinned |
| **Schema:** a foreign key read in a named schema (`main` or an attached database) | names that schema for the referenced table, and in `AllForeignKeysTo` for the referencing table | `ReadTable` in `main` reads no foreign keys; `AllForeignKeysFrom` and `AllForeignKeysTo` name no schema for the referenced table (measured on Windows) |
| **Schema:** the type of a text column | `NVarchar` on every platform | `Varchar` on Linux (measured), `NVarchar` on Windows |
| **Connection:** `ServerName()` of a closed connection | `"SQLite"` | `""` |
| **Connection:** busy timeout | `sqlite3_busy_timeout`, applied at once on a change; 0 means no wait | the driver's `Timeout=` attribute, read only when connecting: a change applies from the next `Connect()`, 0 becomes 1 ms. See [usage.md](usage.md#sqlite-busy-timeout-and-journal-mode) |
| **Connection:** query timeouts | accepted, read back as 0, not enforced | the same |
| **Connection:** `IsAlive()`, which the pool checks | `true` while the database is open | the driver's `SQL_ATTR_CONNECTION_DEAD` |
| **Features:** block fetch and parameter arrays | none: every read and every batch go row by row. `ExecuteBatchNative`, `ExecuteBatchFetch` and `ExecuteBatch` of `SqlRawColumn` fail with `IM001`; `RowArrayCursor` is ODBC-only | both |
| **Features:** `SqlBackup`, the `dbtool` commands, profiles | not supported: `SqlBackup` refuses a `SqliteConnectInfo` with `IM001` (see [sql-backup.md](sql-backup.md)); `dbtool` and profiles take ODBC connection strings only | supported |
| **Features:** connection-string attributes | none: `SqliteConnectInfo` has the database, the open flags and the settings | the driver's keywords |
| **Statistics:** batches | a batch of column arrays counts one `ExecuteBatch` per row; a batch of records counts one `Execute` per row. See [statistics.md](statistics.md#what-is-counted) | one `ExecuteBatch` per batch where parameter arrays are bound |
| **Relation loads:** a record of a private in-memory database | the load fails with `RelationError::QueryFailed` and opens no connection; one warning per mapper. See [Relation loads](#relation-loads) | `Database=:memory:` is not recognised as private |
| **Tests:** skipped cases | a test case skipped in a native run tests an ODBC-only feature (`UNSUPPORTED_DRIVER`, `REQUIRES_ODBC_DRIVER`) or a feature of another database (skipped on SQLite through ODBC too); it is never a hidden failure | |

A native run, and a SQLite3-only build, report skipped cases of this kind and nothing else: a skip there means the
test covers an ODBC-only feature or a feature of another database, so a skip is never a hidden failure. The only
failures a clean run reports are the two "failed as expected" placeholders for tests clang-cl cannot compile; an ODBC
run has them too.

### Durability: `synchronous`

The native driver does not change `PRAGMA synchronous`, so a connection runs SQLite's default, `FULL`. The SQLite
ODBC driver runs `NORMAL` by default (measured on Windows). It has a `SyncPragma` connection option, found as a
string in the Windows driver binary and not tried.

In the measurement of [Performance](#performance), with each driver's default settings, the native driver took
longer than the SQLite ODBC driver in three cases only: the cases that write one row per autocommitted statement to
a file. There it took between 1.29 and 1.41 times as long (single insert 1.41: 39.4 s through ODBC, 55.7 s natively, for 20 000
rows; update by key 1.38; delete by key 1.29). File writes inside a transaction lose part of the native driver's
lead under the defaults too: the bulk row-major insert of 1 000 rows goes from 0.38 (equal settings) to 0.90, the
column-major one from 0.33 to 0.82, and `mapper_create_all@1000` from 0.34 to 0.67. In memory the defaults change
nothing. The settings read back in that run were `synchronous=1` (NORMAL) through ODBC and `synchronous=2` (FULL)
natively; with both at `synchronous=OFF` and `journal_mode=MEMORY` the three cases are at 0.81, 0.87 and 0.92.

For these three cases the cause was measured. With the native driver set to the ODBC driver's `synchronous=NORMAL`
(both paths read back `synchronous=1 journal_mode=delete` on a file; 5 runs, 20 000 rows), the three cases take about
the same time on both paths: native/ODBC 0.98 for delete (39.69 s through ODBC, 38.86 s natively), 0.99 for insert, 1.03 for update.
They are bound by the disk sync of each commit (about 2 ms per commit on the machine measured), not by the driver,
so their ratio depends on the storage device.

`FULL` syncs on every commit. With the default (rollback) journal, `NORMAL` can lose the most recent commits and,
in rare cases, corrupt the database after a power loss or an operating-system crash. With
`journalMode = SqliteJournalMode::Wal`, `NORMAL` cannot corrupt the database but can still lose the most recent
commits after a power loss (they survive a crash of the application). `SqliteConnectionSettings` has no field for
`synchronous`, so set it yourself. The first option is to run the statement on the connection right after
connecting:

<!-- snippet: doc-sqlite-synchronous-connection -->
```cpp
auto connection = SqlConnection { connectInfo }; // a SqliteConnectInfo
auto stmt = SqlStatement { connection };
(void) stmt.ExecuteDirect("PRAGMA synchronous = NORMAL");
```

The second is the post-connected hook, which reaches every connection, including those the pool and the
`DataMapper` open on your behalf. The hook is one process-wide slot (see
[Both drivers in one process](#both-drivers-in-one-process)):

<!-- snippet: doc-sqlite-synchronous -->
```cpp
SqlConnection::SetPostConnectedHook([](SqlConnection& connection) {
    if (connection.DriverId() != SqlDriverId::Sqlite3)
        return;
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("PRAGMA synchronous = NORMAL");
});
```

An application that also sets a default schema chains the two in one hook: it issues the statement that
`SetDefaultSchema`'s hook issues (the formatter's `SetDefaultSchemaStatement`, empty where the database has no
session-level default schema), and installs the hook after any call to `SetDefaultSchema`, which would replace it:

<!-- snippet: doc-sqlite-synchronous-default-schema -->
```cpp
SqlConnection::SetPostConnectedHook([](SqlConnection& connection) {
    // What MigrationManager::SetDefaultSchema("app") installs, which this hook replaces:
    auto const* formatter = SqlQueryFormatter::Get(connection.ServerType());
    auto const schemaStatement = formatter != nullptr ? formatter->SetDefaultSchemaStatement("app") : std::string {};
    if (!schemaStatement.empty())
        (void) SqlStatement { connection }.ExecuteDirect(schemaStatement);

    if (connection.DriverId() == SqlDriverId::Sqlite3)
        (void) SqlStatement { connection }.ExecuteDirect("PRAGMA synchronous = NORMAL");
});
```

### Relation loads

A record read from a private in-memory database (`SqliteConnectInfo` with `":memory:"`, an empty name, or a `file:`
URI that is private) cannot load a relation on demand: every other connection would open a new, empty database.
Such a load fails at once with `RelationError::QueryFailed`, opens no connection, and warns through `SqlLogger`,
once per mapper. Open the database as `file::memory:?cache=shared` with `SqliteOpenFlags::Uri`, or load the
relations eagerly with `With<>()` or `LoadRelations()`. [connection-pool.md](connection-pool.md#relation-loads)
lists which URIs count as private.

## Performance

The table compares the native driver with SQLite through the SQLite ODBC driver, case by case, as the time the
native driver took divided by the time ODBC took (native/ODBC): below 1.00 the native driver took less time. It was
measured on the library code of this pull request on 2026-12-02, with the preset `clangcl-release-dual` (Windows,
clang-cl, release), SQLite 3.43.2 on both paths, on one machine (14-core x86-64 laptop CPU (2023), 32 GB RAM, NVMe
SSD, Windows 11): 15 runs per case, the minimum of the runs, 20 000 rows (the bulk cases at 1 000 and 100 000 rows),
58 cases (29 on a file, 29 in memory). Numbers on other machines differ; the ratios are what the table is for.
Under driver defaults, the ratios of file writes depend on the storage device, those of the three cases marked †
most, which are bound by disk syncs.

- **Equalised:** both paths at `synchronous=OFF` and `journal_mode=MEMORY`. The native driver took less time than
  SQLite through ODBC in all 58 cases: native/ODBC between 0.14 and 0.92, median 0.35.
- **Driver defaults:** each driver as it connects by default. Read back in the run: `synchronous=1` (NORMAL) through
  ODBC, `synchronous=2` (FULL) natively, and `journal_mode=delete` on a file. Median 0.38. Three cases are above 1.00
  (marked †), the three that write one row per autocommitted statement to a file; see
  [Durability: `synchronous`](#durability-synchronous) for their measured cause.

The two time columns are the minima of the equal-settings run. Under driver defaults the three marked cases take far
longer: 39.4 s through ODBC and 55.7 s natively for the 20 000 single inserts, not the 395 ms and 319 ms of the
table.

The native driver has no block fetch and no parameter arrays; every read and every batch goes row by row.

- SQLite: ODBC 3.43.2, native 3.43.2
- Rows: 20000 (the `stmt_bulk_*`, `mapper_create_all@N` and `mapper_query_all@N` cases run at 1000 and 100000 rows)
- Runs: 15
- Warm-up: 1
- Build preset: clangcl-release-dual
- Commit: the library code of this pull request
- Date: 2026-12-02
- Machine: 14-core x86-64 laptop CPU (2023), 32 GB RAM, NVMe SSD, Windows 11

| case | storage | ODBC min, equalised (ms) | native min, equalised (ms) | native/ODBC equalised | native/ODBC driver defaults |
|---|---|---:|---:|---:|---:|
| mapper_create | file | 251.003 | 104.614 | 0.42 | 0.45 |
| mapper_create_all@1000 | file | 4.220 | 1.429 | 0.34 | 0.67 |
| mapper_create_all@100000 | file | 425.485 | 144.195 | 0.34 | 0.36 |
| mapper_delete | file | 46.148 | 18.421 | 0.40 | 0.57 |
| mapper_query_all | file | 72.823 | 29.263 | 0.40 | 0.42 |
| mapper_query_all@1000 | file | 3.421 | 1.259 | 0.37 | 0.38 |
| mapper_query_all@100000 | file | 373.040 | 154.398 | 0.41 | 0.41 |
| mapper_query_single | file | 315.640 | 206.291 | 0.65 | 0.67 |
| mapper_update | file | 126.117 | 50.186 | 0.40 | 0.50 |
| stmt_bulk_fetch_all@1000 | file | 1.464 | 0.329 | 0.23 | 0.23 |
| stmt_bulk_fetch_all@100000 | file | 155.762 | 39.934 | 0.26 | 0.26 |
| stmt_bulk_insert_column_major@1000 | file | 2.112 | 0.695 | 0.33 | 0.82 |
| stmt_bulk_insert_column_major@100000 | file | 214.871 | 70.377 | 0.33 | 0.37 |
| stmt_bulk_insert_row_major@1000 | file | 1.832 | 0.690 | 0.38 | 0.90 |
| stmt_bulk_insert_row_major@100000 | file | 187.422 | 70.723 | 0.38 | 0.41 |
| stmt_delete_by_key | file | 31.151 | 11.528 | 0.37 | 0.61 |
| stmt_delete_by_key_autocommit | file | 307.604 | 281.779 | 0.92 | 1.29 † |
| stmt_execute_batch_column_major | file | 43.035 | 14.526 | 0.34 | 0.44 |
| stmt_execute_batch_column_major_native | file | 30.054 | 9.713 | 0.32 | 0.41 |
| stmt_execute_batch_row_major | file | 38.089 | 14.387 | 0.38 | 0.48 |
| stmt_execute_direct_adhoc | file | 255.830 | 173.497 | 0.68 | 0.70 |
| stmt_insert_single | file | 87.301 | 30.024 | 0.34 | 0.41 |
| stmt_insert_single_autocommit | file | 394.929 | 319.478 | 0.81 | 1.41 † |
| stmt_select_bound_columns | file | 65.416 | 23.659 | 0.36 | 0.36 |
| stmt_select_bound_columns_bind_once | file | 50.066 | 20.740 | 0.41 | 0.41 |
| stmt_select_get_column | file | 72.577 | 22.900 | 0.32 | 0.32 |
| stmt_select_point | file | 202.921 | 145.896 | 0.72 | 0.70 |
| stmt_update_by_key | file | 55.758 | 20.246 | 0.36 | 0.56 |
| stmt_update_by_key_autocommit | file | 319.727 | 276.726 | 0.87 | 1.38 † |
| mapper_create | memory | 246.024 | 100.487 | 0.41 | 0.41 |
| mapper_create_all@1000 | memory | 3.938 | 1.212 | 0.31 | 0.31 |
| mapper_create_all@100000 | memory | 402.325 | 125.472 | 0.31 | 0.32 |
| mapper_delete | memory | 43.793 | 15.228 | 0.35 | 0.35 |
| mapper_query_all | memory | 69.764 | 27.114 | 0.39 | 0.39 |
| mapper_query_all@1000 | memory | 3.346 | 1.229 | 0.37 | 0.36 |
| mapper_query_all@100000 | memory | 372.684 | 144.193 | 0.39 | 0.39 |
| mapper_query_single | memory | 159.920 | 59.797 | 0.37 | 0.37 |
| mapper_update | memory | 117.154 | 44.228 | 0.38 | 0.37 |
| stmt_bulk_fetch_all@1000 | memory | 1.425 | 0.314 | 0.22 | 0.22 |
| stmt_bulk_fetch_all@100000 | memory | 149.885 | 32.111 | 0.21 | 0.21 |
| stmt_bulk_insert_column_major@1000 | memory | 1.952 | 0.550 | 0.28 | 0.29 |
| stmt_bulk_insert_column_major@100000 | memory | 198.983 | 57.379 | 0.29 | 0.29 |
| stmt_bulk_insert_row_major@1000 | memory | 1.644 | 0.530 | 0.32 | 0.34 |
| stmt_bulk_insert_row_major@100000 | memory | 170.626 | 55.514 | 0.33 | 0.32 |
| stmt_delete_by_key | memory | 28.910 | 8.975 | 0.31 | 0.32 |
| stmt_delete_by_key_autocommit | memory | 46.620 | 23.190 | 0.50 | 0.50 |
| stmt_execute_batch_column_major | memory | 38.102 | 11.157 | 0.29 | 0.29 |
| stmt_execute_batch_column_major_native | memory | 28.966 | 9.504 | 0.33 | 0.32 |
| stmt_execute_batch_row_major | memory | 33.916 | 10.765 | 0.32 | 0.32 |
| stmt_execute_direct_adhoc | memory | 104.052 | 30.663 | 0.29 | 0.30 |
| stmt_insert_single | memory | 81.734 | 24.684 | 0.30 | 0.31 |
| stmt_insert_single_autocommit | memory | 106.983 | 45.707 | 0.43 | 0.42 |
| stmt_select_bound_columns | memory | 63.184 | 20.962 | 0.33 | 0.33 |
| stmt_select_bound_columns_bind_once | memory | 49.161 | 18.562 | 0.38 | 0.38 |
| stmt_select_get_column | memory | 69.801 | 20.110 | 0.29 | 0.29 |
| stmt_select_point | memory | 58.325 | 8.095 | 0.14 | 0.13 |
| stmt_update_by_key | memory | 50.313 | 14.654 | 0.29 | 0.30 |
| stmt_update_by_key_autocommit | memory | 63.910 | 25.536 | 0.40 | 0.42 |

† native took longer than ODBC (native/ODBC above 1):

- † `stmt_delete_by_key_autocommit/file` (driver defaults): cause: measured: with the native driver set to the ODBC driver's `synchronous=NORMAL` the case takes about the same time on both paths (native/ODBC 0.98 to 1.03); the native default is `synchronous=FULL`
- † `stmt_insert_single_autocommit/file` (driver defaults): cause: measured: with the native driver set to the ODBC driver's `synchronous=NORMAL` the case takes about the same time on both paths (native/ODBC 0.98 to 1.03); the native default is `synchronous=FULL`
- † `stmt_update_by_key_autocommit/file` (driver defaults): cause: measured: with the native driver set to the ODBC driver's `synchronous=NORMAL` the case takes about the same time on both paths (native/ODBC 0.98 to 1.03); the native default is `synchronous=FULL`

To reproduce the table, run the two benchmark runs and `scripts/bench-sqlite-drivers-table.py` as
`src/benchmark/how_to.md` describes in section 7, "Native SQLite3 driver vs ODBC + SQLite3".

## Using an installed package

```cmake
find_package(Lightweight CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE Lightweight::Lightweight)

if("SQLITE3" IN_LIST Lightweight_DRIVERS)
    # this package has the native SQLite3 driver
endif()
```

The package sets two variables:

- `Lightweight_DRIVERS`: the drivers the package was built with, as a list (`ODBC`, `SQLITE3`, or `ODBC;SQLITE3`).
- `Lightweight_SQLITE3_SHARED`: `TRUE` when the native driver's SQLite is a shared library the application can link
  and share (a system `libsqlite3`, or `sqlite3.dll` of a dynamic vcpkg triplet). `FALSE` when it is a private copy
  (the downloaded fallback, or a static package), when it is not known to be shared, and without the SQLite3
  driver.

The `LIGHTWEIGHT_DRIVER_<NAME>=1` definitions travel with the `Lightweight::Lightweight` target, so an application
can use `#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)` around code that needs a driver.

`Driver::Sqlite3::NativeHandle(connection)` returns the `sqlite3*` of a native connection. Pass it to the
application's own `sqlite3_*` calls only when `Lightweight_SQLITE3_SHARED` is `TRUE`: with a private copy, the
application's SQLite is another library, which must never be called on the handle. Either way, the connection's
thread rule applies to the handle, and closing the connection finalizes every statement prepared on it.

`Lightweight::Profiles` exists only in a package built with ODBC and with `LIGHTWEIGHT_BUILD_TOOLS=ON`; see
[profiles-library.md](profiles-library.md).

The DEB and RPM packages declare their dependencies by driver set. With ODBC: unixODBC, libzip, yaml-cpp and the Qt
libraries of `dbtool-gui` (DEB: `unixodbc`, `libzip4 | libzip5`, `libyaml-cpp0.7 | libyaml-cpp0.8`, `libqt6core6`,
`libqt6gui6`, `libqt6qml6`, `libqt6quick6`, `libqt6quickcontrols2-6`; RPM: `unixODBC`, `libzip`, `yaml-cpp`,
`qt6-qtbase`, `qt6-qtdeclarative`). With the SQLite3 driver linked against a system SQLite: DEB `libsqlite3-0`, RPM
`sqlite-libs`. The downloaded fallback is linked in statically and adds none.

### A package built with C++20 modules

A consumer of a package built with `LIGHTWEIGHT_BUILD_MODULES=ON` compiles `Lightweight.cppm` itself, and so needs
the library's private link targets (libzip with ODBC, SQLite with the SQLite3 driver); the installed configuration
finds them. `import Lightweight;` works with Clang 22 or newer (the oldest version verified). With GCC 14.2, the importing translation unit fails with an
internal compiler error. With CMake 3.28, a project in which more than one target links a modules-built package fails
with a Ninja error `multiple rules generate ...@synth_...`; whether newer CMake versions fix this is not verified.

## Adding a driver

A driver lives in its own directory, `src/Lightweight/Driver/<Name>/`, and is a type that satisfies the `SqlDriver`
concept of `Driver/Concept.hpp`:

- its statement and connection handle structs (`Statement`, `Connection`): trivially copyable, equality comparable
  and default-constructible, with every piece of mutable state behind the native handle, never in the struct;
- its `SqlDriverId`, its display `Name`, and its capabilities as compile-time constants (`SupportsParameterArrays`,
  `SupportsRowArrayFetch`, `StatementsDieWithConnection`, `TranscodesNarrowText`, `HasCatalogFunctions`);
- the statement and connection operations, as free functions found by argument-dependent lookup on the handle
  structs. A driver implements every one of them; an operation it cannot perform answers with the "not supported"
  error (`IM001`) or a stated neutral value. `OpenCatalog` and `CatalogColumnType` belong to them: a driver without
  catalog functions sets `HasCatalogFunctions` to `false`, and `SqlSchema` reads its catalog with the SQL of
  `SqlQueryFormatter::CatalogQueries()` instead.

The driver also needs:

- the leaf binders' overloads for its statement type, in `DataBinder/`, each under
  `#if defined(LIGHTWEIGHT_DRIVER_<NAME>)`;
- its entry in `Driver/DriverSet.hpp`, the one list of enabled drivers that `Driver::Visit` dispatches over;
- its CMake value: the name in `LIGHTWEIGHT_KNOWN_DRIVERS` in the root `CMakeLists.txt`, its sources and
  dependencies under its driver switch.

The confinement rules keep a driver's API in its directory. A driver's types, constants, calls and headers appear
only in `Driver/<Name>/` and in the leaf binders' overloads for it; everything else reaches the driver through
`Driver::Visit` and speaks the neutral types of `SqlBindingTypes.hpp`. `scripts/check-driver-confinement.py`
enforces this for the ODBC and SQLite3 drivers in CI, with an allowlist that gives a reason for every entry; a new
driver adds its own rules there.

## See also

- [usage.md](usage.md) — connecting, the SQLite busy timeout and journal mode.
- [data-binder.md](data-binder.md) — the binder contract and the leaf binders of each driver.
- [schema-introspection.md](schema-introspection.md#the-two-sqlite-drivers) — how the native driver reads the catalog.
- [connection-pool.md](connection-pool.md) — pools on either driver, relation loads.
