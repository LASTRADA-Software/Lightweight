// SPDX-License-Identifier: Apache-2.0

#pragma once

// <sql.h> below needs a few symbols resolved first — see SqlOdbcPrelude.hpp's header comment.
#include "SqlOdbcPrelude.hpp"

#include <sql.h>
#include <sqlext.h>

// Microsoft SQL Server extension for TIME(7) with fractional seconds, for when <msodbcsql.h> is not included.
// This is supported by SQL Server 2008 and later, MariaDB and MySQL ODBC drivers.
// clang-format off
#if !defined(SQL_SS_TIME2)
    #define SQL_SS_TIME2 (-154)

    /// The SQL Server ODBC extension's buffer for a @c TIME(7) value (@c SQL_SS_TIME2 in @c msodbcsql.h).
    struct SQL_SS_TIME2_STRUCT
    {
        /// Hour of the day, 0 to 23.
        SQLUSMALLINT hour;
        /// Minute of the hour, 0 to 59.
        SQLUSMALLINT minute;
        /// Second of the minute, 0 to 59.
        SQLUSMALLINT second;
        /// Fractional seconds in nanoseconds (0 to 999'999'999).
        SQLUINTEGER fraction;
    };

    static_assert(
        sizeof(SQL_SS_TIME2_STRUCT) == 12,
        "SQL_SS_TIME2_STRUCT size must be padded 12 bytes, as per ODBC extension spec."
    );
#endif
// clang-format on
