// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../Api.hpp"
#include "../SqlBindingTypes.hpp"
#include "../SqlConnectInfo.hpp"
#include "../SqlError.hpp"
#include "../SqlServerType.hpp"
#include "Concept.hpp"
#include "DriverSet.hpp"

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

/// @file
/// The driver-neutral face of the @ref Lightweight::Driver::SqlDriver concept: one function per concept
/// operation, taking the tagged @c Lightweight::Driver::StatementHandle /
/// @c Lightweight::Driver::ConnectionHandle instead of a driver's handle struct, plus the optional
/// operations only some drivers provide and the typed visits for code that exists for one driver only.
///
/// Each function visits the handle and calls the driver's function unqualified inside the visit, so that
/// it is found by argument-dependent lookup on the driver's handle struct. A dispatch function itself
/// never matches a driver struct (the handles' constructors are explicit), so a driver lacking a required
/// operation is a compile error rather than a recursion into the dispatch function. The layer exists
/// because inside @c SqlStatement / @c SqlConnection members argument-dependent lookup is suppressed by
/// the same-named members.

namespace Lightweight::Driver
{

namespace detail
{
    /// @brief Whether @p H is one of the tagged handle types the dispatch functions take.
    template <typename H>
    concept TaggedHandle = std::same_as<H, StatementHandle> || std::same_as<H, ConnectionHandle>;

    // Like the driver-list traits in DriverSet.hpp, the traits below are function templates deduced from their
    // arguments rather than class templates with partial specializations, so that an application importing the
    // Lightweight module can instantiate them (GCC 14 does not find such a partial specialization there).

    /// @brief What invoking @p F returns with the first of no arguments it is invocable with: none.
    /// @return @c std::type_identity<void>.
    template <typename F>
    constexpr auto FindFirstInvokeResult() noexcept -> std::type_identity<void>
    {
        return {};
    }

    /// @brief What invoking @p F returns with the first of @p Arg and @p Rest it is invocable with.
    /// @param rest The remaining argument types, tried in order when @p F is not invocable with @p Arg.
    /// @return @c std::type_identity of that result, or of @c void if @p F is invocable with none of them.
    template <typename F, typename Arg, typename... Rest>
    constexpr auto FindFirstInvokeResult(std::type_identity<Arg> /*argument*/, std::type_identity<Rest>... rest) noexcept
    {
        if constexpr (std::is_invocable_v<F, Arg>)
            return std::type_identity<std::invoke_result_t<F, Arg>> {};
        else
            return FindFirstInvokeResult<F>(rest...);
    }

    /// @brief The result of @ref VisitRequired with @p F on a mutable handle of this type.
    /// @return @c std::type_identity of what @p F returns with the first driver struct it takes; of @c void if none.
    template <typename F, typename Role, typename... Drivers>
    constexpr auto FindRequiredVisitResult(BasicHandle<Role, Drivers...>* /*handle*/) noexcept
    {
        return FindFirstInvokeResult<F>(std::type_identity<typename Role::template Type<Drivers>&> {}...);
    }

    /// @brief The result of @ref VisitRequired with @p F on a const handle of this type.
    /// @return @c std::type_identity of what @p F returns with the first driver struct it takes; of @c void if none.
    template <typename F, typename Role, typename... Drivers>
    constexpr auto FindRequiredVisitResult(BasicHandle<Role, Drivers...> const* /*handle*/) noexcept
    {
        return FindFirstInvokeResult<F>(std::type_identity<typename Role::template Type<Drivers> const&> {}...);
    }

    /// @brief The result of @ref VisitRequired with @p F on a handle of type @p Handle (possibly const).
    template <typename F, typename Handle>
    using RequiredVisitResult = decltype(FindRequiredVisitResult<F>(static_cast<Handle*>(nullptr)))::type;

    /// @brief Whether driver @p D connects from @p Info: its @c Connect(D::Connection&, Info const&,
    /// std::source_location) is well-formed, found by argument-dependent lookup.
    template <typename D, typename Info>
    concept DriverConnectsFrom = requires(D::Connection& connection, Info const& info, std::source_location location) {
        { Connect(connection, info, location) } -> std::same_as<std::expected<void, SqlErrorInfo>>;
    };

    /// @brief The first driver among an empty list that connects from @p Info: none.
    /// @return @c std::type_identity<void>.
    template <typename Info>
    constexpr auto FindDriverConnectingFrom(DriverList<> /*drivers*/) noexcept -> std::type_identity<void>
    {
        return {};
    }

    /// @brief The first driver among @p D and @p Rest that connects from @p Info.
    /// @return @c std::type_identity of that driver, or of @c void if there is none.
    template <typename Info, typename D, typename... Rest>
    constexpr auto FindDriverConnectingFrom(DriverList<D, Rest...> /*drivers*/) noexcept
    {
        if constexpr (DriverConnectsFrom<D, Info>)
            return std::type_identity<D> {};
        else
            return FindDriverConnectingFrom<Info>(DriverList<Rest...> {});
    }

    /// @brief The enabled driver that connects from @p Info; @c void if there is none.
    template <typename Info>
    using EnabledDriverConnectingFrom = decltype(FindDriverConnectingFrom<Info>(EnabledDrivers {}))::type;

    /// @brief Whether an enabled driver connects from @p Info (see @ref Lightweight::Driver::Connect).
    template <typename Info>
    inline constexpr bool CanConnectFrom = !std::is_void_v<EnabledDriverConnectingFrom<Info>>;

