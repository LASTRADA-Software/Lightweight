// SPDX-License-Identifier: Apache-2.0

#pragma once

// Included at the end of SqlColumnTypeDefinitions.hpp, which therefore is complete here even when this
// header is the one included first.
#include "../../SqlColumnTypeDefinitions.hpp"
#include "SqlServerTime2.hpp"

#include <cstddef>
#include <optional>

#include <sql.h>
#include <sqlext.h>

namespace Lightweight
{

/// Maps ODBC data type (with given @p size and @p precision) to SqlColumnTypeDefinition
///
/// @return SqlColumnTypeDefinition if the data type is supported, otherwise std::nullopt
constexpr std::optional<SqlColumnTypeDefinition> MakeColumnTypeFromNative(int value, std::size_t size, std::size_t precision)
{
    // Maps ODBC data types to SqlColumnTypeDefinition
    // See: https://learn.microsoft.com/en-us/sql/odbc/reference/appendixes/sql-data-types?view=sql-server-ver16
    using namespace SqlColumnTypeDefinitions;
    // clang-format off
    switch (value)
    {
        case SQL_BIGINT: return Bigint {};
        case SQL_BINARY: return Binary { size };
        case SQL_BIT: return Bool {};
        case SQL_CHAR: return Char { size };
        case SQL_DATE: return Date {};
        case SQL_DECIMAL: return Decimal { .precision = size, .scale = precision };
        case SQL_DOUBLE: return Real { .precision = 53 };
        case SQL_FLOAT: return Real { . precision = precision };
        case SQL_GUID: return Guid {};
        case SQL_INTEGER: return Integer {};
        case SQL_LONGVARBINARY: return VarBinary { .size = size };
        case SQL_LONGVARCHAR: return Varchar { .size = size };
        case SQL_NUMERIC: return Decimal { .precision = size, .scale = precision };
        case SQL_REAL: return Real { .precision = 24 };
        case SQL_SMALLINT: return Smallint {};
        case SQL_TIME: return Time {};
        case SQL_TIMESTAMP: return DateTime {};
        case SQL_TINYINT: return Tinyint {};
        case SQL_TYPE_DATE: return Date {};
        case SQL_TYPE_TIME: return Time {};
        case SQL_SS_TIME2: return Time {}; // Microsoft SQL Server extension
        case SQL_TYPE_TIMESTAMP: return DateTime {};
        case SQL_VARBINARY: return VarBinary { .size = size };
        case SQL_VARCHAR: return Varchar { .size = size };
        case SQL_WCHAR: return NChar { size };
        case SQL_WLONGVARCHAR: return NVarchar { .size = size };
        case SQL_WVARCHAR: return NVarchar { .size = size };
        case SQL_UNKNOWN_TYPE: return std::nullopt;
        default: return std::nullopt;
    }
    // clang-format on
}

} // namespace Lightweight

namespace Lightweight::Driver::Odbc
{

// SqlSchema's floating-point fixups name the definitions the 4- and 8-byte ODBC float types map onto.
static_assert(MakeColumnTypeFromNative(SQL_REAL, 0, 0)
              == SqlColumnTypeDefinition { SqlColumnTypeDefinitions::Real { .precision = 24 } });
static_assert(MakeColumnTypeFromNative(SQL_DOUBLE, 0, 0)
              == SqlColumnTypeDefinition { SqlColumnTypeDefinitions::Real { .precision = 53 } });

} // namespace Lightweight::Driver::Odbc
