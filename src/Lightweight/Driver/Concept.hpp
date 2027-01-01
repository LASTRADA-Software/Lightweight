// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../Api.hpp"
#include "../SqlBindingTypes.hpp"
#include "../SqlError.hpp"

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <type_traits>

namespace Lightweight
{

/// @brief Identifies one of the database drivers the library knows.
///
/// There is one enumerator per known driver, in every build: an id names a driver whether or not the build
/// contains it (see the @c LIGHTWEIGHT_DRIVER_* compile definitions and @c Driver::IsEnabled), so code that
/// merely identifies a driver needs no conditional compilation. Each has an explicit, fixed value, so a
/// driver's id never depends on which drivers the build enables.
enum class SqlDriverId : std::uint8_t
{
    /// The ODBC driver: every DBMS reached through an ODBC driver manager.
    Odbc = 0,

    /// The native SQLite3 driver: SQLite linked into the library, no ODBC driver manager involved.
    Sqlite3 = 1,
};

/// @brief The SQLSTATE of an operation the driver a handle is bound to does not provide.
///
/// It is the state an ODBC driver manager reports for a function its driver lacks ("driver does not
/// support this function"), so one check covers both (see @c IsNotSupportedByDriverError).
inline constexpr std::string_view SqlStateNotSupportedByDriver = "IM001";

/// @brief The parameter type code a driver reports for a parameter whose declared SQL type it cannot tell
/// (see @c Driver::DescribeParameterTypes).
///
/// It is ODBC's @c SQL_UNKNOWN_TYPE, so the ODBC driver's codes need no translation; a driver that cannot
/// describe parameters at all reports no codes rather than this one.
inline constexpr std::int16_t SqlUnknownParameterType = 0;

} // namespace Lightweight

namespace Lightweight::Driver
{

/// @brief What a failed statement does to the transaction around it.
enum class StatementErrorEffect : std::uint8_t
{
    /// The server decides, and is asked where it matters.
    AskServer,
    /// The driver rolls the whole transaction back, and begins another one with the next statement.
    RollsBackTransaction,
};

/// @brief Whether closing a connection reads the driver's diagnostic of a disconnect it refuses.
enum class CloseDiagnostic : std::uint8_t
{
    /// Read it: the connection was opened, so a refused disconnect leaves a session the caller reports.
    Read,
    /// Do not read it: the connection was never opened, and its refused disconnect only says so (ODBC's 08003
    /// "connection not open"), which nobody reports.
    Skip,
};

/// @brief Verdict of a non-throwing checked driver call, carrying the diagnostic that justifies a
///        failure verdict whenever that failure was injected rather than real.
///
/// A bare @c bool is not enough here. When an installed fault source overrides a real success into a
/// failure, the underlying driver call genuinely succeeded, so the handle holds no diagnostic records at
/// all: a caller that recovers by *inspecting* the error (rather than merely branching on it) would read
/// an empty or stale diagnostic off the handle and take the wrong recovery arm. Carrying the injected
/// error alongside the verdict is what makes such an arm reachable from a test, which is the whole point
/// of the seam.
struct CallOutcome
{
    /// Whether the checked call should be treated as having succeeded.
    bool succeeded {};

    /// The injected diagnostic, engaged only when a fault source turned a real success into a failure.
    /// Never engaged for a genuine failure — that one's diagnostic is on the handle, where the caller can
    /// read it. Prefer @ref EffectiveError over branching on this directly.
    std::optional<SqlErrorInfo> injectedError {};

    /// @return @ref succeeded, so an outcome can be tested directly in an `if`.
    [[nodiscard]] explicit constexpr operator bool() const noexcept
    {
        return succeeded;
    }

