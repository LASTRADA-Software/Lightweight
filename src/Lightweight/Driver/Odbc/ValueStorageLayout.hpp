// SPDX-License-Identifier: Apache-2.0

#pragma once

// Pins Lightweight's value storage structs against the ODBC structs they stand in for.
//
// The date, time, timestamp and numeric binders hand `&value.sqlValue` to the driver as the ODBC struct, so the
// layouts must match byte for byte: size, alignment and every member offset. Each of those binders includes this
// header, so a mismatch fails the library build rather than corrupting values at run time.

// <sql.h> below needs a few symbols resolved first — see SqlOdbcPrelude.hpp's header comment.
#include "../../DataBinder/SqlValueStorage.hpp"
#include "SqlOdbcPrelude.hpp"
#include "SqlServerTime2.hpp"

#include <cstddef>
#include <type_traits>

#include <sql.h>
#include <sqlext.h>

namespace Lightweight::Driver::Odbc::detail
{

/// Whether @p Ours can be handed to the driver in place of @p Odbc: same size and alignment, and plain data.
template <typename Ours, typename Odbc>
inline constexpr bool SameStorageLayout = sizeof(Ours) == sizeof(Odbc) && alignof(Ours) == alignof(Odbc)
                                          && std::is_standard_layout_v<Ours> && std::is_trivially_copyable_v<Ours>;

static_assert(SameStorageLayout<SqlDateStorage, SQL_DATE_STRUCT>);
static_assert(SameStorageLayout<SqlTimestampStorage, SQL_TIMESTAMP_STRUCT>);
static_assert(SameStorageLayout<SqlTime2Storage, SQL_SS_TIME2_STRUCT>);
static_assert(SameStorageLayout<SqlNumericStorage, SQL_NUMERIC_STRUCT>);
static_assert(sizeof(SqlTime2Storage) == 12);

static_assert(offsetof(SqlDateStorage, year) == offsetof(SQL_DATE_STRUCT, year));
static_assert(offsetof(SqlDateStorage, month) == offsetof(SQL_DATE_STRUCT, month));
static_assert(offsetof(SqlDateStorage, day) == offsetof(SQL_DATE_STRUCT, day));
static_assert(offsetof(SqlTimestampStorage, year) == offsetof(SQL_TIMESTAMP_STRUCT, year));
static_assert(offsetof(SqlTimestampStorage, month) == offsetof(SQL_TIMESTAMP_STRUCT, month));
static_assert(offsetof(SqlTimestampStorage, day) == offsetof(SQL_TIMESTAMP_STRUCT, day));
static_assert(offsetof(SqlTimestampStorage, hour) == offsetof(SQL_TIMESTAMP_STRUCT, hour));
static_assert(offsetof(SqlTimestampStorage, minute) == offsetof(SQL_TIMESTAMP_STRUCT, minute));
static_assert(offsetof(SqlTimestampStorage, second) == offsetof(SQL_TIMESTAMP_STRUCT, second));
static_assert(offsetof(SqlTimestampStorage, fraction) == offsetof(SQL_TIMESTAMP_STRUCT, fraction));
static_assert(offsetof(SqlTime2Storage, hour) == offsetof(SQL_SS_TIME2_STRUCT, hour));
static_assert(offsetof(SqlTime2Storage, minute) == offsetof(SQL_SS_TIME2_STRUCT, minute));
static_assert(offsetof(SqlTime2Storage, second) == offsetof(SQL_SS_TIME2_STRUCT, second));
static_assert(offsetof(SqlTime2Storage, fraction) == offsetof(SQL_SS_TIME2_STRUCT, fraction));
static_assert(offsetof(SqlNumericStorage, precision) == offsetof(SQL_NUMERIC_STRUCT, precision));
static_assert(offsetof(SqlNumericStorage, scale) == offsetof(SQL_NUMERIC_STRUCT, scale));
static_assert(offsetof(SqlNumericStorage, sign) == offsetof(SQL_NUMERIC_STRUCT, sign));
static_assert(offsetof(SqlNumericStorage, val) == offsetof(SQL_NUMERIC_STRUCT, val));

} // namespace Lightweight::Driver::Odbc::detail
