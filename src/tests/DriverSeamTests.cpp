// SPDX-License-Identifier: Apache-2.0

// clang-format off
#include "Utils.hpp" // must precede Entities.hpp, which uses the Member() macro defined there
#include "DataMapper/Entities.hpp"
// clang-format on

#include <Lightweight/Lightweight.hpp>
#include <Lightweight/SqlBindingTypes.hpp>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include <Lightweight/Driver/Odbc/Diagnostics.hpp>

    #include <sql.h>
    #include <sqlext.h>
#endif

using namespace Lightweight;

TEST_CASE("SqlResult: Succeeded accepts only the two success codes", "[DriverSeam]")
{
    CHECK(Succeeded(SqlResult::Success));
    CHECK(Succeeded(SqlResult::SuccessWithInfo));
    CHECK_FALSE(Succeeded(SqlResult::NoData));
    CHECK_FALSE(Succeeded(SqlResult::Error));
    CHECK_FALSE(Succeeded(SqlResult::InvalidHandle));
    CHECK_FALSE(Succeeded(SqlResult::NeedData));
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
// The vocabulary identity with ODBC is asserted in Driver/Odbc/Handles.hpp.
// The value storage layout identity with the ODBC structs is asserted in Driver/Odbc/ValueStorageLayout.hpp.

TEST_CASE("Driver::Odbc maps SQL type codes onto the driver-neutral vocabulary", "[DriverSeam]")
{
    CHECK(Driver::Odbc::ToResultColumnType(SQL_BIGINT) == SqlResultColumnType::BigInt);
    CHECK(Driver::Odbc::ToResultColumnType(SQL_TYPE_DATE) == SqlResultColumnType::Date);
    CHECK(Driver::Odbc::ToResultColumnType(SQL_DATE) == SqlResultColumnType::Date);
    CHECK(Driver::Odbc::ToResultColumnType(SQL_SS_TIME2) == SqlResultColumnType::Time);
    CHECK(Driver::Odbc::ToResultColumnType(SQL_UNKNOWN_TYPE) == SqlResultColumnType::Unknown);

    // The long ODBC types, as SqlSchema tells a legacy SQL Server large-object column by them.
    CHECK(IsLongDataType(Driver::Odbc::ToResultColumnType(SQL_LONGVARCHAR)));
    CHECK(IsLongDataType(Driver::Odbc::ToResultColumnType(SQL_WLONGVARCHAR)));
    CHECK(IsLongDataType(Driver::Odbc::ToResultColumnType(SQL_LONGVARBINARY)));
    CHECK_FALSE(IsLongDataType(Driver::Odbc::ToResultColumnType(SQL_VARCHAR)));
    CHECK_FALSE(IsLongDataType(Driver::Odbc::ToResultColumnType(SQL_WVARCHAR)));
    CHECK_FALSE(IsLongDataType(Driver::Odbc::ToResultColumnType(SQL_VARBINARY)));
}
#endif

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
namespace
{

/// A second, fake driver, so the several-drivers storage of the tagged handles is exercised even in a
/// build that enables only one real driver.
struct FakeStatement
{
    int id {};
    bool operator==(FakeStatement const&) const = default;
};

struct FakeDriver
{
    using Statement = FakeStatement;
    using Connection = FakeStatement;
    static constexpr auto Id = static_cast<SqlDriverId>(0x7F);
    static constexpr std::string_view Name = "Fake";
    static constexpr bool SupportsParameterArrays = false;
    static constexpr bool SupportsRowArrayFetch = false;
    static constexpr bool StatementsDieWithConnection = false;
    static constexpr bool TranscodesNarrowText = false;
    static constexpr bool HasCatalogFunctions = true;
};

// The statement operations SqlDriver requires, found by argument-dependent lookup on FakeStatement. Only
// their signatures matter: the tests below never call them.
[[maybe_unused]] SqlResult Allocate(FakeStatement const& /*connection*/, FakeStatement& /*stmt*/) noexcept
{
    return SqlResult::Error;
}
[[maybe_unused]] void Free(FakeStatement& /*stmt*/) noexcept {}
[[maybe_unused]] void Abandon(FakeStatement& /*stmt*/) noexcept {}
[[maybe_unused]] SqlResult Prepare(FakeStatement& /*stmt*/, std::string_view /*query*/, bool /*wide*/)
{
    return SqlResult::Error;
}
[[maybe_unused]] SqlResult Execute(FakeStatement& /*stmt*/) noexcept
{
    return SqlResult::Error;
}
[[maybe_unused]] SqlResult ExecuteDirect(FakeStatement& /*stmt*/, std::string_view /*query*/, bool /*wide*/)
{
    return SqlResult::Error;
}
[[maybe_unused]] SqlResult Fetch(FakeStatement& /*stmt*/) noexcept
{
    return SqlResult::NoData;
}
[[maybe_unused]] SqlResult MoreResults(FakeStatement& /*stmt*/) noexcept
{
    return SqlResult::NoData;
}
[[maybe_unused]] void CloseCursor(FakeStatement& /*stmt*/) noexcept {}
[[maybe_unused]] void DiscardResults(FakeStatement& /*stmt*/) noexcept {}
[[maybe_unused]] SqlResult UnbindColumns(FakeStatement& /*stmt*/) noexcept
{
    return SqlResult::Success;
}
[[maybe_unused]] SqlResult ResetParameters(FakeStatement& /*stmt*/) noexcept
{
    return SqlResult::Success;
}
[[maybe_unused]] void ResetParameterArrays(FakeStatement& /*stmt*/) noexcept {}
[[maybe_unused]] SqlResult NumResultColumns(FakeStatement const& /*stmt*/, std::int16_t& count) noexcept
{
    count = 0;
    return SqlResult::Success;
}
[[maybe_unused]] SqlResult NumParameters(FakeStatement const& /*stmt*/, std::int16_t& count) noexcept
{
    count = 0;
    return SqlResult::Success;
}
[[maybe_unused]] SqlResult NumRowsAffected(FakeStatement const& /*stmt*/, std::ptrdiff_t& count) noexcept
{
    count = 0;
    return SqlResult::Success;
}
[[maybe_unused]] std::expected<SqlResultColumnType, SqlErrorInfo> ColumnType(FakeStatement const& /*stmt*/,
                                                                             SqlColumnIndex /*column*/)
{
    return SqlResultColumnType::Unknown;
}
[[maybe_unused]] SqlResult SetQueryTimeout(FakeStatement& /*stmt*/, std::chrono::seconds /*timeout*/) noexcept
{
    return SqlResult::Error;
}
[[maybe_unused]] SqlResult QueryTimeout(FakeStatement const& /*stmt*/, std::chrono::seconds& timeout) noexcept
{
    timeout = {};
    return SqlResult::Error;
}
[[maybe_unused]] SqlErrorInfo Diagnose(FakeStatement const& /*stmt*/)
{
    return {};
}
[[maybe_unused]] void RequireSuccess(FakeStatement const& /*stmt*/, SqlResult /*result*/, std::source_location /*location*/)
{
}
[[maybe_unused]] Driver::CallOutcome CheckResult(FakeStatement const& /*stmt*/,
                                                 SqlResult result,
                                                 std::source_location /*location*/)
{
    return Driver::CallOutcome { .succeeded = Succeeded(result), .injectedError = std::nullopt };
}
[[maybe_unused]] SqlResult OpenCatalog(FakeStatement const& /*stmt*/, Driver::SqlCatalogRequest const& /*request*/)
{
    return SqlResult::Error;
}
[[maybe_unused]] SqlResultColumnType CatalogColumnType(FakeStatement const& /*stmt*/, int /*dataType*/) noexcept
{
    return SqlResultColumnType::Unknown;
}
[[maybe_unused]] SqlResult DescribeColumn(FakeStatement const& /*stmt*/,
                                          SqlColumnIndex /*column*/,
                                          Driver::SqlColumnDescription& /*description*/)
{
    return SqlResult::Error;
}
[[maybe_unused]] std::optional<std::int16_t> DescribeResultColumnSqlType(FakeStatement const& /*stmt*/,
                                                                         SqlColumnIndex /*column*/) noexcept
{
    return std::nullopt;
}
[[maybe_unused]] std::size_t DeclaredBoundColumnSize(FakeStatement const& /*stmt*/,
                                                     SqlColumnIndex /*column*/,
                                                     SqlOutputColumnLength /*length*/) noexcept
{
    return 0;
}
[[maybe_unused]] void ResetRowArrayAttributes(FakeStatement& /*stmt*/) noexcept {}
[[maybe_unused]] SqlResult BindUtf16TextParameter(FakeStatement& /*stmt*/,
                                                  std::uint16_t /*parameter*/,
                                                  char16_t* /*text*/,
                                                  std::size_t /*columnSize*/,
                                                  SqlIndicator& /*lengthIndicator*/) noexcept
{
    return SqlResult::Error;
}

// The connection operations SqlDriver requires; FakeStatement doubles as the fake connection struct.
[[maybe_unused]] void Allocate(FakeStatement& /*connection*/) noexcept {}
[[maybe_unused]] std::expected<void, SqlErrorInfo> Close(FakeStatement& /*connection*/,
                                                         Driver::CloseDiagnostic /*diagnostic*/) noexcept
{
    return {};
}
[[maybe_unused]] SqlResult Disconnect(FakeStatement& /*connection*/) noexcept
{
    return SqlResult::Success;
}
[[maybe_unused]] bool IsAllocated(FakeStatement const& connection) noexcept
{
    return connection.id != 0;
}
[[maybe_unused]] bool IsAlive(FakeStatement const& /*connection*/) noexcept
{
    return false;
}
[[maybe_unused]] SqlErrorInfo LastError(FakeStatement const& /*connection*/)
{
    return {};
}
[[maybe_unused]] std::string ServerName(FakeStatement const& /*connection*/)
{
    return {};
}
[[maybe_unused]] std::string ServerVersion(FakeStatement const& /*connection*/)
{
    return {};
}
[[maybe_unused]] std::string DriverName(FakeStatement const& /*connection*/)
{
    return {};
}
[[maybe_unused]] std::string DatabaseName(FakeStatement const& /*connection*/)
{
    return {};
}
[[maybe_unused]] std::string UserName(FakeStatement const& /*connection*/)
{
    return {};
}
[[maybe_unused]] bool TransactionActive(FakeStatement const& /*connection*/) noexcept
{
    return false;
}
[[maybe_unused]] bool TransactionsAllowed(FakeStatement const& /*connection*/) noexcept
{
    return false;
}
[[maybe_unused]] SqlResult SetAutoCommit(FakeStatement& /*connection*/, bool /*enabled*/) noexcept
{
    return SqlResult::Error;
}
[[maybe_unused]] SqlResult Commit(FakeStatement& /*connection*/) noexcept
{
    return SqlResult::Error;
}
[[maybe_unused]] SqlResult Rollback(FakeStatement& /*connection*/) noexcept
{
    return SqlResult::Error;
}
[[maybe_unused]] std::optional<SqlIsolationMode> Isolation(FakeStatement const& /*connection*/) noexcept
{
    return std::nullopt;
}

[[maybe_unused]] SqlResult SetIsolation(FakeStatement& /*connection*/, SqlIsolationMode /*mode*/) noexcept
{
    return SqlResult::Error;
}
[[maybe_unused]] bool RollbackOpenTransaction(FakeStatement& /*connection*/) noexcept
{
    return false;
}
[[maybe_unused]] std::expected<std::string, SqlErrorInfo> SearchPatternEscape(FakeStatement const& /*connection*/)
{
    return std::unexpected { Driver::NotSupportedByDriver(FakeDriver::Id, "catalog access") };
}

static_assert(Driver::SqlDriver<FakeDriver>);

using TwoDriverStatementHandle =
    Driver::detail::BasicHandle<Driver::detail::StatementRole, Driver::Odbc::Driver, FakeDriver>;

/// @return One of a few distinct, never-dereferenced addresses that stand in for native ODBC handles.
SQLHANDLE FakeNativeHandle(std::size_t index)
{
    static auto targets = std::array<int, 3> {};
    return &targets.at(index);
}

/// A handle and the one move-constructed from it, in that order.
template <typename Handle>
struct MovedApart
{
    /// The handle moved from.
    Handle source;
    /// The handle move-constructed from @ref source.
    Handle target { std::move(source) };
};

/// Moves @p source into a new handle and returns both, so the moved-from state can be inspected
/// without reading a moved-from local.
template <typename Handle>
std::pair<Handle, Handle> MoveApart(Handle source)
{
    auto apart = MovedApart<Handle> { .source = std::move(source) };
    return { std::move(apart.source), std::move(apart.target) };
}

/// An object and the one it was move-assigned onto.
template <typename T>
struct MoveAssignedApart
{
    /// The object moved from.
    T source;
    /// The object @ref source was move-assigned onto.
    T target;
};

/// Move-assigns @p source onto @p target and returns both, so the moved-from state can be inspected
/// without reading a moved-from local.
template <typename T>
MoveAssignedApart<T> MoveAssignApart(T source, T target)
{
    auto apart = MoveAssignedApart<T> { .source = std::move(source), .target = std::move(target) };
    apart.target = std::move(apart.source);
    return apart;
}

/// Returns a statement with @c SELECT 42 prepared, after checking it executes and fetches 42.
SqlStatement PreparedSelect42()
{
    auto stmt = SqlStatement {};
    stmt.Prepare("SELECT 42");
    {
        auto cursor = stmt.Execute();
        REQUIRE(cursor.FetchRow());
        CHECK(cursor.GetColumn<int>(1) == 42);
    }
    return stmt;
}

/// Executes the statement prepared on @p stmt (@c SELECT 42) and checks it fetches 42.
void CheckPreparedSelect42(SqlStatement& stmt)
{
    auto cursor = stmt.Execute();
    REQUIRE(cursor.FetchRow());
    CHECK(cursor.GetColumn<int>(1) == 42);
}

/// @return The driver of the test environment's default connection: the native one for a native environment.
SqlDriverId DefaultDriverId()
{
    return std::holds_alternative<SqliteConnectInfo>(SqlConnection::DefaultConnectInfo()) ? SqlDriverId::Sqlite3
                                                                                          : SqlDriverId::Odbc;
}

} // namespace

TEST_CASE("Driver handles: a moved-from handle is empty", "[DriverSeam]")
{
    auto [a, b] = MoveApart(Driver::StatementHandle { Driver::Odbc::Statement { .handle = FakeNativeHandle(0) } });
    CHECK(a.IsEmpty());
    CHECK_FALSE(b.IsEmpty());
    CHECK(b.DriverId() == SqlDriverId::Odbc);
    CHECK(Driver::VisitRequired(b, "reading", [](Driver::Odbc::Statement& s) { return s.handle; }) == FakeNativeHandle(0));

    // A visit hands out references through decltype(auto), on a non-const and on a const handle.
    decltype(auto) native =
        Driver::VisitRequired(b, "reading", [](Driver::Odbc::Statement& s) -> auto& { return s.handle; });
    static_assert(std::same_as<decltype(native), SQLHSTMT&>);
    auto const& constB = b;
    decltype(auto) constNative =
        Driver::VisitRequired(constB, "reading", [](Driver::Odbc::Statement const& s) -> auto& { return s.handle; });
    static_assert(std::same_as<decltype(constNative), SQLHSTMT const&>);
    CHECK(&native == &constNative);
}

TEST_CASE("Driver handles: Reset forgets the handle", "[DriverSeam]")
{
    auto handle = Driver::ConnectionHandle { Driver::Odbc::Connection { .env = {}, .dbc = FakeNativeHandle(1) } };
    CHECK_FALSE(handle.IsEmpty());
    handle.Reset();
    CHECK(handle.IsEmpty());
    CHECK(handle.DriverId() == SqlDriverId::Odbc);
    CHECK(Driver::ConnectionHandle {}.IsEmpty());

    // A value-initialized driver struct makes an empty handle bound to that driver.
    auto const empty = Driver::StatementHandle { Driver::Odbc::Statement {} };
    CHECK(empty.IsEmpty());
    CHECK(empty.DriverId() == SqlDriverId::Odbc);
    CHECK(Driver::VisitRequired(empty, "reading", [](Driver::Odbc::Statement const& s) { return s.handle; }) == nullptr);
}

TEST_CASE("Driver handles: with several drivers, Visit dispatches on the held driver", "[DriverSeam]")
{
    auto odbc = TwoDriverStatementHandle { Driver::Odbc::Statement { .handle = FakeNativeHandle(2) } };
    auto fake = TwoDriverStatementHandle { FakeStatement { .id = 42 } };
    CHECK(odbc.DriverId() == SqlDriverId::Odbc);
    CHECK(fake.DriverId() == FakeDriver::Id);

    auto const which = [](auto const& held) -> int {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(held)>, FakeStatement>)
            return held.id;
        else
            return held.handle == FakeNativeHandle(2) ? 1 : -1;
    };
    CHECK(odbc.Visit(which) == 1);
    CHECK(fake.Visit(which) == 42);

    auto [movedFrom, movedTo] = MoveApart(std::move(fake));
    CHECK(movedFrom.IsEmpty());
    CHECK(movedFrom.DriverId() == FakeDriver::Id); // a moved-from handle keeps its driver
    CHECK(movedFrom.Visit(which) == 0);
    CHECK(movedTo.Visit(which) == 42);

    // A value-initialized driver struct holds nothing, but is bound to its driver.
    auto const emptyFake = TwoDriverStatementHandle { FakeStatement {} };
    CHECK(emptyFake.IsEmpty());
    CHECK(emptyFake.DriverId() == FakeDriver::Id);

    // A default handle is an empty one of the first driver; Visit is valid on it.
    auto const defaulted = TwoDriverStatementHandle {};
    CHECK(defaulted.IsEmpty());
    CHECK(defaulted.DriverId() == SqlDriverId::Odbc);
    CHECK(defaulted.Visit(which) == -1);
}

