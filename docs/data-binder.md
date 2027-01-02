# Data Binder API

Lightweight SQL client is non-intrusively extensible with respect to custom column data types.

A lot of standard types are already supported, but if you need to add a custom type, you can do it by implementing a simple interface.

## The binder contract

A binder is a specialization of `SqlDataBinder<T>` with up to five static members:
`ColumnType`, `InputParameter()`, `OutputColumn()`, `GetColumn()` and `Inspect()`. Their signatures
are driver-neutral: they use the types from `SqlBindingTypes.hpp` rather than the ODBC ones.
If you wrote a binder against an older release, four substitutions bring it up to date:

| Before (ODBC types)    | Now                                                                         |
|------------------------|-----------------------------------------------------------------------------|
| `SQLHSTMT stmt`        | `Driver::Odbc::Statement& stmt` in a leaf binder, `auto& stmt` in a composite one |
| `SQLUSMALLINT column`  | `SqlColumnIndex column`                                                     |
| `SQLLEN* indicator`    | `SqlIndicator* indicator` (`SqlNullData` denotes SQL NULL)                  |
| `SQLRETURN`            | `SqlResult` (test it with `Succeeded()`)                                    |

A binder that composes built-in binders takes `auto& stmt` and is driver-independent; a binder that
calls a driver's own API is a *leaf* binder: it takes that driver's `Statement&` and has one set of
overloads per driver it supports. Composing is the common case and the recommended one: the built-in
binders already have an overload for every driver the library is built with, so a composing binder works
with all of them and never names one.

