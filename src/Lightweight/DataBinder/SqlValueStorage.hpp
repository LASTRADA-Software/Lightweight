// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

namespace Lightweight
{

/// Lightweight-owned storage of a SQL DATE value.
///
/// Layout-identical to ODBC's `SQL_DATE_STRUCT`, so an ODBC driver can bind it in place without a copy.
///
/// @ingroup DataTypes
struct SqlDateStorage
{
    /// Year, may be negative.
    std::int16_t year;
    /// Month of the year, 1-12.
    std::uint16_t month;
    /// Day of the month, 1-31.
    std::uint16_t day;
};

/// Lightweight-owned storage of a SQL TIMESTAMP / DATETIME value.
///
/// Layout-identical to ODBC's `SQL_TIMESTAMP_STRUCT`.
///
/// @ingroup DataTypes
struct SqlTimestampStorage
{
    /// Year, may be negative.
    std::int16_t year;
    /// Month of the year, 1-12.
    std::uint16_t month;
    /// Day of the month, 1-31.
    std::uint16_t day;
    /// Hour of the day, 0-23.
    std::uint16_t hour;
    /// Minute of the hour, 0-59.
    std::uint16_t minute;
    /// Second of the minute, 0-59.
    std::uint16_t second;
    /// Fractional seconds in nanoseconds.
    std::uint32_t fraction;
};

/// Lightweight-owned storage of a SQL TIME value with fractional seconds.
///
/// Layout-identical to the SQL Server ODBC extension `SQL_SS_TIME2_STRUCT` (12 bytes, padded).
///
/// @ingroup DataTypes
struct SqlTime2Storage
{
    /// Hour of the day, 0-23.
    std::uint16_t hour;
    /// Minute of the hour, 0-59.
    std::uint16_t minute;
    /// Second of the minute, 0-59.
    std::uint16_t second;
    /// Fractional seconds in microseconds, as `SqlTime` writes and reads them.
    ///
    /// No driver reads or writes this field today: `SqlTime` binds as `SQL_C_TYPE_TIME`, whose
    /// `SQL_TIME_STRUCT` ends after `second`. A binding as `SQL_C_SS_TIME2` would hand the driver this field
    /// as nanoseconds, so such a binding must convert it first.
    std::uint32_t fraction;
};

/// Lightweight-owned storage of a SQL NUMERIC / DECIMAL value.
///
/// Layout-identical to ODBC's `SQL_NUMERIC_STRUCT`.
///
/// @ingroup DataTypes
struct SqlNumericStorage
{
    /// Total number of decimal digits.
    std::uint8_t precision;
    /// Number of digits after the decimal point.
    std::int8_t scale;
    /// 1 for positive, 0 for negative.
    std::uint8_t sign;
    /// Little-endian unscaled magnitude.
    std::uint8_t val[16];
};

} // namespace Lightweight