TEST_CASE("Driver handles: with several drivers, Reset keeps the driver", "[DriverSeam]")
{
    auto handle = TwoDriverStatementHandle { FakeStatement { .id = 7 } };
    handle.Reset();
    CHECK(handle.IsEmpty());
    CHECK(handle.DriverId() == FakeDriver::Id);
    CHECK(handle.Visit([](auto const& held) { return std::same_as<std::remove_cvref_t<decltype(held)>, FakeStatement>; }));
}

TEST_CASE("Driver handles: with several drivers, self-move-assignment keeps the handle", "[DriverSeam]")
{
    auto handle = TwoDriverStatementHandle { FakeStatement { .id = 9 } };
    // Through a reference, so the compiler's self-move diagnostic does not reject the test itself.
    auto& alias = handle;
    handle = std::move(alias);
    CHECK_FALSE(handle.IsEmpty());
    CHECK(handle.DriverId() == FakeDriver::Id);
    CHECK(handle.Visit([](auto const& held) -> int {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(held)>, FakeStatement>)
            return held.id;
        else
            return -1;
    }) == 9);
}

TEST_CASE("Driver handles: with several drivers, Visit returns references through decltype(auto)", "[DriverSeam]")
{
    auto handle = TwoDriverStatementHandle { FakeStatement { .id = 1 } };
    auto const idOf = []<typename Held>(Held& held) -> int& {
        if constexpr (std::same_as<std::remove_const_t<Held>, FakeStatement>)
            return held.id;
        else
        {
            static auto unused = 0;
            return unused;
        }
    };
    decltype(auto) id = handle.Visit(idOf);
    static_assert(std::same_as<decltype(id), int&>);
    id = 5;
    CHECK(handle.Visit([](auto const& held) {
        if constexpr (std::same_as<std::remove_cvref_t<decltype(held)>, FakeStatement>)
            return held.id;
        else
            return -1;
    }) == 5);

    auto const& constHandle = handle;
    auto const constIdOf = []<typename Held>(Held const& held) -> int const& {
        if constexpr (std::same_as<Held, FakeStatement>)
            return held.id;
        else
        {
            static constexpr auto unused = 0;
            return unused;
        }
    };
    decltype(auto) constId = constHandle.Visit(constIdOf);
    static_assert(std::same_as<decltype(constId), int const&>);
    CHECK(&constId == &id);
}

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement: moving leaves the source without a handle", "[DriverSeam]")
{
    auto stmt = SqlStatement {};
    CHECK(stmt.ExecuteDirectScalar<int>("SELECT 1").value_or(-1) == 1);
    auto [first, second] = MoveApart(std::move(stmt));
    CHECK(first.DriverHandle().IsEmpty());
    CHECK_FALSE(second.DriverHandle().IsEmpty());
    // The target works; the source destructs without freeing anything (no double free under ASan).
    CHECK(second.ExecuteDirectScalar<int>("SELECT 2").value_or(-1) == 2);
    CHECK(second.DriverId() == DefaultDriverId());
    #if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    if (DefaultDriverId() == SqlDriverId::Sqlite3)
        CHECK(Driver::Sqlite3::NativeHandle(second) != nullptr);
    #endif
}

