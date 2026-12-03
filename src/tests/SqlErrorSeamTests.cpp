// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for the error-handling seam: the classification policy and the injectable diagnostic
// source. Neither needs a database, so these run identically on every platform and DBMS.
//
// Before this seam existed, the policy below was unreachable from a test: deciding how a failed
// ODBC call surfaces required a driver that returned a specific SQLSTATE on demand.

#include <Lightweight/Driver/Odbc/Connection.hpp>
#include <Lightweight/Driver/Odbc/Diagnostics.hpp>
#include <Lightweight/SqlError.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

using namespace Lightweight;
using Lightweight::Driver::Odbc::ClassifyResult;
using Lightweight::Driver::Odbc::Diagnose;
using Lightweight::Driver::Odbc::GetDiagnosticSource;
using Lightweight::Driver::Odbc::RequireSuccess;
using Lightweight::Driver::Odbc::SetDiagnosticSource;
using Lightweight::Driver::Odbc::SqlDiagnosticSource;
using Lightweight::Driver::Odbc::ToResult;

namespace
{

SqlErrorInfo MakeError(std::string sqlState, std::int32_t nativeCode = 0, std::string message = {})
{
    return SqlErrorInfo {
        .nativeErrorCode = nativeCode,
        .sqlState = std::move(sqlState),
        .message = std::move(message),
    };
}

/// A diagnostic source that reports one scripted error for every handle.
class ScriptedDiagnosticSource: public SqlDiagnosticSource
{
  public:
    explicit ScriptedDiagnosticSource(SqlErrorInfo error) noexcept:
        _error { std::move(error) }
    {
    }

    [[nodiscard]] SqlErrorInfo Diagnose(SQLSMALLINT /*handleType*/, SQLHANDLE /*handle*/) override
    {
        ++_callCount;
        return _error;
    }

    [[nodiscard]] int CallCount() const noexcept
    {
        return _callCount;
    }

  private:
    SqlErrorInfo _error;
    int _callCount = 0;
};

/// Installs a diagnostic source for the duration of a scope and clears it again, so a failing
/// assertion cannot leak the override into later tests.
class ScopedDiagnosticSource
{
  public:
    explicit ScopedDiagnosticSource(SqlDiagnosticSource& source) noexcept
    {
        SetDiagnosticSource(&source);
    }

    ScopedDiagnosticSource(ScopedDiagnosticSource const&) = delete;
    ScopedDiagnosticSource& operator=(ScopedDiagnosticSource const&) = delete;
    ScopedDiagnosticSource(ScopedDiagnosticSource&&) = delete;
    ScopedDiagnosticSource& operator=(ScopedDiagnosticSource&&) = delete;

    ~ScopedDiagnosticSource()
    {
        SetDiagnosticSource(nullptr);
    }
};

} // namespace

// ================================================================================================
// ClassifyResult - the error-handling policy, in isolation
// ================================================================================================

TEST_CASE("ClassifyResult: success codes require no action", "[SqlError][classification]")
{
    // Both ODBC success codes must classify as None regardless of what the diagnostics say -
    // SQL_SUCCESS_WITH_INFO carries diagnostics but is not a failure.
    CHECK(ClassifyResult(ToResult(SQL_SUCCESS), MakeError("00000")) == SqlFailureAction::None);
    CHECK(ClassifyResult(ToResult(SQL_SUCCESS_WITH_INFO), MakeError("01004")) == SqlFailureAction::None);

    // Even a would-be soft-failure SQLSTATE must not trigger on a success code.
    CHECK(ClassifyResult(ToResult(SQL_SUCCESS), MakeError("07009")) == SqlFailureAction::None);
}

TEST_CASE("ClassifyResult: 07009 is demoted to invalid_argument", "[SqlError][classification]")
{
    // Invalid Descriptor Index. Some drivers omit optional columns, and callers recover by
    // substituting a default rather than failing the query - so this must not become SqlException.
    CHECK(ClassifyResult(ToResult(SQL_ERROR), MakeError("07009")) == SqlFailureAction::ThrowInvalidArgument);
}

