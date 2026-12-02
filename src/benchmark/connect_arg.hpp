// SPDX-License-Identifier: Apache-2.0
//
// The database argument of the runtime benchmarks: an ODBC connection string, or `sqlite3:<path>` for a database
// file opened by the native SQLite3 driver.
//
// It also compiles against a library that predates the driver seam (no LIGHTWEIGHT_DRIVER_* macro, no
// SetDefaultConnectInfo), where it is the plain ODBC connection string it always was: the benchmark sources of a
// newer tree are built against an older library to compare the two.

#pragma once

#include <Lightweight/Lightweight.hpp>

#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

namespace BenchConnect
{

/// The prefix of an argument that names a database file for the native SQLite3 driver.
inline constexpr auto NativeSqlitePrefix = std::string_view { "sqlite3:" };

/// The connect info a benchmark's database argument names.
/// @param argument `sqlite3:<path>` for a database file opened by the native SQLite3 driver (a build with it);
///                 anything else is an ODBC connection string.
/// @return The connect info.
/// @throws std::invalid_argument for an ODBC connection string in a build without ODBC.
[[nodiscard]] inline Lightweight::SqlConnectInfo ParseConnectArgument(std::string_view argument)
{
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    if (argument.starts_with(NativeSqlitePrefix))
        return Lightweight::SqliteConnectInfo { .database = std::string { argument.substr(NativeSqlitePrefix.size()) } };
#endif
#if defined(LIGHTWEIGHT_DRIVER_ODBC) || !defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    return Lightweight::SqlConnectionString { std::string { argument } };
#else
    throw std::invalid_argument { "an ODBC connection string needs a build with ODBC" };
#endif
}

/// The database argument a benchmark uses when none is given.
/// @param odbcDefault The ODBC connection string used where the library has ODBC.
/// @param fileName The file name, in the temporary directory, of the native SQLite3 database used without ODBC.
/// @return @p odbcDefault, or `sqlite3:<temporary directory>/<fileName>` in a build without ODBC.
[[nodiscard]] inline std::string DefaultConnectArgument([[maybe_unused]] std::string_view odbcDefault,
                                                        [[maybe_unused]] std::string_view fileName)
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC) || !defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    return std::string { odbcDefault };
#else
    auto const path = (std::filesystem::temp_directory_path() / fileName).u8string();
    return std::string { NativeSqlitePrefix } + std::string { path.begin(), path.end() };
#endif
}

/// Makes the database a benchmark's argument names the default connection.
/// @param argument The database argument (see @ref ParseConnectArgument).
/// @throws std::invalid_argument for an ODBC connection string in a build without ODBC.
inline void SetDefaultConnection(std::string_view argument)
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC) || defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    Lightweight::SqlConnection::SetDefaultConnectInfo(ParseConnectArgument(argument));
#else
    Lightweight::SqlConnection::SetDefaultConnectionString(
        std::get<Lightweight::SqlConnectionString>(ParseConnectArgument(argument)));
#endif
}

} // namespace BenchConnect