TEST_CASE_METHOD(SqlTestFixture, "SqlConnection: moving leaves the source without a handle", "[DriverSeam]")
{
    auto [first, second] = MoveApart(SqlConnection {});
    CHECK(first.DriverHandle().IsEmpty());
    CHECK_FALSE(second.DriverHandle().IsEmpty());
    if (DefaultDriverId() == SqlDriverId::Odbc)
        CHECK(Driver::Odbc::NativeHandle(second) != SQL_NULL_HDBC);
    #if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    if (DefaultDriverId() == SqlDriverId::Sqlite3)
        CHECK(Driver::Sqlite3::NativeHandle(second) != nullptr);
    #endif
    CHECK(second.DriverId() == DefaultDriverId());
}

TEST_CASE_METHOD(SqlTestFixture, "DriverId survives Close() and a move", "[DriverSeam]")
{
    // A closed connection holds no native handle, but stays bound to its driver.
    auto connection = SqlConnection {};
    REQUIRE_FALSE(connection.DriverHandle().IsEmpty());
    connection.Close();
    CHECK(connection.DriverHandle().IsEmpty());
    CHECK(connection.DriverId() == DefaultDriverId());

    // So does a moved-from statement.
    auto [movedFrom, target] = MoveApart(SqlStatement {});
    REQUIRE(movedFrom.DriverHandle().IsEmpty());
    CHECK(movedFrom.DriverId() == DefaultDriverId());
    CHECK(target.DriverId() == DefaultDriverId());
}

