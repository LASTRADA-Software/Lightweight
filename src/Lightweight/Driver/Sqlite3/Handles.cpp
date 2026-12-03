// SPDX-License-Identifier: Apache-2.0

#include "../../SqlConnection.hpp"
#include "../../SqlStatement.hpp"
#include "../DriverSet.hpp"
#include "Connection.hpp"
#include "Handles.hpp"
#include "Statement.hpp"

#include <concepts>
#include <string_view>
#include <type_traits>

#include <sqlite3.h>

#if SQLITE_VERSION_NUMBER < 3037000
    #error "The SQLite3 driver requires SQLite 3.37.0 or newer (see MinimumLibraryVersionNumber)."
#endif

namespace Lightweight::Driver::Sqlite3
{

static_assert(SQLITE_VERSION_NUMBER >= MinimumLibraryVersionNumber);

int LibraryVersionNumber() noexcept
{
    return sqlite3_libversion_number();
}

std::string_view LibraryVersion() noexcept
{
    return sqlite3_libversion();
}

// In this namespace `Driver` names the Sqlite3::Driver struct, hence the qualified Visit.

::sqlite3* NativeHandle(SqlConnection const& connection) noexcept
{
    return ::Lightweight::Driver::Visit(connection.DriverHandle(), [](auto const& held) -> ::sqlite3* {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(held)>, Connection>)
            return NativeHandle(held);
        else
            return nullptr;
    });
}

::sqlite3_stmt* NativeHandle(SqlStatement const& stmt) noexcept
{
    return ::Lightweight::Driver::Visit(stmt.DriverHandle(), [](auto const& held) -> ::sqlite3_stmt* {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(held)>, Statement>)
            return NativeHandle(held);
        else
            return nullptr;
    });
}

} // namespace Lightweight::Driver::Sqlite3