    /// @brief The name of a connect-info type, as the error of a connect no enabled driver performs shows it.
    /// @return The unqualified type name.
    template <typename Info>
    constexpr std::string_view ConnectInfoName() noexcept
    {
        static_assert(std::same_as<Info, SqliteConnectInfo>, "Info must be one of the SqlConnectInfo alternatives.");
        return "SqliteConnectInfo";
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// @brief The name of the ODBC connection-string alternative.
    /// @return "SqlConnectionString".
    template <>
    constexpr std::string_view ConnectInfoName<SqlConnectionString>() noexcept
    {
        return "SqlConnectionString";
    }

    /// @brief The name of the ODBC data-source alternative.
    /// @return "SqlConnectionDataSource".
    template <>
    constexpr std::string_view ConnectInfoName<SqlConnectionDataSource>() noexcept
    {
        return "SqlConnectionDataSource";
    }
#endif

    /// @brief The error of connecting from @p Info through a driver that does not connect from it.
    /// @param driver The driver the handle is bound to.
    /// @return SQLSTATE @c IM001 with the message "connecting from a <Info> is not supported by the <driver> driver".
    template <typename Info>
    [[nodiscard]] SqlErrorInfo ConnectNotSupported(SqlDriverId driver)
    {
        return NotSupportedByDriver(driver, std::format("connecting from a {}", ConnectInfoName<Info>()));
    }

    /// @brief Whether one of @p Drivers has the id @p id.
    template <SqlDriver... Drivers>
    constexpr bool IsEnabled(SqlDriverId id, DriverList<Drivers...> /*drivers*/) noexcept
    {
        return ((Drivers::Id == id) || ...);
    }

    /// @brief The name of the driver among @p Drivers whose id is @p id; "unknown" if there is none.
    template <SqlDriver... Drivers>
    constexpr std::string_view NameOf(SqlDriverId id, DriverList<Drivers...> /*drivers*/) noexcept
    {
        auto name = std::string_view { "unknown" };
        (void) ((Drivers::Id == id ? (name = Drivers::Name, true) : false) || ...);
        return name;
    }

    /// @brief A capability of the driver among @p Drivers whose id is @p id; @c false if there is none.
    /// @param id The driver's id.
    /// @param select Returns the capability of driver @c D when called with a @c std::type_identity<D>.
    /// @return What @p select returns for that driver.
    template <typename Select, SqlDriver... Drivers>
    constexpr bool CapabilityOf(SqlDriverId id, Select const& select, DriverList<Drivers...> /*drivers*/) noexcept
    {
        auto supported = false;
        (void) ((Drivers::Id == id ? (supported = select(std::type_identity<Drivers> {}), true) : false) || ...);
        return supported;
    }
} // namespace detail

/// @brief Whether the library was built with driver @p id (a fold over the enabled drivers).
/// @param id The driver's id; every known driver has one, whether or not the build contains it.
/// @return @c true when the driver is one of the enabled drivers.
[[nodiscard]] constexpr bool IsEnabled(SqlDriverId id) noexcept
{
    return detail::IsEnabled(id, detail::EnabledDrivers {});
}

/// @brief Whether a connection opened from the default connect info refuses to connect while no default was set
/// (see SqlConnection::SetDefaultConnectInfo): with SQLSTATE @c 08001 instead of opening what the unset default
/// names. Holds in a build without the ODBC driver, whose unset default would be a @c SqliteConnectInfo naming a
/// private temporary database. With ODBC the unset default is an empty connection string, which the driver manager
/// refuses itself.
inline constexpr bool RefusesUnsetDefaultConnectInfo = !IsEnabled(SqlDriverId::Odbc);

/// @brief The display name of an enabled driver, as error messages show it.
/// @param id The driver's id.
/// @return The driver's @c Name (e.g. "ODBC"); "unknown" for an id no enabled driver has.
[[nodiscard]] constexpr std::string_view NameOf(SqlDriverId id) noexcept
{
    return detail::NameOf(id, detail::EnabledDrivers {});
}

/// @brief Whether an enabled driver executes parameter arrays natively (one call per batch).
/// @param id The driver's id.
/// @return The driver's @c SupportsParameterArrays; @c false for an id no enabled driver has.
[[nodiscard]] constexpr bool SupportsParameterArrays(SqlDriverId id) noexcept
{
    return detail::CapabilityOf(
        id, []<typename D>(std::type_identity<D>) { return D::SupportsParameterArrays; }, detail::EnabledDrivers {});
}

/// @brief Whether an enabled driver fetches blocks of rows into array-bound columns natively.
/// @param id The driver's id.
/// @return The driver's @c SupportsRowArrayFetch; @c false for an id no enabled driver has.
[[nodiscard]] constexpr bool SupportsRowArrayFetch(SqlDriverId id) noexcept
{
    return detail::CapabilityOf(
        id, []<typename D>(std::type_identity<D>) { return D::SupportsRowArrayFetch; }, detail::EnabledDrivers {});
}

/// @brief Whether closing a connection of an enabled driver destroys its statement handles, so that they must
/// not be freed afterwards.
/// @param id The driver's id.
/// @return The driver's @c StatementsDieWithConnection; @c false for an id no enabled driver has.
[[nodiscard]] constexpr bool StatementsDieWithConnection(SqlDriverId id) noexcept
{
    return detail::CapabilityOf(
        id, []<typename D>(std::type_identity<D>) { return D::StatementsDieWithConnection; }, detail::EnabledDrivers {});
}

/// @brief Whether an enabled driver may pass narrow text through a client codepage, so that whether narrow
/// text round-trips byte-exact depends on the backend.
/// @param id The driver's id.
/// @return The driver's @c TranscodesNarrowText; @c false for an id no enabled driver has.
[[nodiscard]] constexpr bool TranscodesNarrowText(SqlDriverId id) noexcept
{
    return detail::CapabilityOf(
        id, []<typename D>(std::type_identity<D>) { return D::TranscodesNarrowText; }, detail::EnabledDrivers {});
}

/// @brief Whether an enabled driver reads a database's catalog with catalog functions of its own (ODBC's SQLTables,
/// SQLColumns, ...); @c false when SqlSchema reads it with the SQL of SqlQueryFormatter::CatalogQueries().
/// @param id The driver's id.
/// @return The driver's @c HasCatalogFunctions; @c false for an id no enabled driver has.
[[nodiscard]] constexpr bool HasCatalogFunctions(SqlDriverId id) noexcept
{
    return detail::CapabilityOf(
        id, []<typename D>(std::type_identity<D>) { return D::HasCatalogFunctions; }, detail::EnabledDrivers {});
}

// {{{ The statement half of the SqlDriver concept

/// @brief Allocates a statement of the connection's driver and binds @p statement to that driver.
/// @param connection The connection to allocate on.
/// @param statement Receives the statement; whatever it held before is forgotten, not freed. It is bound to
///                  the connection's driver whatever the result, and empty on failure.
/// @return The driver's result of allocating.
[[nodiscard]] inline SqlResult AllocateStatement(ConnectionHandle const& connection, StatementHandle& statement) noexcept
{
    return Visit(connection, [&statement](auto const& held) {
        using D = detail::DriverOfConnection<std::remove_cvref_t<decltype(held)>, detail::EnabledDrivers>;
        auto driverStatement = typename D::Statement {};
        auto const result = Allocate(held, driverStatement);
        statement = StatementHandle { driverStatement };
        return result;
    });
}

/// @brief Frees the statement's driver handle and leaves @p statement empty, bound to the same driver.
/// @param statement The statement; may be empty.
inline void Free(StatementHandle& statement) noexcept
{
    Visit(statement, [](auto& held) { Free(held); });
}

/// @brief Gives up the statement's driver handle after its connection session ended, and leaves @p statement
/// empty, bound to the same driver: what died with the session is not touched again, what the driver still
/// holds for the statement is released (see each driver's @c Abandon).
/// @param statement The statement; may be empty.
inline void Abandon(StatementHandle& statement) noexcept
{
    Visit(statement, [](auto& held) { Abandon(held); });
}

/// @brief A second handle naming the same driver statement as @p statement (its driver struct copied, see
/// @c SqlDriverHandleStruct): it owns nothing more, so only one of the two may free it.
/// @param statement The statement.
/// @return The alias, bound to the same driver.
[[nodiscard]] inline StatementHandle Alias(StatementHandle const& statement) noexcept
{
    return Visit(statement, [](auto const& held) { return StatementHandle { held }; });
}

/// @brief Tells whether two handles name the same driver statement.
/// @param first One handle.
/// @param second The other handle.
/// @return @c true when both are bound to the same driver and hold equal structs.
[[nodiscard]] inline bool SameStatement(StatementHandle const& first, StatementHandle const& second) noexcept
{
    return Visit(first, [&second](auto const& heldFirst) {
        return Visit(second, [&heldFirst](auto const& heldSecond) {
            if constexpr (std::same_as<decltype(heldFirst), decltype(heldSecond)>)
                return heldFirst == heldSecond;
            else
                return false;
        });
    });
}

/// @brief Prepares @p query on the statement.
/// @param statement The statement.
/// @param query The SQL text, UTF-8.
/// @param wideQueryText Whether the driver is to receive the text as UTF-16 (see
///                      SqlConnection::AcceptsWideQueryText()); a driver taking UTF-8 only ignores it.
/// @return The driver's result.
[[nodiscard]] inline SqlResult Prepare(StatementHandle& statement, std::string_view query, bool wideQueryText)
{
    return Visit(statement, [&](auto& held) { return Prepare(held, query, wideQueryText); });
}

/// @brief Executes the prepared statement with the currently bound parameters.
/// @param statement The statement.
/// @return The driver's result; @c SqlResult::NoData for a searched UPDATE/DELETE that matched no rows.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE SqlResult Execute(StatementHandle& statement) noexcept
{
    return Visit(statement, [](auto& held) { return Execute(held); });
}

/// @brief Executes @p query directly, without preparing it.
/// @param statement The statement.
/// @param query The SQL text, UTF-8.
/// @param wideQueryText As for @c Prepare.
/// @return The driver's result.
[[nodiscard]] inline SqlResult ExecuteDirect(StatementHandle& statement, std::string_view query, bool wideQueryText)
{
    return Visit(statement, [&](auto& held) { return ExecuteDirect(held, query, wideQueryText); });
}

/// @brief Fetches the next row of the result set into the bound columns.
/// @param statement The statement.
/// @return The driver's result; @c SqlResult::NoData past the last row.
[[nodiscard]] inline LIGHTWEIGHT_FORCE_INLINE SqlResult Fetch(StatementHandle& statement) noexcept
{
    return Visit(statement, [](auto& held) { return Fetch(held); });
}

/// @brief Advances to the next pending result set.
/// @param statement The statement.
/// @return The driver's result; @c SqlResult::NoData when none is pending.
[[nodiscard]] inline SqlResult MoreResults(StatementHandle& statement) noexcept
{
    return Visit(statement, [](auto& held) { return MoreResults(held); });
}

/// @brief Closes the cursor of a result set that was read to its end. Pending result sets are left alone.
/// @param statement The statement.
inline void CloseCursor(StatementHandle& statement) noexcept
{
    Visit(statement, [](auto& held) { CloseCursor(held); });
}

/// @brief Drains every pending result set and closes the cursor, so the handle can run another query.
/// An error met while draining is not returned.
/// @param statement The statement.
inline void DiscardResults(StatementHandle& statement) noexcept
{
    Visit(statement, [](auto& held) { DiscardResults(held); });
}

/// @brief Unbinds every bound result column.
/// @param statement The statement.
/// @return The driver's result.
[[nodiscard]] inline SqlResult UnbindColumns(StatementHandle& statement) noexcept
{
    return Visit(statement, [](auto& held) { return UnbindColumns(held); });
}

/// @brief Drops every parameter binding.
/// @param statement The statement.
/// @return The driver's result.
[[nodiscard]] inline SqlResult ResetParameters(StatementHandle& statement) noexcept
{
    return Visit(statement, [](auto& held) { return ResetParameters(held); });
}

/// @brief Restores single-row parameter binding after a parameter-array execution. Not reported.
/// @param statement The statement.
inline void ResetParameterArrays(StatementHandle& statement) noexcept
{
    Visit(statement, [](auto& held) { ResetParameterArrays(held); });
}

/// @brief Reports the number of columns of the current result set.
/// @param statement The statement.
/// @param count Receives the column count (0 for a statement that produced no result set).
/// @return The driver's result.
[[nodiscard]] inline SqlResult NumResultColumns(StatementHandle const& statement, std::int16_t& count) noexcept
{
    return Visit(statement, [&count](auto const& held) { return NumResultColumns(held, count); });
}

/// @brief Reports the number of parameters of the prepared statement.
/// @param statement The statement.
/// @param count Receives the parameter count.
/// @return The driver's result.
[[nodiscard]] inline SqlResult NumParameters(StatementHandle const& statement, std::int16_t& count) noexcept
{
    return Visit(statement, [&count](auto const& held) { return NumParameters(held, count); });
}

/// @brief Reports the number of rows the last executed statement affected.
/// @param statement The statement.
/// @param count Receives the row count; -1 when the driver cannot tell.
/// @return The driver's result.
[[nodiscard]] inline SqlResult NumRowsAffected(StatementHandle const& statement, std::ptrdiff_t& count) noexcept
{
    return Visit(statement, [&count](auto const& held) { return NumRowsAffected(held, count); });
}

/// @brief The SQL data type of a result column, as the driver describes it.
/// @param statement The statement, with a result set.
/// @param column The 1-based result column.
/// @return The type, @c SqlResultColumnType::Unknown for a type without an enumerator, or the statement's
///         diagnostics if the column cannot be described.
[[nodiscard]] inline std::expected<SqlResultColumnType, SqlErrorInfo> ColumnType(StatementHandle const& statement,
                                                                                 SqlColumnIndex column)
{
    return Visit(statement, [column](auto const& held) { return ColumnType(held, column); });
}

/// @brief Sets the query timeout of the statement.
/// @param statement The statement.
/// @param timeout The timeout; zero means none.
/// @return The driver's result.
[[nodiscard]] inline SqlResult SetQueryTimeout(StatementHandle& statement, std::chrono::seconds timeout) noexcept
{
    return Visit(statement, [timeout](auto& held) { return SetQueryTimeout(held, timeout); });
}

/// @brief Reports the query timeout of the statement.
/// @param statement The statement.
/// @param timeout Receives the timeout; zero means none.
/// @return The driver's result.
[[nodiscard]] inline SqlResult QueryTimeout(StatementHandle const& statement, std::chrono::seconds& timeout) noexcept
{
    return Visit(statement, [&timeout](auto const& held) { return QueryTimeout(held, timeout); });
}

/// @brief Reads the statement's diagnostics: the first record its last failed call left.
/// @param statement The statement.
/// @return The diagnostics; value-initialized fields when the driver has none to report.
[[nodiscard]] inline SqlErrorInfo Diagnose(StatementHandle const& statement)
{
    return Visit(statement, [](auto const& held) { return Diagnose(held); });
}

/// @brief Throws unless @p result indicates success: @c std::invalid_argument for a soft failure the
/// caller is expected to recover from, @c SqlException otherwise (see @c ClassifyResult).
/// @param statement The statement @p result came from.
/// @param result The result to check.
/// @param location Where the check originated; the driver's fault seam sees it. Defaults to the caller's
///                 location.
inline void RequireSuccess(StatementHandle const& statement,
                           SqlResult result,
                           std::source_location location = std::source_location::current())
{
    Visit(statement, [&](auto const& held) { RequireSuccess(held, result, location); });
}

/// @brief The non-throwing, fault-seam-aware verdict on @p result.
/// @param statement The statement @p result came from.
/// @param result The result to check.
/// @param location Where the check originated; the driver's fault seam sees it.
/// @return The verdict, plus the injected diagnostic when one was injected.
[[nodiscard]] inline CallOutcome CheckResult(StatementHandle const& statement,
                                             SqlResult result,
                                             std::source_location location)
{
    return Visit(statement, [&](auto const& held) { return CheckResult(held, result, location); });
}

/// @brief Opens the catalog result set @p request names on @p statement, in the layout the ODBC specification
/// gives that catalog function.
/// @param statement The statement to open the result set on.
/// @param request The catalog function and its arguments.
/// @return The driver's result; on a driver without catalog functions @c SqlResult::Error, with the statement's
///         diagnostics @c NotSupportedByDriver(id, "catalog access") (SQLSTATE @c IM001).
[[nodiscard]] inline SqlResult OpenCatalog(StatementHandle const& statement, SqlCatalogRequest const& request)
{
    return Visit(statement, [&request](auto const& held) { return OpenCatalog(held, request); });
}

/// @brief The type a @c DATA_TYPE code of the driver's catalog result sets (see @c OpenCatalog) stands for.
/// @param statement The statement holding the catalog result set.
/// @param dataType The code, as read from the result set.
/// @return The type; @c SqlResultColumnType::Unknown for a code without an enumerator, and on a driver without
///         catalog functions.
[[nodiscard]] inline SqlResultColumnType CatalogColumnType(StatementHandle const& statement, int dataType) noexcept
{
    return Visit(statement, [dataType](auto const& held) { return CatalogColumnType(held, dataType); });
}

/// @brief Describes a result column: its type and its size.
/// @param statement The statement, with a result set.
/// @param column The 1-based result column.
/// @param description Receives the description.
/// @return The driver's result.
[[nodiscard]] inline SqlResult DescribeColumn(StatementHandle const& statement,
                                              SqlColumnIndex column,
                                              SqlColumnDescription& description)
{
    return Visit(statement, [&](auto const& held) { return DescribeColumn(held, column, description); });
}

/// @brief The driver's own SQL type code of a result column, as the driver's leaf binders read it (see
/// @c SqlDataBinderCallback::DescribeResultColumnType).
/// @param statement The statement, with a result set.
/// @param column The 1-based result column.
/// @return The code; @c std::nullopt when the driver cannot describe the column, or has no such codes (its binders
///         then never ask).
[[nodiscard]] inline std::optional<std::int16_t> DescribeResultColumnSqlType(StatementHandle const& statement,
                                                                             SqlColumnIndex column) noexcept
{
    return Visit(statement, [column](auto const& held) { return DescribeResultColumnSqlType(held, column); });
}

/// @brief The declared length of a result column as a bound buffer size (see
/// @c SqlDataBinderCallback::MinimumOutputColumnSize).
/// @param statement The statement holding the result set.
/// @param column The 1-based result column.
/// @param length Which declared length to ask for.
/// @return The number of elements to bind, without a terminator; @c detail::DefaultBoundColumnSize where the
///         driver reports no usable length.
[[nodiscard]] inline std::size_t DeclaredBoundColumnSize(StatementHandle const& statement,
                                                         SqlColumnIndex column,
                                                         SqlOutputColumnLength length) noexcept
{
    return Visit(statement, [&](auto const& held) { return DeclaredBoundColumnSize(held, column, length); });
}

/// @brief Restores single-row fetching after a row-array fetch. Not reported; nothing for a driver without row
/// arrays.
/// @param statement The statement.
inline void ResetRowArrayAttributes(StatementHandle& statement) noexcept
{
    Visit(statement, [](auto& held) { ResetRowArrayAttributes(held); });
}

// }}}

// {{{ The connection half of the SqlDriver concept

/// @brief Allocates the driver's connection resources, unless the connection already holds them.
/// @param connection The connection, bound to its driver.
inline void Allocate(ConnectionHandle& connection) noexcept
{
    Visit(connection, [](auto& held) { Allocate(held); });
}

/// @brief Closes the connection: disconnects it, frees its driver resources and leaves @p connection
/// empty, bound to the same driver. Not reported.
/// @param connection The connection; it must own its resources (not be borrowed).
/// @param diagnostic Whether a refused disconnect's diagnostic is read (@c Skip for a connection never opened).
/// @return Nothing, or the driver's diagnostic of a disconnect it refused, when read (the resources are freed
///         regardless).
[[nodiscard]] inline std::expected<void, SqlErrorInfo> Close(ConnectionHandle& connection,
                                                             CloseDiagnostic diagnostic) noexcept
{
    return Visit(connection, [diagnostic](auto& held) { return Close(held, diagnostic); });
}

/// @brief Ends the connection's session, keeping its driver resources for the next connect.
/// @param connection The connection; one that holds no session has nothing to end.
/// @return The driver's result; a failure means the driver refused, and the session goes on.
[[nodiscard]] inline SqlResult Disconnect(ConnectionHandle& connection) noexcept
{
    return Visit(connection, [](auto& held) { return Disconnect(held); });
}

/// @brief Tells whether @p connection holds a driver connection (connected or not).
/// @param connection The connection.
/// @return Whether the driver connection is allocated.
[[nodiscard]] inline bool IsAllocated(ConnectionHandle const& connection) noexcept
{
    return Visit(connection, [](auto const& held) { return IsAllocated(held); });
}

/// @brief Tells whether the driver still considers the connection alive.
/// @param connection The connection.
/// @return Whether the connection is alive.
[[nodiscard]] inline bool IsAlive(ConnectionHandle const& connection) noexcept
{
    return Visit(connection, [](auto const& held) { return IsAlive(held); });
}

/// @brief Reads the connection's diagnostics: the first record its last failed call left.
/// @param connection The connection.
/// @return The diagnostics; value-initialized fields when the driver has none to report.
[[nodiscard]] inline SqlErrorInfo LastError(ConnectionHandle const& connection)
{
    return Visit(connection, [](auto const& held) { return LastError(held); });
}

/// @brief The non-throwing, fault-seam-aware verdict on @p result of a call on @p connection.
/// @param connection The connection @p result came from.
/// @param result The result to check.
/// @param location Where the check originated; the driver's fault seam sees it.
/// @return The verdict, plus the injected diagnostic when one was injected.
[[nodiscard]] inline CallOutcome CheckResult(ConnectionHandle const& connection,
                                             SqlResult result,
                                             std::source_location location)
{
    return Visit(connection, [&](auto const& held) { return CheckResult(held, result, location); });
}

/// @brief The name of the DBMS the connection is connected to.
/// @param connection The connected connection.
/// @return The name in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] inline std::string ServerName(ConnectionHandle const& connection)
{
    return Visit(connection, [](auto const& held) { return ServerName(held); });
}

/// @brief The version of the DBMS the connection is connected to.
/// @param connection The connected connection.
/// @return The version in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] inline std::string ServerVersion(ConnectionHandle const& connection)
{
    return Visit(connection, [](auto const& held) { return ServerVersion(held); });
}

/// @brief The name of the driver (library) the connection runs on.
/// @param connection The connected connection.
/// @return The name in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] inline std::string DriverName(ConnectionHandle const& connection)
{
    return Visit(connection, [](auto const& held) { return DriverName(held); });
}

/// @brief The name of the database in use.
/// @param connection The connected connection.
/// @return The name in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] inline std::string DatabaseName(ConnectionHandle const& connection)
{
    return Visit(connection, [](auto const& held) { return DatabaseName(held); });
}

/// @brief The name of the user the connection is logged in as.
/// @param connection The connected connection.
/// @return The name in UTF-8, or an empty string if the driver cannot tell.
[[nodiscard]] inline std::string UserName(ConnectionHandle const& connection)
{
    return Visit(connection, [](auto const& held) { return UserName(held); });
}

/// @brief Tells whether a transaction is open, i.e. autocommit is off.
/// @param connection The connection.
/// @return Whether a transaction is open.
[[nodiscard]] inline bool TransactionActive(ConnectionHandle const& connection) noexcept
{
    return Visit(connection, [](auto const& held) { return TransactionActive(held); });
}

/// @brief Tells whether the data source supports transactions.
/// @param connection The connected connection.
/// @return Whether transactions are supported.
[[nodiscard]] inline bool TransactionsAllowed(ConnectionHandle const& connection) noexcept
{
    return Visit(connection, [](auto const& held) { return TransactionsAllowed(held); });
}

/// @brief Switches autocommit mode on or off.
/// @param connection The connection.
/// @param enabled Whether every statement commits on its own.
/// @return The driver's result.
[[nodiscard]] inline SqlResult SetAutoCommit(ConnectionHandle& connection, bool enabled) noexcept
{
    return Visit(connection, [enabled](auto& held) { return SetAutoCommit(held, enabled); });
}

/// @brief Commits the open transaction.
/// @param connection The connection.
/// @return The driver's result.
[[nodiscard]] inline SqlResult Commit(ConnectionHandle& connection) noexcept
{
    return Visit(connection, [](auto& held) { return Commit(held); });
}

/// @brief Rolls back the open transaction.
/// @param connection The connection.
/// @return The driver's result.
[[nodiscard]] inline SqlResult Rollback(ConnectionHandle& connection) noexcept
{
    return Visit(connection, [](auto& held) { return Rollback(held); });
}

/// @brief Sets the transaction isolation level of the connection.
/// @param connection The connection.
/// @param mode The isolation level; not @c SqlIsolationMode::DriverDefault.
/// @return The driver's result.
[[nodiscard]] inline SqlResult SetIsolation(ConnectionHandle& connection, SqlIsolationMode mode) noexcept
{
    return Visit(connection, [mode](auto& held) { return SetIsolation(held, mode); });
}

/// @brief The transaction isolation level of the connection.
/// @param connection The connection.
/// @return The level, or none when the driver has no such setting or does not tell.
[[nodiscard]] inline std::optional<SqlIsolationMode> Isolation(ConnectionHandle const& connection) noexcept
{
    return Visit(connection, [](auto const& held) { return Isolation(held); });
}

/// @brief Rolls back the open transaction and switches autocommit back on.
/// @param connection The connection, with a transaction open.
/// @return Whether both steps succeeded.
[[nodiscard]] inline bool RollbackOpenTransaction(ConnectionHandle& connection) noexcept
{
    return Visit(connection, [](auto& held) { return RollbackOpenTransaction(held); });
}

/// @brief The string the driver escapes the wildcards of a catalog search pattern with (see @c OpenCatalog).
/// @param connection The connected connection.
/// @return The escape, empty when the driver reports none; on a driver without catalog functions
///         @c NotSupportedByDriver(id, "catalog access") (SQLSTATE @c IM001).
[[nodiscard]] inline std::expected<std::string, SqlErrorInfo> SearchPatternEscape(ConnectionHandle const& connection)
{
    return Visit(connection, [](auto const& held) { return SearchPatternEscape(held); });
}

// }}}

// {{{ Connecting: what a connection is opened from differs per driver

/// @brief Tells whether connecting from @p Info binds @p handle to another driver than the one it is bound to.
/// @param handle The connection's handle.
/// @return @c true when an enabled driver connects from @p Info and it is not the handle's; @c false otherwise,
///         also when no enabled driver connects from @p Info.
template <typename Info>
[[nodiscard]] bool RebindsDriverFor(ConnectionHandle const& handle) noexcept
{
    using D = detail::EnabledDriverConnectingFrom<Info>;
    if constexpr (std::is_void_v<D>)
        return false;
    else
        return handle.DriverId() != D::Id;
}

/// @brief Binds @p handle to the enabled driver D for which `Connect(D::Connection&, Info const&,
/// std::source_location)` is well-formed (found by argument-dependent lookup), closing what the handle held
/// if that was another driver's. No such driver: no change.
/// @param handle The connection's handle; it must own what it holds (not be borrowed).
template <typename Info>
void BindDriverFor(ConnectionHandle& handle) noexcept
{
    using D = detail::EnabledDriverConnectingFrom<Info>;
    if constexpr (!std::is_void_v<D>)
    {
        if (handle.DriverId() == D::Id)
            return;
        if (!handle.IsEmpty())
            std::ignore = Close(handle, CloseDiagnostic::Skip); // SqlConnection closes a connected handle first
        handle = ConnectionHandle { typename D::Connection {} };
    }
}

/// @brief Connects @p handle from @p info through the enabled driver that connects from it.
/// @param handle The connection's handle, bound by @c BindDriverFor and allocated by @c Allocate.
/// @param info What to connect from.
/// @param location Where the connect originated; the driver's fault seam sees it as the location of its
///                 connection checks.
/// @return Nothing on success, else the driver's diagnostics of the failed step. When no enabled driver
///         connects from @p Info, or @p handle is bound to another driver:
///         std::unexpected(NotSupportedByDriver(handle.DriverId(), "connecting from a <Info>")).
template <typename Info>
[[nodiscard]] std::expected<void, SqlErrorInfo> Connect(ConnectionHandle& handle,
                                                        Info const& info,
                                                        std::source_location location)
{
    using D = detail::EnabledDriverConnectingFrom<Info>;
    if constexpr (std::is_void_v<D>)
        return std::unexpected(detail::ConnectNotSupported<Info>(handle.DriverId()));
    else
        return Visit(handle, [&](auto& held) -> std::expected<void, SqlErrorInfo> {
            if constexpr (std::same_as<std::remove_cvref_t<decltype(held)>, typename D::Connection>)
                return Connect(held, info, location);
            else
                return std::unexpected(detail::ConnectNotSupported<Info>(handle.DriverId()));
        });
}

// }}}

// {{{ Optional operations: the driver's function when it has one, else the stated fallback

/// @brief Tells whether the connection's driver receives wide (UTF-16) query text unchanged.
/// @param connection The connected connection.
/// @return The driver's answer; @c true for a driver without the operation.
[[nodiscard]] inline bool AcceptsWideQueryText(ConnectionHandle const& connection) noexcept
{
    return Visit(connection, [](auto const& held) {
        if constexpr (requires { AcceptsWideQueryText(held); })
            return AcceptsWideQueryText(held);
        else
            return true;
    });
}

/// @brief Tells whether the connection's driver can read a bound output column again, so that a bound value
/// longer than its buffer is read in full (see @c SqlConnection::ReadsBoundColumnsAgain).
/// @param connection The connected connection.
/// @return The driver's answer; @c true for a driver without the operation, which fills a bound column afresh for
///         every row and so never cuts a value off.
[[nodiscard]] inline bool ReadsBoundColumnsAgain(ConnectionHandle const& connection) noexcept
{
    return Visit(connection, [](auto const& held) {
        if constexpr (requires { ReadsBoundColumnsAgain(held); })
            return ReadsBoundColumnsAgain(held);
        else
            return true;
    });
}

/// @brief Tells how the narrow string binders exchange text with the connection's driver (see
/// @c SqlConnection::NarrowTextBindingMode).
/// @param connection The connected connection.
/// @param serverType The connected backend.
/// @param connectInfo What the connection was connected from.
/// @return The driver's answer; @c detail::NarrowTextBindingOf(serverType) for a driver without the operation.
[[nodiscard]] inline ::Lightweight::detail::NarrowTextBinding NarrowTextBinding(ConnectionHandle const& connection,
                                                                                SqlServerType serverType,
                                                                                SqlConnectInfo const& connectInfo)
{
    return Visit(connection, [&](auto const& held) {
        if constexpr (requires { NarrowTextBinding(held, serverType, connectInfo); })
            return NarrowTextBinding(held, serverType, connectInfo);
        else
            return ::Lightweight::detail::NarrowTextBindingOf(serverType);
    });
}

/// @brief Tells what a failed statement does to the transaction around it on a connection.
/// @param connection The connected connection.
/// @param serverType The connected backend.
/// @param connectInfo What the connection was connected from.
/// @return The driver's answer; @c AskServer for a driver without the operation.
[[nodiscard]] inline StatementErrorEffect EffectOfStatementError(ConnectionHandle const& connection,
                                                                 SqlServerType serverType,
                                                                 SqlConnectInfo const& connectInfo)
{
    return Visit(connection, [&]([[maybe_unused]] auto const& held) {
        if constexpr (requires { EffectOfStatementError(held, serverType, connectInfo); })
            return EffectOfStatementError(held, serverType, connectInfo);
        else
            return StatementErrorEffect::AskServer;
    });
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
/// @brief Names the driver a connect from @p connectionString reaches, without connecting (see
/// @c ServerTypeFromDriverName): the connection string's own @c DRIVER, else what the driver manager lists for its
/// @c DSN.
/// @param connection The connection, allocated.
/// @param connectionString The connection string to connect from.
/// @return The driver's answer; empty for a driver without the operation, or when nothing names the driver.
[[nodiscard]] inline std::string DriverNameOf(ConnectionHandle const& connection,
                                              SqlConnectionString const& connectionString)
{
    return Visit(connection, [&](auto const& held) -> std::string {
        if constexpr (requires { DriverNameOf(held, connectionString); })
            return DriverNameOf(held, connectionString);
        else
            return {};
    });
}
#endif

/// @brief Records whether the connection's driver takes text through its wide entry points, where the
/// driver has such a choice; does nothing otherwise.
/// @param connection The connected connection.
/// @param acceptsWideQueryText What @c AcceptsWideQueryText found.
inline void RegisterTextEntry(ConnectionHandle const& connection, bool acceptsWideQueryText) noexcept
{
    Visit(connection, [acceptsWideQueryText](auto const& held) {
        if constexpr (requires { RegisterTextEntry(held, acceptsWideQueryText); })
            RegisterTextEntry(held, acceptsWideQueryText);
    });
}

/// @brief Records @p statement as belonging to a connection whose driver takes text only through its
/// ANSI entry points, where the driver has such a choice; does nothing otherwise.
/// @param statement The freshly allocated statement.
/// @param connection The connection it was allocated on.
inline void RegisterAnsiOnly(StatementHandle const& statement, ConnectionHandle const& connection) noexcept
{
    Visit(statement, [&connection](auto const& heldStatement) {
        Visit(connection, [&heldStatement](auto const& heldConnection) {
            if constexpr (requires { RegisterAnsiOnly(heldStatement, heldConnection); })
                RegisterAnsiOnly(heldStatement, heldConnection);
        });
    });
}

/// @brief Describes the declared SQL type of each of the first @p count parameters.
/// @param statement The prepared statement.
/// @param count The number of parameters to describe.
/// @return The driver's type codes; empty for a driver without the operation.
[[nodiscard]] inline std::vector<std::int16_t> DescribeParameterTypes(StatementHandle const& statement, std::size_t count)
{
    return Visit(statement, [count](auto const& held) {
        if constexpr (requires { DescribeParameterTypes(held, count); })
            return DescribeParameterTypes(held, count);
        else
            return std::vector<std::int16_t> {};
    });
}

/// @brief The number of parameters currently bound on the statement.
/// @param statement The statement.
/// @return The driver's count; -1 for a driver without the operation, or when it cannot tell.
[[nodiscard]] inline std::int16_t BoundParameterCount(StatementHandle const& statement) noexcept
{
    return Visit(statement, [](auto const& held) {
        if constexpr (requires { BoundParameterCount(held); })
            return BoundParameterCount(held);
        else
            return std::int16_t { -1 };
    });
}

// }}}

// {{{ Typed visits for code that exists for one driver only

/// @brief Calls @p f with the held struct when @p f is invocable with it; otherwise does nothing.
/// @param handle The statement or connection handle.
/// @param f The callable, e.g. taking one driver's struct only.
template <typename Handle, typename F>
    requires detail::TaggedHandle<std::remove_cvref_t<Handle>>
void VisitIfSupported(Handle&& handle, F&& f)
{
    Visit(std::forward<Handle>(handle), [&f](auto& held) {
        if constexpr (std::is_invocable_v<F, decltype(held)>)
            std::invoke(std::forward<F>(f), held);
    });
}

/// @brief Calls @p f with the held struct when invocable; otherwise throws
/// SqlException(NotSupportedByDriver(id, operation)).
/// @param handle The statement or connection handle.
/// @param operation The name of the operation @p f performs, for the error message.
/// @param f The callable, e.g. taking one driver's struct only.
/// @return What @p f returns.
template <typename Handle, typename F>
    requires detail::TaggedHandle<std::remove_cvref_t<Handle>>
decltype(auto) VisitRequired(Handle&& handle, std::string_view operation, F&& f)
{
    // An rvalue handle is visited through the const overload, as Visit binds it.
    using Visited = std::conditional_t<std::is_lvalue_reference_v<Handle>,
                                       std::remove_reference_t<Handle>,
                                       std::remove_reference_t<Handle> const>;
    using Result = detail::RequiredVisitResult<F, Visited>;
    auto const driverId = handle.DriverId();
    return Visit(std::forward<Handle>(handle), [&](auto& held) -> Result {
        if constexpr (std::is_invocable_v<F, decltype(held)>)
            return std::invoke(std::forward<F>(f), held);
        else
            throw SqlException(NotSupportedByDriver(driverId, operation));
    });
}

// }}}

} // namespace Lightweight::Driver