TEST_CASE_METHOD(SqlTestFixture, "SqlStatement: move assignment hands over a prepared statement", "[DriverSeam]")
{
    // In both sections the source stays bound to its driver and destructs safely (no double free under ASan).
    SECTION("onto a default-constructed statement")
    {
        auto [movedFrom, target] = MoveAssignApart(PreparedSelect42(), SqlStatement {});
        CheckPreparedSelect42(target);
        CHECK(target.DriverId() == DefaultDriverId());
        CHECK(movedFrom.DriverId() == DefaultDriverId());
    }

    SECTION("onto a statement that already executed a query")
    {
        auto used = SqlStatement {};
        CHECK(used.ExecuteDirectScalar<int>("SELECT 1").value_or(-1) == 1);
        auto [movedFrom, target] = MoveAssignApart(PreparedSelect42(), std::move(used));
        CheckPreparedSelect42(target);
        CHECK(target.DriverId() == DefaultDriverId());
        CHECK(movedFrom.DriverId() == DefaultDriverId());
    }
}

// With a single driver the tag must cost nothing: the handles of a build where ODBC is the only enabled driver
// store no tag.
    #if defined(LIGHTWEIGHT_DRIVER_ODBC) && !defined(LIGHTWEIGHT_DRIVER_SQLITE3)
