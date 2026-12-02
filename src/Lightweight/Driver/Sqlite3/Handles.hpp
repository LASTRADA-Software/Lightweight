// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../../Api.hpp"
#include "../Concept.hpp"

#include <string_view>

// SQLite's two handle types, declared here once so that no public header needs sqlite3.h: it is included only
// by the driver's .cpp files and its private State.hpp.
struct sqlite3;
struct sqlite3_stmt;

namespace Lightweight
{
class SqlConnection;
class SqlStatement;
} // namespace Lightweight

namespace Lightweight::Driver::Sqlite3
{

/// @brief The driver-owned state of one SQLite connection (defined in the driver's private State.hpp).
struct ConnectionState;

/// @brief The driver-owned state of one SQLite statement (defined in the driver's private State.hpp).
struct StatementState;

/// @brief The SQLite3 driver's connection handle struct: one pointer to the driver-owned connection state.
///
/// Threading: a connection and its statements are used by one thread at a time, their destruction included (a
/// statement must not be freed on one thread while another thread uses its connection). The driver keeps its
/// bookkeeping of a connection's statements without a lock. Different connections may be used on different threads
/// at the same time; the driver refuses to connect with a SQLite library built single-threaded
/// (@c SQLITE_THREADSAFE=0).
struct Connection
{
    /// The connection's state; null for a connection that holds nothing.
    ConnectionState* state {};

    /// Compares the state pointers.
    bool operator==(Connection const&) const = default;
};

/// @brief The SQLite3 driver's statement handle struct: one pointer to the driver-owned statement state.
struct Statement
{
    /// The statement's state; null for a statement that holds nothing.
    StatementState* state {};

    /// Compares the state pointers.
    bool operator==(Statement const&) const = default;
};

/// @brief The native SQLite3 driver: names its handle structs, its driver id and its capabilities.
struct Driver
{
    /// The statement handle struct.
    using Statement = Sqlite3::Statement;

    /// The connection handle struct.
    using Connection = Sqlite3::Connection;

    /// The id the tagged handles carry for this driver.
    static constexpr SqlDriverId Id = SqlDriverId::Sqlite3;

    /// The driver's name, as error messages show it (@c IM001 "... is not supported by the SQLite3 driver") and
    /// @c Driver::NameOf reports it: the kind of driver, beside @c "ODBC". Not what @c SqlConnection::DriverName()
    /// reports: that names the driver a connection runs on — for ODBC the driver library the driver manager
    /// loaded, for this driver the fixed @c "sqlite3-native" (see @c Driver::Sqlite3::DriverName).
    static constexpr std::string_view Name = "SQLite3";

    /// SQLite executes one parameter set per step; a batch is a loop over rows, not one native call.
    static constexpr bool SupportsParameterArrays = false;

    /// SQLite steps one row at a time; there is no block fetch into array-bound columns.
    static constexpr bool SupportsRowArrayFetch = false;

    /// Whether closing a connection destroys its statement handles, so that they must not be freed afterwards.
    /// False: a statement's state outlives its connection, orphaned, until the statement is freed.
    static constexpr bool StatementsDieWithConnection = false;

    /// Narrow text is passed to and from SQLite as UTF-8, byte-exact; there is no client codepage.
    static constexpr bool TranscodesNarrowText = false;

    /// SQLite has no catalog functions: SqlSchema reads the catalog with the SQL of the SQLite formatter.
    static constexpr bool HasCatalogFunctions = false;
};

/// @brief The native SQLite connection of @p connection.
///
/// For calls the driver does not offer (a user-defined function, a backup, a pragma read through the C API). The
/// handle stays the driver's:
/// - Statements prepared on it are the caller's to finalize, before the connection is closed or connected again:
///   closing finalizes every statement SQLite still lists on the database, these included, so a later
///   @c sqlite3_finalize of one of them is a double free.
/// - It belongs to the SQLite library Lightweight is linked against. When that is a private copy (the bundled
///   fallback build, linked with hidden visibility, or a static vcpkg triplet), a @c sqlite3_* function of another
///   copy in the same process must never be called on it: only one built into the same binary as Lightweight's.
///   An application using the installed package reads which case it is in from the CMake variable
///   @c Lightweight_SQLITE3_SHARED: @c TRUE when that SQLite is a shared library the application can link and call
///   on this handle, @c FALSE when it is a private copy or not known to be shared (then treat it as private).
/// - The connection's thread rule applies: one thread at a time, as for the connection itself.
///
/// @param connection Any connection handle struct.
/// @return The native connection; null until connected.
[[nodiscard]] LIGHTWEIGHT_API ::sqlite3* NativeHandle(Connection const& connection) noexcept;

/// @brief The native SQLite prepared statement of @p stmt.
/// @param stmt Any statement handle struct.
/// @return The native statement; null when nothing is prepared.
[[nodiscard]] LIGHTWEIGHT_API ::sqlite3_stmt* NativeHandle(Statement const& stmt) noexcept;

/// @brief The native SQLite connection of @p connection; the rules of the handle-struct overload apply (statements
/// prepared on it are finalized when the connection closes, and only the SQLite library Lightweight links may be
/// called on it).
/// @param connection Any connection, including a closed or moved-from one.
/// @return The native connection; null when the connection is closed or belongs to another driver.
[[nodiscard]] LIGHTWEIGHT_API ::sqlite3* NativeHandle(SqlConnection const& connection) noexcept;

/// @brief The native SQLite prepared statement of @p stmt.
/// @param stmt Any statement, including a moved-from one.
/// @return The native statement; null when nothing is prepared or the statement belongs to another driver.
[[nodiscard]] LIGHTWEIGHT_API ::sqlite3_stmt* NativeHandle(SqlStatement const& stmt) noexcept;

/// @brief The version number of the SQLite library the driver is linked against.
/// @return @c sqlite3_libversion_number(), e.g. 3050004 for SQLite 3.50.4.
[[nodiscard]] LIGHTWEIGHT_API int LibraryVersionNumber() noexcept;

/// @brief The version of the SQLite library the driver is linked against.
/// @return @c sqlite3_libversion(), e.g. "3.50.4".
[[nodiscard]] LIGHTWEIGHT_API std::string_view LibraryVersion() noexcept;

/// @brief The oldest SQLite the driver supports (3.37.0: STRICT tables), as a @ref LibraryVersionNumber.
inline constexpr int MinimumLibraryVersionNumber = 3'037'000;

} // namespace Lightweight::Driver::Sqlite3
