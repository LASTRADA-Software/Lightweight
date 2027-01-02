# Lightweight SQL Backup File Format

> See [sql-backup.md](sql-backup.md) for how the backup engine works (parallelism, memory profile, fault tolerance).

This document specifies the file format used by the Lightweight `SqlBackup` facility and as used by the `dbtool` command-line tool. The backup file is a standard **ZIP archive** containing a metadata manifest and a collection of data chunks for each table.

## 1. Archive Structure

The backup file is a ZIP archive with the following internal structure:

```text
/
├── metadata.json           # Global manifest and schema definition
├── checksums.json          # SHA-256 of every data chunk and attachment
├── attachments/            # Optional caller-supplied files (see section 7)
│   └── <Name>
└── data/                   # Data directory
    └── <TableName>/        # One folder per table
        ├── 0001.msgpack    # Data chunks (MsgPack)
        ├── 0002.msgpack
        └── ...
```

- **`metadata.json`**: Located at the root. Contains backup metadata and the full database schema.
- **`checksums.json`**: Located at the root. Maps each data chunk and attachment entry name to its SHA-256 (`{"algorithm": "sha256", "files": {...}}`).
  A schema-only backup without attachments has none.
- **`attachments/<Name>`**: Files the caller stored with the backup, see [section 7](#7-attachments).
- **`data/<TableName>/`**: Contains the actual row data for the table, split into multiple chunks associated with the table.
  A multi-schema archive (format version `2.0`, see [section 6](#6-multi-schema-archives)) uses `data/<SchemaName>/<TableName>/` instead.
  Dots in either name are written as underscores.
- **Chunks**: Files are named sequentially (e.g., `0001.msgpack`, `0002.msgpack`) and contain a batch of rows in a column-oriented MessagePack format.

## 2. Metadata Manifest (`metadata.json`)

The `metadata.json` file is a JSON object with the following fields:

| Field | Type | Description |
| --- | --- | --- |
| `format_version` | String | The backup format version: `1.0` for an archive of one schema, `2.0` for a [multi-schema archive](#6-multi-schema-archives). |
| `creation_time` | ISO 8601 String | Timestamp of when the backup was created (e.g., `2024-01-01T12:00:00Z`). |
| `complete` | Boolean | Whether the archive holds every table with its data: false for a filtered or schema-only backup and for one in which a table failed. Missing in archives of older versions, which count as complete. |
| `original_connection_string` | String | The connection string used to create the backup, with `PWD`/`Password` attribute values redacted to `***`. Redaction parses the string attribute-wise and honours ODBC `{...}` quoting, so a brace-quoted password containing `;` (`PWD={pa;ss}`) is masked whole. Diagnostic only — it is not read back at restore time. |
| `schema_name` | String | The database schema name (e.g., `dbo` for SQL Server). Empty in a multi-schema archive. |
| `schema_names` | Array | (Multi-schema archives only) The names of the schemas the archive holds, sorted. |
| `server` | Object | Server identification information. |
| `schema` | Array | A list of table definitions. |

### 2.1 Server Identification

The `server` object contains information about the source database server:

| Field | Type | Description |
| --- | --- | --- |
| `name` | String | The DBMS name (e.g., `Microsoft SQL Server`, `PostgreSQL`, `SQLite`). |
| `version` | String | The DBMS version string reported by ODBC (e.g., `16.00.4165`). |
| `driver` | String | The ODBC driver name used for the connection. |
| `full_version` | String | (Optional) Full version string from the database server. For SQL Server this is the result of `SELECT @@VERSION`, for PostgreSQL `SELECT version()`, and for SQLite `SELECT sqlite_version()`. |

### 2.2 Table Definition

Each object in the `schema` array represents a table:

| Field | Type | Description |
| --- | --- | --- |
| `name` | String | The table name. |
| `failed` | Boolean | (Optional) Present and `true` when the backup could not read all rows of the table, so its data is not whole. A restore refuses such a table and reports it as failed, unless `RestoreSettings::restoreFailedTables` (`dbtool restore --restore-failed-tables`) asks for what is there. |
| `source_schema` | String | (Single-schema archives only, optional) The schema the table was read from. A table filter may name it; the restore target does not depend on it. |
| `schema` | String | (Multi-schema archives only) The schema the table belongs to. |
| `rows` | Integer | Total number of rows in the table at the time of backup. |
| `columns` | Array | List of column definitions. |
| `foreign_keys` | Array | List of foreign key constraints. |
| `primary_keys` | Array | List of column names that form the primary key. |
| `indexes` | Array | List of indexes, see [section 2.5](#25-index-definition). |

### 2.3 Column Definition

| Field | Type | Description |
| --- | --- | --- |
| `name` | String | Column name. |
| `type` | String | SQL type (e.g., `integer`, `text`, `blob`, `real`, `bool`). |
| `is_primary_key` | Boolean | `true` if this column is part of the primary key. |
| `is_nullable` | Boolean | `true` if the column allows NULL values. |
| `is_auto_increment` | Boolean | `true` if the column is auto-incrementing. |
| `is_unique` | Boolean | `true` if the column has a unique constraint. A filtered index, or one that holds an expression, does not make its column unique. |
| `identity` | Object | (Optional) How an identity column counts: `start`, `increment`, and `always` (`true` for PostgreSQL's `GENERATED ALWAYS`). Written for SQL Server and for PostgreSQL's `GENERATED ... AS IDENTITY`. A SQL Server identity column outside the primary key keeps its `IDENTITY` too. |
| `last_identity_value` | Integer | (Optional) The last value an auto-incrementing column had given when it was backed up. A restore of the rows lets the column count on from it, so that the value of a deleted row is not given again. Missing when it gave none, and in an archive without rows; the column then counts on from its largest value. |
| `fraction_digits` | Integer | (Optional) The digits of a second a `timestamp` holds. Missing means the declared default of the target. |
| `time_zone` | Boolean | (Optional) Present and `true` on a `timestamp` column that holds a UTC offset (PostgreSQL `TIMESTAMPTZ`, SQL Server `DATETIMEOFFSET`). |
| `default_value` | String | (Optional) The default value as SQL text, as the source database's catalog reports it. Restore applies it only in the forms of section 2.3.1; see there for what happens to any other. |
| `size` | Integer | (Optional) Size for `varchar`, `binary`, etc. |
| `legacyLob` | Boolean | (Optional) Present and `true` on a `varchar`, `nvarchar` or `varbinary` column that is `TEXT`, `NTEXT` or `IMAGE` on the SQL Server it was backed up from, so that restoring onto SQL Server recreates that type. Other databases ignore it. Missing means `false`. |
| `collation` | String | (Optional) The collation of a text column on SQL Server, when it is another one than that of the database it was backed up from. Restore applies it on SQL Server; other databases ignore it. |
| `row_version` | Boolean | (Optional) Present and `true` on a `varbinary` column that is a `ROWVERSION` on the SQL Server it was backed up from. Restore creates the same type on SQL Server and leaves its archived values out, because the server fills it. |
| `verbatim_values` | Boolean | (Optional) Present and `true` on a column whose values are archived as text, whatever its type is, because the type cannot hold all of them: a text in an `INTEGER` column of SQLite, `infinity` in a `DATE` column of PostgreSQL. A restore into the same kind of database gives the database that text to read; any other restore converts it like every value, and reports what does not convert. |
| `precision` | Integer | (Optional) Precision for `decimal`. `0` is a PostgreSQL `NUMERIC` declared without a precision, which keeps every digit. |
| `scale` | Integer | (Optional) Scale for `decimal`. |

#### 2.3.1 Column Defaults on Restore

A default is SQL text that the target database evaluates on every insert that omits the column, with the
rights of the inserting session; an archive is untrusted input. Restore therefore accepts a default only in
the forms the target database's own catalog reports, checked against the target's dialect, and writes it
into `CREATE TABLE` within parentheses (`DEFAULT (...)`). The check models two readers of the text: the
database's lexer (quoted text, white space, comments, where a token ends) and the ODBC driver's own scan of
the statement for `?` parameter markers and `{...}` escape sequences, which tracks plain ``'...'`` literals
like the database but not every other quoted form (the SQLite driver does not read `[name]` as quoted;
psqlODBC misreads some ``E'...'`` literals). Accepted text reads as one value to both, so the closing
parenthesis ends it. The drivers' scans were measured on the SQLite ODBC driver 0.99991, psqlODBC 16.00.0000
(PostgreSQL Unicode) and Microsoft ODBC Driver 18 for SQL Server (msodbcsql18.dll 2018.187.1.1); other drivers
and versions - FreeTDS, ODBC Driver 17 for SQL Server, older psqlODBC - were not. What the check does not
model: a driver that converts the statement text to another code page (Lightweight hands SQL Server and
PostgreSQL the text as UTF-16 and the SQLite driver as UTF-8 bytes unchanged), and a PostgreSQL session
whose `standard_conforming_strings` is not on - every restore session that runs statements (the one that
creates the schema, the workers that load the data, the ones that create indexes and foreign keys) sets it
on first, and psqlODBC follows the setting. On SQLite, the sessions that create the schema and load the data
set `synchronous = OFF`, `journal_mode = WAL` and `foreign_keys = OFF` (the workers also the page cache);
the sessions that create indexes and foreign keys keep the database's settings. All three databases report a default restored this way as they
reported the original, so a later backup records the same text.

Accepted, optionally within parentheses, with nothing after the value and only spaces and tabs between
its tokens:

- a string literal, ``'...'`` with ``''`` for a quote inside it; a backslash in it is an ordinary character
  (restore sets PostgreSQL's `standard_conforming_strings` on for its sessions). Prefixes: ``X'..'`` on
  SQLite; ``X'..'``, ``B'..'`` and ``N'..'`` on PostgreSQL (not ``E'..'``, which `pg_get_expr` never writes);
  ``N'..'`` on SQL Server. ``X'..'`` and ``B'..'`` hold digits only. SQLite also takes its legacy `"text"`,
  which restore writes as ``'text'``, without `{`, `}` and `?`;
- a number, optionally signed, with fraction and exponent; on SQL Server also `0x...`;
- `NULL`, `TRUE`, `FALSE`, `CURRENT_TIMESTAMP`, `CURRENT_DATE`, `CURRENT_TIME` (SQLite, PostgreSQL),
  `LOCALTIMESTAMP`, `LOCALTIME`, `CURRENT_USER`, `SESSION_USER`, `CURRENT_ROLE` (PostgreSQL),
  `NULL` and `CURRENT_TIMESTAMP` (SQL Server); on PostgreSQL `CURRENT_TIMESTAMP`, `CURRENT_TIME`,
  `LOCALTIMESTAMP` and `LOCALTIME` also with a precision, `(3)`;
- a call, with values of these forms as arguments, of `datetime`, `date`, `time`, `strftime`,
  `julianday`, `unixepoch` (SQLite); `now`, `clock_timestamp`, `statement_timestamp`,
  `transaction_timestamp`, `gen_random_uuid`, `uuid_generate_v4`, `nextval`, `timezone` (PostgreSQL);
  `getdate`, `getutcdate`, `sysdatetime`, `sysutcdatetime`, `sysdatetimeoffset`, `newid`,
  `newsequentialid` (SQL Server). Only these unqualified names: a schema-qualified call, such as
  `extensions.uuid_generate_v4()`, and the functions that read the session's user or host (`suser_sname()`,
  `user_name()`, `host_name()`) are refused;
- `CAST(value AS type)`; on PostgreSQL also `value::type`, `value AT TIME ZONE zone` and `ARRAY[value, ...]`; on SQL Server also
  `CONVERT(type, value[, style])` and `NEXT VALUE FOR sequence`. A type or sequence is a name (quoted or
  not, also qualified; `[name]` on SQL Server only), the words that continue it (`character varying`,
  `timestamp without time zone`), an optional size and, on PostgreSQL, `[]`. A quoted name holds no `{`,
  `}` or `?`.

Any other default - a call of another function, an operator, a subquery, a second clause after the value,
a comment (`--`, `/*`) or a control character anywhere in the text, a line break among them and inside a
literal too, or `{`, `}` or `?` outside a plain string literal - is refused, with an error naming the table
and column, and that table is not restored: an existing table of that name is left alone, with its own
constraints (a foreign key of it that references a table the restore recreates goes with that table's
cascading drop). The other tables restore, but a refused table makes the restore incomplete: foreign keys
and indexes are then applied to no table, and the restore reports an error. `--drop-refused-defaults` gets
a complete restore.

With `RestoreSettings::refusedColumnDefault = RefusedColumnDefault::DropDefault` (`dbtool restore
--drop-refused-defaults`) the table is restored without that default instead, with a warning.

The backup runs the same check on each default, as a restore into the same kind of database does, and warns
about the ones it would refuse.

This refuses some defaults a database does report, which earlier versions restored:

- a string default holding a line break or another control character (SQLite reports `dflt_value` as the
  table declares it);
- on SQLite, a type in brackets (`CAST(1 AS [INTEGER])`);
- a quoted type or sequence name holding `{`, `}` or `?`;
- a SQLite `"text"` default holding `{`, `}` or `?`;
- on PostgreSQL, an ``E'...'`` literal.

An archive holding one restores that table only with `--drop-refused-defaults`.

**From another kind of database.** Before that check, a restore into another kind of database than the archive
comes from writes a default the way the target does: it takes the casts of PostgreSQL (two colons and a type
after the value) and the parentheses of SQL Server off, and translates booleans, binary values, string prefixes, and the
functions for the current time, date and a new UUID. For SQLite, which compares dates as text, it writes a date
(``'20240102'``) the way SQLite stores one (``'2024-01-02'``, or ``'2024-01-02 00:00:00.000'`` in a column with a time). What it does not know stays as it is, and is checked like any other.

**Defaults that draw from a sequence.** Sequences are not archived. A PostgreSQL column with a sequence of its
own (`SERIAL`) is archived as one that counts up, and is one in every target. A default that draws from any other
sequence (`nextval`, `NEXT VALUE FOR`) is left out, and the backup warns about it. The `nextval` default in an
archive of an earlier version is read as a column that counts up.

Names (tables, schemas, columns, keys, indexes) may hold any character but a control character
(0x00-0x1F, 0x7F, the C1 controls U+0080-U+009F, and the line and paragraph separators U+2028 and U+2029);
an archive naming one is refused before anything is created, and the backup that writes it warns. A message or a restore failure report that
quotes archive text - a name, an entry name, a checksum, a value of a failed row, a database message
echoing one, a JSON parse error - writes such a character as `\xHH`.

### 2.4 Foreign Key Definition

Each object in the `foreign_keys` array represents a foreign key constraint:

| Field | Type | Description |
| --- | --- | --- |
| `name` | String | The name of the foreign key constraint (may be empty). |
| `columns` | Array | List of column names in the local table. |
| `referenced_table` | String | The name of the referenced (parent) table. |
| `referenced_schema` | String | (Optional) The schema of the referenced table. Always present in a multi-schema archive. In any other one, present only when the referenced table is in another schema and not in the archive; the key then refers to that schema after the restore, too. |
| `referenced_columns` | Array | List of column names in the referenced table. |
| `on_delete`, `on_update` | String | The referential actions, such as `CASCADE` or `SET NULL`. Missing means `NO ACTION`. |

### 2.5 Index Definition

| Field | Type | Description |
| --- | --- | --- |
| `name` | String | The name of the index. A restore into a database whose index names are unique per schema (PostgreSQL, SQLite) adds the table name to a name that is used twice. |
| `columns` | Array | List of column names, in index order. |
| `is_unique` | Boolean | `true` for a unique index. |
| `descending_columns` | Array | (Optional) Those of `columns` that are sorted in descending order. |

The format cannot hold filtered indexes, indexes on expressions and generated columns. The backup leaves
their definition out and warns about each.

## 3. Data Chunk Format (`.msgpack`)

Each `.msgpack` file in the `data/` directories is a standalone **MessagePack** file encoding a batch of rows in a **column-oriented** layout.

### 3.1 Top-Level Structure

The file contains a single MessagePack **Array** (size `N`), where `N` is the number of columns in the table.

```text
[ Column0, Column1, ..., ColumnN ]
```

### 3.2 Column Object

Each element in the top-level array is a MessagePack **Map** representing one column's data for the current batch. The map has three keys:

| Key | Description | Type |
| --- | --- | --- |
| `"t"` | **Type** | String identifier for the column data type. |
| `"d"` | **Data** | The actual values (encoding depends on type). |
| `"n"` | **Nulls** | Array of Booleans indicating NULL values. |

### 3.3 Data Types and Encoding

The `"t"` field determines how the `"d"` field is encoded.

| Type Identifier (`"t"`) | SQL Types | Data Encoding (`"d"`) |
| --- | --- | --- |
| `"nil"` | - | **Null**: Present if the column contains only NULL values in this chunk. |
| `"i64"` | `integer`, `bigint`, `smallint`, `tinyint` | **Packed Binary**: A single byte array containing contiguous big-endian 64-bit integers. |
| `"f64"` | `real`, `double` | **Packed Binary**: A single byte array containing contiguous big-endian 64-bit floating point numbers (IEEE 754). |
| `"str"` | `text`, `varchar`, `char`, etc. | **String Array**: A standard MessagePack Array of Strings. |
| `"bool"` | `bool` | **Bool Array**: A standard MessagePack Array of Booleans. |
| `"bin"` | `binary`, `varbinary`, `image` | **Binary Array**: A standard MessagePack Array of Binary blobs. |

### 3.4 Null Handling (`"n"`)

The `"n"` field provides a parallel array of booleans matching the length of the data array.

- `true`: The value at this index is **NULL**. The corresponding value in `"d"` is undefined/default (e.g., 0, empty string).
- `false`: The value at this index is valid.

### 3.5 Packed Binary Format

For performance, numeric types (`i64`, `f64`) are stored as a single binary blob rather than a MessagePack array of individual integers/floats.

- **Structure**: `[Value1][Value2]...[ValueN]`
- **Endianness**: **Big-Endian**.
- **Example**: 3 integers would be stored as a `3 * 8 = 24` byte blob.

### 3.6 Limits on Restore

An archive states every size and count it holds itself, so restore checks each one before it sets memory
aside for it:

- **One archive entry** may declare at most `RestoreSettings::maxEntryBytes` uncompressed bytes (default
  1 GiB; dbtool: `--max-entry-size`). A larger data chunk is an unreadable chunk of its table; a value
  larger than a chunk's usual size can make a chunk of a `VARBINARY(MAX)` or `TEXT` column legitimately
  larger, so raise the limit for such archives.
- **`metadata.json` and `checksums.json`** are read up to 64 MiB, or the entry limit if that is smaller; a
  larger one fails the restore.
- **A batch** must declare as many columns as its table has - or none, as the writer's empty batch of a
  chunk without rows does - a column at most 100,000 values, the most the writer puts into one batch, and
  every column as many rows as the first, as the writer writes them.
- **A chunk** is only an entry named as backup names them, `data/<table folder>/NNNN.msgpack` or
  `NNNN_NN.msgpack`; restore ignores any other entry of a table's folder, with a warning.
- **`backup-diff`** reads every data chunk under the entry limit, and a batch of at most 32,767 columns,
  as it does not know the tables' column counts.
- **Verification** reads `metadata.json` and `checksums.json` up to 64 MiB, and hashes every other entry
  piece by piece, reading no more than a piece into memory at a time, so it sets no limit on their size.

## 4. File Extension

- **Extension**: `.msgpack`
- The file names are sequential 4-digit numbers starting from `0001` (e.g., `0001.msgpack`, `0120.msgpack`).

## 5. Compression

The backup file supports various compression methods for ZIP entries. Compression is configured using the `--compression` and `--compression-level` options in `dbtool`.

### 5.1 Supported Compression Methods

| Method | Description | Compatibility |
|--------|-------------|---------------|
| `none` / `store` | No compression (ZIP_CM_STORE) | Universal - all ZIP tools |
| `deflate` | Deflate compression (ZIP_CM_DEFLATE) | Universal - default, most compatible |
| `bzip2` | Bzip2 compression (ZIP_CM_BZIP2) | Good - most modern tools |
| `lzma` | LZMA compression (ZIP_CM_LZMA) | Limited - requires LZMA support |
| `zstd` | Zstandard compression (ZIP_CM_ZSTD) | Limited - requires Zstd support |
| `xz` | XZ compression (ZIP_CM_XZ) | Limited - requires XZ support |

### 5.2 Compression Levels

The compression level is specified as an integer from 0 to 9:

- **0**: No compression (fastest)
- **1-3**: Fast compression with lower ratio
- **4-6**: Balanced compression (default: 6)
- **7-9**: Best compression ratio (slowest)

### 5.3 Runtime Availability

Not all compression methods may be available depending on how libzip was compiled. Use `dbtool` to check which methods are supported on your system:

- Methods that are not supported will result in an error message listing available alternatives.
- The `deflate` method is typically always available and is the recommended default.

### 5.4 Restoration Compatibility

Backup files can be restored regardless of which compression method was used, as long as the restoring system's libzip supports the compression method used during backup. For maximum portability, use `deflate` compression.

## 6. Multi-schema Archives

A backup of two or more schemas (`dbtool backup --schema dbo,sales` or `--all-schemas`) writes format version `2.0`.
A backup of one schema, or of none named, keeps writing version `1.0` byte for byte, and version `1.0` archives restore as before.
One exception: such a backup now refuses tables whose archive name or folder would collide, where it used to overwrite one with the other.
Releases that only know version `1.0` refuse a `2.0` archive with "Unsupported backup format version" rather than restore it wrongly.

Version `2.0` differs from `1.0` here:

| Where | Version `2.0` |
| --- | --- |
| `schema_name` | Empty. |
| `schema_names` | Lists the schemas. |
| Table definition | Carries `schema`. Two schemas may hold tables of the same name. |
| Foreign key definition | Carries `referenced_schema`. |
| Data folder | `data/<SchemaName>/<TableName>/`. |

Restoring a version `2.0` archive:

- Recreates each table in its recorded schema, creating missing schemas first, and then adds every foreign key, also those that reference another schema.
- Refuses a target schema (`dbtool restore --schema`).
- Into a database without schemas (SQLite), succeeds only if every table name is unique across the schemas (case-insensitively), and then drops the schemas. Otherwise it is refused.
- `backup-diff` keys a table of a version `2.0` archive as `<SchemaName>/<TableName>`, the data folder below `data/`.

## 7. Attachments

A backup can store files the caller supplies (`BackupSettings::attachments`) next to the table data, for example a
`manifest.json` that describes where the backup came from. Each one is an entry `attachments/<Name>`, compressed like
the rest of the archive.

- **Names** are relative paths in UTF-8 with `/` separating folders, such as `manifest.json` or `notes/readme.txt`.
  A backup is refused before it connects to the database when a name is not well-formed UTF-8, contains a control
  character (0x00-0x1F, 0x7F), is empty, starts or ends with `/`, contains a backslash or a colon, or has an empty, `.`
  or `..` path segment. Ignoring ASCII letter case, since archives get extracted on case-insensitive file systems, a
  name must also differ from every other one and must not be the folder of another (`notes` next to
  `notes/readme.txt`).
- **Integrity:** `checksums.json` lists every attachment with its SHA-256, also in a schema-only backup, which then
  writes `checksums.json` for its attachments alone. `VerifyArchive` verifies them like data chunks and refuses an
  `attachments/` entry that `checksums.json` does not list; folder entries (names ending in `/`) are no attachments.
- **Reading:** `ListArchiveAttachments` returns the names without the `attachments/` prefix, sorted, and refuses an
  archive holding a name that breaks the rules above, so each name is safe to use as a relative path.
  `ReadArchiveAttachment` returns one attachment's bytes and refuses one that `checksums.json` does not list or whose
  SHA-256 does not match.
- **Restore and `backup-diff`** take table data only from the entries below `data/`, so they ignore attachments.

Attachments leave `format_version` unchanged: readers that predate them consume only `metadata.json`,
`checksums.json` and the entries below `data/`, so they ignore the attachments.
