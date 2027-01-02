# dbtool - Database Management CLI

## Overview

`dbtool` is a command-line utility for managing database migrations and performing backup/restore operations.
It works with any ODBC-compatible database including SQLite, SQL Server, and PostgreSQL.

Key features:
- Apply, rollback, and manage SQL migrations
- Full database backup with compression
- Selective table backup and restore
- Parallel processing for large databases
- Checksum verification for migration integrity

## Installation

### Pre-built installers

Released artifacts ship `dbtool` and `dbtool-gui` together with every runtime
DLL or shared object they need. They do **not** include an ODBC driver — you
must install the appropriate driver for your database separately (e.g.,
Microsoft ODBC Driver for SQL Server, PostgreSQL ODBC, or SQLite ODBC).

`dbtool-gui` additionally offers **managed backups**: pick a single folder on
the Settings page and the Backups page keeps one `<profile>.zip` per
configured profile there, with one-click "back up all", safe atomic
overwrite, and restore into any profile or an ad-hoc connection string. See
`src/tools/dbtool-gui/README.md` for details; this is a GUI-only convenience
layer over the same `backup`/`restore` primitives described below.

| Platform           | Artifact                          | Install command                                     |
|--------------------|-----------------------------------|------------------------------------------------------|
| Windows (x86_64)   | `Lightweight-<version>-win64.msi` | `msiexec /i Lightweight-<version>-win64.msi`         |
| Debian / Ubuntu    | `lightweight_<version>_amd64.deb` | `sudo dpkg -i lightweight_<version>_amd64.deb`       |
| Fedora / RHEL      | `lightweight-<version>.x86_64.rpm`| `sudo dnf install lightweight-<version>.x86_64.rpm`  |
| Portable (Linux)   | `Lightweight-<version>-Linux.tar.gz` | extract anywhere; run from `bin/`                  |

Windows installs into `C:\Program Files\Lightweight\bin\`. Linux packages
install into `/usr/bin/` with `Lightweight.so.<version>` under `/usr/lib/`.

### Building from source

```bash
cmake --preset clang-release
cmake --build out/build/clang-release --target dbtool
```

The binary will be located at `out/build/clang-release/src/tools/dbtool/dbtool`.

### Producing the installer locally

```bash
# Linux (TGZ + DEB + RPM)
cmake --preset gcc-release
cmake --build --preset gcc-release
cpack --preset gcc-release

# Windows (WiX MSI)
cmake --preset clangcl-release -DLIGHTWEIGHT_BUILD_GUI=ON
cmake --build --preset clangcl-release
cpack --preset clangcl-release
```

The resulting artefacts land in `out/package/<preset>/`.

## Configuration

### Connection String

dbtool requires a database connection string. The first of these that supplies one wins:

1. **Command-line option**: `--connection-string "..."`.
2. **A named profile**: `--profile <NAME>`, from `--config <FILE>` or from the `dbtool.yml` files
   that discovery merges (see below).
3. **An explicit config file**: `--config <FILE>` without `--profile` uses that file's `defaultProfile`.
4. **Environment variable**: `SQL_CONNECTION_STRING`, then `ODBC_CONNECTION_STRING`.
5. **A discovered config file**: the `defaultProfile` of the `dbtool.yml` files that discovery merges.

The settings of a profile (`schema`, `pluginsDir`, `backupDir`) and the file-wide defaults that
stand in for them (`defaultPluginsDir`, `defaultBackupDir`) apply only when that profile is
selected: named by `--profile`, the default of `--config`, or the discovered default that supplies
the connection. `--connection-string` without `--profile` applies no profile. When the environment
variable overrides a discovered `defaultProfile`, neither that profile's settings nor the file's
`defaultPluginsDir` / `defaultBackupDir` apply, so plugins come from `--plugins-dir` or the current
directory. A discovered profile without a connection of its own (for example a legacy file with
only `PluginsDir`) still applies. A file that sets no `defaultProfile` uses its first profile as
the default.

**Commands that write never use a discovered `defaultProfile`.** Only rule 5 is implicit: a
`dbtool.yml` next to the executable, in one of its parent directories or in the per-user location
can point at a database you did not mean. So a command that can change the database refuses a
target that only rule 5 supplies, names the target and the file, and exits non-zero; pass
`--profile`, `--config` or `--connection-string`, or set `SQL_CONNECTION_STRING`. These commands
are `migrate`, `migrate-to-release`, `apply`, `rollback`, `rollback-to`, `rollback-to-release`,
`mark-applied`, `rewrite-checksums`, `hard-reset`, `unicode-upgrade-tables`, `restore` and `exec`.
With `--dry-run`, `migrate`, `migrate-to-release`, `rewrite-checksums`, `hard-reset`,
`unicode-upgrade-tables` and `restore` only read, and `status`, `list-pending`, `list-applied`,
`releases`, `diff`, `generate` and `backup` always do.

**A plugin post-init hook counts as writing.** Every command that loads migration plugins
(`status`, `list-pending`, `list-applied`, `releases`, `diff`, `generate` and every migration command, `--dry-run`
included) runs each plugin's `LIGHTWEIGHT_MIGRATION_PLUGIN_POSTINIT` hook against the database
first, and a hook may write (for example, one that seeds reference data). So a read-only
command uses a discovered `defaultProfile` only when no loaded plugin exports a post-init hook;
otherwise it refuses, names the plugins, and exits non-zero. The hooks are never skipped
instead, because a bridging hook changes what `status` reports. Choose a target explicitly, or use
a `--plugins-dir` without those plugins. `backup` and `restore` load no plugins.

Against a discovered target dbtool itself creates no missing SQLite database file or folder (the
SQLite ODBC driver may still create an empty file when it connects, as it always did), and it
does not encrypt a plaintext password in that `dbtool.yml` (see
[Profile passwords](#profile-passwords)).

Before it starts, a command that writes prints its target to stderr: server, port, database or
DSN, and where the target came from (never a password):

```
Target: server 127.0.0.1,1444, database inventory (from profile 'inventory' from D:\cfg\dbtool.yml (--config))
Target: database D:\data\b.db (from environment variable SQL_CONNECTION_STRING)
```

`--profile` that no config file defines is an error, also when no `dbtool.yml` is found at all.

### Where dbtool finds `dbtool.yml`

With `--config <FILE>`, dbtool uses exactly that file (a missing file is an error); nothing is
searched and nothing is merged.

Otherwise dbtool **merges several files**, nearest first:

1. every `dbtool.yml` in the directory of the `dbtool` executable and in each of its parent
   directories, up to the filesystem root. A file whose top level sets **`root: true`** ends the
   search: it is loaded, nothing above it is, and the per-user file is not either;
2. the per-user file, as the last layer, only when no loaded file set `root: true`:
   `~/.config/dbtool/dbtool.yml` (Linux/macOS, honouring `$XDG_CONFIG_HOME`) or
   `%APPDATA%\dbtool\dbtool.yml` (Windows). When `LIGHTWEIGHT_DBTOOL_USER_CONFIG_DIR` is set to an
   absolute directory, the per-user file is `dbtool.yml` in that directory instead.

The nearest file wins, per profile name and per file-wide value (`defaultProfile`,
`defaultPluginsDir`, `defaultBackupDir`). A profile from a nearer file replaces a same-named one
from a farther file as a whole; its fields are never mixed. A `defaultPluginsDir` list is not
concatenated across files either. Relative directories (`pluginsDir`, `backupDir`,
`defaultPluginsDir`, `defaultBackupDir`) resolve against the directory of the file they are
written in.

> **Changed:** the current directory and its parents are no longer searched. A project that keeps
> a `dbtool.yml` at its root must now pass it with `--config`, or name its profiles in a file
> above the executable or in the per-user file. Relative `pluginsDir`, `defaultPluginsDir`,
> `backupDir` and `defaultBackupDir` values now resolve against the directory of the `dbtool.yml`
> they are written in — also for a `--config` file — instead of the working directory.

This lets several installations share one set of profiles while each keeps its own plugins:

```
/opt/acme/dbtool.yml               ← root: true; profiles shared by every installation
/opt/acme/app-a/dbtool.yml         ← defaultPluginsDir: ./plugins
/opt/acme/app-a/dbtool(.exe)
/opt/acme/app-b/dbtool.yml         ← defaultPluginsDir: ./plugins
/opt/acme/app-b/dbtool(.exe)
```

`app-a` uses `/opt/acme/app-a/plugins` with the shared profiles, `app-b` its own plugins with the
same profiles. A profile's own `pluginsDir` still beats `defaultPluginsDir`, so a shared profile
that sets `pluginsDir` pins every installation to that directory; leave it unset on shared
profiles.

**Deploying shared profiles.** For a layout like the one above:

- Put `root: true` in a file the installation owns — the shared profiles file, or each
  installation's own file if it should not share. Without it, every `dbtool.yml` further up (up to
  the filesystem root) and the per-user file are merged too, and any of them can supply a
  `defaultPluginsDir`, i.e. decide which plugin code dbtool loads.
- Leave `pluginsDir` unset on shared profiles; each installation names its plugins with
  `defaultPluginsDir` in its own file.
- Write every layered file in the multi-profile shape (see
  [Configuration File Format](#configuration-file-format)). A file in the legacy single-profile
  shape is a profile named `default` plus an implicit `defaultProfile: default`: its `PluginsDir`
  belongs to that profile only (it is not a `defaultPluginsDir`), and as a nearer layer its
  implicit default shadows the shared file's `defaultProfile`. Legacy files keep working on their
  own.

**Where writes go.** `add-profile` without `--config` writes a new profile into the `root: true`
file when one was loaded, otherwise into the per-user file (created if missing) — even when files
were found above the executable. Replacing an existing profile (`--force`) and encrypting a
plaintext password write to the file the profile came from. Only that one file is edited, with
its comments and formatting kept. When `--set-default` writes `defaultProfile` into a file while
a nearer file sets its own, the nearer one still wins and `add-profile` warns about it.

`LIGHTWEIGHT_DBTOOL_CONFIG_SEARCH_DIR`, when set, replaces the executable's directory as the start
of the search; it is meant for tests and scripted runs, which can also point
`LIGHTWEIGHT_DBTOOL_USER_CONFIG_DIR` at an empty directory to stay off the user's own file. A
relative value of either resolves against the working directory.

`dbtool list-profiles` shows the merged files in precedence order and which file each profile
came from; `--verbose` prints the files for every other command. `dbtool-gui` uses the same
lookup unless a profile-store path is set in its Settings.

An application can read and write the same profiles through the installed `Lightweight::Profiles`
library; see [profiles-library.md](profiles-library.md). Its writes use the same in-place fallback as
`add-profile`: when `dbtool.yml` is writable but its directory is not, the file is rewritten in place
(not atomically, and through a symlink) instead of failing.

### Configuration File Format

Legacy single-profile shape (still supported):

```yaml
ConnectionString: "DRIVER=SQLite3;Database=mydb.db"
PluginsDir: ./plugins
Schema: myschema
```

Multi-profile shape:

```yaml
defaultProfile: prod
defaultPluginsDir: ./plugins        # store-wide fallback for any profile
                                    # that omits its own `pluginsDir`;
                                    # relative to this file's directory
