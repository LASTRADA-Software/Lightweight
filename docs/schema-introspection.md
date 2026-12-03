# Schema introspection

`SqlSchema` reads an existing database's structure back out into plain C++ structures: tables,
columns, primary keys, foreign keys in both directions, and indexes. It is the layer `ddl2cpp` is
built on, and it is public API — reach for it when you need to inspect a schema you did not define
in C++, or generate something from it.

Everything lives in the `Lightweight::SqlSchema` namespace and works through an ordinary
`SqlStatement`, so it obeys the same connection and transaction rules as the rest of the library. It works on every
driver: through ODBC it calls the driver's catalog functions, and on the native SQLite3 driver, which has none, it
reads the catalog with SQL.

## Reading every table

```cpp
#include <Lightweight/Lightweight.hpp>

auto stmt = Light::SqlStatement {};

std::vector<Light::SqlSchema::Table> const tables =
    Light::SqlSchema::ReadAllTables(stmt, /* database */ "MyDatabase");
```

The `schema` parameter is optional and defaults to the driver's notion of the default schema. For
SQL Server that is typically `dbo`. The SQLite ODBC driver reports no schemas; the native SQLite3 driver reads the
schema you name — `main`, the default, or the name of an attached database (see
[The two SQLite drivers](#the-two-sqlite-drivers)).

Reading a large schema is not instant, so `ReadAllTables` accepts a progress callback that fires
per table:

```cpp
auto const tables = Light::SqlSchema::ReadAllTables(
    stmt,
    "MyDatabase",
    /* schema */ {},
    [](std::string_view tableName, size_t current, size_t total) {
        std::println("[{}/{}] {}", current, total, tableName);
    });
```

Two further optional parameters follow: a `TableReadyCallback`, invoked as soon as one table's
schema is complete so you can stream results instead of waiting for the whole database, and a
`TableFilterPredicate`, which skips reading columns and constraints for tables you do not care
about. Filtering at that level is much cheaper than reading everything and discarding it.

## Reading one table

`ReadTable` describes a single table and returns `std::nullopt` when it does not exist. It asks the
catalog for that one table (a filtered lookup, not a full listing) and describes only it:

```cpp
auto const table = SqlSchema::ReadTable(
    stmt, SqlSchema::FullyQualifiedTableName { .catalog = database, .schema = "", .table = "Orders" });
```

If you only need columns and the primary key, pass `TableReadScope::ColumnsAndPrimaryKey`. That skips
the two foreign-key reads, the index read and the foreign-key target casing lookups; `foreignKeys`,
`externalForeignKeys` and `indexes` come back empty. Because the foreign keys are not read, each
column's `isForeignKey` stays `false` and its `foreignKeyConstraint` stays empty. The column names and
types, `isUnique`, `isAutoIncrement`, `isPrimaryKey` and `primaryKeys` are the same as in the default
`TableReadScope::Full`.

```cpp
auto const table = SqlSchema::ReadTable(stmt, name, SqlSchema::TableReadScope::ColumnsAndPrimaryKey);
```

## What you get back

`Table` describes one table:

| Field | Meaning |
|-------|---------|
| `schema`, `name` | Where the table lives and what it is called. |
| `columns` | Ordered `Column` definitions. |
| `primaryKeys` | Column names forming the primary key — more than one for a composite key. |
| `foreignKeys` | Foreign keys declared *on* this table. |
| `externalForeignKeys` | Foreign keys on *other* tables pointing *at* this one. |
| `indexes` | Indexes excluding the primary-key index. |

`externalForeignKeys` is what makes relation inference possible: `foreignKeys` gives you the
`BelongsTo` side, and `externalForeignKeys` gives you the `HasMany` side of the same relationship.

Each `Column` carries its name, a portable `SqlColumnTypeDefinition`, the raw
`dialectDependantTypeString` as the driver reported it, plus `isNullable`, `isUnique`, `size`,
`decimalDigits`, `isAutoIncrement`, `isPrimaryKey`, `isForeignKey`, an optional
`foreignKeyConstraint`, and `defaultValue`.

Keep both type representations in mind: `type` is the normalized form to compare or map against,
while `dialectDependantTypeString` is what the database actually said and is the better thing to
show a human when a type does not round-trip as expected.

## Following relationships directly

When you only need the edges and not whole tables:

```cpp
auto const table = Light::SqlSchema::FullyQualifiedTableName {
    .catalog = {}, .schema = {}, .table = "Orders"
};

auto const incoming = Light::SqlSchema::AllForeignKeysTo(stmt, table);   // who points at Orders
auto const outgoing = Light::SqlSchema::AllForeignKeysFrom(stmt, table); // what Orders points at
```

## Turning a description back into DDL

`MakeCreateTablePlan` converts a `Table` (or a whole `TableList`) into a `SqlCreateTablePlan`, which
the query formatter renders as `CREATE TABLE` for the target DBMS. Because the plan goes through
`SqlQueryFormatter`, a schema read from PostgreSQL can be emitted as SQL Server DDL without you
writing per-dialect code:

```cpp
auto const plan = Light::SqlSchema::MakeCreateTablePlan(tables);
```

The `TableList` overload maps each table independently and **preserves the order you pass in** — it
does not topologically sort by foreign-key dependency. If the target DBMS enforces that a referenced
table exists before the referencing one, order the list yourself before calling it.

## Event-driven reading

For very large schemas, or when you want to react as the schema is read rather than materialize all
of it, implement the `EventHandler` interface and pass it to the `ReadAllTables` overload that takes
one. It is a SAX-style callback interface: `OnTables`, `OnTable` (return `false` to skip a table),
`OnPrimaryKeys`, `OnForeignKey`, `OnColumn`, `OnExternalForeignKey`, `OnIndexes`, and `OnTableEnd`.

## The two SQLite drivers

A database can be read through the SQLite ODBC driver or, in a build with the native SQLite3 driver, through
`SqliteConnectInfo`. `SqlSchema` returns the same description through both for everything Lightweight itself
creates, with the exceptions listed below. The other differences between the two drivers are collected in
[drivers.md](drivers.md#the-differences).

**How the native driver reads the catalog.** The driver has no catalog functions
(`Driver::HasCatalogFunctions` is `false`), so `SqlSchema` asks `SqlQueryFormatter::CatalogQueries()` for the SQL
texts of the dialect. SQLite's texts read `sqlite_schema` and the table-valued pragmas (`pragma_table_info`,
`pragma_table_xinfo`, `pragma_index_list`, `pragma_index_info`, `pragma_foreign_key_list`). A name in value position
(an argument of a table-valued pragma, a `WHERE` comparison) is bound as a parameter; this includes the table name of the
primary-key and outgoing-foreign-key reads. A name in identifier position is put into the text as a quoted identifier,
with every double quote doubled: a schema name, which SQL cannot bind in a `FROM` clause. Through the SQLite ODBC driver
the primary key and the outgoing foreign keys are read with `PRAGMA table_info` and `PRAGMA foreign_key_list`
statements instead, the table name quoted into their text as an identifier.

**One schema per read.** Every part of a table — columns, keys, indexes, foreign keys — comes from one schema: the
one you name (`main` or an attached database) or else `main`. Natively, a temporary table that has the name of a table in
`main` is not read in its place; through the SQLite ODBC driver it is: its columns, keys and indexes are reported
under `main`'s name and `main`'s foreign keys are lost (measured on Windows). A schema that does not exist holds no table: natively `ReadAllTables` returns an
empty list, `ReadTable` returns `std::nullopt` and the foreign-key reads return nothing. Through the SQLite ODBC
driver `ReadAllTables` returns an empty list and `ReadTable` `std::nullopt` too (the driver lists `main`'s tables
whatever the schema, and `SqlSchema` keeps only the rows of the schema asked for), while `AllForeignKeysFrom` throws
`SqlException`, because its `PRAGMA` read fails on the schema, and `AllForeignKeysTo` ignores the schema and returns
what it finds (measured on Windows). Natively, a foreign key read in a named schema (any one, `main` included) names that schema for its
referenced table and, in `AllForeignKeysTo`, for the referencing table too, since SQLite foreign keys never cross
databases; through the SQLite ODBC driver the referenced table has no schema.

**Names are data.** A table or schema name is read as one name, whatever it holds. A table whose name has a double
quote, a parenthesis and a semicolon followed by SQL text is described as that table through both SQLite drivers,
and the database is left unchanged. Natively a table name is matched with `LIKE ? ESCAPE '\'` after its `_` and `%`
are escaped, so `ReadTable` of `M%` finds no table; the name of a schema with a double quote in it is read as
itself. (This page states what holds for the SQLite paths; the other drivers' handling of search-pattern
characters is not covered here.)

**Declared types.** SQLite stores the type of a column as the text the `CREATE TABLE` gave, so both the native
driver and `SqlSchema` map that text to a `SqlColumnTypeDefinition` with one table, the declared-type table of
`SqliteDeclaredTypes.hpp` (`SqliteListedDeclaredType`). It holds the type names Lightweight emits — `BIGINT`,
`BLOB`, `BOOLEAN`, `CHAR`, `DATE`, `DATETIME`, `DECIMAL`, `GUID`, `INTEGER`, `NCHAR`, `NVARCHAR`, `REAL`,
`SMALLINT`, `TEXT`, `TIME`, `TIMESTAMP`, `TINYINT`, `VARBINARY`, `VARCHAR` — matched in any case and without the
"(size)". A size and digits declared in "(n[, d])" always win. A declaration without them has the table's default
size: 19 for `BIGINT`, 1 for `BOOLEAN`, 3 for `DATETIME`, `TIMESTAMP` and `TINYINT`, 5 for `SMALLINT`, 10 for `INTEGER`, 53
for `REAL`, and none for the rest; digits default to none.

A name outside the table is mapped by SQLite's own affinity rules (`SqliteCatalogDeclaredType`), in this order:
a name containing `INT` is a `Bigint`; `CHAR`, `CLOB` or `TEXT` is `NVarchar` with the declared size, size 0 (unbounded) without one; `BLOB` is a `VarBinary`; `REAL`, `FLOA` or `DOUB` is a `Real` of precision 53; an empty declared
type is `NVarchar` of size 0; anything else (numeric affinity) is a `Decimal` with the declared precision and scale, or
a `Real` of precision 53 when none is declared. The fallback never fails, and takes the size of the listed type
of the same type (`INT` gets `BIGINT`'s 19, `STRING` gets `REAL`'s 53).

Generated columns are omitted on both paths: the native driver reads `pragma_table_xinfo` without its hidden
columns, and the SQLite ODBC driver does not list them.

**What differs between the two drivers, and why.** The table of every column type Lightweight creates, with its
primary and foreign keys, unique columns and indexes, reads the same through both drivers, except for three things,
each a measured artefact of the SQLite ODBC driver or a rule of the native driver:

| Field | SQLite ODBC driver | Native driver |
|-------|--------------------|---------------|
| `decimalDigits` | 10 for every column: it reports its radix (`NUM_PREC_RADIX`) as the digits | the digits the declaration states (2 for `DECIMAL(10, 2)`), else 0 |
| `size` of `INTEGER` | 9 | 10, the digits of a 32-bit integer (a native rule) |
| `size` of `DECIMAL(p, s)` | `s`, the scale | `p`, the precision |

Declarations Lightweight does not emit add three more, and all of them are native rules or artefacts of the ODBC
driver too:

- `INT` is `Bigint` of size 19 natively (SQLite's integer affinity is 64-bit); the ODBC driver guesses `Integer` of
  size 9.
- `STRING` is `Real` of precision 53 natively (numeric affinity); the ODBC driver guesses unsized text.
- Two foreign keys between the same pair of tables are two constraints natively, told apart by the constraint id the
  catalog reports. The SQLite ODBC driver reports no constraint name, so `SqlSchema` merges them into one.

The ODBC driver's guesses for names outside the table are not imitated.

**Text is wide natively everywhere.** The native driver reports every SQLite text column as `NVarchar`, on
every platform. Through ODBC the SQLite driver reports text narrow (`Varchar`) on Linux (measured; expected on macOS, not measured) and wide on
Windows, so a schema read there differs in those columns' types. `ddl2cpp` follows the type it is given: for a
`VARCHAR(N)` column it emits `SqlAnsiString<N>` where the column reads narrow and `SqlDynamicUtf16String<N>` where
it reads wide.

## See also

- [ddl2cpp-relation-generation.md](ddl2cpp-relation-generation.md) — how `ddl2cpp` turns this data into records and relations.
- [sql-migrations.md](sql-migrations.md) — defining schema from C++ rather than reading it.
- [sqlquery.md](sqlquery.md) — the DDL surface of the query builder.
