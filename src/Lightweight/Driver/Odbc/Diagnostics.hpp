// SPDX-License-Identifier: Apache-2.0

#pragma once

// <sql.h> below needs a few symbols resolved first — see SqlOdbcPrelude.hpp's header comment.
#include "../../Api.hpp"
#include "../../SqlBindingTypes.hpp"
#include "../../SqlError.hpp"
#include "Handles.hpp"
#include "SqlOdbcPrelude.hpp"

#include <optional>
#include <source_location>

#include <sql.h>
#include <sqlext.h>

namespace Lightweight::Driver::Odbc
{

/// @brief Converts an ODBC return code to the driver-neutral @ref SqlResult.
///
/// Free: the two are bit-identical, which @c Handles.hpp asserts.
///
/// @param rc The ODBC return code.
/// @return The same code as a @ref SqlResult.
[[nodiscard]] constexpr SqlResult ToResult(SQLRETURN rc) noexcept
{
    return static_cast<SqlResult>(rc);
}

/// @brief Supplies diagnostics for an ODBC handle.
///
/// Exists so error paths can be driven from a unit test without a database. Production code never
/// installs one: with no source configured, @ref Diagnose reads diagnostics from the driver as
/// usual. A test installs a source that returns a scripted @ref SqlErrorInfo, which makes the
/// classification and propagation logic reachable without provoking a real driver failure.
///
/// @see SetDiagnosticSource
class SqlDiagnosticSource
{
  public:
    SqlDiagnosticSource() = default;
    SqlDiagnosticSource(SqlDiagnosticSource const&) = delete;
    SqlDiagnosticSource& operator=(SqlDiagnosticSource const&) = delete;
    SqlDiagnosticSource(SqlDiagnosticSource&&) = delete;
    SqlDiagnosticSource& operator=(SqlDiagnosticSource&&) = delete;
    virtual ~SqlDiagnosticSource() = default;