defaultBackupDir: /var/backups/lightweight  # store-wide fallback backup folder
profiles:
  prod:
    schema: dbo
    backupDir: /var/backups/lightweight/prod  # per-profile override of defaultBackupDir
    connectionString: "DRIVER={ODBC Driver 18 for SQL Server};Server=...;Database=prod"
  dev:
    pluginsDir: ./dev-plugins       # per-profile override
    connectionString: "DRIVER=SQLite3;Database=dev.db"
```

`defaultPluginsDir` also accepts a YAML sequence to fan out plugin discovery
across multiple directories — handy when a vendor ships a shared plugin set
under one prefix and the operator keeps local overrides under another:

```yaml
defaultPluginsDir:
  - ./plugins                       # local / operator-owned plugins
  - /opt/lightweight/plugins        # vendor-shipped baseline
```

When the same plugin filename appears in more than one of those directories,
dbtool keeps the file with the newest modification time and discards the
others — so dropping a fresher build into `./plugins` reliably shadows the
baseline copy without having to rebuild the YAML. Filename comparison is
case-insensitive on Windows and case-sensitive elsewhere; when two
same-named files share the same modification time, the directory listed
earlier in the sequence wins.

Plugins load in a fixed order: directory by directory in the order they are
listed, and within one directory by file name, compared ordinally (character
code by character code, so case-sensitively: `Zeta` sorts before `alpha`). A
plugin that shadows a same-named one from an earlier directory loads in the
place of the one it shadows. The order in which the filesystem lists a
directory plays no part, so the load order is the same on every machine.

Pass `--verbose` (`-v`) to see one stderr line per discarded duplicate, e.g.:

```
plugin 'pricing.dll' from ./plugins/pricing.dll shadowed by /opt/lightweight/plugins/pricing.dll (newer mtime)
```

The effective plugin directory for a given run resolves as: `--plugins-dir`
CLI option → profile's own `pluginsDir` → top-level `defaultPluginsDir`
(possibly a list) → current working directory. The profile and file steps apply only when the
file's profile is selected (see [Connection String](#connection-string)): not with
`--connection-string` alone, and not when `SQL_CONNECTION_STRING` overrides a discovered
`defaultProfile`.

#### Backup folder (`defaultBackupDir` / `backupDir`)

`defaultBackupDir` names a folder backups are written to, and a profile can override it with its
own `backupDir`. This lets a deployment (an installer, say) pre-configure where backups go, so
`dbtool` and `dbtool-gui` use the same folder without every user setting it up. The effective
folder resolves like `pluginsDir`: the profile's own `backupDir` → top-level `defaultBackupDir` →
none (the behaviour described below for `--output`).

- [`dbtool backup`](#backup) uses it for a bare file name in `--output`, or for a generated name
  when `--output` is omitted. A path with a directory part is used exactly as given. The folder is
  created when it is missing.
- `dbtool-gui` uses `defaultBackupDir` as its default backup folder, unless a folder was chosen in
  its Settings. It keeps every profile's archive in one folder, so a per-profile `backupDir` is
  not used there.
- As with the other profile defaults, a run that gives `--connection-string` without `--profile`
  applies no profile and therefore no backup folder.
- Relative paths resolve against the directory of the `dbtool.yml` they are written in (also for a
  `--config` file). Before layered discovery they were relative to the working directory.

### Profile passwords

A profile can carry its password in `dbtool.yml`. dbtool stores it **encrypted**:

```yaml
profiles:
  prod:
    connectionString: "DRIVER={ODBC Driver 18 for SQL Server};Server=db;Database=prod;UID=deploy"
    password: "enc:v1:q8x0...=="
```

You never need to produce the `enc:` value by hand:

- **`dbtool add-profile`** prompts for the password and writes the profile with it encrypted (see
  [add-profile](#add-profile)).
- **Plaintext is upgraded automatically.** If you write `password: hunter2`, dbtool uses it as is
  and — once a connection with it has succeeded — rewrites that one value in place as `enc:...`.
  The value is rewritten in the file the profile came from; the rest of that file (comments,
  ordering, formatting) is left untouched. A password that fails to
  connect is left alone. A `dbtool.yml` that was only discovered, and whose default profile is
  therefore no target for writing commands, is not rewritten either; name it with `--config` or
  the profile with `--profile` to upgrade it. If the file is read-only, dbtool warns that the
  password stays plaintext on disk and carries on. If the file lives in a git repository, dbtool
  warns that the old plaintext may remain in its history — change the database password in that
  case.
  dbtool-gui follows the same rule: it encrypts the value as soon as a connection with it succeeds,
  whether that is its interactive connect or the start of a managed backup or restore.

`password` and `secretRef` are mutually exclusive. `secretRef` (`env:`, `file:`, `stdin:`) remains
the choice for secrets that must not be in the file at all. `list-profiles` shows each profile's
`AUTH` as `encrypted`, `plaintext`, `secretRef` or `-`.

#### Security model

Values are encrypted with AES-256-CBC + HMAC-SHA256 (encrypt-then-MAC) using only the operating
system's cryptography (Windows CNG, OpenSSL libcrypto on Linux, CommonCrypto on macOS). The master
key is built into official dbtool / dbtool-gui binaries by CI; nothing on the user's machine is
needed, so the same `dbtool.yml` works on every machine.

| Someone who has… | can read the password? |
|---|---|
| only the `dbtool.yml` (repository, share, ticket, screenshot) | No |
| the dbtool source code | No — the key is not in the repository |
| modified an `enc:` value | No — tampering is detected and the connection is refused |
| an official dbtool / dbtool-gui binary | **Yes** — the key is embedded in it |

In other words, the encryption keeps passwords out of plain sight in configuration files; it is
not a vault. Use `secretRef` when holders of the binary must not be able to recover a password.

Builds made without the CI key (local developer builds, forks, distribution packages) use a public
development key and write `enc:dev:...` values. Official builds refuse those with a clear message;
re-run `dbtool add-profile --force`, or replace the value with the plaintext password so it is
re-encrypted on the next connect.

#### Providing the master key at build time

The key ring is read when CMake configures the project, in exactly one of two ways:

| Input | Typical use |
|---|---|
| `DBTOOL_MASTER_KEYS` environment variable: `id=<64 hex>[,id=<64 hex>...]` | GitHub Actions secret exported to the configure step |
| `-DDBTOOL_MASTER_KEYS_FILE=<path>` (or the env var of the same name): a file with one `id=<64 hex>` per line | GitLab "File" variables; package ports (vcpkg/Conan) that strip the environment but forward CMake options |

Generate a key with `openssl rand -hex 32`. Ids are `[a-z0-9]`, at most 16 characters; `dev` is
reserved. The first entry encrypts and every entry decrypts, so to **rotate**, prepend a new key
(`v2=...,v1=...`), ship that build, then re-encrypt profiles at leisure. Only the file *path* is
stored in `CMakeCache.txt`; the keys only land in a generated header inside the build tree, which
is never installed. Configuring with neither input prints
`dbtool: no master key provided - using the public development key`. A build tree that was once
configured with a key ring refuses to be re-configured without one (so an automatic re-configure
cannot silently produce a development-key build); use a fresh build directory, or
`-U DBTOOL_KEYRING_WAS_RELEASE`, when you really want that.

### Inspecting configured profiles

Use `list-profiles` to enumerate every profile of the merged configuration files. The command does not open a database connection, so it works against
any platform. Values of `PWD=` / `Password=` inside a profile's raw
`connectionString` are redacted to `***` in the output:

```bash
$ dbtool list-profiles
Profiles (merged from 2 file(s)):
  /opt/acme/app-a/dbtool.yml (executable directory)
  /opt/acme/dbtool.yml (executable directory) (root)