    /// @brief The diagnostic describing this failure, from whichever source actually has one.
    ///
    /// @param readFromHandle Invoked only when the failure was not injected, to read the real
    ///                       handle's diagnostic (e.g. @c Driver::Diagnose or
    ///                       @c SqlConnection::LastError). Deliberately lazy: reading
    ///                       diagnostics off a handle is a driver round-trip, and there is
    ///                       nothing to read when the failure was injected.
    /// @return The injected diagnostic when there is one, otherwise @p readFromHandle's result.
    template <typename ReadFromHandle>
        requires std::is_invocable_r_v<SqlErrorInfo, ReadFromHandle const&>
    [[nodiscard]] SqlErrorInfo EffectiveError(ReadFromHandle const& readFromHandle) const
    {
        return injectedError.has_value() ? *injectedError : readFromHandle();
    }
};

/// @brief The error of an operation the driver a handle is bound to does not provide.
/// @param driver The driver lacking the operation.
/// @param operation The name of the operation, as the message shows it.
/// @return SQLSTATE @ref SqlStateNotSupportedByDriver, native error code 0, and the message
///         "<operation> is not supported by the <driver name> driver".
[[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo NotSupportedByDriver(SqlDriverId driver, std::string_view operation);

/// @brief Decides how a failed result should surface, given the diagnostics already retrieved from the
///        driver.
///
/// This is the error-handling *policy* of the library, split out from @c RequireSuccess so it can be
/// exercised without a database: it performs no I/O and touches no handle, so a test drives it by
/// constructing a @ref SqlErrorInfo - the approach `SqlErrorDetectionTests.cpp` already uses for the
/// error-classification helpers.
///
/// @param result    The result being classified.
/// @param errorInfo The diagnostics corresponding to @p result.
/// @return The action the caller should take.
///
/// @note Deliberately not @c constexpr: @ref SqlErrorInfo holds @c std::string members, so a call
///       can never be a constant expression, and the keyword would only mislead.
[[nodiscard]] LIGHTWEIGHT_API SqlFailureAction ClassifyResult(SqlResult result, SqlErrorInfo const& errorInfo) noexcept;

/// @brief What a catalog call asks for: the ODBC catalog function and its arguments, in driver-neutral terms.
///
/// The result set a driver opens for it has the layout the ODBC specification gives that catalog function;
/// a driver without catalog functions (@c HasCatalogFunctions is @c false) opens none and fails the call
/// (see @ref OpenCatalog).
struct SqlCatalogRequest
{
    /// @brief The catalog function.
    enum class Kind : std::uint8_t
    {
        Tables,      //!< the tables of a catalog and schema, narrowed to a table name search pattern
        Columns,     //!< every column of a table
        PrimaryKeys, //!< the primary key of a table
        ForeignKeys, //!< the foreign keys between a primary-key table and a foreign-key table
        Statistics,  //!< the indexes of a table
    };

    /// The catalog function to open.
    Kind kind = Kind::Tables;
    /// The catalog (database) name; empty for none. For @c ForeignKeys: of the primary-key table.
    std::string_view catalog;
    /// The schema name, or for @c Tables and @c Columns a search pattern; empty for none. For @c ForeignKeys: of the
    /// primary-key table.
    std::string_view schema;
    /// The table name, or for @c Tables and @c Columns a search pattern; empty for all tables (@c Tables) or for an
    /// open side (@c ForeignKeys). For @c ForeignKeys: the primary-key table.
    std::string_view table;
    /// @c ForeignKeys only: the catalog name of the foreign-key table; empty for none.
    std::string_view foreignCatalog;
    /// @c ForeignKeys only: the schema name of the foreign-key table; empty for none.
    std::string_view foreignSchema;
    /// @c ForeignKeys only: the name of the foreign-key table; empty for any.
    std::string_view foreignTable;
    /// @c Statistics only: whether to report the unique indexes only.
    bool uniqueOnly = false;
    /// Whether the driver is to receive the text as UTF-16 (see SqlConnection::AcceptsWideQueryText()); a driver
    /// taking UTF-8 only ignores it.
    bool wideText = false;
};

/// @brief What a driver reports about a result column (see @ref DescribeColumn).
struct SqlColumnDescription
{
    /// The column's type, @c SqlResultColumnType::Unknown for one without an enumerator.
    SqlResultColumnType type = SqlResultColumnType::Unknown;

    /// The column size (maximum character count for character columns); 0 when the driver cannot bound it.
    std::size_t columnSize = 0;
};

/// @brief A per-driver handle struct: plain data the tagged handles store verbatim.
///
/// A driver handle struct is a handle: it is trivially copyable, copies alias one native resource, and every
/// piece of mutable driver state lives behind the native handle, never in the struct. That is what makes the
/// copies the library takes correct — deferred binder callbacks capture the struct by value (a reference would
/// dangle once the owning @c SqlStatement is moved), and a cursor keeps its own copy — while the owning
/// @c SqlStatement / @c SqlConnection, which frees the native resource, is never copied. A driver that cached
/// state in the struct would see each copy diverge.
///
/// It is trivially copyable, so storing and moving it costs no more than its bytes, and equality
/// comparable, so a handle can tell whether it holds anything: a value-initialized struct holds nothing.
template <typename H>
concept SqlDriverHandleStruct =
    std::default_initializable<H> && std::is_trivially_copyable_v<H> && std::equality_comparable<H>;

/// @brief The statement operations a driver provides, as free functions found by argument-dependent
/// lookup on its statement handle struct.
///
/// Each returns the driver's result code rather than throwing, so the caller decides how to check it;
/// @c Diagnose, @c RequireSuccess and @c CheckResult are the driver's ways of checking one.
///
/// Catalog access is part of it, so that the schema reader compiles against every driver without naming one:
/// @c OpenCatalog opens the result set of a @ref Lightweight::Driver::SqlCatalogRequest in ODBC's catalog layout, and
/// @c CatalogColumnType reads that layout's type codes. A driver without catalog functions
/// (@c HasCatalogFunctions is @c false) implements both with the one "not supported by this driver" error
/// (SQLSTATE @c IM001) and the type @c Unknown; SqlSchema never calls them on it, since it reads that driver's
/// catalog with the SQL of @c SqlQueryFormatter::CatalogQueries(). Likewise each operation a driver has no data
/// for answers with that error or the stated neutral value (no SQL type code, the default bound size, nothing
/// to reset), never by being absent: shared code calls every operation unconditionally.
template <typename D>
concept SqlDriverStatementOperations = requires(D::Statement& stmt,
                                                D::Statement const& constStmt,
                                                D::Connection const& connection,
                                                std::string_view query,
                                                bool wideQueryText,
                                                SqlColumnIndex column,
                                                std::int16_t& count,
                                                std::ptrdiff_t& rowCount,
                                                std::chrono::seconds timeout,
                                                std::chrono::seconds& timeoutOut,
                                                SqlResult result,
                                                std::source_location location,
                                                SqlCatalogRequest const& catalogRequest,
                                                int catalogDataType,
                                                SqlColumnDescription& description,
                                                SqlOutputColumnLength length,
                                                std::uint16_t parameter,
                                                char16_t* utf16Text,
                                                std::size_t columnSize,
                                                SqlIndicator& lengthIndicator) {
    { Allocate(connection, stmt) } -> std::same_as<SqlResult>;
    { Free(stmt) } -> std::same_as<void>;
    { Abandon(stmt) } -> std::same_as<void>;
    { Prepare(stmt, query, wideQueryText) } -> std::same_as<SqlResult>;
    { Execute(stmt) } -> std::same_as<SqlResult>;
    { ExecuteDirect(stmt, query, wideQueryText) } -> std::same_as<SqlResult>;
    { Fetch(stmt) } -> std::same_as<SqlResult>;
    { MoreResults(stmt) } -> std::same_as<SqlResult>;
    { CloseCursor(stmt) } -> std::same_as<void>;
    { DiscardResults(stmt) } -> std::same_as<void>;
    { UnbindColumns(stmt) } -> std::same_as<SqlResult>;
    { ResetParameters(stmt) } -> std::same_as<SqlResult>;
    { ResetParameterArrays(stmt) } -> std::same_as<void>;
    { NumResultColumns(constStmt, count) } -> std::same_as<SqlResult>;
    { NumParameters(constStmt, count) } -> std::same_as<SqlResult>;
    { NumRowsAffected(constStmt, rowCount) } -> std::same_as<SqlResult>;
    { ColumnType(constStmt, column) } -> std::same_as<std::expected<SqlResultColumnType, SqlErrorInfo>>;
    { SetQueryTimeout(stmt, timeout) } -> std::same_as<SqlResult>;
    { QueryTimeout(constStmt, timeoutOut) } -> std::same_as<SqlResult>;
    { Diagnose(constStmt) } -> std::same_as<SqlErrorInfo>;
    { RequireSuccess(constStmt, result, location) } -> std::same_as<void>;
    { CheckResult(constStmt, result, location) } -> std::same_as<CallOutcome>;
    { OpenCatalog(constStmt, catalogRequest) } -> std::same_as<SqlResult>;
    { CatalogColumnType(constStmt, catalogDataType) } -> std::same_as<SqlResultColumnType>;
    { DescribeColumn(constStmt, column, description) } -> std::same_as<SqlResult>;
    { DescribeResultColumnSqlType(constStmt, column) } -> std::same_as<std::optional<std::int16_t>>;
    { DeclaredBoundColumnSize(constStmt, column, length) } -> std::same_as<std::size_t>;
    { ResetRowArrayAttributes(stmt) } -> std::same_as<void>;
    { BindUtf16TextParameter(stmt, parameter, utf16Text, columnSize, lengthIndicator) } -> std::same_as<SqlResult>;
};

/// @brief The connection and transaction operations a driver provides, as free functions found by
/// argument-dependent lookup on its connection handle struct.
///
/// Establishing a connection is not part of it: what a connection is opened from differs per driver.
/// Operations that can fail return the driver's result code rather than throwing, so the caller decides
/// how to check it.
template <typename D>
concept SqlDriverConnectionOperations = requires(D::Connection& connection,
                                                 D::Connection const& constConnection,
                                                 bool enabled,
                                                 SqlIsolationMode isolationMode,
                                                 CloseDiagnostic closeDiagnostic,
                                                 SqlResult result,
                                                 std::source_location location) {
    { Allocate(connection) } -> std::same_as<void>;
    { Close(connection, closeDiagnostic) } -> std::same_as<std::expected<void, SqlErrorInfo>>;
    { Disconnect(connection) } -> std::same_as<SqlResult>;
    { IsAllocated(constConnection) } -> std::same_as<bool>;
    { IsAlive(constConnection) } -> std::same_as<bool>;
    { LastError(constConnection) } -> std::same_as<SqlErrorInfo>;
    { ServerName(constConnection) } -> std::same_as<std::string>;
    { ServerVersion(constConnection) } -> std::same_as<std::string>;
    { DriverName(constConnection) } -> std::same_as<std::string>;
    { DatabaseName(constConnection) } -> std::same_as<std::string>;
    { UserName(constConnection) } -> std::same_as<std::string>;
    { TransactionActive(constConnection) } -> std::same_as<bool>;
    { TransactionsAllowed(constConnection) } -> std::same_as<bool>;
    { SetAutoCommit(connection, enabled) } -> std::same_as<SqlResult>;
    { Commit(connection) } -> std::same_as<SqlResult>;
    { Rollback(connection) } -> std::same_as<SqlResult>;
    { SetIsolation(connection, isolationMode) } -> std::same_as<SqlResult>;
    { Isolation(constConnection) } -> std::same_as<std::optional<SqlIsolationMode>>;
    { RollbackOpenTransaction(connection) } -> std::same_as<bool>;
    { CheckResult(constConnection, result, location) } -> std::same_as<CallOutcome>;
    { SearchPatternEscape(constConnection) } -> std::same_as<std::expected<std::string, SqlErrorInfo>>;
};

/// @brief A database driver the library can be built with.
///
/// A driver names its statement and connection handle structs, its @c SqlDriverId, its display
/// @c Name (as error messages show it) and its capabilities, and provides the
/// @c SqlDriverStatementOperations and the @c SqlDriverConnectionOperations. The capabilities are
/// compile-time constants:
/// - @c SupportsParameterArrays: whether a statement can execute a whole column-major or row-wise parameter
///   array in one call (native batch execution).
/// - @c SupportsRowArrayFetch: whether a statement can fetch a block of rows into array-bound columns in one
///   call (block fetch and transparent prefetch).
/// - @c StatementsDieWithConnection: whether closing a connection destroys its statement handles, so that they
///   must not be freed afterwards.
/// - @c TranscodesNarrowText: whether the driver may pass narrow text through a client codepage, so that
///   whether narrow text round-trips byte-exact depends on the backend (see
///   @c SqlConnection::RoundTripsNarrowTextByteExact); a driver exchanging narrow text as UTF-8 says @c false.
/// - @c HasCatalogFunctions: whether the driver reads a database's catalog with catalog functions of its own (ODBC's
///   @c SQLTables, @c SQLColumns, ...); a driver without says @c false, and SqlSchema reads the catalog with the SQL
///   of @c SqlQueryFormatter::CatalogQueries().
template <typename D>
concept SqlDriver =
    requires {
        typename D::Statement;
        typename D::Connection;
        { D::Id } -> std::convertible_to<SqlDriverId>;
        { D::Name } -> std::convertible_to<std::string_view>;
        { D::SupportsParameterArrays } -> std::convertible_to<bool>;
        { D::SupportsRowArrayFetch } -> std::convertible_to<bool>;
        { D::StatementsDieWithConnection } -> std::convertible_to<bool>;
        { D::TranscodesNarrowText } -> std::convertible_to<bool>;
        { D::HasCatalogFunctions } -> std::convertible_to<bool>;
    } && SqlDriverHandleStruct<typename D::Statement> && SqlDriverHandleStruct<typename D::Connection>
    && SqlDriverStatementOperations<D> && SqlDriverConnectionOperations<D>;

} // namespace Lightweight::Driver