TEST_CASE("ClassifyResult: other failures become SqlException", "[SqlError][classification]")
{
    CHECK(ClassifyResult(ToResult(SQL_ERROR), MakeError("23000")) == SqlFailureAction::ThrowSqlException); // constraint
    CHECK(ClassifyResult(ToResult(SQL_ERROR), MakeError("42S02")) == SqlFailureAction::ThrowSqlException); // no such table
    CHECK(ClassifyResult(ToResult(SQL_ERROR), MakeError("08S01")) == SqlFailureAction::ThrowSqlException); // link failure
    CHECK(ClassifyResult(ToResult(SQL_ERROR), MakeError("HYT00")) == SqlFailureAction::ThrowSqlException); // timeout
    CHECK(ClassifyResult(ToResult(SQL_INVALID_HANDLE), MakeError("HY000")) == SqlFailureAction::ThrowSqlException);

    // An empty/unknown SQLSTATE must still be treated as a genuine error, never silently ignored.
    CHECK(ClassifyResult(ToResult(SQL_ERROR), MakeError("")) == SqlFailureAction::ThrowSqlException);
}

TEST_CASE("ClassifyResult: only the exact 07009 state is demoted", "[SqlError][classification]")
{
    // Guards against a prefix/substring comparison creeping in: neighbouring 070xx states are
    // genuine errors and must not inherit the demotion.
    CHECK(ClassifyResult(ToResult(SQL_ERROR), MakeError("07001")) == SqlFailureAction::ThrowSqlException);
    CHECK(ClassifyResult(ToResult(SQL_ERROR), MakeError("07006")) == SqlFailureAction::ThrowSqlException);
    CHECK(ClassifyResult(ToResult(SQL_ERROR), MakeError("0700")) == SqlFailureAction::ThrowSqlException);
}

// ================================================================================================
// SqlDiagnosticSource - driving the propagation path without a database
// ================================================================================================

TEST_CASE("SqlDiagnosticSource: install and clear", "[SqlError][seam]")
{
    // Asserted as a round-trip back to whatever was installed before, rather than as "null by
    // default": the slot is process-global, so a bare null check would depend on test ordering
    // (the suite is run with `--order rand` in some setups) and on no other translation unit
    // leaking a source, turning an unrelated mistake into a failure far from its cause.
    auto* const before = GetDiagnosticSource();

    auto source = ScriptedDiagnosticSource { MakeError("23000") };

    {
        auto const installed = ScopedDiagnosticSource { source };
        CHECK(GetDiagnosticSource() == &source);
    }

    CHECK(GetDiagnosticSource() == before);
}

TEST_CASE("RequireSuccess: throws SqlException carrying the scripted diagnostics", "[SqlError][seam]")
{
    auto source = ScriptedDiagnosticSource { MakeError("23000", 2627, "Violation of UNIQUE KEY constraint") };
    // [[maybe_unused]]: FAIL() below ends the path clang-analyzer explores, so it reads the guard,
    // which is held for its destructor, as never used.
    [[maybe_unused]] auto const installed = ScopedDiagnosticSource { source };

    // A null handle is fine: the scripted source never dereferences it, which is precisely what
    // makes this path reachable without a live statement.
    try
    {
        RequireSuccess(Driver::Odbc::Statement {}, ToResult(SQL_ERROR));
        FAIL("RequireSuccess must throw on SQL_ERROR");
    }
    catch (SqlException const& e)
    {
        CHECK(e.info().sqlState == "23000");
        CHECK(e.info().nativeErrorCode == 2627);
        CHECK(std::string { e.what() }.contains("Violation of UNIQUE KEY constraint"));
    }

    CHECK(source.CallCount() == 1);
}

TEST_CASE("RequireSuccess: 07009 surfaces as invalid_argument, not SqlException", "[SqlError][seam]")
{
    auto source = ScriptedDiagnosticSource { MakeError("07009", 0, "Invalid Descriptor Index") };
    auto const installed = ScopedDiagnosticSource { source };

    // The distinction matters: callers that read optional columns catch std::invalid_argument to
    // substitute a default. If this regressed to SqlException those call sites would start failing
    // queries that previously succeeded.
    CHECK_THROWS_AS(RequireSuccess(Driver::Odbc::Statement {}, ToResult(SQL_ERROR)), std::invalid_argument);
}