NAME  DEFAULT  CONNECTION                            AUTH       SCHEMA  PLUGINSDIR               BACKUPDIR                      FILE
prod  *        DRIVER={ODBC Driver 18 for SQL Se...  encrypted  dbo     /opt/acme/app-a/plugins  /var/backups/lightweight/prod  /opt/acme/dbtool.yml
dev            DRIVER=SQLite3;Database=dev.db        -                  /opt/acme/dev-plugins    /var/backups/lightweight       /opt/acme/dbtool.yml
```

The header lists the merged files nearest first, how each was found, and marks the one that set
`root: true`. `BACKUPDIR` is the profile's effective backup folder: its own `backupDir`, else
`defaultBackupDir`. `FILE` is the file the profile came from.

Use `--config <FILE>` to inspect a non-default configuration file. When no
config file is found, `list-profiles` prints where it looked and exits successfully.

### Database-Specific Connection Strings

**SQLite:**
```
DRIVER=SQLite3;Database=/path/to/database.db
```

**SQL Server:**
```
DRIVER={ODBC Driver 18 for SQL Server};Server=localhost;Database=mydb;UID=sa;PWD=password;TrustServerCertificate=yes
```

**PostgreSQL:**
```
DRIVER={PostgreSQL Unicode};Server=localhost;Port=5432;Database=mydb;Uid=postgres;Pwd=password
```

## Migration Commands

### new-migration \<TITLE\>

Creates an empty migration source file, with its timestamp filled in, and prints its path. It needs no
database and no profile:

```bash
dbtool new-migration "Add users table" --output-dir migrations
# migrations/20261105213000_add_users_table.cpp
```

```cpp
#include <Lightweight/SqlMigration.hpp>

using namespace Lightweight::SqlColumnTypeDefinitions;

LIGHTWEIGHT_SQL_MIGRATION(20261105213000, "Add users table")
{
    // Describe the schema change on `plan`, for example:
    //     plan.CreateTable("users").PrimaryKeyWithAutoIncrement("id").RequiredColumn("email", Varchar(255));
    // Remove the line below once `plan` is used. See docs/sql-migrations.md.
    static_cast<void>(plan);
}
```

- The timestamp is the current time in **UTC**, so developers in different time zones sort consistently.
  When a file in the target directory already starts with that timestamp or a later one, the new
  timestamp is one second after the latest of them: timestamps stay unique and increasing there.
- The file goes into the current directory, or into `--output-dir`, which must exist. It is a plain
  source file: add it to your plugin's build yourself, and keep `LIGHTWEIGHT_MIGRATION_PLUGIN()` in exactly
  one source file of the plugin (see [Plugin System](#plugin-system)).
- The file name holds the title's ASCII letters and digits, lowercased, joined by `_` and cut at 64
  characters. The title itself is kept in full in the source.
- A blank title and a title with control characters are refused. Nothing is overwritten.

This is a scaffold: it does not compare your records with the database, and writes no schema change for you.

### migrate

Apply all pending migrations:

```bash
dbtool migrate --connection-string "DRIVER=SQLite3;Database=test.db"
```

Use `--dry-run` to preview SQL without executing:

```bash
dbtool migrate --dry-run --connection-string "..."
```

Only the SQL and its comments go to stdout; everything else, such as the plugins that are loaded, goes to
stderr. So `dbtool migrate --dry-run > plan.sql` writes a file that a database shell can run.

Use `--up-to <TIMESTAMP>` to stop after the migration of that timestamp:

```bash
dbtool migrate --up-to 20260126120000
```

Plugins may register [pre-migrate steps](#optional-pre-migrate-steps) that run before the first migration.

On success, `migrate` prints a status summary (registered, applied, pending,
latest release, checksum verdict) so you can confirm the database's current
state in a single command. If there are no pending migrations, it explicitly
reports that the database is already up to date instead of `"Applied 0 migrations."`.

#### Backup requirement

A release declared with `LIGHTWEIGHT_SQL_RELEASE(version, highestTimestamp, { .requiresBackup = true })`,
a migration whose `RequiresBackup()` returns true, or a pre-migrate step whose `requiresBackup`
predicate returns true demands a backup of the database taken after its last migration (see
[Backup requirement](sql-migrations.md#backup-requirement)). Only the work the command runs counts:
`migrate` checks every pending migration, `migrate-to-release <VERSION>` the pending ones up to that
release, `apply <TIMESTAMP>` that one migration, and each of them the steps whose predicate is true.

The requirement is met when the newest `backup` or `restore` record in `schema_backups` saw exactly
the migration history the database has now (`dbtool migrate --backup-to`, `dbtool backup --record` and
`dbtool restore` write such records, see [backup](#backup)). Otherwise the command refuses before any step or migration runs, prints what
demands the backup and how to take one, and exits with code `4`:

```
Error: release 3.0.0 requires a backup of this database taken after its last migration.
The newest backup (before-upgrade.zip, 2026-10-18 09:00:00 UTC) does not match the current migration history.
Run: dbtool migrate --backup-to <file>   or   dbtool backup --record --output <file>
Or, to migrate without a backup (recorded as waived): dbtool migrate --without-backup
```

- `--backup-to <file>` backs up the database (as `backup --output <file>` would), verifies the
  archive, records it and then migrates, all under the one migration lock the command holds. A backup
  that fails stops the command; an archive that cannot be recorded is named in the refusal, or in a
  warning when the command goes on. `migrate` takes the backup even when nothing is pending;
  `migrate-to-release` takes no backup when the database is already at or past the release, and says so.
- `--without-backup` is the only override: the command runs, prints a warning naming what it skips
  and writes a `waived` row into `schema_backups`. A `waived` row never counts as a backup later.
  It cannot be combined with `--backup-to`.
- `--dry-run` never refuses: it prints `-- Backup required: ...` and says what a real run would do
  (refuse, back up first with `--backup-to`, or migrate and record the waiver with `--without-backup`),
  and writes nothing.

> **The lock does not stop the application.** The migration lock keeps other migrations out between
> the backup and the migration, not the application's own writes. Stop the application during an
> upgrade that requires a backup, or the backup misses what it wrote in between.

#### Skipped rows

An insert declared with `Insert(...).IfNotExists({keys})` (see
[SQL Migrations](sql-migrations.md#rows-that-may-already-exist-ifnotexists)) skips its row when
the database already holds a row with the same key values. The migration still succeeds, and
dbtool prints one line per skipped row on stdout, at the default log level:

```text
Skipped existing row: <timestamp> <table> (<key>=<value>[, <key>=<value>...])
```

- `<timestamp>` is the migration's timestamp, `<table>` the table name, prefixed with
  `<schema>.` when the migration sets a schema.
- Keys appear in the order the migration lists them. Numbers are printed bare; any other value is
  single-quoted, with an embedded `'` doubled.
- The existing row is left unchanged, even when its non-key columns differ from the migration's values.
- A key value clipped by truncation (see [Compatibility Flags](sql-migrations.md#compatibility-flags)) is
  printed as it was looked up.
- The lines are printed once the migration has committed. A migration that fails rolls back, and
  its skipped rows are neither printed nor counted.

The command's summary line then adds the count, for example
`Successfully applied 3 migration(s), skipped 2 existing row(s).` The suffix
`, skipped N existing row(s)` is printed only when N > 0, and the same applies to `apply`,
`rollback`, `rollback-to`, `migrate-to-release` and `rollback-to-release`. `--dry-run` executes
nothing, so it shows the conditional `INSERT ... WHERE NOT EXISTS (...)` statement but reports no skips.

```text
[2/3] Applying 20240301000001 Seed categories
Skipped existing row: 20240301000001 Categories (Id=200)
Successfully applied 3 migration(s), skipped 1 existing row(s).
```

#### Custom default schema (`--schema`)

> **PostgreSQL and `WithSchema(...)`:** a `CreateTable` in a migration built with `WithSchema("s")`
> now creates `"s"."T"` and its indexes in that schema, where earlier releases created `"T"` in the
> `search_path` schema. Two consequences on PostgreSQL:
> - A database whose checksums were stored by such a release reports mismatches for those migrations.
>   Once it is verified, run `dbtool rewrite-checksums`.
> - A fresh `migrate` needs the schema to exist before the migration runs.

The `--schema <NAME>` flag pins the connection's default schema for the
migration runner — useful when the target database expects unqualified DDL/DML
to land in a non-default schema (e.g. `lasa` instead of `dbo` / `public`):

```bash
dbtool migrate --schema lasa --connection-string "..."
```

Per-backend behaviour:

| Backend     | What `--schema` does for migrations                                                                                              |
|-------------|-----------------------------------------------------------------------------------------------------------------------------------|
| PostgreSQL  | Emits `SET search_path TO "<schema>", public` on every new connection. The `schema_migrations` history table is created here and unqualified DDL inside migrations lands here too. |
| SQL Server  | **No session-level switch is portable.** Use the login's server-side `DEFAULT_SCHEMA` (`ALTER USER … WITH DEFAULT_SCHEMA = lasa`). `--schema` is still accepted (it qualifies table names in backup/restore archives) but does *not* relocate `schema_migrations`. |
| SQLite      | No-op — SQLite has no schema concept beyond attached databases.                                                                  |

Schema names are validated against `[A-Za-z0-9_]` to keep them safe to
interpolate into `SET search_path`. Anything else is rejected.

The same flag also applies to `apply`, `rollback`, `migrate-to-release`,
`rollback-to-release`, `status`, and the backup/restore commands (where the
schema additionally qualifies table names inside the archive).

### migrate-to-release \<VERSION\>

Apply pending migrations up to (and including) the named release. Forward-only:
if the database is already at or past the target release, the command is a
no-op and prints a hint pointing at `rollback-to-release`. Pair with
`--dry-run` (`-n`) to preview the SQL without touching the database.

```bash
dbtool migrate-to-release 1.0.0
dbtool migrate-to-release 1.0.0 --dry-run
```

The release version must match a `LIGHTWEIGHT_SQL_RELEASE(...)` declaration
shipped by one of the loaded plugins. Use `dbtool releases` to list them.

If a pending migration whose timestamp is `<= release.highestTimestamp`
declares a dependency on a migration whose timestamp is `>` the release
boundary (and is not already applied), `migrate-to-release` refuses to run
rather than applying a partial state that violates the dependency contract.

A release, migration or step among the work it runs can require a backup first; see
[Backup requirement](#backup-requirement) (`--backup-to`, `--without-backup`, exit code `4`).

### list-pending

List migrations waiting to be applied:

```bash
dbtool list-pending --plugins-dir ./plugins
```

### list-applied

List migrations that have been applied:

```bash
dbtool list-applied
```

### status

Show migration status with checksum verification:

```bash
dbtool status
```

Outputs:
- Total registered migrations
- Applied and pending counts
- Checksum mismatches (if any migrations were modified after application)

### diff

Compares the schema that the applied migrations produce with the one the database has, for example to
find what someone changed by hand:

```bash
dbtool diff
```

```
~ table users
  ~ column name:
      migrations: VARCHAR(50)
      database:   VARCHAR(80) NOT NULL
  + column note: INTEGER
  - index: (email)
+ table audit (only in the database)

4 difference(s) between the 12 applied migration(s) and the database.
```

`+` marks what only the database has, `-` what only the migrations declare, and `~` what both define
differently. The command exits with 0 when there is no difference and with 1 when there is one (or on an
error), and changes nothing.

It compares tables, columns (type, `NOT NULL`, default, auto increment), primary keys, indexes (columns, order,
uniqueness) and foreign keys (columns, `ON DELETE` / `ON UPDATE`). Types are compared as the database
spells them, so a declared `TINYINT` that PostgreSQL stores as `SMALLINT` is no difference.

It does not compare:

- pending migrations, which are listed below the differences;
- what a migration does with raw SQL, or a migration that is applied but not registered. A table made that way
  shows as only in the database, and the migrations are listed;
- the names of indexes and constraints, collations, the conditions of partial indexes, check constraints, views
  and triggers;
- tables in schemas that no migration uses; these schemas are listed. `dbtool`'s own tables are left out.

A renamed column or table shows as one that is missing and one that is new. With the compatibility flag
`fk-match-referenced-text`, a foreign-key column that took the text type of the column it refers to shows as
different, because the migration declares the other type.

### generate \<TITLE\>

Writes what [`diff`](#diff) finds as the source file of a new migration, and prints its path. Use it after
changing a database by hand, so that other databases get the same change. The database is only read:

```bash
dbtool generate "Add user notes" --output-dir migrations
# migrations/20261105213000_add_user_notes.cpp
```

```cpp
#include <Lightweight/SqlMigration.hpp>

using namespace Lightweight::SqlColumnTypeDefinitions;

LIGHTWEIGHT_SQL_MIGRATION(20261105213000, "Add user notes")
{
    // Generated by `dbtool generate` from the differences between the applied migrations and a database.
    // Check these, and write by hand what the steps below leave out:
    // - users: the new column note has the default 'none'.

    plan.AlterTable("users")
        .AddNotRequiredColumn("note", Varchar { .size = 80 });

    plan.CreateIndex("idx_users_note", "users", { "note" });
}
```

The steps lead from the migrations to the database: what only the database has is created, and **what only the
migrations declare is dropped**. Read the file before you use it. Then:

1. Add the file to your plugin's build.
2. Run `dbtool mark-applied <TIMESTAMP>` for the database it was generated from, which has the changes already.
   After that, `dbtool diff` reports none of the changes the steps declare.
3. Run `dbtool migrate` for the others.

- File name, timestamp and `--output-dir` are as for [`new-migration`](#new-migration-title). The timestamp also
  comes after every registered migration.
- Without a difference, no file is written and the command exits with 0.
- The command refuses to run while there are pending migrations, or applied ones that are not registered, because
  the steps would repeat or undo what these do. Remove by hand what a migration with raw SQL already does; such
  migrations are listed.
- A renamed table or column is written as one dropped and one new, which loses its data. A note says where that may
  be the case: use `RenameTo` or `RenameColumn` instead.
- Types are those the database reports: a `TINYINT` that PostgreSQL stores as `SMALLINT` is written as `Smallint {}`.

Notes at the top of the file list what the migration functions cannot express, or the database does not tell:

- the default of a new or changed column of an existing table, and whether it counts itself up;
- a changed primary key;
- partial indexes, indexes with descending columns, and on PostgreSQL those that are on an expression, no B-tree, have
  `INCLUDE` columns, put their NULLs elsewhere or have an operator class;
- virtual tables of SQLite;
- dropping a UNIQUE constraint;
- foreign keys of several columns, when they are dropped, have `ON DELETE` / `ON UPDATE` actions, or refer to another
  schema.

What `diff` does not compare is not in the file either.

### apply \<TIMESTAMP\>

Apply a specific migration by timestamp:

```bash
dbtool apply 20260126120000
```

`apply` has no dry run: it rejects `--dry-run` with an error instead of applying.
Use `dbtool migrate --dry-run` to preview pending migrations.

When the migration, or its release, or a pre-migrate step requires a backup, `apply` refuses without
one like `migrate`; see [Backup requirement](#backup-requirement).

### rollback \<TIMESTAMP\>

Revert a specific migration:

```bash
dbtool rollback 20260126120000
```

### rollback-to \<TIMESTAMP\>

Rollback all migrations applied after the specified timestamp:

```bash
dbtool rollback-to 20260101000000
```

The target migration itself is NOT reverted. A migration that another applied migration depends on is not
reverted before that one: the command stops with an error when the dependent migration would stay.

### mark-applied \<TIMESTAMP\>

Mark a migration as applied without executing its SQL:

```bash
dbtool mark-applied 20260126120000
```

Useful for:
- Baseline migrations when setting up an existing database
- Skipping migrations that were applied manually

### rollback-to-release \<VERSION\>

Rolls back every migration applied after the named release:

```bash
dbtool rollback-to-release 1.0.0
```

The release's own migrations are kept; only what came after is reverted.

`rollback`, `rollback-to`, `rollback-to-release`, `mark-applied`, `apply` and `exec` have no preview, so they
refuse `--dry-run`.

### releases

Lists the releases declared by the registered migrations, with each one's migration count and
whether it is fully applied:

```bash
dbtool releases
```

### rewrite-checksums

Rewrites `schema_migrations.checksum` so the stored checksums match the steps that the current code
declares:

```bash
dbtool rewrite-checksums --yes
```

The preview (`--dry-run`) lists two kinds separately. **Valid checksums of an earlier release** were
computed from the SQL and still match; replacing them is always safe. **Checksum drift** means that a
checksum no longer matches. Rewrite those **only** after a change that kept the meaning of a
migration, for example other whitespace in a `RawSql` step. If the logic actually changed, the
checksum mismatch is a real warning and rewriting it hides a genuine divergence. Because it edits
migration bookkeeping, it refuses to run without `--yes` — there is no interactive prompt, the
command simply exits. See [Checksum Mismatches](#checksum-mismatches).

### hard-reset

Drops every table the registered migrations own, plus the `schema_migrations` table and the
`schema_backups` table with all its backup, restore and `waived` records, and leaves tables it does
not own untouched:

```bash
dbtool hard-reset --yes
dbtool migrate
```

The pairing with `migrate` is the point: `hard-reset` returns the database to "no migrations
applied" so the full set can be replayed from scratch. Which tables count as migration-owned is
computed by folding the registered migration plan, not by guessing from the live schema, so user
tables survive. Like `rewrite-checksums`, it refuses to run without `--yes`.

`--dry-run` prints the three groups it computed — tables to drop, migration-declared but absent, and
user-owned tables it will preserve — and whether it would drop `schema_backups`, without touching
anything.

Two things go with the dropped tables although no migration made them, and nobody creates them again. Both are
listed, in the dry run too: views on these tables (PostgreSQL), and foreign keys that preserved tables have to them
(PostgreSQL and SQL Server).

With `--schema` on PostgreSQL, only the tables of that schema are dropped, next to those of the schemas that migrations name. Tables
of the same name in other schemas are left alone.

### unicode-upgrade-tables

Rewrites legacy `VARCHAR`/`CHAR` columns to `NVARCHAR`/`NCHAR` where the registered migrations now
declare wide types:

```bash
dbtool unicode-upgrade-tables --dry-run
dbtool unicode-upgrade-tables --yes
```

This exists for databases created before a migration switched a column to a wide type: the
migration history is already marked applied, so nothing would otherwise re-run to widen the
existing columns. Run it with `--dry-run` first to see the planned `ALTER` statements.

On SQL Server a column cannot change between narrow and wide text while anything depends on it.
The command therefore reads every dependent object from the catalog — primary-key, unique,
foreign-key (on either side, composite included), default and check constraints, indexes (with
their included columns and filters) and statistics — drops them, alters the columns and recreates
each object under its original name with its original definition, the options of an index (fill factor,
compression, duplicate handling, disabled) among them. The columns keep their collation. The dry run lists those
objects. Objects it cannot recreate safely — schema-bound views or functions, computed columns,
columnstore, XML, spatial and full-text indexes — stop the command before anything changes; drop
them, run it, and recreate them yourself.

On PostgreSQL the command likewise reads the foreign keys on the changing columns from the catalog
and recreates each under its own name with its own definition: its columns, the referenced table
with its schema, and its `ON DELETE` / `ON UPDATE` actions. So keys that another tool created
survive the upgrade unchanged. On SQLite each table is rebuilt from its own `CREATE TABLE`
statement, which keeps its keys.

The command works unit by unit, and each unit is one transaction, committed before the next one
starts. A unit is a table, together with every table a foreign key joins to it through a column
that changes, and the objects dropped and recreated for them. So no unit leaves an object dropped
behind it. The dry run prints the number of transactions and lists the units of several tables,
and the run prints a line for each committed unit.

**Progress.** A real run shows a planning spinner, then one overall bar weighted by the rows of
the planned tables (catalog estimates on SQL Server and PostgreSQL, `COUNT(*)` elsewhere; a table
whose rows cannot be read counts as indeterminate), a task per unit ("Unit k of n") and a bar per
table of the running unit with its current step. A large table's `ALTER` reports nothing while it
runs, so its bar shows elapsed time until it completes. A failing unit is marked failed. The
display follows `--progress`; a dry run only prints the plan.

Under the simple recovery model, or while log backups run during the upgrade, the transaction log
then only has to hold one unit, and the largest unit sets its peak: tables that many foreign keys
join can form one large unit. Under the full or bulk-logged recovery model without log backups, the
log keeps everything until the next log backup, as one transaction over the whole database would.

When a unit fails, it is rolled back, and the command stops with an error that names it and says
how many units were committed before it. Those stay committed. Run the command again after fixing
the cause: it reads the live schema anew, so the columns already widened are no longer in the plan
and it continues with the failed unit.

A foreign key on SQL Server needs both of its columns to have the same type. So when the command
widens a column, it also widens every column a foreign key joins to it, on either side and
transitively, even when no migration declares that column — a column left over from an older
schema, say. The dry run lists such a column as `(not declared; joined by a foreign key to
<table>.<column>)`. A joined column must have the same narrow type and size and must not be
declared with another type; otherwise the command names it and stops before anything changes.

The dry run lists each column as `<table>.<column>`. When the columns to upgrade span several
schemas, every table in the list, in the foreign-key notes and in the refusal is written as
`<schema>.<table>` instead.

Declared table and column names match the live ones without regard to case on SQLite and on SQL
Server under a case-insensitive database collation (the default; the collation is not checked),
when no live name matches exactly (within a schema); on PostgreSQL they must match exactly.

In a database whose tables span several schemas, each declared table stands for one live table,
which the command finds like this:
- the schema that `WithSchema` names;
- otherwise the first schema that holds a table of that name, in the order the connection resolves
  unqualified names: on SQL Server the login's `DEFAULT_SCHEMA` (`dbo` for a sysadmin), then `dbo`;
  on PostgreSQL the search path, which `--schema` sets (see the table above). On SQL Server
  `--schema` and the profile's schema do not change this order;
- otherwise the only schema that holds a table of that name, even one the connection does not
  resolve unqualified names through.

Run it with the application's login (on PostgreSQL, the application's `--schema`), so that it widens
the tables the application's unqualified statements reach. Tables of the same name in other schemas
are left alone, except for columns that a foreign key joins to a widened column, which are widened in
their own schema. When several schemas hold a declared name, none of them is on the connection's
resolution order and one of them has a column to widen, the command names the schemas and stops
before anything changes.

Backup and restore cover every schema. This command differs because the migrations declare each
table once.

### exec \<QUERY\>

Executes an SQL query and prints any result set:

```bash
dbtool exec "SELECT COUNT(*) FROM Users"
```

Pass `-` as the argument, or omit it entirely, to read the query from stdin:

```bash
echo "SELECT * FROM Users WHERE id = 1" | dbtool exec -
dbtool exec < query.sql
```

A text with several statements prints every result set and row count, and the command fails when any of
the statements does. A statement without a result set reports how many rows it affected. Row counts go to stderr, so
stdout holds the rows only.

SQLite takes one statement at a time: its ODBC driver refuses a text with several.

### list-profiles

Lists the profiles defined in the configuration file (see [Configuration](#configuration)):

```bash
dbtool list-profiles
```

### add-profile

Adds a profile to `dbtool.yml` with its password encrypted. With `--config`, that file (created if
missing). Otherwise the `root: true` file of the merged files, else the per-user file; with
`--force`, an existing profile is replaced in the file it came from (see
[Where dbtool finds `dbtool.yml`](#where-dbtool-finds-dbtoolyml)). A name that any merged file
already defines is refused without `--force`, naming that file. Existing comments and formatting are preserved.

```bash
# Prompts for the password (no echo) and stores it encrypted
dbtool add-profile --name prod --dsn ACME_PROD --uid deploy --set-default

# Scripted: the password is read from stdin
printf '%s\n' "$DB_PASSWORD" | dbtool add-profile --name ci \
    --connection-string "DRIVER={PostgreSQL Unicode};Server=db;Database=app;Uid=ci"
```

| Option | Meaning |
|---|---|
| `--name <NAME>` | Profile name (required) |
| `--connection-string <STR>` / `--dsn <DSN>` | Exactly one is required. A `PWD=` inside the connection string is moved into the encrypted `password` field |
| `--uid <UID>` | User name, also for a connection string that has no `UID` |
| `--schema <S>`, `--plugins-dir <DIR>`, `--backup-dir <DIR>` | Stored on the profile (`--backup-dir` becomes its `backupDir`). A relative directory is made absolute against the current directory before it is written, since relative values in `dbtool.yml` resolve against that file's directory |
| `--no-password` | Store the profile without a password |
| `--set-default` | Make it the `defaultProfile` |
| `--force` | Replace an existing profile of the same name |

Passwords are never accepted as command-line arguments.

### resolve-secret \<REF\>

Resolves a single secret reference and prints it to stdout, without connecting to any database:

```bash
dbtool resolve-secret env:DB_PASSWORD
dbtool resolve-secret file:/run/secrets/db_password
dbtool resolve-secret stdin:
```

`file:` followed by an absolute path reads that file, as container platforms mount secrets: its whole content
without the line break at its end. `file:` followed by anything else looks that name up as a key in the
per-user credentials file. A user without a home directory has no credentials file; none is read from the
working directory.

This is a debugging aid for configuration: it lets you confirm that a `env:` / `file:` / `stdin:`
reference in a profile resolves to what you expect, before a connection failure sends you looking
in the wrong place.

## Backup & Restore

### backup

Create a compressed backup of the database:

```bash
dbtool backup --output backup.zip --compression zstd --jobs 4
```

**Where the file goes.** When `dbtool.yml` names a backup folder for the selected profile
([`backupDir` / `defaultBackupDir`](#backup-folder-defaultbackupdir--backupdir)):

```bash
# a bare file name is written into that folder
dbtool backup --profile prod --output nightly.zip

# no --output: writes <profile>-<YYYYMMDD-HHMMSS>.zip (local time) into that folder
dbtool backup --profile prod

# a path with a directory part is used exactly as given
dbtool backup --profile prod --output /srv/exports/once.zip
```

The folder is created if it is missing, and the file that was written is printed. Without a
configured folder `--output` is required and is used as given.

**Compression methods:** `none`, `deflate`, `bzip2`, `lzma`, `zstd`, `xz`

**Filter tables with wildcards:**

```bash
# Backup specific tables
dbtool backup --output backup.zip --filter-tables=Users,Products

# Backup tables matching patterns
dbtool backup --output backup.zip --filter-tables="*_log,audit*"

# Backup schema-qualified tables
dbtool backup --output backup.zip --filter-tables=dbo.Users,sales.*
```

**Several schemas in one archive.** A database whose tables span several schemas, with foreign
keys between them, needs all of them in one archive, or the restore cannot recreate the foreign
keys that cross into a schema the archive lacks:

```bash
# the schemas named
dbtool backup --output backup.zip --schema dbo,sales

# every schema that holds a user table
dbtool backup --output backup.zip --all-schemas
```

`--all-schemas` leaves out the system schemas `sys`, `INFORMATION_SCHEMA` and `guest`, and those
starting with `db_` (SQL Server roles) or `pg_` (PostgreSQL catalogs). It cannot be combined with
`--schema`, and it overrides a profile's `schema`. On SQLite, which has no schemas, it writes the
ordinary single-schema archive.

Two or more schemas write a multi-schema archive (format version `2.0`, see
[sql-backup-format.md](sql-backup-format.md)), which records each table's schema and each foreign
key's referenced schema. A single `--schema X`, and no `--schema` at all, write the archive layout
they always wrote (format version `1.0`). One exception: a backup refuses tables whose archive
name or folder would collide (see below), where it used to overwrite one with the other.

**The backup writes nothing into the database, unless `--record` asks it to.** A backup is a read: by
default it neither creates `schema_backups` nor adds a row to it, so it needs no write rights and works
on a replica or a database no migration manages yet. With `--record`, after the archive is written,
`backup` verifies it against its checksums and appends a `backup` record to `schema_backups` with the
migration history it saw before it read any data, so that a later `migrate` whose work requires a
backup accepts it (see [Backup requirement](#backup-requirement)). `migrate --backup-to` does the same
under the migration lock, with no gap between backup and migration, and is the simpler way to back up
right before migrating. Even with `--record`, no record is written for `--schema-only`, for a
`--filter-tables` other than `*`, or for a target taken from a discovered `dbtool.yml`; `--verbose`
says why a backup was not recorded and, when one is written, prints its id. A `schema_backups` the user cannot
write only warns (the backup still exits `0`), and such a backup cannot satisfy a requirement. An
archive that fails verification fails the command. The record lives in the connection's default
schema, or in the schema a single `--schema` names. The archive leaves out the bookkeeping tables:
`schema_backups` itself and, on SQLite, the migration lock's `_lightweight_locks`, so a restore
never brings back old records or a held lock.

> **SQL Server and PostgreSQL without `--schema`:** the backup reads the tables of every schema but
> records none of them, and a restore puts every table into one schema. Tables of the same name in
> different schemas are refused: the backup stops and names them. For a database whose tables span
> several schemas, use `--all-schemas` or `--schema a,b`.

**A failed backup keeps the archive before it.** The archive is written to `<output>.partial` and gets its
name only when the backup is done, so a backup that stops early never replaces the good archive of the day
before. A table whose rows could not all be read is marked in the archive, and `restore` refuses that table.

**What is not archived is named.** The backup warns about each part of the schema that a restore will not bring
back: `CHECK` and exclusion constraints, `INCLUDE` columns and special methods of indexes, the precision of a
PostgreSQL `TIME(n)`, `MATCH FULL` and `DEFERRABLE` of foreign keys, defaults that draw from a sequence,
partitioning and system versioning. The rows of a partition are archived once, with the partitioned table, and
those of an inheriting table with that table.

**Values that their column's type cannot represent** are archived as text and come back in a database of the same
kind: a text in an `INTEGER` column of SQLite, `infinity` and dates before Christ of PostgreSQL. The backup finds
them with one query per table that reads the table once, except on SQL Server, which has no such values. The one
exception are binary values in a text column of SQLite: they are archived as text, with a warning.

**A filter that matches nothing is an error**, for `backup` and for `restore`.

### restore

Restore a database from backup:

```bash
dbtool restore --input backup.zip --jobs 4
```

**Restore to a different schema:**

```bash
dbtool restore --input backup.zip --schema new_schema
```

**Restore only specific tables:**

```bash
dbtool restore --input backup.zip --filter-tables=Users,Products
```

The foreign keys that other tables have to a restored table are created again after the restore. A view of
another object that depends on the table does not come back, and the restore warns about it.

**Tables whose backup failed.** An archive marks a table whose rows the backup could not all read. `restore`
does not touch such a table and exits non-zero. `--restore-failed-tables` restores the rows the archive has.

**Multi-schema archives.** An archive written with several schemas restores every table into the
schema it comes from:

- Schemas that do not exist yet are created first. Then come the tables, the data, and finally all
  foreign keys, including those that cross schemas.
- `--schema` is refused: remapping several schemas onto others is not supported. A profile's
  `schema` is ignored when it names one of the archive's schemas (compared case-insensitively), so a
  profile with `schema: dbo` restores a `dbo,sales` archive; any other profile schema is refused like
  `--schema`, before anything is touched. dbtool-gui applies the same rule to a profile's schema, and
  passes a schema typed for a custom target on, where it is refused.
- `--schema-only` and `--filter-tables` work as for any archive. A filter pattern can name the
  schema (`--filter-tables=sales.*`).
- On SQLite, which has no schemas, the archive restores only if every table name is unique across
  its schemas, compared case-insensitively as SQLite does; the tables then lose their schema.
  Otherwise the restore is refused and names the tables that occur in more than one schema.

**The restore is recorded.** After a successful restore the archive is verified and a `restore`
record with the migration history the restore left is appended to `schema_backups`, so the database
counts as backed up by that archive. The live `schema_backups` is never replaced: a restore skips the
bookkeeping tables, also in archives of older versions that still hold them. No record is written for
`--schema-only`, a `--filter-tables` other than `*`, a target taken from a discovered `dbtool.yml`,
or an archive whose `metadata.json` marks it partial (filtered, schema-only, or a table failed). An
archive that fails verification still restores: the restore warns that it is not recorded and cannot
satisfy a migration backup requirement, and exits `0`. A `schema_backups` that cannot be written
only warns, too.

**`CHAR(n)` padding.** Restoring a SQL Server or PostgreSQL archive into SQLite strips the trailing
spaces of `CHAR`/`NCHAR` values, which SQLite would keep and compare exactly; restores into the same kind
of database, or into a padding one, keep them. See [SQL Backup](sql-backup.md#charn-padding-across-databases).

**Restoring into PostgreSQL.** Tables are created in the schema the restore targets: the archive's
`schema_name`, or `--schema`. A single-schema archive from SQL Server records `dbo`, which a
PostgreSQL database usually lacks, so restore it with `--schema public` (or another existing schema).

**Restoring into another kind of database.** Text of SQLite and PostgreSQL, which is Unicode, goes into `NVARCHAR`
and `NCHAR` columns on SQL Server. The PostgreSQL schema `public` of a multi-schema archive becomes `dbo` there, as
SQL Server cannot have a schema of that name. Column defaults are
[translated](sql-backup-format.md#231-column-defaults-on-restore). SQLite stores a decimal of more than 15 digits as
the nearest `double`; the restore warns once per column whose values lose digits that way.

**A restore keeps going past values and rows that do not restore.** A GUID column takes any
well-formed `xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx` value, whatever its version digit, and restores the same
bytes. A value that does not convert to its column's type (a malformed GUID, number, date or time,
a number outside the column's range, or a binary value in a text column) is restored as NULL when the
column is nullable. A row the database rejects (a duplicate key, a violated constraint) or whose NOT
NULL value does not convert is left out, and every other row is restored. Only a column the driver
cannot bind at all fails its table, and only a lost connection that does not come back stops a worker.
If a table failed, was left unfinished by a stopped worker, or could not be created, the restore does
not apply foreign key constraints and indexes, and `dbtool restore` exits non-zero.
The full rules are in [SQL Backup](sql-backup.md#restore-failures).

After the progress output `dbtool restore` prints what failed, per table: the number of failed rows
and of cells restored as NULL, up to five ranges of failed rows (`<chunk> rows a–b`), the failure
reasons with their occurrence counts and a few sample keys, the NULLed cells per column, the table
failure and the number of unreadable chunks, followed by totals:

```
Restore failures:
  ORDERS: 2 rows failed, 3 cells set to NULL
    data/ORDERS/0002_00.msgpack rows 4–5
    2 x 23000 duplicate key (e.g. key 7)
    column NOTE: 3 cells set to NULL (not a valid number)
Total: 2 rows failed in 1 table, 3 cells set to NULL
```

The block is bounded: at most 100 row ranges and 20 reasons are kept per table, and failures beyond
that are only counted ("... and N more"). It is absent when everything was restored.

**Exit code.** `dbtool restore` exits non-zero when anything failed: a failed row, a value restored
as NULL, a failed table, an unreadable chunk, a stopped worker, or a restore refused before it moved
any data (which prints its error but no failure block). A failed table may be left partly restored:
each chunk is its own transaction, so chunks of the table that were restored before the failing one
(or, with `--jobs` above 1, at the same time by other workers) stay. A chunk in which a row failed is
rolled back and replayed batch by batch, each batch committing on its own, so the batches of the
failing chunk committed before the table failed stay too. No `restore` record is
written to `schema_backups` for a restore that failed.

### backup-diff

Compare the **data content** of two backup archives to detect silent data corruption — for
example, to prove that a concurrent (multi-threaded) backup contains the same rows as a safe
single-threaded baseline:

```bash
dbtool backup-diff --left backup_st.zip --right backup_mt.zip
```

This is a pure file comparison: it opens **no database connection**.

The comparison is **order-independent**. Two backups of the same database can legitimately emit
rows in a different order and split them into different chunks (different pagination, worker
interleaving), so chunk-level checksums would diverge even when the data is identical. Instead,
`backup-diff` compares the *multiset of rows* per table:

- Tables present in only one archive are reported as a difference, also when they are empty.
- For each common table, every row is decoded from its `data/<table>/NNNN.msgpack` chunks
  (`data/<schema>/<table>/...` in a multi-schema archive),
  serialized to a canonical, length-prefixed, type-tagged byte encoding (with an explicit NULL
  marker so e.g. string `"12"` followed by int `3` can never collide with string `"123"`),
  hashed with SHA-256, and counted into a `digest -> count` map. The two maps are then compared.
  Only digests and counts are retained, so memory stays proportional to the number of *distinct*
  rows — archives with millions of rows remain tractable. One table is processed at a time on
  both sides; neither archive is held in memory in full.
- For differing tables, the command reports the per-side row count, the number of rows present
  only on each side, and up to three example differing row digests.

It prints a summary line (`N tables compared, M identical, K differing`) and exits `0` when every
common table is identical and both archives hold the same set of tables, or `1` otherwise.

`schema_backups`, the backup bookkeeping table, is always treated as ignored. Backups leave it out;
archives of older versions hold it, and two of them differ in it by the record of the first.

## Command-Line Options Reference

An option takes its value as the next argument or after an equals sign (`--name=value`). dbtool refuses an
option it does not know, an empty value (`--backup-to ""`), and a number with anything behind it, and runs
nothing in these cases.

| Option | Description | Default |
|--------|-------------|---------|
| `--connection-string <STR>` | ODBC connection string | |
| `--schema <NAME>` | Database schema to use. `backup` takes a comma-separated list and then writes a multi-schema archive | |
| `--all-schemas` | For backup: every schema that holds a user table | |
| `--config <FILE>` | Path to configuration file | every `dbtool.yml` from the executable's directory upward, merged, then the per-user file unless one sets `root: true` (see [Configuration](#configuration)) |
| `--plugins-dir <DIR>` | Directory to scan for migration plugins | `.` (current directory) |
| `--output-dir <DIR>` | Directory `new-migration` and `generate` create their file in. It must exist | `.` (current directory) |
| `--output <FILE>` | Output file for backup. A bare file name, or no `--output`, goes into the profile's `backupDir` / `defaultBackupDir` when one is configured | |
| `--input <FILE>` | Input file for restore | |
| `--left <FILE>` | First (baseline) backup archive for `backup-diff` | |
| `--right <FILE>` | Second (candidate) backup archive for `backup-diff` | |
| `--filter-tables <PATTERN>` | Table filter (wildcards supported) | `*` (all tables) |
| `--jobs <N>` | Number of concurrent jobs | `1` |
| `--compression <METHOD>` | Compression method for backup | `deflate` |
| `--compression-level <N>` | Compression level (0-9) | `6` |
| `--chunk-size <SIZE>` | Chunk size for backup data | `10M` |
| `--progress <TYPE>` | Progress output: `unicode`, `ascii`, `logline` | `unicode` |
| `--quiet`, `-q` | Suppress progress output; errors are still written to stderr | |
| `--dry-run`, `-n` | Preview without executing. Commands that change the database and have no preview (`apply`, `rollback`, `rollback-to`, `rollback-to-release`, `mark-applied`, `exec`) reject it | |
| `--no-lock` | Skip migration locking | |
| `--backup-to <FILE>` | For `migrate`, `apply`, `migrate-to-release`: back up, verify and record the database first (as `backup --output`), under the migration lock. Not with `--schema-only` or `--filter-tables` | |
| `--without-backup` | For `migrate`, `apply`, `migrate-to-release`: run although a required backup is missing; warns and records a `waived` row. Not with `--backup-to` | |
| `--schema-only` | For backup/restore: skip data, transferring schema only | |
| `--memory-limit <SIZE>` | Memory limit for restore (accepts the size suffixes below) | |
| `--max-entry-size <SIZE>` | Largest archive entry `restore`, its `--dry-run` and `backup-diff` read (default `1G`; accepts the size suffixes below; see [the backup format](sql-backup-format.md#36-limits-on-restore)). Raise it for an archive whose chunks hold values of several hundred MiB | |
| `--batch-size <N>` | Rows per batch for restore | |
| `--restore-failed-tables` | For restore: also restore the tables whose backup failed, with the rows the archive has | |
| `--drop-refused-defaults` | For restore: a column default the target database refuses (see [the backup format](sql-backup-format.md#231-column-defaults-on-restore)) is dropped, with a warning, and its table restored without it. Without it, that table is not restored. `--dry-run` lists the defaults a restore into the archive's own database refuses | |
| `--ignore-table <NAME>` | For `backup-diff`: report differences in this table but do not fail. Repeatable. In a multi-schema archive a table is `<schema>/<table>` or `<schema>.<table>` (dots in names written as `_`); a bare table name also matches when only one schema holds it, and is refused as ambiguous otherwise. A name that matches no table is reported as a warning | |
| `--profile <NAME>` | Named profile from the configuration file | store default |
| `--up-to <TIMESTAMP>` | For `migrate`: the last migration to apply. Other commands reject it | no bound |
| `--max-retries <N>` | Maximum retry attempts for transient errors | `3` |
| `--verbose`, `-v` | Emit extra informational output (e.g. shadowed plugins) | |
| `--yes`, `-y` | Confirm destructive actions without prompting | |
| `--show-examples` | Print usage examples and exit | |
| `--help` | Show help message | |

### Size Suffixes

The `--chunk-size` option accepts size suffixes:
- Bytes: `1024` or `1024B`
- Kilobytes: `10K` or `10KB`
- Megabytes: `10M` or `10MB`
- Gigabytes: `1G` or `1GB`

## Plugin System

Migrations can be packaged as shared library plugins. dbtool scans the plugins directory for `.so`, `.dll`, or `.dylib` files
whose name ends in `Plugin` before the extension, such as `MigrationsPlugin.so`. This keeps it from loading other libraries that
lie there. With `--verbose`, it names each library it did not load for that reason.

### Creating a Migration Plugin

1. Write migrations using the `LIGHTWEIGHT_SQL_MIGRATION` macro
2. Add `LIGHTWEIGHT_MIGRATION_PLUGIN()` in exactly one source file
3. Build as a shared library

```cpp
// migrations.cpp
#include <Lightweight/SqlMigration.hpp>

LIGHTWEIGHT_MIGRATION_PLUGIN()

LIGHTWEIGHT_SQL_MIGRATION(20260126120000, "Create users table")
{
    plan.CreateTable("users")
        .PrimaryKeyWithAutoIncrement("id")
        .RequiredColumn("email", Varchar(255))
        .Timestamps();
}
```

### Loading Plugins

```bash
dbtool migrate --plugins-dir ./build/plugins
```

### Optional Post-Init Hook

A plugin may export an optional `LightweightMigrationPluginPostInitReported` symbol that
`dbtool` calls **once per invocation**, after `schema_migrations` has been created
and a live connection is available. Use this for one-shot bridging work that needs
both a `SqlConnection` and the merged `MigrationManager` — for example, importing
a legacy version-tracking table into `schema_migrations`.

```cpp
#include <Lightweight/SqlMigration.hpp>

LIGHTWEIGHT_MIGRATION_PLUGIN()

LIGHTWEIGHT_MIGRATION_PLUGIN_POSTINIT(connection, manager)
{
    // Runs after CreateMigrationHistory(). Make it idempotent: dbtool invokes
    // this on every run, including `status`. Return early when there is nothing
    // to do.
    MyPlugin::BridgeLegacyState(manager, connection);
}
```

The hook is **optional** — plugins that don't export the symbol behave exactly as
before. Per-plugin exceptions are logged to stderr but do not abort `dbtool`: the
macro's entry point catches them, so none crosses the plugin boundary. A plugin built
against an older Lightweight exports only `LightweightMigrationPluginPostInit`, whose
signature differs; `dbtool` does not call it and logs a warning to rebuild the plugin.

Post-init runs before every command, read-only ones included, and before the
migration lock is taken and any migration runs. It is therefore the wrong place
for work that needs the migrated schema; use the post-migrate hook for that.

### Optional Post-Migrate Hook

A plugin may export an optional `LightweightMigrationPluginPostMigrate` symbol for
work that needs the migrated schema, such as seeding reference data. `dbtool` calls
it once per plugin after a **successful** `migrate`, `migrate-to-release` or `apply`
— also when nothing was pending — on the migration connection, while the migration
lock is still held (with `--no-lock` no lock is taken, so the hook runs unlocked too).
It never runs for `--dry-run`, read-only commands (`status`, `list-*`, `releases`,
...), rollbacks, `mark-applied`, or a migration that failed. `apply` has no dry run
and rejects `--dry-run` instead of applying. `dbtool-gui` calls it under the same
conditions after an apply run, and releases the lock before it reports the run.

```cpp
#include <Lightweight/SqlMigration.hpp>

LIGHTWEIGHT_MIGRATION_PLUGIN()

LIGHTWEIGHT_MIGRATION_PLUGIN_POSTMIGRATE(connection, manager)
{
    // Runs after the migrations committed. Make it idempotent: it runs after every
    // successful migrate, including runs where nothing was pending.
    MyPlugin::SeedReferenceData(connection);
}
```

The hook is **optional** — plugins that don't export the symbol behave exactly as
before. Unlike post-init, a failure is fatal for the command: when the body throws,
the error is reported on stderr (`Plugin post-migrate failed (<plugin>): <message>`)
and `dbtool` exits non-zero. The migrations that ran before the hook stay applied;
the remaining plugins' hooks still run. The macro exports a non-throwing entry point
that catches the exception inside the plugin, so it never crosses the shared-library
boundary.

### Optional Pre-Migrate Steps

A plugin may register steps from its post-init hook with
`manager.AddPreMigrateStep(title, options, step)` (see
[Pre-migrate steps](sql-migrations.md#pre-migrate-steps)). `migrate`, `apply` and
`migrate-to-release` run them in registration order before their first migration, also when
nothing is pending, on the migration connection and under the migration lock (with `--no-lock` no
lock is taken). With `--dry-run` the steps are called in dry-run mode: they report their plan, change
nothing and run without the lock. Read-only commands, rollbacks and `mark-applied` never run them.

A step that throws stops the command before any migration is applied and `dbtool` exits non-zero
with `Pre-migrate step "<title>" failed: <message>`; the post-migrate hooks do not run. The failed
step shows as failed, not done: a cross mark (`unicode`), `x` (`ascii`) or a `failed ...` line (`loglines`).

Without registered steps the commands print exactly what they print without this feature. With steps,
the steps and the migrations render as tasks according to `--progress`: `unicode` and `ascii` draw bars
that repaint in place, `loglines` prints one line per event, and `--quiet` draws nothing. When stdout
is not a terminal the animated styles fall back to log lines, so a redirected run or a CI log holds
no cursor escape sequences. In bar mode the manager's own messages (for example
`Skipped existing row: ...`) print above the bars with an `info ` prefix; with `loglines`,
`--quiet` or a redirected stdout they print as they do without steps. A dry run draws its tasks to
stderr as log lines, whatever `--progress` says, so `dbtool migrate --dry-run > plan.sql` keeps only the SQL and its `--` comments.

### Plugin Lifetime

`dbtool` keeps its plugins loaded until it exits; `dbtool-gui` also unloads them when it
reloads the plugin list (another profile or plugins directory). Before either unloads a
plugin, and also when a later plugin fails to load, the migration manager drops what the
plugins gave it: the compat policy (`SetCompatPolicy`, usually installed from a plugin's
static initializer), the pre-migrate steps, the migrations and the releases. The process then exits with the
command's own exit code.

Anything else a plugin installs process-wide — a callback on the migration manager or the
connection, a logger — is code from the plugin's library, and the plugin must remove it
itself in a static destructor. Otherwise the process calls into an unloaded library when
it destroys that callback, and crashes on exit.

## Workflow Examples

### Full Migration Workflow

```bash
# Check current status
dbtool status

# Preview pending migrations
dbtool migrate --dry-run

# Apply migrations
dbtool migrate

# Verify all checksums
dbtool status
```

### Backup Before Migration

`--backup-to` backs up, verifies and records the database and then migrates, under one migration lock
(see [Backup requirement](#backup-requirement)):

```bash
dbtool migrate --backup-to pre-migration-backup.zip --compression zstd
```

The same in separate steps:

```bash
# Create backup, recorded so that a migration requiring a backup accepts it
dbtool backup --record --output pre-migration-backup.zip --compression zstd

# Apply migrations
dbtool migrate

# If something goes wrong, restore
dbtool restore --input pre-migration-backup.zip
```

### Parallel Backup and Restore

For large databases, use multiple jobs:

```bash
# Backup with 4 parallel workers
dbtool backup --output backup.zip --jobs 4

# Restore with 4 parallel workers
dbtool restore --input backup.zip --jobs 4
```

## Troubleshooting

### Connection Errors

- **Login failed**: Verify username and password in connection string
- **Server not found**: Check server address and port, ensure server is running
- **Driver not found**: Install the required ODBC driver
- **Network error**: Check firewall settings and network connectivity

### Checksum Mismatches

The checksum of a migration is computed from the steps its code declares: the tables, columns, keys,
values and raw SQL texts. It does not depend on the database or on the SQL that Lightweight generates
for the steps. If `dbtool status` reports a mismatch, there are two quite different causes.

**1. The checksum was stored by an earlier release.** Releases before this change computed it from the
generated SQL. Such a checksum is still accepted while the migration generates the same SQL, so
upgrading alone reports nothing new. But a release that generates other SQL for a step makes it
mismatch, even though nobody touched the migration. To rule this out for good, replace these checksums
once, best while `dbtool status` still reports all of them as valid:

```bash
dbtool rewrite-checksums --dry-run   # lists them as "Valid checksums of an earlier release"
dbtool rewrite-checksums --yes
```

After that, and for every migration applied from now on, upgrading Lightweight does not change
checksums. An earlier release does not know the new checksums, though, and reports them as mismatches
(it still runs; mismatches are reported, not enforced).

If such a checksum mismatches already, confirm that the migrations are exactly those that a release
touched, then rewrite them.

The release that fixes the findings of issue #732 changes the SQL of these steps:

- text that is not plain ASCII, date and time literals, and binary values in `Insert`, `Update` and `Delete`;
- `UPDATE` and `DELETE` with a schema or a table alias, and `WHERE` clauses on them;
- `CREATE TABLE IF NOT EXISTS`, foreign keys and indexes on SQL Server, where the check for an existing
  object now looks at the table it belongs to;
- foreign keys, and `DROP TABLE` and `DROP INDEX`, of migrations with `WithSchema(...)`;
- dropping and altering columns, foreign keys and indexes, which now looks their names up in the catalog.

The release that fixes the findings of issue #734 changes the SQL of these steps:

- on SQL Server, dropping and altering columns, which now takes the default and the indexes of the column off
  first and puts them back; columns made from `SqlDateTime` fields, which are `DATETIME2` now; `VARCHAR(4001)` to `VARCHAR(8000)`,
  which was `VARCHAR(MAX)`; and text that is not plain ASCII;
- on PostgreSQL, altering the type of a column, which now converts text to numbers;
- on SQLite, dropping a column, and date and time literals in `Insert`, `Update` and `Delete`;
- on every database, columns made from `uint16_t` and `uint32_t` fields, which are one size wider, and the names
  of indexes that are longer than 63 bytes.

**2. A migration really was modified after it was applied.** Then the database schema may genuinely be
out of sync with the code. Review the change and create a new migration instead of editing the old one;
do **not** run `rewrite-checksums`, which would erase the evidence.

### Lock Acquisition Failed

If migration locking fails:
- Another migration may be running
- Use `--no-lock` to skip locking (only if you're certain no other migrations are running)

### Crashes and Assertions (Windows)

A failed CRT assertion, an invalid CRT parameter or `abort()` is reported on stderr and ends the
process with exit code 3; a crash ends it with its exception code (e.g. `0xC0000005`). Neither opens
a dialog, so scripts and CI never hang waiting for a click. A DLL that fails to load before `main`
starts is outside the process's control; run `dbtool` from a parent that sets the error mode (ctest
does) to suppress that dialog too.

`dbtool` always behaves this way, and so do the test executables. `dbtool-gui` keeps the standard
Windows dialogs for interactive use; set `LIGHTWEIGHT_NO_ERROR_DIALOGS=1` for a scripted run. A
scripted run can also set `LIGHTWEIGHT_DBTOOL_GUI_SETTINGS_DIR` to keep `dbtool-gui`'s settings in
an INI file under that directory instead of the user's settings. Its default backup folder (used
when none is chosen in Settings and the loaded `dbtool.yml` sets no `defaultBackupDir`) is then the
`backups` folder in that directory instead of the per-user one.

## See Also

- [sql-migrations.md](sql-migrations.md) - Guide to writing SQL migrations in C++
- @ref Lightweight::SqlMigration::MigrationManager - C++ API for managing migrations
