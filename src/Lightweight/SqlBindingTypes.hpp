// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>

namespace Lightweight
{

/// @brief 1-based index of a result column or statement parameter.
using SqlColumnIndex = std::uint16_t;

/// @brief Length of a bound value in bytes, or @ref SqlNullData to denote SQL NULL.
using SqlIndicator = std::ptrdiff_t;

/// @brief Indicator value denoting SQL NULL.
inline constexpr SqlIndicator SqlNullData = -1;

/// @brief Driver-neutral result code of a statement/connection operation.
///
/// The enumerator values are bit-identical to the ODBC `SQLRETURN` codes, so the ODBC driver converts for free.
// The underlying type stays 16-bit: a narrower one would fold an out-of-range driver return code onto a valid
// enumerator (256 would read as Success), so a driver failure could pass as success.
// NOLINTNEXTLINE(performance-enum-size) - must match SQLRETURN; narrower would fold e.g. 256 onto Success
enum class SqlResult : std::int16_t
{
    /// The operation succeeded.
    Success = 0,
    /// The operation succeeded and diagnostic information is available.
    SuccessWithInfo = 1,
    /// An asynchronous operation is still running.
    StillExecuting = 2,
    /// More data is needed (e.g. for data-at-execution parameters).
    NeedData = 99,
    /// No (more) data is available.
    NoData = 100,
    /// Output parameter data is available.
    ParamDataAvailable = 101,
    /// The operation failed.
    Error = -1,
    /// The handle passed to the operation was invalid.
    InvalidHandle = -2,
};

/// @brief Driver-neutral SQL data type of a result column, as the driver describes it.
///
/// One enumerator per type class callers distinguish; a driver maps its native type codes onto these
/// (the ODBC driver's mapping table lives in @c Driver/Odbc/Statement.cpp).
enum class SqlResultColumnType : std::uint8_t
{
    /// The driver reported a type that has no enumerator here.
    Unknown,
    /// Fixed-length narrow character data (@c CHAR).
    Char,
    /// Variable-length narrow character data (@c VARCHAR).
    VarChar,
    /// Long or unbounded narrow character data (@c TEXT, @c VARCHAR(MAX)).
    LongVarChar,
    /// Fixed-length wide (Unicode) character data (@c NCHAR).
    WChar,
    /// Variable-length wide (Unicode) character data (@c NVARCHAR).
    WVarChar,
    /// Long or unbounded wide (Unicode) character data (@c NVARCHAR(MAX)).
    WLongVarChar,
    /// A single bit (@c BIT, @c BOOLEAN).
    Bit,
    /// An 8-bit integer (@c TINYINT).
    TinyInt,
    /// A 16-bit integer (@c SMALLINT).
    SmallInt,
    /// A 32-bit integer (@c INTEGER).
    Integer,
    /// A 64-bit integer (@c BIGINT).
    BigInt,
    /// A single-precision floating-point number (@c REAL).
    Real,
    /// A floating-point number of driver-defined precision (@c FLOAT).
    Float,
    /// A double-precision floating-point number (@c DOUBLE PRECISION).
    Double,
    /// An exact numeric value (@c NUMERIC).
    Numeric,
    /// An exact numeric value (@c DECIMAL).
    Decimal,
    /// Fixed-length binary data (@c BINARY).
    Binary,
    /// Variable-length binary data (@c VARBINARY).
    VarBinary,
    /// Long or unbounded binary data (@c VARBINARY(MAX), @c BLOB, @c BYTEA).
    LongVarBinary,
    /// A calendar date (@c DATE).
    Date,
    /// A time of day (@c TIME).
    Time,
    /// A date and time of day (@c TIMESTAMP, @c DATETIME, @c DATETIME2).
    Timestamp,
    /// A natively typed GUID (@c UNIQUEIDENTIFIER, @c UUID).
    Guid,
};

/// @brief Tells whether a column type is one of the long types (@c LongVarChar, @c WLongVarChar,
/// @c LongVarBinary): character or binary data without a declared bound.
/// @param type The column type.
/// @return @c true for a long character or binary type.
[[nodiscard]] constexpr bool IsLongDataType(SqlResultColumnType type) noexcept
{
    return type == SqlResultColumnType::LongVarChar || type == SqlResultColumnType::WLongVarChar
           || type == SqlResultColumnType::LongVarBinary;
}

/// @brief Which declared length of a result column sizes a buffer bound to it.
enum class SqlOutputColumnLength : std::uint8_t
{
    Octets,     //!< the declared length in bytes: for a buffer of bytes (narrow text, binary)
    Characters, //!< the declared length in characters: for a buffer of characters (UTF-16 text)
};

/// @brief Tests whether a result code denotes success.
/// @param result The result code to inspect.
/// @return `true` for @ref SqlResult::Success and @ref SqlResult::SuccessWithInfo, `false` otherwise.
[[nodiscard]] constexpr bool Succeeded(SqlResult result) noexcept
{
    return result == SqlResult::Success || result == SqlResult::SuccessWithInfo;
}

/// What is done with a savepoint of a transaction (see SqlQueryFormatter::SavepointStatements()).
enum class SqlSavepointAction : std::uint8_t
{
    /// Sets the savepoint.
    Set,
    /// Forgets the savepoint and keeps what was done since.
    Release,
    /// Undoes what was done since the savepoint, and forgets it.
    Rollback,
};

/// Represents the isolation level of a SQL transaction.
///
/// The isolation level determines the degree of isolation of data between concurrent transactions.
/// The higher the isolation level, the less likely it is that two transactions will interfere with each other.
///
/// The enumerator values are bit-identical to the ODBC `SQL_TXN_*` codes, so the ODBC driver converts for free.
///
/// @see https://learn.microsoft.com/en-us/sql/odbc/reference/develop-app/transaction-isolation-levels
enum class SqlIsolationMode : std::uint8_t
{
    /// The default isolation level of the SQL driver or DBMS
    DriverDefault = 0,

    /// Transactions are not isolated from each other, allowing to concurrently read uncommitted changes.
    ReadUncommitted = 1,

    /// The transaction waits until the locked writes are committed by other transactions.
    ///
    /// The transaction holds a read lock (if it only reads the row) or write lock (if it updates
    /// or deletes the row) on the current row to prevent other transactions from updating or deleting it.
    ReadCommitted = 2,

    /// The transaction waits until the locked writes are committed by other transactions.
    ///
    /// The transaction holds read locks on all rows it returns to the application and write locks
    /// on all rows it inserts, updates, or deletes.
    RepeatableRead = 4,

    /// The transaction waits until the locked writes are committed by other transactions.
    ///
    /// The transaction holds a read lock (if it only reads rows) or write lock (if it can update
    /// or delete rows) on the range of rows it affects.
    Serializable = 8,
};

} // namespace Lightweight