TEST_CASE("RequireSuccess: success codes never consult the diagnostic source", "[SqlError][seam]")
{
    auto source = ScriptedDiagnosticSource { MakeError("23000") };
    auto const installed = ScopedDiagnosticSource { source };

    CHECK_NOTHROW(RequireSuccess(Driver::Odbc::Statement {}, ToResult(SQL_SUCCESS)));
    CHECK_NOTHROW(RequireSuccess(Driver::Odbc::Statement {}, ToResult(SQL_SUCCESS_WITH_INFO)));

    // The zero call count is the evidence that the seam adds nothing to the success path: it is
    // reached only after SQL_SUCCEEDED has already returned false.
    CHECK(source.CallCount() == 0);
}

TEST_CASE("Driver::Odbc::Diagnose: routes through the installed source", "[SqlError][seam]")
{
    auto source = ScriptedDiagnosticSource { MakeError("42S02", 208, "Invalid object name") };
    auto const installed = ScopedDiagnosticSource { source };

    auto const info = Diagnose(Driver::Odbc::Statement {});

    CHECK(info.sqlState == "42S02");
    CHECK(info.nativeErrorCode == 208);
    CHECK(info.message == "Invalid object name");
    CHECK(source.CallCount() == 1);
}

namespace
{

/// A diagnostic source that records which handle it was asked about.
class RecordingDiagnosticSource: public SqlDiagnosticSource
{
  public:
    [[nodiscard]] SqlErrorInfo Diagnose(SQLSMALLINT handleType, SQLHANDLE handle) override
    {
        lastHandleType = handleType;
        lastHandle = handle;
        return {};
    }

    SQLSMALLINT lastHandleType = 0; ///< The handle type of the last call.
    SQLHANDLE lastHandle = nullptr; ///< The handle of the last call.
};

} // namespace

TEST_CASE("Driver::Odbc::Diagnose: a connection reads its connection handle", "[SqlError][seam]")
{
    auto source = RecordingDiagnosticSource {};
    auto const installed = ScopedDiagnosticSource { source };
    auto envTarget = 0;
    auto dbcTarget = 0;
    auto* const env = static_cast<SQLHENV>(&envTarget);
    auto* const dbc = static_cast<SQLHDBC>(&dbcTarget);

    // Both handles held: the connection handle.
    std::ignore = Diagnose(Driver::Odbc::Connection { .env = env, .dbc = dbc });
    CHECK(source.lastHandleType == SQL_HANDLE_DBC);
    CHECK(source.lastHandle == dbc);

    // Neither held (a closed connection): still the connection handle, as SqlConnection::LastError read it
    // before the diagnostics moved into Driver::Odbc.
    std::ignore = Diagnose(Driver::Odbc::Connection {});
    CHECK(source.lastHandleType == SQL_HANDLE_DBC);
    CHECK(source.lastHandle == nullptr);

    // Only the environment held (its SQLAllocHandle for the connection failed): the environment handle.
    std::ignore = Diagnose(Driver::Odbc::Connection { .env = env });
    CHECK(source.lastHandleType == SQL_HANDLE_ENV);
    CHECK(source.lastHandle == env);
}

TEST_CASE("Driver::Odbc::LastError: reads the connection handle only", "[SqlError][seam]")
{
    auto source = RecordingDiagnosticSource {};
    auto const installed = ScopedDiagnosticSource { source };
    auto envTarget = 0;
    auto dbcTarget = 0;
    auto* const env = static_cast<SQLHENV>(&envTarget);
    auto* const dbc = static_cast<SQLHDBC>(&dbcTarget);

    // Both handles held: the connection handle.
    std::ignore = Driver::Odbc::LastError(Driver::Odbc::Connection { .env = env, .dbc = dbc });
    CHECK(source.lastHandleType == SQL_HANDLE_DBC);
    CHECK(source.lastHandle == dbc);

    // Only the environment held: still the connection handle (null), unlike Diagnose(Connection), so that
    // SqlConnection::LastError reads what it read before the diagnostics moved into Driver::Odbc.
    std::ignore = Driver::Odbc::LastError(Driver::Odbc::Connection { .env = env });
    CHECK(source.lastHandleType == SQL_HANDLE_DBC);
    CHECK(source.lastHandle == nullptr);
}