static_assert(sizeof(Driver::StatementHandle) == sizeof(SQLHSTMT));
static_assert(sizeof(Driver::ConnectionHandle) == sizeof(Driver::Odbc::Connection));
    #endif

// The transaction operations of the ODBC driver, found by argument-dependent lookup on its connection struct.
static_assert(requires(Driver::Odbc::Connection& c) {
    { Commit(c) } -> std::same_as<SqlResult>;
    { Rollback(c) } -> std::same_as<SqlResult>;
    { SetAutoCommit(c, true) } -> std::same_as<SqlResult>;
});
#endif

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
namespace
{
/// Counts every fault-source call and injects nothing.
class CountingFaultSource final: public Driver::Odbc::SqlFaultSource
{
  public:
    [[nodiscard]] std::optional<SqlErrorInfo> NextFailure(SQLHSTMT /*hStmt*/,
                                                          std::source_location const& /*sourceLocation*/) override
    {
        ++calls;
        return std::nullopt;
    }

    [[nodiscard]] std::optional<SqlErrorInfo> NextConnectionFailure(SQLHDBC /*hDbc*/,
                                                                    std::source_location const& /*sourceLocation*/) override
    {
        ++calls;
        return std::nullopt;
    }

    int calls = 0;
};
} // namespace

TEST_CASE("RequireSuccess: a statement without a handle never consults the fault source", "[DriverSeam]")
{
    auto source = CountingFaultSource {};
    Driver::Odbc::SetFaultSource(&source);
    auto const restore = detail::Finally([] { Driver::Odbc::SetFaultSource(nullptr); });
    CHECK_NOTHROW(Driver::Odbc::RequireSuccess(Driver::Odbc::Statement {}, SqlResult::Success));
    CHECK(source.calls == 0);
}

