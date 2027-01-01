# SQL Migrations

## Introduction

SQL migrations provide a structured way to evolve your database schema over time.
Each migration represents a discrete change (creating tables, adding columns, etc.)
that can be applied or reverted independently.

Key benefits:
- Version control for database schema
- Reproducible database setup across environments
- Safe rollback capabilities
- Checksum verification to detect unauthorized changes

## Creating Migrations

### Using the LIGHTWEIGHT_SQL_MIGRATION Macro

The simplest way to create a migration:

```cpp
#include <Lightweight/SqlMigration.hpp>

LIGHTWEIGHT_SQL_MIGRATION(20260126120000, "Create users table")
{
    plan.CreateTable("users")
        .PrimaryKeyWithAutoIncrement("id")
        .RequiredColumn("email", Varchar(255))
        .RequiredColumn("name", Varchar(100))
        .Column("phone", Varchar(20))
        .Timestamps();
}
```

The migration is automatically registered with the MigrationManager when the program starts, and
unregistered again when it is destroyed. Registration is tied to the object's lifetime, so a
migration that does not live for the whole program -- one with automatic storage duration, say --
leaves no dangling pointer behind in the manager it registered with.

### Using the Migration Class

For more control, including rollback support:

<!-- snippet: doc-migration-class -->
```cpp
static Lightweight::SqlMigration::Migration<20260126120000> const createUsersTable(
    "Create users table",
    // Up migration
    [](SqlMigrationQueryBuilder& plan) {
        plan.CreateTable("users").PrimaryKeyWithAutoIncrement("id").RequiredColumn("email", Varchar(255)).Timestamps();
    },
    // Down migration (optional)
    [](SqlMigrationQueryBuilder& plan) { plan.DropTable("users"); });
```

### Timestamp Format

Migration timestamps use the format **YYYYMMDDHHMMSS** (14 digits):

```cpp
MigrationTimestamp { 20260126143052 }  // 2026-01-26 14:30:52
```

