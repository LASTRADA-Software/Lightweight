// SPDX-License-Identifier: Apache-2.0

#pragma once

// See SqlOdbcPrelude.hpp's header comment for why this replaces a direct <Windows.h> include.
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include "Driver/Odbc/SqlOdbcPrelude.hpp"
#endif

#include <cstddef>
#include <cstdint>
#include <optional>
#include <variant>

namespace Lightweight
{

/// @brief Represents if a column is nullable or not.
enum class SqlNullable : uint8_t
{
    NotNull,
    Null,
};

namespace SqlColumnTypeDefinitions
{

    // `legacyLob` on Varchar, NVarchar and VarBinary declares SQL Server's TEXT, NTEXT and IMAGE, and is what
    // SqlSchema reports for such a column. Other databases ignore it. It takes part in comparisons, so a live
    // TEXT column differs from a declared Varchar of the same size.
    //
    // `Timestamp::fractionDigits` is the number of digits kept after the second (empty: as many as the database keeps
    // by default); `withTimeZone` declares SQL Server's DATETIMEOFFSET and PostgreSQL's TIMESTAMP WITH TIME ZONE.
    //
    // A `Decimal` with precision 0 declares PostgreSQL's NUMERIC without a precision, which keeps every digit.
    // clang-format off
struct Bigint { auto operator<=>(Bigint const&) const = default; };
struct Binary { std::size_t size = 255; auto operator<=>(Binary const&) const = default; };
struct Bool { auto operator<=>(Bool const&) const = default; };
struct Char { std::size_t size = 1; auto operator<=>(Char const&) const = default; };
struct Date { auto operator<=>(Date const&) const = default; };
struct DateTime { auto operator<=>(DateTime const&) const = default; };
struct Decimal { std::size_t precision {}; std::size_t scale {}; auto operator<=>(Decimal const&) const = default; };
struct Guid { auto operator<=>(Guid const&) const = default; };
struct Integer { auto operator<=>(Integer const&) const = default; };
struct NChar { std::size_t size = 1; auto operator<=>(NChar const&) const = default; };
struct NVarchar { std::size_t size = 255; bool legacyLob = false; auto operator<=>(NVarchar const&) const = default; };
struct Real { std::size_t precision = {}; auto operator<=>(Real const&) const = default; };
struct Smallint { auto operator<=>(Smallint const&) const = default; };
struct Text { std::size_t size {}; auto operator<=>(Text const&) const = default; };
struct Time { auto operator<=>(Time const&) const = default; };
struct Timestamp { std::optional<std::uint8_t> fractionDigits {}; bool withTimeZone = false; auto operator<=>(Timestamp const&) const = default; };
struct Tinyint { auto operator<=>(Tinyint const&) const = default; };
struct VarBinary { std::size_t size = 255; bool legacyLob = false; bool rowVersion = false; auto operator<=>(VarBinary const&) const = default; };
struct Varchar { std::size_t size = 255; bool legacyLob = false; auto operator<=>(Varchar const&) const = default; };
    // clang-format on

} // namespace SqlColumnTypeDefinitions

using SqlColumnTypeDefinition = std::variant<SqlColumnTypeDefinitions::Bigint,
                                             SqlColumnTypeDefinitions::Binary,
                                             SqlColumnTypeDefinitions::Bool,
                                             SqlColumnTypeDefinitions::Char,
                                             SqlColumnTypeDefinitions::Date,
                                             SqlColumnTypeDefinitions::DateTime,
                                             SqlColumnTypeDefinitions::Decimal,
                                             SqlColumnTypeDefinitions::Guid,
                                             SqlColumnTypeDefinitions::Integer,
                                             SqlColumnTypeDefinitions::NChar,
                                             SqlColumnTypeDefinitions::NVarchar,
                                             SqlColumnTypeDefinitions::Real,
                                             SqlColumnTypeDefinitions::Tinyint,
                                             SqlColumnTypeDefinitions::Smallint,
                                             SqlColumnTypeDefinitions::Text,
                                             SqlColumnTypeDefinitions::Time,
                                             SqlColumnTypeDefinitions::Timestamp,
                                             SqlColumnTypeDefinitions::VarBinary,
                                             SqlColumnTypeDefinitions::Varchar>;

} // namespace Lightweight

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
  // MakeColumnTypeFromNative() and the SQL_SS_TIME2 fallback.
    #include "Driver/Odbc/NativeColumnType.hpp"
#endif
