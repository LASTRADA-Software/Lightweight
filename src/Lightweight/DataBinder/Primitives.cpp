// SPDX-License-Identifier: Apache-2.0

#include "BasicStringBinder.hpp"
#include "Primitives.hpp"
#include "SqlFixedString.hpp"

#include <array>
#include <charconv>

namespace Lightweight
{

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
// We use jump tables below to avoid CPU branch prediction misses.

template <typename Int64Type>
SqlResult Int64DataBinderHelper<Int64Type>::InputParameter(Driver::Odbc::Statement& stmt,
                                                           SqlColumnIndex column,
                                                           Int64Type const& value,
                                                           SqlDataBinderCallback& cb) noexcept
{
    // clang-format off
    using Fn = SqlResult (*)(Driver::Odbc::Statement&, SqlColumnIndex, Int64Type const&, SqlDataBinderCallback&) noexcept;
    static constexpr auto map = std::array<Fn, 5> {
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::InputParameter, // Unknown
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::InputParameter, // Microsoft SQL
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::InputParameter, // PostgreSQL
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::InputParameter, // SQLite
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::InputParameter, // MySQL
    };
    // clang-format on
    auto const index = static_cast<size_t>(cb.ServerType());
    return map[index](stmt, column, value, cb);
}

template <typename Int64Type>
SqlResult Int64DataBinderHelper<Int64Type>::BatchInputParameter(Driver::Odbc::Statement& stmt,
                                                                SqlColumnIndex column,
                                                                Int64Type const* values,
                                                                size_t rowCount,
                                                                SqlDataBinderCallback& cb,
                                                                SqlIndicator* indicators) noexcept
{
    // clang-format off
    using Fn = SqlResult (*)(Driver::Odbc::Statement&, SqlColumnIndex, Int64Type const*, size_t, SqlDataBinderCallback&, SqlIndicator*) noexcept;
    static constexpr auto map = std::array<Fn, 5> {
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::BatchInputParameter, // Unknown
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::BatchInputParameter, // Microsoft SQL
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::BatchInputParameter, // PostgreSQL
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::BatchInputParameter, // SQLite
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::BatchInputParameter, // MySQL
    };
    // clang-format on
    auto const index = static_cast<size_t>(cb.ServerType());
    return map[index](stmt, column, values, rowCount, cb, indicators);
}

template <typename Int64Type>
SqlResult Int64DataBinderHelper<Int64Type>::OutputColumn(Driver::Odbc::Statement& stmt,
                                                         SqlColumnIndex column,
                                                         Int64Type* result,
                                                         SqlIndicator* indicator,
                                                         SqlDataBinderCallback& cb) noexcept
{
    // clang-format off
    using Fn = SqlResult (*)(Driver::Odbc::Statement&, SqlColumnIndex, Int64Type*, SqlIndicator*, SqlDataBinderCallback&) noexcept;
    static constexpr auto map = std::array<Fn, 5> {
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::OutputColumn, // Unknown
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::OutputColumn, // Microsoft SQL
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::OutputColumn, // PostgreSQL
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::OutputColumn, // SQLite
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::OutputColumn, // MySQL
    };
    // clang-format on
    auto const index = static_cast<size_t>(cb.ServerType());
    return map[index](stmt, column, result, indicator, cb);
}

template <typename Int64Type>
SqlResult Int64DataBinderHelper<Int64Type>::GetColumn(Driver::Odbc::Statement& stmt,
                                                      SqlColumnIndex column,
                                                      Int64Type* result,
                                                      SqlIndicator* indicator,
                                                      SqlDataBinderCallback const& cb) noexcept
{
    // clang-format off
    using Fn = SqlResult (*)(Driver::Odbc::Statement&, SqlColumnIndex, Int64Type*, SqlIndicator*, SqlDataBinderCallback const&) noexcept;
    static constexpr auto map = std::array<Fn, 5> {
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::GetColumn, // Unknown
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::GetColumn, // Microsoft SQL
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::GetColumn, // PostgreSQL
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::GetColumn, // SQLite
        &SqlSimpleDataBinder<Int64Type, SqlColumnTypeDefinitions::Bigint {}>::GetColumn, // MySQL
    };
    // clang-format on
    auto const index = static_cast<size_t>(cb.ServerType());
    return map[index](stmt, column, result, indicator, cb);
}
#endif

template struct Int64DataBinderHelper<int64_t>;
template struct Int64DataBinderHelper<uint64_t>;

#if !defined(_WIN32) && !defined(__APPLE__)
template struct Int64DataBinderHelper<long long>;
template struct Int64DataBinderHelper<unsigned long long>;
#endif

} // namespace Lightweight