TEST_CASE_METHOD(SqlTestFixture,
                 "RequireSuccess: a statement with a handle consults the fault source once on success",
                 "[DriverSeam]")
{
    auto stmt = SqlStatement {};
    UNSUPPORTED_DRIVER(stmt, SqlDriverId::Sqlite3); // the ODBC driver's fault seam on an ODBC handle
    auto source = CountingFaultSource {};
    Driver::Odbc::SetFaultSource(&source);
    auto const restore = detail::Finally([] { Driver::Odbc::SetFaultSource(nullptr); });
    CHECK_NOTHROW(
        Driver::Odbc::RequireSuccess(Driver::Odbc::Statement { Driver::Odbc::NativeHandle(stmt) }, SqlResult::Success));
    CHECK(source.calls == 1);
}

TEST_CASE("ToResult: maps ODBC return codes onto SqlResult", "[DriverSeam]")
{
    STATIC_CHECK(Driver::Odbc::ToResult(SQL_SUCCESS) == SqlResult::Success);
    STATIC_CHECK(Driver::Odbc::ToResult(SQL_NO_DATA) == SqlResult::NoData);
    STATIC_CHECK(Driver::Odbc::ToResult(SQL_ERROR) == SqlResult::Error);
}
#endif

// {{{ Binder capability concepts: their truth values select code paths, so they are pinned here.
namespace
{
struct NotBindable
{
};
} // namespace

static_assert(SqlInputParameterBinder<int>);
static_assert(SqlInputParameterBinder<SqlAnsiString<8>>);
static_assert(SqlInputParameterBinder<std::optional<int>>);
static_assert(SqlInputParameterBinder<std::string>);
static_assert(SqlInputParameterBinder<std::string_view>);
static_assert(!SqlInputParameterBinder<NotBindable>);

static_assert(SqlOutputColumnBinder<int>);
static_assert(SqlOutputColumnBinder<SqlAnsiString<8>>);
static_assert(SqlOutputColumnBinder<std::optional<int>>);
static_assert(SqlOutputColumnBinder<std::string>);
static_assert(!SqlOutputColumnBinder<std::string_view>);
static_assert(!SqlOutputColumnBinder<NotBindable>);

static_assert(SqlGetColumnNativeType<int>);
static_assert(SqlGetColumnNativeType<SqlAnsiString<8>>);
static_assert(SqlGetColumnNativeType<std::optional<int>>);
static_assert(SqlGetColumnNativeType<std::string>);
static_assert(!SqlGetColumnNativeType<std::string_view>);
static_assert(!SqlGetColumnNativeType<NotBindable>);

static_assert(SqlInputParameterBatchBinder<std::vector<int>>);
static_assert(SqlInputParameterBatchBinder<std::vector<SqlAnsiString<8>>>);
static_assert(SqlInputParameterBatchBinder<std::vector<std::optional<int>>>);
static_assert(SqlInputParameterBatchBinder<std::vector<std::string>>);
static_assert(!SqlInputParameterBatchBinder<std::vector<NotBindable>>);

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
static_assert(!detail::SqlHasOptionalRowWiseBatchBinder<int, Driver::Odbc::Statement>);
static_assert(detail::SqlHasOptionalRowWiseBatchBinder<SqlAnsiString<8>, Driver::Odbc::Statement>);
static_assert(!detail::SqlHasOptionalRowWiseBatchBinder<std::string, Driver::Odbc::Statement>);
#endif
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
// The row-wise array bind is the ODBC driver's: no binder offers it for the native statement.
static_assert(!detail::SqlHasOptionalRowWiseBatchBinder<SqlAnsiString<8>, Driver::Sqlite3::Statement>);
#endif

namespace
{
/// Whether the declared digits of a SqlDynamicNumeric column can be asked of @p Statement (what
/// SqlStatement::DeclaredDynamicNumericDigits asks for every enabled driver).
template <typename Statement>
constexpr bool AsksDynamicNumericColumnDigits =
    requires { SqlDataBinder<SqlDynamicNumeric>::ColumnDigits(std::declval<Statement const&>(), SqlColumnIndex { 1 }); };
} // namespace

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
static_assert(AsksDynamicNumericColumnDigits<Driver::Odbc::Statement>);
#endif
#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
static_assert(!AsksDynamicNumericColumnDigits<Driver::Sqlite3::Statement>);
#endif

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
namespace
{
/// Whether the arithmetic binder of @p Binder binds as C type @p cType and declares SQL type @p sqlType.
template <typename Binder>
constexpr bool BindsAs(SQLSMALLINT cType, SQLINTEGER sqlType) noexcept
{
    return Binder::TheCType == cType && Binder::TheSqlType == sqlType;
}

/// Whether the 64-bit integral type @p T binds as C type @p cType and SQL_BIGINT; @c true for a @p T of another
/// width, for the types that are 64 bits wide on some platforms only (long, unsigned long).
template <typename T>
consteval bool WideBindsAs(SQLSMALLINT cType) noexcept
{
    if constexpr (sizeof(T) != sizeof(std::int64_t))
        return true;
    else
        return BindsAs<SqlSimpleDataBinder<T, SqlColumnTypeDefinitions::Bigint {}>>(cType, SQL_BIGINT);
}
} // namespace