    /// @brief Returns the diagnostics for the given handle.
    ///
    /// @param handleType One of @c SQL_HANDLE_ENV, @c SQL_HANDLE_DBC or @c SQL_HANDLE_STMT.
    /// @param handle The handle the diagnostics are requested for. A fake may ignore it.
    /// @return The diagnostics to report for @p handle.
    [[nodiscard]] virtual SqlErrorInfo Diagnose(SQLSMALLINT handleType, SQLHANDLE handle) = 0;
};

/// @brief Overrides the source of ODBC diagnostics process-wide.
///
/// Intended for tests. Ownership is not transferred and remains with the caller, which must keep
/// @p source alive until it is cleared. Pass @c nullptr to restore the real ODBC reader.
///
/// This mirrors how @c SqlLogger::SetLogger installs a logger, and costs nothing on the success
/// path: the override is consulted only once a call has already failed and diagnostics are being
/// retrieved.
///
/// @param source The source to install, or @c nullptr to restore the default.
LIGHTWEIGHT_API void SetDiagnosticSource(SqlDiagnosticSource* source);

/// @brief Returns the currently installed diagnostic source, or @c nullptr if none is installed.
[[nodiscard]] LIGHTWEIGHT_API SqlDiagnosticSource* GetDiagnosticSource() noexcept;

/// @brief Reads the first diagnostic record of a statement handle.
///
/// Consults the installed @ref SqlDiagnosticSource, if any, instead of the driver. Never throws on
/// encoding errors: those degrade to a best-effort lossy conversion.
///
/// @param stmt The statement whose diagnostics are read.
/// @return The diagnostics; value-initialized fields when the driver has none to report.
[[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo Diagnose(Statement const& stmt);

/// @brief Reads the first diagnostic record of a statement handle that is not a warning.
///
/// ODBC orders the records of a block fetch by row, so a warning of an earlier row (01S07, 01004) comes
/// before the error of a later one. Consults the installed @ref SqlDiagnosticSource, if any, instead of
/// the driver.
///
/// @param stmt The statement whose diagnostics are read.
/// @return The first record whose SQLSTATE class is not 01; record 1 when every record is a warning.
[[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo DiagnoseFirstError(Statement const& stmt);

/// @brief Reads the first diagnostic record of a connection.
///
/// Reads the connection handle; reads the environment handle instead when the connection handle is
/// null and the environment handle is not (a failed @c SQLAllocHandle for the connection reports on
/// the environment). Consults the installed @ref SqlDiagnosticSource, if any, instead of the driver.
///
/// @param connection The connection whose diagnostics are read.
/// @return The diagnostics; value-initialized fields when the driver has none to report.
[[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo Diagnose(Connection const& connection);

// The error-handling policy RequireSuccess applies is driver-neutral; it lives in Driver/Concept.hpp.
// (Inside this namespace, `Driver` names the ODBC driver struct, hence the full qualification.)
using ::Lightweight::Driver::ClassifyResult;

/// @brief Reports the diagnostics of @p stmt to the installed logger when @p result is a failure.
///
/// @param stmt The statement @p result came from.
/// @param result The return code to check.
/// @param location Where the check originated; reported to the logger.
LIGHTWEIGHT_API void LogIfFailed(Statement const& stmt, SqlResult result, std::source_location location);

/// @brief Substitutes a scripted failure for an ODBC call that actually succeeded.
///
/// Exists so error-recovery paths can be driven from a test. Some failures cannot be provoked
/// through a real driver at all: a backup worker's transient-error retry arm needs a class-08 or
/// HYT00 SQLSTATE, but every fault reachable from a test file (unreachable driver, unwritable path,
/// dropped table) surfaces as HY000, which the retry policy classifies as non-transient. Without a
/// seam those arms are unreachable rather than merely untested.
///
/// Production code never installs one: with no source configured, @c RequireSuccess consults
/// nothing and returns on success exactly as before. This mirrors @c SqlDiagnosticSource and
/// @c SqlLogger::SetLogger, injection mechanisms the project already uses.
///
/// @see SetFaultSource
class SqlFaultSource
{
  public:
    SqlFaultSource() = default;
    SqlFaultSource(SqlFaultSource const&) = delete;
    SqlFaultSource& operator=(SqlFaultSource const&) = delete;
    SqlFaultSource(SqlFaultSource&&) = delete;
    SqlFaultSource& operator=(SqlFaultSource&&) = delete;
    virtual ~SqlFaultSource() = default;

    /// @brief Decides whether the next statement-handle check should fail.
    ///
    /// Called by @c RequireSuccess for a call that the driver reported as successful. Returning
    /// an engaged optional makes @c RequireSuccess throw @c SqlException carrying that
    /// diagnostic, as though the driver had failed.
    ///
    /// @note Never called for a null statement handle. @c RequireSuccess also guards
    ///       @c SQLAllocHandle during statement construction, where failing would leave a
    ///       half-constructed @c SqlStatement whose destructor cannot release the handle; it
    ///       therefore skips injection entirely while @p hStmt is still @c SQL_NULL_HSTMT. A fake
    ///       may narrow further via @p sourceLocation — the function name of a real execution is
    ///       @c ExecuteDirect / @c Execute / @c Prepare — but does not have to in order to be safe.
    ///
    /// @param hStmt The statement handle being checked, never @c SQL_NULL_HSTMT. A fake may ignore it.
    /// @param sourceLocation Where in the library the check is happening.
    /// @return The error to inject, or @c std::nullopt to let the successful call through.
    [[nodiscard]] virtual std::optional<SqlErrorInfo> NextFailure(SQLHSTMT hStmt,
                                                                  std::source_location const& sourceLocation) = 0;

    /// @brief Decides whether the next connection-handle check should fail.
    ///
    /// The connection-side counterpart of @ref NextFailure, consulted by
    /// @c detail::CheckOdbcConnectionCall for a call that the driver reported as successful on a
    /// @c SQLHDBC rather than a @c SQLHSTMT (e.g. a pre-connect attribute set). Returning an engaged
    /// optional makes the caller treat the call as failed, exactly as an injected @ref NextFailure
    /// does for a statement check.
    ///
    /// Defaults to never injecting, so a fake that predates connection-handle support and overrides
    /// only @ref NextFailure keeps compiling and behaving exactly as before.
    ///
    /// @note Never called for a null connection handle, for the same reason @ref NextFailure is never
    ///       called for a null statement handle: a fault injected while a @c SqlConnection is still
    ///       being constructed or is in the middle of tearing down its handle could leave the handle
    ///       leaked or double-released.
    ///
    /// @param hDbc The connection handle being checked, never @c SQL_NULL_HDBC. A fake may ignore it.
    /// @param sourceLocation Where in the library the check is happening.
    /// @return The error to inject, or @c std::nullopt to let the successful call through.
    [[nodiscard]] virtual std::optional<SqlErrorInfo> NextConnectionFailure(
        [[maybe_unused]] SQLHDBC hDbc, [[maybe_unused]] std::source_location const& sourceLocation)
    {
        return std::nullopt;
    }
};

/// @brief Installs a fault source process-wide.
///
/// Intended for tests. Ownership is not transferred and remains with the caller, which must keep
/// @p source alive until it is cleared. Pass @c nullptr to disable fault injection.
///
/// @param source The source to install, or @c nullptr to disable.
LIGHTWEIGHT_API void SetFaultSource(SqlFaultSource* source) noexcept;

/// @brief Returns the currently installed fault source, or @c nullptr if none is installed.
[[nodiscard]] LIGHTWEIGHT_API SqlFaultSource* GetFaultSource() noexcept;

/// @brief Throws unless the given return code indicates success.
///
/// Retrieves the diagnostics for @p stmt and applies @ref ClassifyResult to decide how the
/// failure surfaces: @c std::invalid_argument for a soft failure the caller is expected to recover
/// from, @c SqlException otherwise.
///
/// @param stmt The statement @p result came from.
/// @param result The return code to check.
/// @param location Where the check originated; reported in the exception message. Defaults to
///                 the caller's location.
LIGHTWEIGHT_API void RequireSuccess(Statement const& stmt,
                                    SqlResult result,
                                    std::source_location location = std::source_location::current());

namespace detail
{
    /// @brief Verdict of a non-throwing checked ODBC call: the driver-neutral
    ///        @ref Lightweight::Driver::CallOutcome, whose injected error comes from a @ref SqlFaultSource.
    ///
    /// @see CheckOdbcCall, CheckOdbcConnectionCall
    using OdbcCallOutcome = ::Lightweight::Driver::CallOutcome;

    /// @brief Non-throwing checked-call helper for inline `SQL_SUCCEEDED` recovery checks against a
    ///        statement handle.
    ///
    /// Some recovery arms cannot go through @ref RequireSuccess because they must not throw: the
    /// caller recovers by branching (e.g. declining to retry, or declining to pool a handle), and
    /// that recovery is the whole point of being able to drive the call to its failure branch from a
    /// test. This helper gives such a call site the same fault-injection seam @ref RequireSuccess
    /// already offers, without the throw: the returned outcome carries the @c SQL_SUCCEEDED verdict
    /// for @p result, unless an installed @ref SqlFaultSource overrides a real success into an
    /// injected failure via @ref SqlFaultSource::NextFailure — in which case it also carries that
    /// injected diagnostic, since the handle has none to offer.
    ///
    /// Mirrors @ref RequireSuccess's safety property: never consults the fault source while @p hStmt
    /// is @c SQL_NULL_HSTMT, so a call made before a statement handle is fully valid cannot be
    /// disturbed by injection.
    ///
    /// @param result The ODBC return code to check.
    /// @param hStmt The statement handle @p result came from.
    /// @param sourceLocation Where the check originated; forwarded to the fault source. Defaults to
    ///                       the caller's location.
    /// @return The verdict for @p result, plus the injected diagnostic when one was injected.
    [[nodiscard]] LIGHTWEIGHT_API OdbcCallOutcome
    CheckOdbcCall(SQLRETURN result, SQLHSTMT hStmt, std::source_location sourceLocation = std::source_location::current());

    /// @brief Non-throwing checked-call helper for inline `SQL_SUCCEEDED` recovery checks against a
    ///        connection handle.
    ///
    /// The connection-handle counterpart of @ref CheckOdbcCall(SQLRETURN, SQLHSTMT,
    /// std::source_location): same contract, keyed on a @c SQLHDBC via
    /// @ref SqlFaultSource::NextConnectionFailure instead of @ref SqlFaultSource::NextFailure. Never
    /// consults the fault source while @p hDbc is @c SQL_NULL_HDBC, for the same reason the
    /// statement-handle overload skips a null @c SQLHSTMT.
    ///
    /// @param result The ODBC return code to check.
    /// @param hDbc The connection handle @p result came from.
    /// @param sourceLocation Where the check originated; forwarded to the fault source. Defaults to
    ///                       the caller's location.
    /// @return The verdict for @p result, plus the injected diagnostic when one was injected.
    [[nodiscard]] LIGHTWEIGHT_API OdbcCallOutcome CheckOdbcConnectionCall(
        SQLRETURN result, SQLHDBC hDbc, std::source_location sourceLocation = std::source_location::current());
} // namespace detail

} // namespace Lightweight::Driver::Odbc