`dbtool new-migration <title>` creates a source file with the current UTC time filled in (see
[dbtool.md](dbtool.md#new-migration-title)). `dbtool generate <title>` also fills in the steps, from changes made to a
database by hand.

Timestamps must be:
- **Unique** across all migrations
- **Monotonically increasing** (newer migrations have higher timestamps)

### Plugin Macro for Shared Libraries

When creating migrations in a shared library plugin, add this macro to exactly one source file:

```cpp
#include <Lightweight/SqlMigration.hpp>

LIGHTWEIGHT_MIGRATION_PLUGIN()

// Your migrations here...
LIGHTWEIGHT_SQL_MIGRATION(20260126120000, "Create users table")
{
    // ...
}
```

The `LIGHTWEIGHT_MIGRATION_PLUGIN()` macro exports the `AcquireMigrationManager()` function
that dbtool uses to load migrations from the plugin.

A plugin can also export two optional hooks, described in
[dbtool.md](dbtool.md#optional-post-init-hook):

| Macro | Runs |
|-------|------|
| `LIGHTWEIGHT_MIGRATION_PLUGIN_POSTINIT(connection, manager)` | before every dbtool command, read-only ones included; failures are logged only |
| `LIGHTWEIGHT_MIGRATION_PLUGIN_POSTMIGRATE(connection, manager)` | after a successful `migrate` / `migrate-to-release` / `apply`, under the migration lock; a failure fails the command |

The post-init hook may also call `manager.AddPreMigrateStep(...)` to register work that runs before
the first migration; see [Pre-migrate steps](#pre-migrate-steps).

## Table Operations

### CreateTable

Create a new table with various column types:

```cpp
plan.CreateTable("posts")
    .PrimaryKeyWithAutoIncrement("id", Bigint())
    .RequiredColumn("title", Varchar(200))
    .Column("body", Text())
    .RequiredColumn("published", Bool())
    .RequiredForeignKey("user_id", Bigint(), { .tableName = "users", .columnName = "id" })
    .Timestamps();
```

**Column modifiers** (chain after column declaration):
- `.Unique()` - Add unique constraint
- `.Index()` - Create an index on this column
- `.UniqueIndex()` - Create a unique index

```cpp
plan.CreateTable("users")
    .PrimaryKeyWithAutoIncrement("id")
    .RequiredColumn("email", Varchar(255)).Unique().Index()
    .RequiredColumn("username", Varchar(50)).UniqueIndex();
```

**Conditional creation:**

```cpp
plan.CreateTableIfNotExists("users")
    .PrimaryKeyWithAutoIncrement("id")
    .RequiredColumn("email", Varchar(255));
```

### AlterTable

Modify an existing table:

```cpp
plan.AlterTable("users")
    .AddColumn("phone", Varchar(20))
    .AddNotRequiredColumn("nickname", Varchar(50))
    .RenameColumn("email", "email_address")
    .AddIndex("email_address")
    .AddUniqueIndex("phone")
    .DropColumn("legacy_field");
```

**Available operations:**

| Method | Description |
|--------|-------------|
| `.AddColumn(name, type)` | Add a non-nullable column |
| `.AddNotRequiredColumn(name, type)` | Add a nullable column |
| `.RenameColumn(old, new)` | Rename a column |
| `.DropColumn(name)` | Remove a column |
| `.AlterColumn(name, type, nullable)` | Change column type or nullability |
| `.AddIndex(column)` | Create an index |
| `.AddUniqueIndex(column)` | Create a unique index |
| `.DropIndex(column)` | Remove an index |
| `.AddForeignKey(column, ref)` | Add foreign key to existing column |
| `.AddForeignKeyColumn(name, type, ref)` | Add new column with foreign key |
| `.DropForeignKey(column)` | Remove foreign key constraint |
| `.RenameTo(newName)` | Rename the table |

> **SQLite note:** SQLite has no native `ALTER TABLE … ALTER COLUMN` or `… ADD/DROP CONSTRAINT`, so
> `.AlterColumn(...)`, `.AddForeignKey(...)`, and `.DropForeignKey(...)` are applied by rebuilding the
> table. That rebuild runs only when the migration is applied through `MigrationManager`
> (`ApplyPendingMigrations()`); the generated `ToSql()` text for these operations is a
> `-- LIGHTWEIGHT_SQLITE_GUARD:` sentinel comment that does nothing if executed directly. Applying such
> a migration via `SqlStatement::MigrateDirect` throws rather than silently skipping the change.

**Defaults and indexes.** A column with a default or an index can be dropped, and its type can be changed, on every
database: SQL Server and SQLite refuse that on their own, so the generated step takes the default and the indexes
off the column first and, when the column stays, puts them back. On SQL Server a changed text column keeps its
collation. A primary key or a foreign key on the column still has to be dropped by the migration.

**Conditional operations:**

```cpp
plan.AlterTable("users")
    .AddColumnIfNotExists("phone", Varchar(20))
    .DropColumnIfExists("obsolete_field")
    .DropIndexIfExists("email");
```

`DropIndex` and `DropIndexIfExists` of `AlterTable` take the column of an index that a migration made for it. An
index of any other name or over several columns is dropped by its name, through the plan:

```cpp
plan.DropIndex("orders_by_customer_and_date", "orders");
plan.DropIndexIfExists("orders_by_date", "orders");
```

On PostgreSQL, dropping a column of a primary key drops the whole key, and so does the schema that is computed from
the migrations. Add a new key if the table still needs one.

### DropTable

Remove a table:

```cpp
plan.DropTable("obsolete_table");
```

**Conditional drop:**

```cpp
plan.DropTableIfExists("maybe_exists");
```

**Cascade drop** (removes foreign key constraints):

```cpp
plan.DropTableCascade("table_with_dependencies");
```

## Data Manipulation

### Insert

Insert data during migrations:

```cpp
plan.Insert("settings")
    .Set("key", "app_version")
    .Set("value", "1.0.0");
```

#### Rows that may already exist (`IfNotExists`)

A database may already contain a reference row that a later migration inserts, for example one
applied earlier by a hotfix. A plain `Insert` then fails with a duplicate key and stops the whole
migration. `IfNotExists` names the key columns that identify the row and makes the insert skip it
when a row with the same key values exists:

```cpp
plan.Insert("Categories")
    .Set("Id", 200)
    .Set("Name", "Books")
    .IfNotExists({ "Id" });
```

It runs as one statement on every backend, with the table schema-qualified the same way as a plain
insert. Run through `MigrationManager` (and so through `dbtool`), every value is bound as a
parameter:

```sql
INSERT INTO "Categories" ("Id", "Name") SELECT ?, ?
WHERE NOT EXISTS (SELECT 1 FROM "Categories" WHERE "Id" = ?)
```

- Previews (`--dry-run`, `ToSql`) show the same statement with the values as literals, rendered
  exactly as a plain `Insert` renders them. `ToBoundSql` returns the bound form. Adding
  `IfNotExists` changes a migration's checksum.
- `SqlStatement::MigrateDirect` and other callers that execute `ToSql()` output run the literal
  form instead; it skips existing rows the same way.
- UTF-8 text is bound as UTF-16, so it is stored exactly as its literal would store it, in wide and
  narrow columns alike. Integers and NULL (into any column type) store identically, too.
- On SQL Server, a migration with an `IfNotExists` insert first runs `SET NOCOUNT OFF`, since the
  skip is read from the affected-row count; the setting stays in effect for the session afterwards.
- A GUID, date, time or timestamp is bound as the text its literal quotes, so the server parses
  the same text either way. Bound natively, a time or timestamp would keep the fraction the literal
  drops (a timestamp literal has milliseconds), and SQLite would store a timestamp in a different
  text form, which a key comparison then never matches.
  On SQL Server, a date sent as text into a DATETIME or SMALLDATETIME column under a session
  language with DMY date order (e.g. `SET LANGUAGE British`) is read as `yyyy-dd-mm`; a plain
  `Insert` literal is read the same way, and a DATE or DATETIME2 column is not affected.
- `SqlDynamicNumeric` (also at high scale such as DECIMAL(28,12)), binary values and `bool` are
  bound natively and store exactly as their literals.
- A key column of any of these types finds a row a plain `Insert` stored.
- A `double` is bound as its binary value. In FLOAT/REAL columns and in DECIMAL columns of low scale
  (e.g. `40.3399`, `0.5`, `-12.25` into DECIMAL(10,4)) it stores exactly as the literal of a plain
  `Insert`. Known divergences, where the literal is parsed as a decimal instead:
  - a DECIMAL column with more fractional digits than the double holds exactly: `123456.789012`
    into DECIMAL(28,12) stores `123456.789011999994` bound and `123456.789012000000` as a literal;
  - SQLite parses some literals 1-2 ULP away from the correctly rounded double (e.g.
    `0.30000000000000004`, `1e-7`), which the bound value carries;
  - a double into a text column: SQLite stores `3.0` bound as `"3.0"`, as a literal as `"3"`.

  Do not key `IfNotExists` on such a double: in these cases the bound key misses a row a plain
  `Insert` stored, and the insert then adds a duplicate. Use `SqlNumeric` / `SqlDynamicNumeric`
  for exact decimal values.
- An existing row is left as it is, **even when its non-key columns differ** from the values in
  the migration. `IfNotExists` only prevents the duplicate; it never updates.
- Several key columns are combined with `AND`: `.IfNotExists({ "Kind", "Id" })`.
- Rendering the plan throws `std::invalid_argument` when a key column is not one of the `Set`
  columns, or when its value is NULL (`=` never matches NULL, so the row would be inserted again on
  every run). `IfNotExists({})` throws right away.
- Each skipped row is counted (`MigrationManager::SkippedExistingRowCount()`) and reported through
  the manager's log sink as `Skipped existing row: <timestamp> <table> (<key>=<value>, ...)`. See
  [dbtool](dbtool.md#skipped-rows) for how `dbtool` prints it.

### Update

Update existing data:

```cpp
plan.Update("settings")
    .Set("value", "2.0.0")
    .Where("key", "=", "app_version");
```

### Delete

Remove data:

```cpp
plan.Delete("settings")
    .Where("key", "=", "deprecated_setting");
```

### CreateIndex

Create standalone indexes:

```cpp
plan.CreateIndex("idx_users_email", "users", {"email"});
plan.CreateUniqueIndex("idx_users_phone", "users", {"phone"});
```

Dropping or altering a column, a foreign key or an index finds it by its columns in the catalog, so it also
works for one whose name was chosen by the database or that was created before a rename.

On SQLite, several of these steps rebuild the table. The rebuild keeps triggers, views, indexes, `CHECK`
constraints and the counter of an `AUTOINCREMENT` key. While migrations run, SQLite does not enforce foreign
keys; before a migration commits, the library checks them, and a migration that would leave a new row without
its parent fails and is rolled back.

Composite indexes:

```cpp
plan.CreateIndex("idx_posts_user_date", "posts", {"user_id", "created_at"});
```

#### Partial (filtered) indexes

Pass a `SqlCreateIndexOptions` to index only the rows that match a predicate. SQLite and
PostgreSQL call this a *partial* index, SQL Server a *filtered* index; all three accept the
same `WHERE` clause after the column list.

A typical use is deduplicating on an optional key: rows that have a key must be unique, rows
without one may repeat. An unconditional unique index would reject the second row with an
empty key.

```cpp
plan.CreateIndex("idx_queue_key", "queue", {"dedup_key"},
                 {.type = IndexType::Unique, .whereExpression = R"("dedup_key" <> '')"});
// CREATE UNIQUE INDEX "idx_queue_key" ON "queue" ("dedup_key") WHERE "dedup_key" <> ''
```

`whereExpression` is the predicate body without the leading `WHERE`. It is emitted verbatim,
so quote identifiers and literals yourself. To stay portable, keep to what SQL Server accepts
in a filter: comparisons of a column with a constant, `IS [NOT] NULL` and `IN (...)` lists,
joined with `AND` (no `OR`, functions or computed expressions).

> **SQL Server:** a filtered index requires `ANSI_WARNINGS ON` both to be created and for every
> `INSERT`, `UPDATE` and `DELETE` on its table; otherwise SQL Server fails the statement with
> error 1934. Lightweight's default string-truncation mode (`SqlStringTruncationMode::Truncate`)
> turns `ANSI_WARNINGS` off, so connections that apply or write through a filtered index must
> use `SqlStringTruncationMode::Error`, set per connection with
> `SqlConnection::SetStringTruncationMode` or for new connections with
> `SqlConnection::SetDefaultStringTruncationMode`. SQLite and PostgreSQL have no such requirement.

> **Limitation:** the backup tool (`dbtool backup` / `SqlBackup`) reads indexes from the live
> schema and does not capture index predicates yet. It backs a partial index up as an index
> over all rows, and a single-column partial *unique* index can also mark its column unique.
> Restoring data that relies on the predicate (such as two rows with an empty `dedup_key`)
> therefore fails for such tables.

## Raw SQL

For database-specific features or complex operations:

```cpp
plan.RawSql("CREATE EXTENSION IF NOT EXISTS pgcrypto");
plan.RawSql("ALTER TABLE users ADD CONSTRAINT check_age CHECK (age >= 0)");
```

## SQL Column Types

| C++ Type | SQL Type | Notes |
|----------|----------|-------|
| `Integer()` | INTEGER | 32-bit integer |
| `Smallint()` | SMALLINT | 16-bit integer |
| `Bigint()` | BIGINT | 64-bit integer |
| `Tinyint()` | TINYINT | 8-bit integer |
| `Real()` | REAL/FLOAT | Floating point |
| `Bool()` | BOOLEAN/BIT | Boolean |
| `Char(n)` | CHAR(n) | Fixed-length string |
| `Varchar(n)` | VARCHAR(n) | Variable-length string |
| `NChar(n)` | NCHAR(n) | Fixed-length Unicode string |
| `NVarchar(n)` | NVARCHAR(n) | Variable-length Unicode string |
| `Text()` | TEXT | Large text |
| `DateTime()` | DATETIME (SQLite, SQL Server), TIMESTAMP (PostgreSQL) | Date and time |
| `Timestamp { .fractionDigits, .withTimeZone }` | DATETIME2/DATETIMEOFFSET, TIMESTAMP/TIMESTAMPTZ | Date and time with the given digits of a second, optionally with a UTC offset |
| `Date()` | DATE | Date only |
| `Time()` | TIME | Time only |
| `Guid()` | UNIQUEIDENTIFIER/UUID | UUID/GUID |
| `Decimal(p, s)` | DECIMAL(p, s) | Fixed-point number; a precision of 0 is PostgreSQL's `NUMERIC` without a limit |
| `Binary(n)` | BINARY(n) | Fixed-length binary |
| `VarBinary(n)` | VARBINARY(n) | Variable-length binary |

To declare one of SQL Server's legacy large-object types, set `legacyLob` on the matching type: `Varchar { .legacyLob = true }` is
`TEXT`, `NVarchar { .legacyLob = true }` is `NTEXT` and `VarBinary { .legacyLob = true }` is `IMAGE`. Other databases ignore the flag.
`SqlSchema` sets it on the columns it reads, so a backup and restore keeps these types. SQL Server has restrictions of its own here:
these columns cannot be indexed, sorted or be part of a key, and `ALTER COLUMN` cannot turn a `TEXT` column into `NTEXT`.

Usage:

```cpp
using namespace Lightweight::SqlColumnTypeDefinitions;

plan.CreateTable("example")
    .PrimaryKeyWithAutoIncrement("id", Bigint())
    .RequiredColumn("name", Varchar(100))
    .Column("price", Decimal { .precision = 10, .scale = 2 })
    .Column("created_at", DateTime());
```

> **`DATETIME` columns on SQL Server.** `DateTime()` makes a `DATETIME` column, which rounds to 1/300 of a second, so a
> `SqlDateTime` compared with it (`Where(..., "=", at)`, or a key of `Update()` and `Delete()`) usually matches no row.
> Use `Timestamp {}` for such columns. A `SqlDateTime` field makes one since the fixes for issue #734 and made a
> `DATETIME` column before. Existing columns are left as they are; change them with
> `.AlterColumn("created_at", Timestamp {}, SqlNullable::Null)` in a new migration.

## Migration Manager API

### Custom Default Schema

When the target database expects unqualified DDL to land in a non-default
schema (e.g. `lasa` instead of `dbo` / `public`), tell the manager about it
*before* opening the first connection:

```cpp
auto& manager = MigrationManager::GetInstance();
manager.SetDefaultSchema("lasa"); // empty disables
manager.CreateMigrationHistory();
manager.ApplyPendingMigrations();
```

`SetDefaultSchema` installs a post-connect hook that emits the dialect-
specific "make this the session default" statement for every new connection:

- **PostgreSQL** — `SET search_path TO "lasa", public`. Both
  `schema_migrations` and unqualified DDL inside migrations land in `lasa`.
- **SQL Server** — no portable session-level switch exists; the hook is a
  no-op. Configure the connecting login's `DEFAULT_SCHEMA` server-side
  (`ALTER USER … WITH DEFAULT_SCHEMA = lasa`). Migrations that need to write
  to a specific schema regardless of the login default should use the
  `WithSchema(...)` builder.
- **SQLite** — no schema concept; the hook is a no-op.

On PostgreSQL a `CreateTable` built with `WithSchema(...)` names the schema for the table and its
indexes (earlier releases created them in the `search_path` schema). So the schema must exist, and
a database whose checksums were stored by such a release reports mismatches for those migrations until
`dbtool rewrite-checksums` rewrites them. The table's inline foreign keys still name the referenced
table without a schema; they resolve through the `search_path`, so the referenced table must lie
in a schema on the `search_path`.

Schema names are validated against `[A-Za-z0-9_]` and rejected via
`std::invalid_argument` otherwise. Passing `""` clears any previously
installed hook.

`dbtool` exposes this via the `--schema` flag and `dbtool-gui` exposes it as
a "Schema" input on both the Profile and the direct-ODBC connection tabs.

### Progress reporting

Long-running library calls report their work through `Lightweight::ProgressTask`, an interface the
host (a CLI, a GUI) implements and passes in; the library only calls it. Tasks nest: a task opens
sub-tasks with `BeginSubTask`, advances with `Advance`, and destroying a task marks it finished. A
total of 0 makes a task indeterminate (the host shows that it runs, not how far it got). Long loops
poll `IsCancellationRequested()` at safe points. `UnicodeUpgradeTables` takes an `ExecutionMode`
and a `ProgressTask*` (null reports nothing); `RunPreMigrateSteps` takes a `ProgressTask&`.
`NullProgressTask` reports nothing and is never cancelled, for hosts that pass none.
`UnicodeUpgradeTables` reports planning, an overall task weighted by the planned tables' row counts,
a task per unit and per table. It checks for cancellation after each committed unit except the last and
then returns with `UnicodeUpgradeResult::wasCancelled` set (`committedUnitCount` says how many units it
committed); a later call continues with the next unit. `dbtool` draws the task tree with its `--progress`
styles. A task that fails calls `Fail(reason)` before it ends, so the host shows it as failed (a row that
stays visible), not as done.

### Pre-migrate steps

A plugin can register work that runs before the first pending migration, such as widening columns
the migrations then rely on. Register it from the post-init hook:

```cpp
MigrationManager::AddPreMigrateStep(std::string title,
                                    PreMigrateStepOptions options,
                                    PreMigrateStep step);
// PreMigrateStep = std::function<void(SqlConnection&, MigrationManager&, ProgressTask&, ExecutionMode)>
```

- **When they run:** `migrate`, `apply` and `migrate-to-release` run the steps in registration order
  whenever they reach their apply phase, also with nothing pending (`apply` once its migration is
  found; `migrate-to-release` after its "already at or past" check). Status and read-only commands
  never run them.
- **Lock and connection:** a step gets the migration connection, on which the command holds the migration
  lock unless it opted out of locking.
- **Dry run:** with `ExecutionMode::DryRun` the step reports its plan and changes nothing. A dry run
  calls the steps, like it previews migrations, without taking the lock.
- **Progress:** each step runs under its own sub-task of the command's `ProgressTask`, titled like the step.
- **Failure:** a step that throws stops the command with `PreMigrateStepError` before any migration runs;
  later steps do not run, and the step's task ends as failed. A step that can live with a problem calls
  `progress.Log(ProgressTask::LogLevel::Warning, ...)` and returns normally; the migrations then continue.
- **Cancellation:** `RunPreMigrateSteps` checks `IsCancellationRequested()` before and after each step and
  returns `PreMigrateStepsOutcome::Cancelled`; the caller then applies no migration.
- **Lifetime:** a step is code of its plugin. Hosts call `RemoveAllPreMigrateSteps()` before running post-init
  hooks again (a reconnect) and before unloading a plugin, so a step is never registered twice nor outlives
  its library.
- **`requiresBackup`:** an optional predicate in `PreMigrateStepOptions`, evaluated on the migration
  connection before the run, says whether this run of the step demands a backup (see
  [Backup requirement](#backup-requirement)). Hosts evaluate it on every check, not only before a
  run (dbtool-gui after each connect, run and backup), and on whatever thread they check from, a
  worker or a GUI's own thread. Keep it reasonably cheap, and free of thread affinity.

```cpp
LIGHTWEIGHT_MIGRATION_PLUGIN_POSTINIT(connection, manager)
{
    if (NeedsTextWidening(connection))
        manager.AddPreMigrateStep("Widen text columns",
                                  { .requiresBackup = [](SqlConnection&, MigrationManager& m) {
                                        return !m.UnicodeUpgradeTables(ExecutionMode::DryRun).columns.empty();
                                    } },
                                  [](SqlConnection&, MigrationManager& m, ProgressTask& progress, ExecutionMode mode) {
                                      std::ignore = m.UnicodeUpgradeTables(mode, &progress);
                                  });
}
```

### Backup requirement

Work that is hard to undo can demand a backup of the database first. Three things can:

- a migration: `MigrationBase::RequiresBackup()`, set through `MigrationMetadata::requiresBackup`;
- a release, as shorthand for all of its migrations:
  `LIGHTWEIGHT_SQL_RELEASE("3.0.0", 20260501120000, { .requiresBackup = true });`
  (or `MigrationManager::RegisterRelease(version, timestamp, { .requiresBackup = true })`);
- a pre-migrate step whose `requiresBackup` predicate returns true.

`MigrationManager::BackupRequirementFor(toRun)` answers whether the work a command is about to run needs a
backup and whether one exists. **Only the work the command will run counts:** pass all pending migrations
for `migrate`, the pending ones up to the release for `migrate-to-release`, the named one for `apply`.
Step predicates are evaluated by that call, on the migration connection. A predicate that throws makes
the call throw.

```cpp
auto const pending = std::vector<MigrationTimestamp> { /* what the command will run */ };
auto const requirement = manager.BackupRequirementFor(pending);
if (requirement.required && !requirement.satisfied)
{
    // requirement.reasons: `release 3.0.0`, `migration 20260501120000 "Add orders"`, `step "Widen text columns"`
}
```

| Member | Meaning |
|--------|---------|
| `required` | Something demands a backup. |
| `reasons` | What demands it, in this order: releases, migrations, steps. A migration whose release already demands one is not named again. |
| `satisfied` | True when nothing is required; otherwise the newest `backup` or `restore` record covers the database's current state. |
| `lastBackup` | The newest `backup` or `restore` record; `waived` rows are skipped. |

When nothing demands a backup, neither `schema_backups` nor `schema_migrations` is read or created.

**Freshness rule** (`BackupRecordCovers`): a backup that saw exactly the current migration history covers.
`ReadMigrationHistoryState` returns a digest: the SHA-256 of the physical `schema_migrations` rows sorted
by version, one `<version>|<applied_at>` line each (`applied_at` as milliseconds since the Unix epoch,
empty when null; the virtual-applied overlay does not count). A `backup` or `restore` record covers when
its stored digest equals the current one, so any migration applied, re-applied, rolled back or re-stamped
since changes the result. Only values read from the database are compared; `created_at` is informational.
A `waived` row (or any unknown kind) never covers.

A record is built from a `MigrationHistoryState` (`BackupRecord::observedState`), never from a clock. Read
the state before the backup reads any data, and for a restore after it finished.

Only backups recorded by Lightweight's tools (`dbtool`, `dbtool-gui`) count, because only they write
`schema_backups` rows. An archive made by other means satisfies nothing.

> **The migration lock stops other migrations, not the application's own writes made between the backup
> and the migration. Stop the application during such an upgrade.**

### Applying Migrations Programmatically

```cpp
#include <Lightweight/SqlMigration.hpp>

using namespace Lightweight::SqlMigration;

// Get the singleton instance
auto& manager = MigrationManager::GetInstance();

// Create the schema_migrations table if it doesn't exist
manager.CreateMigrationHistory();

// Apply all pending migrations
size_t applied = manager.ApplyPendingMigrations(
    [](MigrationBase const& m, size_t current, size_t total) {
        std::println("[{}/{}] Applying {} - {}",
            current + 1, total, m.GetTimestamp().value, m.GetTitle());
    }
);

std::println("Applied {} migrations", applied);
```

### Status & Verification

```cpp
// Get migration status summary
auto status = manager.GetMigrationStatus();
std::println("Applied: {}, Pending: {}", status.appliedCount, status.pendingCount);

// Verify checksums of applied migrations
auto mismatches = manager.VerifyChecksums();
for (auto const& result : mismatches) {
    if (!result.matches) {
        std::println("Checksum mismatch for {}: stored={}, computed={}",
            result.timestamp.value, result.storedChecksum, result.computedChecksum);
    }
}
```

The checksum of a migration is computed from the steps that `Up()` declares, not from the SQL they
become. So it is the same on SQLite, SQL Server and PostgreSQL, and a Lightweight release that
generates other SQL for the same steps does not change it. `RawSql` steps count with their text as
written. `migration.ComputeChecksum()` returns it.

Earlier releases stored a checksum of the generated SQL. `VerifyChecksums` still accepts it while the
migration generates the same SQL, so upgrading needs no action. `RewriteChecksums` (`dbtool
rewrite-checksums`) replaces it by the new one; see
@ref checksum-mismatches "dbtool: Checksum Mismatches".

### Comparing with the database

`CompareWithDatabase()` returns how the database differs from what the applied migrations produce, without
changing anything. `dbtool diff` prints it (see [dbtool.md](dbtool.md#diff), which also lists what is not compared).

```cpp
auto const comparison = manager.CompareWithDatabase();
for (auto const& difference: comparison.differences)
    std::println("{} {}: declared '{}', database has '{}'",
        difference.table.table, difference.column, difference.declared, difference.existing);
```

`PlanDatabaseChanges()` returns the comparison together with the migration steps that make another database follow
these changes, and with notes about what the steps cannot express. `dbtool generate` writes them as a migration
source file (see [dbtool.md](dbtool.md#generate-title)).

### Compatibility Flags

Some databases predate the migration set — they were created by older tooling and differ from
what the migrations declare. A *compat policy* returns, per migration, a set of opt-in flags that
relax strict rendering for exactly those migrations. Migration plugins usually install one; it can
also be set directly:

```cpp
manager.SetCompatPolicy([](SqlMigration::MigrationBase const& migration) {
    return std::set<std::string> { std::string(CompatFlagFkMatchReferencedTextName) };
});
```

| Flag | Effect |
|------|--------|
| `lup-truncate` | String values in `Insert` / `Update` steps are truncated to the destination column's width, with a warning, instead of failing. |
| `fk-match-referenced-text` | A foreign-key column declared by `CreateTable` / `AlterTable` (`AddForeignKeyColumn`) takes the narrow/wide variant of the column it references when the two differ only in that respect (`CHAR(n)`↔`NCHAR(n)`, `VARCHAR(n)`↔`NVARCHAR(n)`). The referenced column's type is read from the live database (or from an earlier migration of the same run), and each change is logged as a warning. SQL Server only — PostgreSQL and SQLite store both kinds the same way. |

Flags only change the SQL sent to the database. Checksums are computed from the migration as
declared, so the same migration has the same checksum on every database.

A policy installed by a plugin is code from that plugin's library. `dbtool` and `dbtool-gui`
clear the policy, the migrations and the releases before they unload plugins
(`Lightweight::Tools::UnloadPlugins`): at exit, after a failed plugin load, and in `dbtool-gui`
whenever it reloads the plugin list, where the reloaded plugins' static initializers install
their policy again. A host that loads plugins itself must do the same, or the manager calls into
an unloaded library: at the next migration it applies, or in its destructor when the process exits.

### Preview (Dry-Run)

Generate SQL without executing:

```cpp
auto statements = manager.PreviewPendingMigrations(
    [](MigrationBase const& m, size_t i, size_t n) {
        std::println("-- Migration: {} - {}", m.GetTimestamp().value, m.GetTitle());
    }
);

for (auto const& sql : statements) {
    std::println("{};", sql);
}
```

### Rollback

Revert migrations:

```cpp
// Revert a single migration
auto const* migration = manager.GetMigration(MigrationTimestamp { 20260126120000 });
if (migration) {
    manager.RevertSingleMigration(*migration);
}

// Revert all migrations after a timestamp
auto result = manager.RevertToMigration(
    MigrationTimestamp { 20260101000000 },
    [](MigrationBase const& m, size_t i, size_t n) {
        std::println("Rolling back {} - {}", m.GetTimestamp().value, m.GetTitle());
    }
);

if (result.failedAt) {
    std::println("Failed at {}: {}", result.failedAt->value, result.errorMessage);
}
```

`RevertToMigration` takes a third, optional argument: a function that returns `true` when the rollback should
stop. It is asked before each migration, and `result.stopped` tells that it did. A migration that is not
applied is not reverted, and neither is one that another applied migration still depends on.

### Mark as Applied

Mark a migration as applied without executing:

```cpp
auto const* migration = manager.GetMigration(MigrationTimestamp { 20260126120000 });
if (migration) {
    manager.MarkMigrationAsApplied(*migration);
}
```

## Migration Tracking

### schema_migrations Table

Lightweight automatically creates a `schema_migrations` table to track applied migrations:

| Column | Type | Description |
|--------|------|-------------|
| version | BIGINT | Migration timestamp |
| checksum | VARCHAR(64) | SHA-256 checksum of migration SQL |
| applied_at | DATETIME | When the migration was applied |

### schema_backups Table

`dbtool` and `dbtool-gui` append a row to `schema_backups` after a verified backup taken to cover a migration
(`dbtool migrate --backup-to`, `dbtool backup --record`, dbtool-gui's "Back up now" and "back up first"), after
a restore, and when a run goes ahead without a required backup because the user waived it. A plain backup
is a read of the database and writes nothing into it. The table is created on first use
and dropped by `HardReset` (its rows describe the migration state being discarded). Read and write it with
`ReadLatestBackupRecord` / `WriteBackupRecord`; see [Backup requirement](#backup-requirement) for how it is used.

| Column | Type | Description |
|--------|------|-------------|
| id | BIGINT | Assigned by the database; the newest record has the highest |
| created_at | DATETIME | Informational, UTC: for a backup when it started reading the database, for a restore when it finished |
| archive_file_name | NVARCHAR(255) | Archive name without its directory; empty for `waived` |
| archive_sha256 | VARCHAR(64) | SHA-256 of the archive file, lowercase hex; empty for `waived` |
| last_migration | BIGINT | Highest version in `schema_migrations` at `created_at`; null when there was none |
| migration_state_digest | VARCHAR(64) | Digest of the `schema_migrations` history the backup saw (read before it started; a restore: after it finished) |
| tool_version | VARCHAR(128) | The tool that wrote the row, e.g. `dbtool 1.2.3` |
| kind | VARCHAR(16) | `backup`, `restore` or `waived` |

### Concurrency Control

Use `SqlScopedLock` (the generic distributed-lock RAII type) to prevent
concurrent migrations:

```cpp
#include <Lightweight/SqlScopedLock.hpp>

auto& connection = manager.GetDataMapper().Connection();
SqlScopedLock lock { connection, "lightweight_migration", std::chrono::seconds(30) };
manager.ApplyPendingMigrations();
// Lock released automatically at scope exit.
```

`SqlScopedLock` is **not migration-specific** — any caller that needs a
named cross-process token can use it (cron leadership, "only one worker
processes batch X", queue ownership, …). Pick any string for the lock
name; two processes that pass the same string will serialise on it.

For structured error handling — distinguishing timeout from deadlock
from driver error programmatically — use the non-throwing
`SqlScopedLock::TryConstruct(connection, name, timeout)` factory, which
returns `std::expected<SqlScopedLock, SqlLockError>`.

The dialect-specific primitive is selected automatically by the active
`SqlQueryFormatter`:
- **SQL Server**: `sp_getapplock` / `sp_releaseapplock`
- **PostgreSQL**: `pg_advisory_lock` / `pg_advisory_unlock`
- **SQLite**: `_lightweight_locks` table guarded by a unique constraint

On SQLite the lock is a row, which a rollback would take away again. So a lock cannot be taken there inside of a
transaction: `SqlScopedLock` throws, and `TryConstruct` returns `SqlLockFailureReason::ParameterError`. Take the lock
first and begin the transaction afterwards, on every database.

On SQLite the bookkeeping table `_lightweight_locks` is treated as
infrastructure — `dbtool hard-reset` drops it alongside
`schema_migrations` rather than mistaking it for user data.

## Best Practices

1. **Always write Down()** - Even if rollback is unlikely, having a Down() implementation enables recovery from mistakes.

2. **Test migrations on a copy** - Apply migrations to a test database before production.

3. **Use descriptive titles** - Migration titles should explain the purpose:
   ```cpp
   LIGHTWEIGHT_SQL_MIGRATION(20260126120000, "Add email verification fields to users")
   ```

4. **Keep migrations small** - One logical change per migration is easier to understand and rollback.

5. **Never modify applied migrations** - Instead of editing an existing migration, create a new one. Checksums will detect modifications.

6. **Use conditional operations** - Use `IfNotExists`/`IfExists` variants when idempotency is important.

7. **Backup before migrating** - Use `dbtool migrate --backup-to <file>` (or `dbtool backup --record` before `migrate`) when applying migrations to production.

8. **Review dry-run output** - Always preview migrations with `--dry-run` before applying:
   ```bash
   dbtool migrate --dry-run
   ```

## See Also

- [dbtool.md](dbtool.md) - Command-line tool for managing migrations
- @ref Lightweight::SqlMigrationQueryBuilder - Query builder API reference
- @ref Lightweight::SqlMigration::MigrationManager - Migration manager API reference