// The ODBC types of the arithmetic binders, as the specializations passed them as template arguments before the
// binders read them from detail::OdbcArithmeticTypes. A 64-bit type binds through SqlSimpleDataBinder<T, Bigint>,
// as Int64DataBinderHelper's jump tables do.
static_assert(BindsAs<SqlDataBinder<std::int8_t>>(SQL_C_STINYINT, SQL_SMALLINT));
static_assert(SqlDataBinder<std::int8_t>::WideCType == SQL_C_SBIGINT);
static_assert(BindsAs<SqlDataBinder<std::uint8_t>>(SQL_C_UTINYINT, SQL_TINYINT));
static_assert(BindsAs<SqlDataBinder<std::int16_t>>(SQL_C_SSHORT, SQL_SMALLINT));
static_assert(BindsAs<SqlDataBinder<std::uint16_t>>(SQL_C_USHORT, SQL_INTEGER));
static_assert(BindsAs<SqlDataBinder<std::int32_t>>(SQL_C_SLONG, SQL_INTEGER));
static_assert(BindsAs<SqlDataBinder<std::uint32_t>>(SQL_C_ULONG, SQL_BIGINT));
static_assert(SqlDataBinder<std::uint32_t>::WideCType == SQL_C_SBIGINT);
static_assert(BindsAs<SqlDataBinder<float>>(SQL_C_FLOAT, SQL_REAL));
static_assert(BindsAs<SqlDataBinder<double>>(SQL_C_DOUBLE, SQL_DOUBLE));
static_assert(WideBindsAs<std::int64_t>(SQL_C_SBIGINT));
static_assert(WideBindsAs<std::uint64_t>(SQL_C_UBIGINT));
static_assert(WideBindsAs<long long>(SQL_C_SBIGINT));
static_assert(WideBindsAs<unsigned long long>(SQL_C_UBIGINT));
static_assert(WideBindsAs<long>(SQL_C_SBIGINT));
static_assert(WideBindsAs<unsigned long>(SQL_C_UBIGINT));
static_assert(WideBindsAs<std::size_t>(SQL_C_UBIGINT));
#endif

static_assert(!SqlHasRowWiseBatchBinder<int>);
static_assert(!SqlHasRowWiseBatchBinder<std::string>);
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
static_assert(SqlHasRowWiseBatchBinder<SqlAnsiString<8>>);
static_assert(SqlHasRowWiseBatchBinder<std::optional<int>>);
static_assert(SqlHasRowWiseBatchBinder<std::optional<SqlAnsiString<8>>>);
// Satisfied at declaration level only: the optional binder declares the entry point for every inner type.
static_assert(SqlHasRowWiseBatchBinder<std::optional<std::string>>);
#else
// Without ODBC no binder has a row-wise batch entry point: there are no parameter arrays.
static_assert(!SqlHasRowWiseBatchBinder<SqlAnsiString<8>>);
static_assert(!SqlHasRowWiseBatchBinder<std::optional<int>>);
#endif
static_assert(SqlInputParameterBinder<Field<int>>);
static_assert(SqlOutputColumnBinder<Field<std::optional<int>>>);
static_assert(SqlGetColumnNativeType<Field<SqlAnsiString<8>>>);
static_assert(SqlInputParameterBinder<SqlVariant>);
static_assert(SqlGetColumnNativeType<SqlVariant>);
// DataMapper binds a BelongsTo member as a column (Insert/Update via SqlInputParameterBinder, the
// reflection-path BindOutputColumn via SqlOutputColumnBinder) and must skip relation members like HasMany.
static_assert(SqlInputParameterBinder<decltype(Email::user)>);
static_assert(SqlOutputColumnBinder<decltype(Email::user)>);
static_assert(SqlInputParameterBinder<decltype(NullableForeignKeyUser::user)>);
static_assert(SqlOutputColumnBinder<decltype(NullableForeignKeyUser::user)>);
static_assert(!SqlInputParameterBinder<decltype(User::emails)>);
static_assert(!SqlOutputColumnBinder<decltype(User::emails)>);
// }}}

namespace
{
/// A user type whose binder only composes a built-in binder: it names no driver.
struct Celsius
{
    double value {};
};
} // namespace

template <>
struct Lightweight::SqlDataBinder<Celsius>
{
    static constexpr auto ColumnType = SqlDataBinder<double>::ColumnType;

    static SqlResult InputParameter(auto& stmt, SqlColumnIndex column, Celsius const& v, SqlDataBinderCallback& cb) noexcept
    {
        return SqlDataBinder<double>::InputParameter(stmt, column, v.value, cb);
    }

    static SqlResult OutputColumn(
        auto& stmt, SqlColumnIndex column, Celsius* r, SqlIndicator* ind, SqlDataBinderCallback& cb) noexcept
    {
        return SqlDataBinder<double>::OutputColumn(stmt, column, &r->value, ind, cb);
    }

    static SqlResult GetColumn(
        auto& stmt, SqlColumnIndex column, Celsius* r, SqlIndicator* ind, SqlDataBinderCallback const& cb) noexcept
    {
        return SqlDataBinder<double>::GetColumn(stmt, column, &r->value, ind, cb);
    }

    static std::string Inspect(Celsius const& v)
    {
        return std::format("{}", v.value);
    }
};