A bound value is referenced, not copied: a value passed to `Execute(args...)` must stay alive and
unchanged until that call returns, and a value bound with `BindInputParameter()` as long as its binding
is executed, which is until the parameter is bound again or the statement is prepared again. A binder
that hands the driver a converted copy (a narrowed or re-encoded string, a value formatted as text)
must keep that copy alive for exactly as long: hand it to `SqlDataBinderCallback::KeepInputParameterAlive()`
once the bind has succeeded, or wrap the bind in `detail::KeepAliveIfBound()` (see
[InputParameter()](#inputparameter) below), or render it into
`SqlDataBinderCallback::ProvideBatchStagingBuffer()`, a slot of the parameter that lasts as long as its
binding. Never free such a copy from a callback planned with `PlanPostExecuteCallback()`: the statement
runs it after the first execution, and executing the same binding again would then read freed memory.

A binder works on a connection only if it has an overload for that connection's driver. Binding a type
through a driver it has no overload for throws `SqlException` with SQLSTATE `IM001` ("binding a value of
type ... is not supported by the ... driver"); a type that no driver of the build can bind does not compile.

### Leaf binders for the ODBC driver

The overloads take `Driver::Odbc::Statement&`, reach the native statement handle through its `handle`
member, and convert the native return code with `Driver::Odbc::ToResult()`.

The library's own ODBC overloads sit inside `#if defined(LIGHTWEIGHT_DRIVER_ODBC)`, because `Driver::Odbc` and the
ODBC headers exist only in a build with the ODBC driver. A leaf binder of your own needs the same fence around its
ODBC overloads to compile in a build without ODBC (`LIGHTWEIGHT_DRIVERS=SQLITE3`, see [drivers.md](drivers.md)).

### Leaf binders for the SQLite3 driver

In a build with the SQLite3 driver (`LIGHTWEIGHT_DRIVERS` includes `SQLITE3`), the overloads take
`Driver::Sqlite3::Statement&` and live inside `#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)`. They include
`<Lightweight/Driver/Sqlite3/Statement.hpp>` and call its typed functions; `sqlite3.h` is never needed.
A leaf binder for this driver has three functions:

- `InputParameter()` binds the value with one of `BindNull()`, `BindInt64()`, `BindDouble()`,
  `BindText()` (UTF-8), `BindText16()` (UTF-16) or `BindBlob()`. Text and bytes follow the lifetime rule
  above; integers and floating-point numbers are bound by value.
- `OutputColumn()` calls `RegisterOutputColumn(stmt, column, result, indicator)`. That registers the
  type's own `GetColumn()` as the reader of the column: every fetched row runs it into `result`.
- `GetColumn()` reads the current row with `ReadInt64()`, `ReadDouble()`, `ReadText()`, `ReadText16()`
  or `ReadBlob()`; `ColumnStorageClass()` tells which kind of value SQLite holds in the cell. A NULL
  reports `SqlNullData` through the indicator and leaves the target untouched; for a bound output column
  the reader `RegisterOutputColumn()` registers then makes the target its empty value `T{}` (for a type
  that has one), so a NULL row never shows the row before it, as on ODBC. The text and byte views
  point into SQLite's buffer: they stay valid until the statement is stepped (the next fetch), reset
  (`Execute()`, closing the cursor) or finalized, or the same column is read again in another form (a `ReadText()`
  view ends when the column is read as UTF-16 or as a blob, a `ReadText16()` view when it is read as UTF-8, a
  `ReadBlob()` view when it is read as text) — so copy out what you keep. A value
  the type cannot hold is reported with `Fail(stmt, sqlState, message)`, which records the diagnostic and
  returns `SqlResult::Error`.

<!-- snippet: doc-binder-sqlite3-overload -->
```cpp
struct RgbColor
{
    std::uint8_t red {};
    std::uint8_t green {};
    std::uint8_t blue {};

    bool operator==(RgbColor const&) const = default;
};

// Only a build with the SQLite3 driver declares Driver::Sqlite3.
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #include <Lightweight/Driver/Sqlite3/Statement.hpp>

template <>
struct Lightweight::SqlDataBinder<RgbColor>
{
    static constexpr auto ColumnType = SqlColumnTypeDefinitions::Integer {};

    static SqlResult InputParameter(Driver::Sqlite3::Statement& stmt,
                                    SqlColumnIndex column,
                                    RgbColor const& value,
                                    SqlDataBinderCallback& /*cb*/) noexcept
    {
        return Driver::Sqlite3::BindInt64(stmt, column, (value.red * 65536) + (value.green * 256) + value.blue);
    }

    static SqlResult OutputColumn(Driver::Sqlite3::Statement& stmt,
                                  SqlColumnIndex column,
                                  RgbColor* result,
                                  SqlIndicator* indicator,
                                  SqlDataBinderCallback& /*cb*/) noexcept
    {
        // Every fetched row runs GetColumn below for this column.
        return Driver::Sqlite3::RegisterOutputColumn(stmt, column, result, indicator);
    }

    static SqlResult GetColumn(Driver::Sqlite3::Statement& stmt,
                               SqlColumnIndex column,
                               RgbColor* result,
                               SqlIndicator* indicator,
                               SqlDataBinderCallback const& /*cb*/) noexcept
    {
        auto packed = std::int64_t {};
        auto const read = Driver::Sqlite3::ReadInt64(stmt, column, packed, indicator);
        if (!Succeeded(read) || (indicator && *indicator == SqlNullData))
            return read; // NULL leaves *result untouched
        if (packed < 0 || packed > 0xFFFFFF)
            return Driver::Sqlite3::Fail(stmt, "22003", "not an RGB color");
        *result = RgbColor { .red = static_cast<std::uint8_t>(packed / 65536),
                             .green = static_cast<std::uint8_t>((packed / 256) % 256),
                             .blue = static_cast<std::uint8_t>(packed % 256) };
        return read;
    }
};
#endif
```

On the SQLite3 driver, as through ODBC, a parameter stays bound across executions until it is bound again,
the parameters are reset (`Driver::Sqlite3::ResetParameters()`) or another query is prepared: a statement
bound once with `BindInputParameter()` executes again with the same values, and binding one parameter again
changes only that one. A parameter that was never bound fails `Execute()` with SQLSTATE `07002` instead of
writing NULL. Text and bytes bound to a statement without result columns (an `INSERT`, `UPDATE` or `DELETE`)
are referenced, not copied, so the bound value must stay alive as long as the binding is executed, as through
ODBC; a number is copied when it is bound, so a change to the variable is seen only once it is bound again.
Parameters bound by hand are not read by `ExecuteDirect()` on the SQLite3 driver, which binds a parameter to a
prepared statement and prepares the direct query's text afresh. On a statement that has prepared nothing,
`stmt.BindInputParameter(1, 42)` itself throws `SqlException` with SQLSTATE `HY010` ("no statement is prepared");
after an earlier direct query the bind goes to that query's statement, and a parameter it does not have throws
`std::invalid_argument` (`07009`). Through ODBC, `stmt.BindInputParameter(1, 42); stmt.ExecuteDirect("SELECT ?")`
reads the bound value. Pass the values to `Prepare()` and `Execute(args...)` instead.

### Mixing `Execute(args...)` and `BindInputParameter()`

`Execute(args...)`, `ExecuteWithVariants()` and the batches bind values that need not outlive the call,
such as the temporary in `stmt.Execute(std::string { "a" }, 1)`. So the first `BindInputParameter()` after
such a call resets every parameter binding that call made, and releases the copies kept for them: bind
every parameter again before the next `Execute()` without arguments. A parameter that is not bound again
fails that `Execute()` rather than executing a value that is gone, with the driver's "parameter not bound"
error: SQLSTATE `07002` on the SQLite3 driver and on SQL Server, `HY000` through the SQLite and PostgreSQL
ODBC drivers (measured on Windows). Binding by hand right after `Prepare()`, and executing a binding made by hand any number of
times, are not affected. The same holds on every driver.

## Custom Column Data Type Binder Example

Suppose you have a custom type `Celsius` that wraps a `double` (the first lines of the example below).
To bind it, specialize `SqlDataBinder<>` and forward each member to the binder of the wrapped type.
Because every member only composes `SqlDataBinder<double>`, the binder takes `auto& stmt` and names no
driver. Give each member a `requires`-clause that asks for the member it forwards to, as the library's own
composing binders (`std::optional<T>`, `Field<T>`) do: in a build with more than one driver the library
asks every binder about every driver's statement type, and without the clause a binder that composes a
leaf binder lacking an overload for one driver (say, your own ODBC-only leaf binder) compiles in an
ODBC-only build but fails to compile in a build with the SQLite3 driver too, even if only ODBC connections
are used. With the clause the type is simply not bindable on that driver's statements: binding it there
throws `SqlException` with `IM001` at run time. (Forwarding through `Driver::BindInputParameter()` instead of
the wrapped type's binder has the same effect for the input side.)

<!-- snippet: doc-binder-composite -->
```cpp
struct Celsius
{
    double value {};
};

template <>
struct Lightweight::SqlDataBinder<Celsius>
{
    static constexpr auto ColumnType = SqlDataBinder<double>::ColumnType;

    // Each member is offered for exactly the statements SqlDataBinder<double> takes (the requires-clauses): in a build
    // with several drivers the library asks every binder about every driver's statement type.
    static SqlResult InputParameter(auto& stmt, SqlColumnIndex column, Celsius const& v, SqlDataBinderCallback& cb) noexcept
        requires requires { SqlDataBinder<double>::InputParameter(stmt, column, v.value, cb); }
    {
        return SqlDataBinder<double>::InputParameter(stmt, column, v.value, cb);
    }

    static SqlResult OutputColumn(
        auto& stmt, SqlColumnIndex column, Celsius* r, SqlIndicator* ind, SqlDataBinderCallback& cb) noexcept
        requires requires { SqlDataBinder<double>::OutputColumn(stmt, column, &r->value, ind, cb); }
    {
        return SqlDataBinder<double>::OutputColumn(stmt, column, &r->value, ind, cb);
    }

    static SqlResult GetColumn(
        auto& stmt, SqlColumnIndex column, Celsius* r, SqlIndicator* ind, SqlDataBinderCallback const& cb) noexcept
        requires requires { SqlDataBinder<double>::GetColumn(stmt, column, &r->value, ind, cb); }
    {
        return SqlDataBinder<double>::GetColumn(stmt, column, &r->value, ind, cb);
    }

    static std::string Inspect(Celsius const& v)
    {
        return std::format("{}", v.value);
    }
};
```

This is the binder `src/tests/DocExampleTests.cpp` runs (`Doc.Binder.Composite`, on every database and
driver), and `src/tests/DriverSeamTests.cpp` tests the same composition as an input parameter (`Execute()`),
as a bound output column (`BindOutputColumns()`) and through `ExecuteDirectScalar()`, on both drivers.
Under block prefetch (the default) `ExecuteDirectScalar<T>()` and a bound column keep such a result set on
the per-row path so the binder runs; a raw `GetColumn<T>()` on a result set that is already block-prefetched
throws `HY000` instead (see [Custom types and block prefetch](#custom-types-and-block-prefetch)).

The binder's members:

- `ColumnType` is the column type used when the type appears in a `DataMapper` record or a migration,
  e.g. `SqlColumnTypeDefinitions::Guid {}`.
- `OutputColumn()` binds `r` so that each fetched row writes into it; `ind` receives the
  value's length or `SqlNullData`.
- `GetColumn()` reads the current row's value at `column` on demand.
- The `SqlDataBinderCallback` gives access to runtime information (such as the server type) and lets
  the binder plan work to run after execution (`PlanPostExecuteCallback()`) or after a fetched column was processed (`PlanPostProcessOutputColumn()`).

## InputParameter()

The `InputParameter()` function binds the custom type to the SQL statement as an input parameter.

It is usually sufficient to call one of the already existing `SqlDataBinder<T>::InputParameter(...)` 
functions for the underlying type.

Sometimes you may need to perform additional operations, such as converting the custom type to the
underlying type, before calling the `SqlDataBinder<T>::InputParameter(...)` function. Then you can
make use of the passed `callback` to also make sure any additional operations are performed
at the end of the binding process.

A binder that binds a copy it made (a converted string, a value in another layout) instead of the
caller's value must keep that copy alive for as long as the parameter is bound to it: the driver reads
it at every `Execute()` until the parameter is bound again. Hand the copy to
`callback.KeepInputParameterAlive(column, buffer)` once the bind has succeeded, or wrap the bind in
`detail::KeepAliveIfBound()`, which does exactly that. The same holds on every driver; the ODBC overload
of such a binder looks like this:

```cpp
static SqlResult InputParameter(Driver::Odbc::Statement& stmt,
                                SqlColumnIndex column,
                                CustomType const& value,
                                SqlDataBinderCallback& cb) noexcept
{
    auto const copy = std::make_shared<int>(value.value * 10);
    return detail::KeepAliveIfBound(
        cb,
        column,
        copy,
        Driver::Odbc::ToResult(SQLBindParameter(
            stmt.handle, column, SQL_PARAM_INPUT, SQL_C_SLONG, SQL_INTEGER, 0, 0, copy.get(), 0, nullptr)));
}
```

The statement releases the copy when the parameter is bound again after an execution (a failed one too), when a batch it was
bound for has executed, and when the parameter bindings are dropped (a new query is prepared, or a direct
query replaces a prepared one, or a bind by hand resets the bindings of an `Execute(args...)` call, see
[Mixing `Execute(args...)` and `BindInputParameter()`](#mixing-executeargs-and-bindinputparameter)). A failed
bind hands nothing over, so the previous binding keeps its buffers.

## OutputColumn()

The `OutputColumn()` function binds the custom type to the SQL statement as an output parameter.

It is usually sufficient to call one of the already existing `SqlDataBinder<T>::OutputColumn(...)`

## GetColumn()

The `GetColumn()` function retrieves the custom type from the SQL statement.

Calling `GetColumn()` is usually less efficient than calling `OutputColumn()` because it requires
an additional copy operation.

### Custom types and block prefetch

By default a connection fetches eligible result sets (all columns numeric, temporal or GUID) in blocks
of rows and serves `GetColumn<T>()` from that block buffer (see "Transparent block-prefetch" in
[usage.md](usage.md)). The block buffer holds the column's value as a built-in type; it cannot run a
custom binder. Where the column type is known before the first fetch, Lightweight keeps such a result
set on the per-row path, so the custom binder runs: a column bound with `BindOutputColumns()`,
`ExecuteDirectScalar<CustomType>()`, and the members of a record read with `SqlRowIterator<T>`.

A raw `GetColumn<CustomType>()` on a result set that is already block-prefetched learns the type too late
and throws a `SqlException` (SQLSTATE `HY000`) instead of returning a wrong value. Two ways out:

- bind the column with `BindOutputColumns()` (or `BindOutputColumn()`) before the first `FetchRow()`, or
- disable block prefetch for the connection with `SqlConnection::SetDefaultPrefetchDepth(1)`.

`char` is handled the same way: its binder reads the column as text, which the block buffer does not do for
a numeric column, so `GetColumn<char>()` on a block-prefetched result set throws `HY000` too, while a bound
`char` keeps the per-row path. Reading a built-in type from a column of another kind (for example a `REAL`
column as `std::string`) follows the rules in "Reading a column as another type under prefetch" in
[usage.md](usage.md#reading-a-column-as-another-type-under-prefetch).

## Inspect()

The `Inspect()` function is used to provide a human-readable representation of the custom type.

This function should be used purely for debugging purposes.

## UnwritableYear() (optional)

`static std::optional<std::int16_t> UnwritableYear(T const& value) noexcept` tells, before anything is
bound, that a value holds a date or timestamp whose year cannot be written (a negative year, see below), and
returns that year. The binders of `SqlDate`, `SqlDateTime`, `std::optional`, `Field`, `BelongsTo` and
`SqlVariant` define it, and a batch that executes row by row checks every row through it before the first
one is stored. A custom binder that wraps a date should define it too, forwarding to the date's binder.
Without it, its bad rows are still refused with `22008`, by the wrapped date's `InputParameter()`, but in
such a batch the rows before the bad one are already stored.

The hook must have exactly this signature. A binder that declares a member named `UnwritableYear` with
another one (returning `std::optional<int>`, say, or not `noexcept`) does not compile: `SqlBinderChecksYear<T>` fails with a
`static_assert` that names the expected signature, rather than skipping the hook and storing the rows before
a bad one.

## A NULL row in a bound variable

A bound output column that is not a `std::optional` reads a NULL row as `T{}`, on every database, per row
and under block prefetch alike, so it never keeps the previous row's value. SQL Server's and PostgreSQL's
drivers leave a buffer bound in place untouched on NULL, so the statement resets a variable whose type is
trivially copyable (the integers, floating point, `char`, `SqlGuid`, `SqlDate`, `SqlTime`, `SqlDateTime`,
`SqlNumeric`, and a custom type of that kind) after its binder's own post-processing. A `Field` or a
`BelongsTo` has the value it wraps reset, so whether it is modified is the same after a NULL row as after any
other. A custom binder of a type that is not trivially copyable (one that owns memory) must set the value
itself on NULL, in the step it plans with `PlanPostProcessOutputColumn()`, as the string and binary binders do.

For a trivially copyable custom type:

- The reset reads the `indicator` passed to its `OutputColumn()`. A binder that binds an indicator of its own
  instead must still write `SqlNullData` (or the length) to the one it was passed, or the reset reads a stale
  indicator.
- The reset overwrites whatever the binder wrote into the value on a NULL row (a NULL sentinel, say) with
  `T{}`. There is no opt-out; read such a column into a `std::optional<T>` instead.
## `SqlGuid` and `SqlTime`: what a read returns

- **`SqlGuid` on SQLite.** SQLite stores a GUID as text. Reading a column whose text is not a GUID (see
  `SqlGuid::TryParse()`) as a `SqlGuid` fails with a `SqlException`, SQLSTATE `22018` (invalid character
  value for cast specification), through `GetColumn()` and a bound output column (the fetch fails), on
  the ODBC driver and the native SQLite3 driver alike. It used to read as the all-zero GUID. A `SqlVariant` read does not fail: the SQLite driver reports the column as
  text, so the variant holds a `SqlGuid` where the text is one, and the text as a `std::string` otherwise.
  A variant reads through the `SqlGuid` binder, and so fails with `22018`, only where the driver reports
  the column as `SQL_GUID`.
- **`SqlDate` and `SqlDateTime` with a negative year are not written.** SQLite would store text no reader
  accepts, SQL Server rejects such a date, and PostgreSQL stores a BC date its driver reads back without the
  sign; so binding one fails with a `SqlException`, SQLSTATE `22008`, also inside a `std::optional`, a `Field`
  or a `SqlVariant`. A batch checks every row first, also where it executes row by row (a column batch whose
  range is not contiguous or whose element type has no array binding, a row batch with a column that is not
  bound in place, an accessor that returns its value by value, or a driver without row-wise parameter
  arrays), so no row of it is stored. Years 0 to 9999 are written as before (PostgreSQL itself refuses year 0).
- **`SqlTime` carries whole seconds.** It is bound as `SQL_C_TYPE_TIME`, whose structure has no fraction,
  so after a read the fraction is always 0, on every database and path; a fraction set before writing is
  not stored. The native SQLite3 driver matches this: it writes `HH:MM:SS` and drops a fraction it finds in
  stored time text when reading it as a `SqlTime`.

## Integer types: full range on every database

Every built-in integer type round-trips its full range through an input parameter, an output column,
`GetColumn()` and the batch paths, given a column wide enough to hold it:

- An input parameter declares an SQL type that holds the whole range: `int8_t` as `SMALLINT`, `uint16_t`
  as `INTEGER`, `uint32_t` as `BIGINT`. SQL Server checks a value against the declared type, so a narrower
  one rejected `-1` as an `int8_t` and anything above `INT32_MAX` as a `uint32_t` with SQLSTATE `22003`.
- The SQLite ODBC driver does not convert the C types of `int8_t` and `uint32_t` over their range (it
  stored `-1` as `255` and `4294967295` as `-1`, and read a `uint32_t` above `INT32_MAX` back as
  `INT32_MAX`). There, selected by `SqlQueryFormatter::ConvertsNarrowIntegerCTypes()`, those two binders
  stage each value through a wider C type: an 8-byte staging buffer per input parameter, one buffer per
  column of a column-wise batch, one staging value plus a copy per row for an output column. A row-wise
  `ExecuteBatch(rows, accessors...)` carrying such a column executes row by row on SQLite, and the
  DataMapper and `FetchAllRowWise()` read a record with such a member per row there. PostgreSQL and SQL Server bind them in place,
  as before.

The column types the DataMapper creates for these records are unchanged (`int8_t` → `TINYINT`, `uint16_t`
→ `SMALLINT`, `uint32_t` → `INTEGER`), and they do not hold the type's whole range on every database
(`TINYINT` is 0..255 on SQL Server; `INTEGER` is 32-bit signed on SQL Server and PostgreSQL). Declare a wider
column where the full range matters.

On SQLite a staged read checks the range too, on the per-row path and under block prefetch alike: it accepts
the type's own range and the form an older version stored (below), and fails with SQLSTATE `22003` for
anything else (300 or -129 read as an `int8_t`, 4294967296 or -2147483649 as a `uint32_t`), as SQL Server
reports a value outside the type. A `NULL` read into a bound non-optional `int8_t` or `uint32_t` sets it to 0,
as the block prefetch does. Through PostgreSQL's driver such a read converts without an error. A value passed
through `BindInputParameter()` on SQLite is copied when it is bound, so bind it again after changing it.

**SQLite databases written by an older version.** Before, `int8_t` -128..-1 was stored as 128..255 and a
`uint32_t` above `INT32_MAX` as its negative 32-bit pattern (4294967295 as -1). Those rows read back
unchanged: a read into `int8_t` takes 128..255 as -128..-1, and a read into `uint32_t` takes
-2147483648..-1 as 2147483648..4294967295. The other narrow types (`uint8_t`, `int16_t`, `uint16_t`, `bool`,
`char`) were stored as they are now. A query that compares such a column with a value (`WHERE c = ?` with -1)
binds the true value, so it does not match the old rows until they are rewritten. Rewriting them once per
affected column is recommended, not required for reading; both statements are idempotent:

```sql
UPDATE "Table" SET "SmallColumn" = "SmallColumn" - 256 WHERE "SmallColumn" BETWEEN 128 AND 255;  -- int8_t
UPDATE "Table" SET "LargeColumn" = "LargeColumn" + 4294967296 WHERE "LargeColumn" < 0;          -- uint32_t
```

**The native SQLite3 driver** (`SqliteConnectInfo`) stores the true value of every integer type, with nothing to
stage, and reads the rows an older version stored through ODBC the same way: `int8_t` takes 128..255 as -128..-1,
`uint32_t` takes -2147483648..-1 as 2147483648..4294967295, anything else outside the type fails with `22003`.
Every integer read follows the rule of the ODBC block prefetch, the ODBC path's default: a value that does not fit
the type fails with `22003`, a real is truncated toward zero first, and a 64-bit type takes the stored bits.
Text is read strictly, as an integer, a `double` or a `SqlNumeric<P, S>`, by one rule on every platform: text that
starts with a digit, `-` or `.`, is no hexadecimal number and is wholly one number (`'12'`, `'1e3'`, `'1.5'`, `'.5'`,
`'-.5'`, `'5.'`) reads as that number by the same rules; any other text (`'abc'`, `''`, `'12abc'`, `' 5'`, `'+5'`,
`'0x10'`, `'nan'`, `'INF'`) and a blob read as NULL. All-digit text (with an optional `-`) is an integer: beyond the
64-bit signed range it reads exactly into a `uint64_t` where it fits and fails with `22003` for any other integer type,
never rounded; a `double` takes the nearest double. Text with a fraction or an exponent follows the rule of a real: the
nearest double, truncated toward zero for an integer type (so `'12345678901234567890.0'` into a `uint64_t` is the
rounded double's value). Text whose real is subnormal (`'1e-310'`) or beyond the range of a `double` (`'1e400'`,
`'1e-400'`) reads as NULL. `SqlDynamicNumeric` parses text as an exact
decimal and refuses text that is none with `22003`, as the ODBC path does (the ODBC path reads `''` as 0).

Through ODBC the SQLite ODBC driver reads text by its own prefix parse instead: the Windows build reads `'12abc'` as 12,
`'1e3'` in a `TEXT` column as 1 when read as an integer, `' 5'` and `'+5'` as 5, `'0x10'` as 16, and `'nan'` and `'INF'`
as a NaN and an infinity when read as a `double`; `'.5'` and `'-.5'` read as an integer are NULL through it and 0
natively. The block prefetch of an `INTEGER` column converts a cell that is no
integer (a real such as 1.5, text such as `'12abc'`) through `SQL_C_SBIGINT`, which depends on the driver's build: the
Windows build reads such a cell as NULL; another build may give the number truncated toward zero (1, 12).

## Narrow text on SQL Server

A `std::string`, `SqlText`, `SqlAnsiString` or another narrow text that holds UTF-8 is sent to SQL Server as UTF-16 when it
has characters outside ASCII, so a column of a Unicode type such as `NVARCHAR` stores every one of them.

**On Windows** narrow text is in the code page of the process instead: the driver converts it from there, and back when
it is read. UTF-8 text in a `std::string` therefore comes back as it was written, but other programs see other
characters in the column. Use `std::u8string`, `std::u16string` or `std::wstring` for such text there.

A `SqlVariant` reads an `NVARCHAR` value as UTF-8 into a `std::string` on every platform. It remembers that in
`SqlVariant::isUtf8Text`, so writing the variant back sends it as UTF-16 and the column keeps its characters, on Windows
too. This holds for the variant and its copies, not for the `std::string` taken out of it: bound on its own, or put into a
new `SqlVariant`, that is narrow text like any other. Assigning a new value to the variant clears the mark.

## `bool`

A `bool` is never written by the driver into the `bool` itself: a `bool` holding any byte but 0 or 1 is undefined
behaviour, and PostgreSQL's driver converts a number to `SQL_C_BIT` by writing its low byte (2 as 2, -1 as 0xFF,
256 as 0). A per-row read (`GetColumn`, a bound column, `ExecuteDirectScalar`, `SqlRowIterator`) reads into a
value the statement stages, through the C type that fits the column's described SQL type (a `SqlVariant` reads a
column described as `SQL_BIT` through the same `bool` read):

| Column type                                              | Read as         | Reads as `true` / `false`                                    |
|----------------------------------------------------------|-----------------|--------------------------------------------------------------|
| integer or bit (`BIT`, `BOOLEAN`, `SMALLINT` … `BIGINT`) | `SQL_C_SBIGINT` | 1 / 0; -1 is `true` on PostgreSQL (see below); else `22003`  |
| floating point or decimal (`REAL`, `FLOAT`, `NUMERIC` …) | `SQL_C_DOUBLE`  | [1, 2) / [0, 1); else `22003`, as ODBC converts to `SQL_C_BIT` |
| text and anything else                                   | `SQL_C_BIT`     | byte 1 / 0 (0xFF as -1 above); else `22003`                  |

The block prefetch, including a prefetched `SqlVariant` of a bit column, applies the same rule to the number it
holds, so a single read gives the same result with and without prefetch on every database: anything but 0 and 1
(and -1 on PostgreSQL) fails with `22003`. Text goes through `SQL_C_BIT` because the drivers parse ``'true'`` only
there (through `SQL_C_SBIGINT` SQLite reports it as `NULL` and PostgreSQL as 0). On SQLite, text in a column
described as integer or bit (``'true'`` in a `BOOLEAN` column) therefore reads as `NULL`, per row as under prefetch;
earlier versions read it as `true` per row. Choosing the C type costs a look-up of the column's type, which the
statement asks the driver once per result set and column; a column bound before `Execute()` describes the prepared
statement. A `NULL` read into a bound non-optional `bool` sets it to `false`, as the block prefetch does.

**PostgreSQL: a boolean true as -1.** psqlODBC with the connection option `TrueIsMinus1=1` reports a `BOOLEAN`
true as -1 (through `SQL_C_BIT` the byte 0xFF). Since the option is not visible to the library, a `bool` read on
PostgreSQL accepts -1 as `true` whatever the connection string says (`SqlQueryFormatter::BooleanTrueMayBeMinusOne`);
in particular, -1 in an `INTEGER` or `BIGINT` column reads as `true` there, where it fails with `22003` on SQL
Server and SQLite. For single reads, any other number (2, 255, 256, -2 …) still fails with `22003`; the row-wise
fetch below takes what the driver writes instead.

**The row-wise fetch differs.** `FetchAllRowWise` — and the DataMapper's `All()`, `First(n)`, `Range()` and the
two-record JOIN, which use it for a record whose columns are all fixed-width — binds each record's `bool` in place
as `SQL_C_BIT`, so it takes what the driver's bit conversion writes, then checks that byte before the record is
used: 0 and 1 read as they are, 0xFF as `true` on PostgreSQL, any other byte fails with `22003`. For a number other
than 0 or 1 that means:

- **SQL Server** fails the row with `22003`, as a single read does.
- **PostgreSQL** writes the number's low byte: a number whose low byte is 1 or 0xFF reads `true` (257 and -255 via
  0x01; 255, 511, -1 and -257 via 0xFF), one whose low byte is 0 reads `false` (256, 512, -256), and any other
  fails with `22003` (2, 254).
- **SQLite** writes 1 for any positive number and 0 otherwise: 2, 255 and 256 read `true`, -1 reads `false`. A
  record that also has an `int8_t` or `uint32_t` member is read per row on SQLite (see above), so there 2 fails with
  `22003` as in a single read.

| Value in an integer column | Single read, with or without prefetch | Row-wise: SQL Server | PostgreSQL | SQLite  |
|----------------------------|---------------------------------------|----------------------|------------|---------|
| 2                          | `22003`                               | `22003`              | `22003`    | `true`  |
| 255                        | `22003`                               | `22003`              | `true`     | `true`  |
| 256                        | `22003`                               | `22003`              | `false`    | `true`  |
| -1                         | `22003` (`true` on PostgreSQL)        | `22003`              | `true`     | `false` |

When a row-wise block fails, the vector keeps the rows of the blocks before it, and none of the failing block.

**The native SQLite3 driver** reads a `bool` by the stored value's storage class, by the rule of a single read: an
integer 0 or 1, a real in [0, 2) as its integral part, any other number `22003`. Text and a blob read as NULL in
every column, as the SQLite ODBC driver reports them in a column described as integer or bit. It has no row-wise
fetch: every read is a single read, the DataMapper's `All()` included. Two differences to the ODBC path remain:

- Text in a column described as text (`TEXT`, `VARCHAR`) reads as NULL natively. Through ODBC the driver parses it
  leniently: `'true'`, `'T'`, `'Y'` and `'1'`..`'9'` read `true`, any other text (`'no'`, `'0'`, `''`) `false`. The
  native driver does not copy that parse; read such a column as text and decide in the application.
- A real in a `BOOLEAN` column (1.5) reads `true` natively. The Windows build of the SQLite ODBC driver answers a
  fraction read as an integer with NULL; another build may convert it to 1, `true`.

## `SqlNumeric<Precision, Scale>` precision limits

`Precision` is a count of **decimal digits**. It may be at most
`Lightweight::SqlMaxNumericPrecision`, which is **19 on every supported toolchain**:

| Toolchain | `SqlMaxNumericPrecision` | Widest column |
|-----------|--------------------------|---------------|
| GCC / Clang (native `__int128`)         | 19 | `DECIMAL(19, s)` — including MS SQL Server's `money` |
| MSVC, clang-cl (software `Int128Soft`)  | 19 | `DECIMAL(19, s)` — including MS SQL Server's `money` |

The bound is deliberately toolchain-independent. A column's precision comes from the
database schema, so a `ddl2cpp`-generated record has to compile wherever it is consumed —
a header that builds under GCC and fails under MSVC would make the generator useless.
`Lightweight::Int128`, the type that carries the unscaled value, is `__int128_t` where the
compiler has one and a software stand-in (`detail::Int128Soft`) where it does not.

`Scale` counts the digits after the decimal point and may be anywhere in
`[0, Precision]`. `Scale == Precision` is the purely fractional case: `SqlNumeric<4, 4>`
is SQL's `DECIMAL(4, 4)` and covers `[0.0000, 0.9999]`.

Note that `SQL_MAX_NUMERIC_LEN` (16) is a *byte* count, not a digit count — do not use
it as a precision bound. It is the size of `SQL_NUMERIC_STRUCT::val`, a 128-bit
mantissa, which is 38 decimal digits. **38 is not the bound either**: it is what the
ODBC struct could hold, not what this implementation can read back. What narrows it is
the **readable width** — every accessor except `ToUnscaledValue()` and `ToString()`
divides through `long double`, so no more digits can be read back through those than that
type's significand holds. The widest `long double` in use is the 80-bit x87 one, whose
64-bit significand gives 19 digits; past that nothing is readable on any platform — a
fetched `SqlNumeric<20, 0>` holding `99999999999999999999` would come back as
`100000000000000000000`.

A column wider than the bound must be read as a string.

### What each accessor delivers

Even inside the bound the accessors do not all carry the same number of digits. For a
value obtained by fetching (i.e. one whose mantissa arrived intact):

| Accessor | Significant digits | Notes |
|----------|--------------------|-------|
| `ToUnscaledValue()` | up to `Precision` | Returns `Lightweight::Int128`. The only accessor that yields the raw integer. |
| `ToString()` | up to `Precision` | Rendered from the unscaled integer, not by formatting a `long double`, so every digit survives on every toolchain. |
| `ToLongDouble()` | 15 guaranteed; up to 19 in practice | Bounded by `long double`: at most 19 (x87 80-bit); **15 where `long double` is a `double`** (MSVC, Clang on Apple Silicon). |
| `ToDouble()` | 15 | `std::numeric_limits<double>::digits10`. |
| `ToFloat()` | **7** | `std::numeric_limits<float>::digits10`. |
| `operator==`, `operator<=>` | up to `Precision` | Compare the unscaled integers, so different numbers never compare equal. `operator==` also takes a `SqlNumeric` of another scale: `1.5` equals `1.50`. |

So the comparisons, `ToUnscaledValue()` and `ToString()` are exact to the declared precision everywhere,
including MSVC; the floating-point accessors are not. If you need more than 15 digits out
of a `SqlNumeric`, use one of those two rather than `ToDouble()`.

Neither `Int128` implementation is formattable by `std::format` (the native `__int128_t`
is not either), so render an unscaled value with
`Lightweight::detail::Int128ToString(value.ToUnscaledValue())`, or just use `ToString()`.

### How many of those digits survive a round-trip

Declaring a wide `Precision` does not by itself guarantee that every digit is
*transferred*. What you can rely on:

- **Up to `std::numeric_limits<double>::digits10` (15) significant decimal digits:
  exact everywhere.** Every backend and driver combination round-trips such a value
  unchanged. Beyond that, note that narrowing to 15 significant digits can round *into*
  the integral part — `123456789012345.6789` becomes `123456789012346` — so a wide
  value is not merely "right up to the decimal point".
- **Beyond 15 significant digits: only on the native `SQL_C_NUMERIC` path.** Two
  independent things can narrow the value to a `double` (≈15 significant digits):
  - The binder deliberately falls back to `SQL_C_DOUBLE` for SQLite and MS SQL Server,
    whose drivers do not handle `SQL_NUMERIC_STRUCT` usably (see
    `NativeNumericSupportIsBroken`). This is why MS SQL Server's own `money` loses
    precision on MS SQL Server: its maximum `922337203685477.5807` reads back as
    `922337203685477.6250`.
  - Some driver *builds* narrow internally even on the native path. The psqlODBC that
    ships for Windows converts through a `double` before filling `SQL_NUMERIC_STRUCT`,
    so a 19-digit value comes back as the mantissa of its nearest `double`; the Linux
    build of the same driver transfers the mantissa verbatim.

  PostgreSQL on Linux is therefore the only combination that carries a full 19-digit
  value end to end today.

One further limit is independent of the driver: assigning from a `float`/`double` — the
only value-setting API besides fetching — is bounded by that floating-point type, so
`SqlNumeric<19, 4> { 922337203685477.5807 }` already holds `922337203685477.6250`
before any database is involved.

If you need exactness above 15 digits on an arbitrary backend, read the column as a
string instead.

## How `SqlVariant` decides which alternative to fill

`SqlDataBinder<SqlVariant>::GetColumn` asks the driver for the column's concise ODBC SQL type
code with **`SQLDescribeCol`** and dispatches into the matching variant alternative. It does not
ask `SQLColAttribute(SQL_DESC_CONCISE_TYPE)`, which the SQLite ODBC driver answers with `SQL_WCHAR`
for a BLOB column. A statement asks it once per result set and column, so the rows after the first
cost no describe call.

The verbose `SQL_DESC_TYPE` collapses every datetime subtype into the single
value `SQL_DATETIME` (9) and every interval subtype into `SQL_INTERVAL` (10), so
it cannot distinguish DATE from TIME from TIMESTAMP. The concise type does:

| Column kind  | `SQL_DESC_CONCISE_TYPE` | Variant alternative |
|--------------|--------------------------|---------------------|
| DATE         | `SQL_TYPE_DATE` (91)     | `SqlDate`           |
| TIME         | `SQL_TYPE_TIME` (92)     | `SqlTime`           |
| TIMESTAMP    | `SQL_TYPE_TIMESTAMP` (93)| `SqlDateTime`       |
| DECIMAL / NUMERIC | `SQL_DECIMAL` (3), `SQL_NUMERIC` (2) | `SqlDynamicNumeric` |
| BINARY / VARBINARY / LONGVARBINARY | `SQL_BINARY` (-2), `SQL_VARBINARY` (-3), `SQL_LONGVARBINARY` (-4) | `SqlBinary` |

### SQLite: a cell whose value is not of its column's type

SQLite lets a cell hold a value of another type than its column's, such as the text ``'hello'`` in
an `INTEGER` column. The SQLite ODBC driver reports such a cell as NULL when it is read as the
column's type. The per-row variant read then reads the cell again as text, so it comes back as
the text, and a real NULL stays NULL.

**Known limit.** A block-prefetched result set cannot read a cell again. A raw
`cursor.GetColumn<SqlVariant>(column)` on a SQLite result set that was already block-prefetched
reads such a cell as NULL: text in an `INTEGER` or `BOOLEAN` column, and text in a `DATE` or
`TIMESTAMP` column, which the block binds as a date or timestamp. Text in a `TIME` column is kept,
because the block binds it as text (measured with the Windows build of the SQLite ODBC driver).
The following read such a cell as text:

- `SqlVariantRowCursor`, and `DataMapper::Query<SqlVariantRow>()`, which reads through it;
- `ExecuteDirectScalar<SqlVariant>()`;
- any read on a connection with `SetDefaultPrefetchDepth(1)`.

`SqlVariantRowCursor` and `ExecuteDirectScalar<SqlVariant>()` keep the result set on the
per-row path on SQLite. SQL Server and PostgreSQL enforce column types, so no such cell exists
there.

The native SQLite3 driver has no block prefetch, so the limit does not apply to it: it reads such a
cell by its storage class (text as `std::string`, a real as `double`, a blob as `SqlBinary`). Two
cells still read differently through ODBC: a real in an `INTEGER` or `BOOLEAN` column (the text of the
real with the Windows build of the driver, or the integer or `bool` another build may convert it to) and a
blob in a text column (the text of its SQL literal, `X'0102'`).

## `SqlDynamicNumeric`: exact decimals in a `SqlVariant`

`SqlNumeric<Precision, Scale>` fixes both at compile time. A value arriving through a
`SqlVariant` learns its precision and scale from the result-set metadata instead, so
DECIMAL/NUMERIC columns fill a `SqlDynamicNumeric`, which carries them alongside the value.

The number is stored as the unscaled integer `value * 10^scale` and never passes through a
binary floating-point type:

```cpp
auto const amount = value.TryGetNumeric().value();
amount.unscaledValue;   // 92233720368547  — exact
amount.scale;           // 4
amount.ToString();      // "9223372036.8547"
amount.ToDouble();      // approximation; lossy beyond a double's 15–16 significant digits
```

`TryGetLongLong()` still works for a `DECIMAL(p, 0)` column, which has no fractional part.

Both directions use the column's decimal literal rather than `SQL_C_NUMERIC`. Retrieving
`SQL_C_NUMERIC` requires the application to publish precision and scale on the descriptor
before each call and a driver that honours them — SQL Server returns scale-0 values
otherwise, and SQLite has no native `SQL_NUMERIC_STRUCT` support at all. These are the same
two backends `SqlDataBinder<SqlNumeric<P, S>>` routes around via
`NativeNumericSupportIsBroken()`. Every supported driver converts a decimal column to and
from its literal exactly, so the literal is the portable representation.

This is why `SqlNumeric<P, S>` is not simply reused here. On those same two backends its own
binder falls back to `SQL_C_DOUBLE`, so it is the exact type only where the driver's
`SQL_NUMERIC_STRUCT` support is sound — precisely the backends LASTRADA does not run on.
`SqlDynamicNumeric` also carries precision and scale as *runtime* values, which a variant
filled from a column described only at runtime needs.

### When a column does not fit

`SqlDynamicNumeric` holds the unscaled value in an `int64_t`, so it represents at most
`SqlMaxDynamicNumericPrecision` (19) significant digits. A wider column — `DECIMAL(38, 0)` is
legal ODBC — cannot be read exactly, and the binder refuses rather than returning a rounded
number. The driver does not fail in that case, so no ODBC diagnostic exists to report:

| Entry point                   | On an unrepresentable value                                            |
|-------------------------------|------------------------------------------------------------------------|
| `GetColumn`                   | Throws `SqlException` with a synthesized `SQLSTATE 22003` and a message naming the limit. Reading the statement's last error instead would yield an empty — or stale — diagnostic. Consequently it is **not** `noexcept`. |
| A bound column (`BindOutputColumns`, a `Field<SqlDynamicNumeric>` of a record) | The fetch throws the same `SqlException` as `GetColumn`. |
| `TryGetColumn`                | Returns `SQL_ERROR` and posts nothing. For callers that can degrade.    |
| `SqlVariant`                  | Falls back to `double`, so such a column stays readable (approximately) exactly as it was before this arm became exact. |

Retrieving the column is split from interpreting it — `ReadLiteral` and `FromColumnLiteral` — because
**ODBC does not let you read the same column twice.** A second `SQLGetData` is permitted only while a
character or binary value is still being delivered in parts; once it has arrived in full, a conforming
driver answers `SQL_NO_DATA`, and SQL Server's and PostgreSQL's both do. So `SqlVariant` derives the
exact value *and* its `double` fallback from one retrieved literal rather than re-reading the column.

Because `GetColumn` can now throw, the generic forwarders that wrap an arbitrary binder —
`SqlDataBinder<std::optional<T>>`, `Field<T>`, `BelongsTo<T>` — are no longer `noexcept` either. They
never could honour it: `SqlDataBinder<SqlNumeric<P, S>>::GetColumn` has always thrown from
`RequireSuccess` on a failed descriptor call, so a `std::optional<SqlNumeric<19, 4>>` column was a
latent `std::terminate`.

Binary columns keep their own `SqlBinary` alternative rather than collapsing into
`std::string`: `InputParameter` dispatches on the alternative, so a value read from a binary
column and written straight back must stay distinguishable from text to bind as
`SQL_C_BINARY` instead of `SQL_C_CHAR`. `TryGetBinary()` hands back a copy; `TryGetStringView()`
is the zero-copy view over the same bytes.

## Driver-specific connection-string requirements

When using `SqlVariant` (or any binder that dispatches on the driver-reported
column type) against PostgreSQL via psqlODBC, the following options must appear
in the connection string:

| Option         | Required value | What it controls                                                                                                              |
|----------------|----------------|-------------------------------------------------------------------------------------------------------------------------------|
| `BoolsAsChar`  | `0`            | Reports `BOOLEAN` columns as `SQL_BIT` so they dispatch into the `bool` alternative. The driver default reports them as `SQL_CHAR`. |
| `LFConversion` | `0`            | Disables LF↔CRLF translation. Required for byte-exact round-trips of `TEXT`/`VARCHAR` values containing `\n`.                  |

`TrueIsMinus1=1` is not required and is accepted: a `bool` read on PostgreSQL takes the -1 it then reports for a
`BOOLEAN` true as `true` (see [`bool`](#bool)).

The canonical postgres entry with these options is in `scripts/tests/.test-env.yml`.