TEST_CASE_METHOD(SqlTestFixture, "A custom binder that composes built-in binders needs no driver code", "[DriverSeam]")
{
    static_assert(std::holds_alternative<SqlColumnTypeDefinitions::Real>(SqlDataBinder<Celsius>::ColumnType));

    auto stmt = SqlStatement {};
    (void) stmt.ExecuteDirect("CREATE TABLE Temps (t DOUBLE PRECISION)");
    stmt.Prepare("INSERT INTO Temps (t) VALUES (?)");
    auto const in = Celsius { 21.5 };
    (void) stmt.Execute(in);

    // Bound output column (OutputColumn).
    {
        auto out = Celsius {};
        stmt.Prepare("SELECT t FROM Temps");
        auto cursor = stmt.Execute();
        cursor.BindOutputColumns(&out);
        REQUIRE(cursor.FetchRow());
        CHECK(out.value == 21.5);
    }

    // Direct read (GetColumn), with block prefetch left on: ExecuteDirectScalar knows the type before the first
    // fetch and keeps the result set on the per-row path, so the custom binder runs.
    CHECK(stmt.ExecuteDirectScalar<Celsius>("SELECT t FROM Temps").value_or(Celsius {}).value == 21.5);
}

#if defined(LIGHTWEIGHT_DRIVER_ODBC) && defined(LIGHTWEIGHT_DRIVER_SQLITE3)
namespace
{

/// @return The SQLSTATE of the SqlException @p action throws; empty when it throws none.
template <typename Action>
std::string SqlStateThrownBy(Action const& action)
{
    try
    {
        action();
    }
    catch (SqlException const& error)
    {
        return error.info().sqlState;
    }
    return {};
}

} // namespace

// In a build with both drivers, SqlVariant is an output column binder (the native driver binds it), so a SqlVariant
// can be bound on an ODBC statement, which has no SqlVariant output column of its own: the block prefetch serves a
// result set whose columns it can reconstruct, and anything else fails with IM001, never leaving the variant unwritten.
TEST_CASE_METHOD(SqlTestFixture, "Dual build: a SqlVariant bound as an output column on ODBC", "[DriverSeam]")
{
    auto stmt = SqlStatement {};
    if (stmt.DriverId() != SqlDriverId::Odbc)
        SKIP("the ODBC driver's handling of a bound SqlVariant");
    stmt.MigrateDirect([](auto& migration) {
        migration.CreateTable("VariantBound")
            .Column("n", SqlColumnTypeDefinitions::Integer {})
            .Column("s", SqlColumnTypeDefinitions::Varchar { .size = 30 });
    });
    (void) stmt.ExecuteDirect(R"(INSERT INTO "VariantBound" ("n", "s") VALUES (42, 'text'))");
    auto const prefetches = stmt.Connection().SupportsNativeRowArrayFetch();

    SECTION("an integer column")
    {
        auto cursor = stmt.ExecuteDirect(R"(SELECT "n" FROM "VariantBound")");
        auto variant = SqlVariant { SqlNullValue };
        if (!prefetches)
        {
            CHECK(SqlStateThrownBy([&] { cursor.BindOutputColumns(&variant); }) == "IM001");
            return;
        }
        cursor.BindOutputColumns(&variant);
        REQUIRE(cursor.FetchRow());
        CHECK(variant.TryGetInt().value_or(0) == 42);
    }

    SECTION("a VARCHAR column")
    {
        auto cursor = stmt.ExecuteDirect(R"(SELECT "s" FROM "VariantBound")");
        auto variant = SqlVariant { SqlNullValue };
        CHECK(SqlStateThrownBy([&] {
                  cursor.BindOutputColumns(&variant);
                  (void) cursor.FetchRow();
              })
              == "IM001");
        CHECK(variant.IsNull());
    }

    SECTION("prefetch depth 1: the bind itself")
    {
        auto const previousDepth = stmt.Connection().DefaultPrefetchDepth();
        auto const restoreDepth = detail::Finally([&] { stmt.Connection().SetDefaultPrefetchDepth(previousDepth); });
        stmt.Connection().SetDefaultPrefetchDepth(1);
        auto cursor = stmt.ExecuteDirect(R"(SELECT "n" FROM "VariantBound")");
        auto variant = SqlVariant { SqlNullValue };
        CHECK(SqlStateThrownBy([&] { cursor.BindOutputColumns(&variant); }) == "IM001");
        CHECK(variant.IsNull());
    }
}
#endif

#if defined(LIGHTWEIGHT_DRIVER_SQLITE3)
// A binder that composes built-in binders needs no driver code, also for the second driver.
TEST_CASE("A composing custom binder works on a native connection", "[DriverSeam][Sqlite3Driver]")
{
    auto connection = SqlConnection { SqliteConnectInfo { .database = ":memory:" } };
    auto stmt = SqlStatement { connection };
    (void) stmt.ExecuteDirect("CREATE TABLE t(c REAL)");
    stmt.Prepare("INSERT INTO t VALUES (?)");
    (void) stmt.Execute(Celsius { 21.5 }); // forwards to SqlDataBinder<double>, whose SQLite overload is the driver's
    CHECK(stmt.ExecuteDirectScalar<Celsius>("SELECT c FROM t").value_or(Celsius {}).value == 21.5);

    auto out = Celsius {};
    stmt.Prepare("SELECT c FROM t");
    auto cursor = stmt.Execute();
    cursor.BindOutputColumns(&out);
    REQUIRE(cursor.FetchRow());
    CHECK(out.value == 21.5);
}
#endif
