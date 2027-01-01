// SPDX-License-Identifier: Apache-2.0

#include "../../AsciiCase.hpp"
#include "../../DataBinder/UnicodeConverter.hpp"
#include "../../SqlLogger.hpp"
#include "../../TracyProfiler.hpp"
#include "Connection.hpp"
#include "Diagnostics.hpp"
#include "SqlOdbcWide.hpp"
#include "Statement.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <initializer_list>
#include <map>
#include <mutex>
#include <optional>
#include <ranges>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#if defined(_WIN32) || defined(_WIN64)
    // <odbcinst.h> needs the Windows types that SqlOdbcPrelude.hpp leaves out.
    #include <Windows.h>
    #include <odbcinst.h>
#endif

namespace Lightweight::Driver::Odbc
{

using namespace std::string_view_literals;

namespace
{

    /// Serializes ODBC connection establishment, to prevent data races in the ODBC driver and OpenSSL
    /// during concurrent TLS handshakes (detected by ThreadSanitizer).
    std::mutex gConnectionMutex {};

    /// Reports a failed connect step to the installed logger, which is user code free to throw, without letting
    /// anything escape: the connect code that calls it reports its failure through its result.
    void ReportConnectError(SqlErrorInfo const& error) noexcept
    {
        try
        {
            SqlLogger::GetLogger().OnError(error);
        }
        catch (...)
        {
            // The failure still reaches the caller through Connect()'s result and LastError().
            std::fputs("SqlConnection: the logger failed while reporting a connect error.\n", stderr);
        }
    }

    /// Switches autocommit on right after the driver connected, through the fault seam, so that a test can fail a
    /// connect after the driver connected; the check reports this function as its location.
    /// @param connection The connection the driver connected.
    /// @return The verdict on the switch.
    detail::OdbcCallOutcome EnableAutoCommitAfterConnect(Connection const& connection)
    {
        auto const sqlResult =
            SQLSetConnectAttrW(connection.dbc, SQL_ATTR_AUTOCOMMIT, detail::OdbcIntAttr(SQL_AUTOCOMMIT_ON), SQL_IS_UINTEGER);
        return detail::CheckOdbcConnectionCall(sqlResult, connection.dbc, std::source_location::current());
    }

    /// Fails a connect after the driver connected (switching autocommit on failed): ends that session, which was
    /// never reported opened, so that the failed Connect() leaves no session behind.
    /// @param connection The connection the driver connected.
    /// @param error Why the connect fails.
    /// @return @p error.
    std::unexpected<SqlErrorInfo> AbandonDriverSession(Connection const& connection, SqlErrorInfo error) noexcept
    {
        // As Close() does with a refused disconnect: reported, and the connection is left as not connected.
        if (!SQL_SUCCEEDED(SQLDisconnect(connection.dbc)))
            ReportConnectError(LastError(connection));
        return std::unexpected(std::move(error));
    }

    /// @brief Reads a string-typed `SQLGetInfoW` value into a UTF-8 `std::string`. The
    /// W variant returns the buffer length in **bytes** (not characters) per the ODBC
    /// spec — divide by `sizeof(SQLWCHAR)` to recover the character count.
    std::string GetInfoStringW(SQLHDBC hDbc, SQLUSMALLINT infoType)
    {
        std::array<SQLWCHAR, 256> buffer {};
        SQLSMALLINT byteLen {};
        auto const sqlResult = SQLGetInfoW(hDbc, infoType, buffer.data(), sizeof(buffer), &byteLen);
        if (!SQL_SUCCEEDED(sqlResult) || byteLen <= 0)
            return {};
        auto const charCount = std::min(static_cast<size_t>(byteLen) / sizeof(SQLWCHAR), buffer.size() - 1);
        auto const utf8 = ToUtf8(std::u16string_view { reinterpret_cast<char16_t const*>(buffer.data()), charCount });
        return std::string { reinterpret_cast<char const*>(utf8.data()), utf8.size() };
    }

    /// Tells whether the driver behind @p hDbc receives wide text unchanged; see AcceptsWideQueryText().
    bool DriverAcceptsWideQueryText([[maybe_unused]] SQLHDBC hDbc) noexcept
    {
#if defined(_WIN32)
        return true;
#else
        constexpr auto probeCharacter = SQLWCHAR { 0x4E2D };
        auto probe = std::array<SQLWCHAR, 10> { 'S', 'E', 'L', 'E', 'C', 'T', ' ', '\'', probeCharacter, '\'' };
        auto echoed = std::array<SQLWCHAR, 32> {};
        SQLINTEGER echoedLength {};
        auto const sqlResult = SQLNativeSqlW(hDbc,
                                             probe.data(),
                                             static_cast<SQLINTEGER>(probe.size()),
                                             echoed.data(),
                                             static_cast<SQLINTEGER>(echoed.size()),
                                             &echoedLength);
        // A driver that cannot echo the text keeps the wide entry points, as before the probe existed.
        if (!SQL_SUCCEEDED(sqlResult) || echoedLength <= 0)
            return true;
        auto const echoedCount = std::min(static_cast<std::size_t>(echoedLength), echoed.size());
        return std::ranges::contains(echoed | std::views::take(echoedCount), probeCharacter);
#endif
    }

    /// The ODBC entry point family a connect call hands its text to.
    enum class OdbcTextEntry : std::uint8_t
    {
        Wide,
        Ansi,
    };

    /// Set once the KnownDrivers() cache is destroyed. Constant-initialized and trivially destructible,
    /// so connections owned by other statics can still read it during static destruction.
    constinit std::atomic<bool> knownDriversDestroyed { false };

    /// Whether drivers an earlier connection of this process reached accept wide text, by DriverKey().
    struct KnownDriverTextEntries
    {
        std::mutex mutex;
        std::map<std::string, bool> acceptsWideText;

        KnownDriverTextEntries() = default;
        KnownDriverTextEntries(KnownDriverTextEntries const&) = delete;
        KnownDriverTextEntries(KnownDriverTextEntries&&) = delete;
        KnownDriverTextEntries& operator=(KnownDriverTextEntries const&) = delete;
        KnownDriverTextEntries& operator=(KnownDriverTextEntries&&) = delete;

        ~KnownDriverTextEntries()
        {
            knownDriversDestroyed.store(true, std::memory_order_relaxed);
        }
    };

    /// The process-wide cache, or nullptr once static destruction destroyed it.
    ///
    /// Destroyed like any static, so a plugin that links this library statically frees its copy's entries
    /// when it is unloaded. Connections owned by statics destroyed later only lose the cached decision.
    KnownDriverTextEntries* KnownDrivers() noexcept
    {
        if (knownDriversDestroyed.load(std::memory_order_relaxed))
            return nullptr;
        static auto instance = KnownDriverTextEntries {};
        return &instance;
    }

    /// True where the driver manager hands wide text to an ANSI-only driver narrowed one code unit to one
    /// byte. The Windows one converts it to the ANSI code page the driver expects instead.
#if defined(_WIN32)
    constexpr auto DriverManagerNarrowsWideText = false;
#else
    constexpr auto DriverManagerNarrowsWideText = true;
#endif

    /// Names the driver a connect call reaches: its connection string's DRIVER, else its DSN.
    std::string DriverKey(SqlConnectionString const& connectionString)
    {
        auto const attributes = ParseConnectionString(connectionString);
        if (auto const driver = attributes.find("DRIVER"); driver != attributes.end())
            return "DRIVER=" + driver->second;
        if (auto const dataSource = attributes.find("DSN"); dataSource != attributes.end())
            return "DSN=" + dataSource->second;
        return {};
    }

    /// Names the driver a connect call to the data source @p dataSource reaches.
    std::string DriverKey(SqlConnectionDataSource const& dataSource)
    {
        return "DSN=" + dataSource.datasource;
    }

    /// Records what the connection to the driver DriverKey(@p connectedTo) names found, so a later connect
    /// decides before connecting. Best effort: a record that cannot be stored only costs a later connect
    /// its decision up front.
    template <typename ConnectedTo>
    void RememberDriverTextEntry(ConnectedTo const& connectedTo, bool acceptsWideText) noexcept
    {
        try
        {
            auto const driverKey = DriverKey(connectedTo);
            if (driverKey.empty())
                return; // Names no driver, so it cannot tell drivers apart either.
            auto* const known = KnownDrivers();
            if (known == nullptr)
                return;
            auto const lock = std::scoped_lock { known->mutex };
            known->acceptsWideText.insert_or_assign(driverKey, acceptsWideText);
        }
        catch (...) // NOLINT(bugprone-empty-catch)
        {
        }
    }

    /// What an earlier connection of this process found about the driver @p driverKey: whether it
    /// accepts wide text, or nothing when no connection reached it yet.
    [[nodiscard]] std::optional<bool> KnownDriverTextEntry(std::string const& driverKey)
    {
        auto* const known = driverKey.empty() ? nullptr : KnownDrivers();
        if (known == nullptr)
            return std::nullopt;
        auto const lock = std::scoped_lock { known->mutex };
        if (auto const entry = known->acceptsWideText.find(driverKey); entry != known->acceptsWideText.end())
            return entry->second;
        return std::nullopt;
    }

    /// Tells whether any of @p texts holds a byte outside ASCII.
    [[nodiscard]] bool HasNonAsciiText(std::initializer_list<std::string_view> texts) noexcept
    {
        return std::ranges::any_of(texts, [](std::string_view text) {
            return std::ranges::any_of(text, [](char c) { return static_cast<unsigned char>(c) >= 0x80; });
        });
    }

    /// Tells whether a connect that failed with @p sqlState may have failed on its narrowed text. A
    /// server that cannot be reached (class 08) or a timeout (HYT00, HYT01) is not fixed by a retry.
    [[nodiscard]] bool MayHaveFailedOnNarrowedText(std::string_view sqlState) noexcept
    {
        return !sqlState.starts_with("08") && sqlState != "HYT00" && sqlState != "HYT01";
    }

    /// Connects @p hDbc through @p connect, which takes the entry point family to use.
    ///
    /// - Text that is all ASCII reaches every driver intact, so it takes the wide entry point.
    /// - Non-ASCII text takes the entry point an earlier connection found the driver to accept.
    /// - For a driver no connection reached yet, nothing can be asked before connecting, so non-ASCII
    ///   text is connected wide first. If that succeeds and the driver turns out ANSI-only, it connects
    ///   again with the UTF-8 bytes. If it fails where the driver manager narrows wide text, the
    ///   narrowed text (a password, a database path) may be why, so unless the failure says the server
    ///   was not reached or timed out, it tries once with the UTF-8 bytes.
    template <typename Connect>
    SQLRETURN ConnectThroughDriverTextEntry(SQLHDBC hDbc,
                                            std::string const& driverKey,
                                            bool hasNonAsciiText,
                                            Connect const& connect)
    {
        if (!hasNonAsciiText)
            return connect(OdbcTextEntry::Wide);
        if (auto const acceptsWideText = KnownDriverTextEntry(driverKey))
            return connect(*acceptsWideText ? OdbcTextEntry::Wide : OdbcTextEntry::Ansi);

        auto const sqlReturn = connect(OdbcTextEntry::Wide);
        if (SQL_SUCCEEDED(sqlReturn))
        {
            if (DriverAcceptsWideQueryText(hDbc))
                return sqlReturn;
            SQLDisconnect(hDbc);
            return connect(OdbcTextEntry::Ansi);
        }
        if (!DriverManagerNarrowsWideText || !MayHaveFailedOnNarrowedText(Diagnose(Connection { .dbc = hDbc }).sqlState))
            return sqlReturn;
        return connect(OdbcTextEntry::Ansi);
    }

    // SQL_COPT_SS_ENCRYPT and its SQL_EN_* values are declared in the Microsoft-specific `msodbcsql.h`
    // (formerly `sqlncli.h`), which unixODBC does not ship and which we must not take a dependency on —
    // Lightweight builds against plain unixODBC on Linux/macOS. Mirror the values instead; they are part
    // of the driver's stable ABI.
    // https://learn.microsoft.com/en-us/sql/relational-databases/native-client-odbc-api/sqlsetconnectattr
    constexpr SQLINTEGER SqlCoptSsEncrypt = 1200 + 23; // SQL_COPT_SS_BASE + 23
    constexpr SQLULEN SqlEncryptOff = 0;               // SQL_EN_OFF
    constexpr SQLULEN SqlEncryptOn = 1;                // SQL_EN_ON

    /// Maps a SqlEncryptionMode onto the SQL_COPT_SS_ENCRYPT attribute value to set.
    ///
    /// @param mode The requested encryption mode.
    /// @return The attribute value, or `std::nullopt` for `DriverDefault` (the attribute is then not
    ///         touched at all, leaving the driver's own configuration in charge).
    constexpr std::optional<SQLULEN> ToOdbcEncryptValue(SqlEncryptionMode mode) noexcept
    {
        switch (mode)
        {
            case SqlEncryptionMode::DriverDefault:
                return std::nullopt;
            case SqlEncryptionMode::Disabled:
                return SqlEncryptOff;
            case SqlEncryptionMode::Enabled:
                return SqlEncryptOn;
        }
        // Unreachable: the switch above is exhaustive over the enumerators, and every arm returns.
        // It stays because a switch over a scoped enum without a default label still leaves the
        // function without a return statement as far as -Wreturn-type is concerned. The coverage
        // report flags this line for that reason, not because a test is missing.
        return std::nullopt;
    }

#if defined(_WIN32) || defined(_WIN64)
    /// Reads an option the way the SQLite ODBC driver does: true when it starts with Y, T or a non-zero digit.
    bool IsSqliteDriverOptionTrue(std::string_view value) noexcept
    {
        return !value.empty() && "YyTt123456789"sv.contains(value.front());
    }

    /// The value of @p key in the profile of the data source @p dataSourceName (user DSN, then system DSN),
    /// or none when the profile does not set it.
    std::optional<std::string> ReadDataSourceProfileValue(std::string_view dataSourceName, std::wstring_view key)
    {
        // A default no profile value can hold tells a missing key from an empty one.
        auto const missing = std::wstring { L"\x01" };
        auto const wideDataSourceName = ToStdWideString(
            std::u8string_view { reinterpret_cast<char8_t const*>(dataSourceName.data()), dataSourceName.size() });
        auto const wideKey = std::wstring { key };
        auto buffer = std::array<wchar_t, 64> {};
        auto const length = SQLGetPrivateProfileStringW(wideDataSourceName.c_str(),
                                                        wideKey.c_str(),
                                                        missing.c_str(),
                                                        buffer.data(),
                                                        static_cast<int>(buffer.size()),
                                                        L"ODBC.INI");
        auto const value = std::wstring_view { buffer.data(), static_cast<size_t>((std::max) (length, 0)) };
        if (value == missing)
            return std::nullopt;
        auto const utf8 = ToUtf8(value);
        return std::string { reinterpret_cast<char const*>(utf8.data()), utf8.size() };
    }
#endif

} // namespace

void Allocate(Connection& connection) noexcept
{
    if (connection.env)
        return; // Handles already allocated

    auto handles = Connection {};
    SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &handles.env);
    SQLSetEnvAttr(handles.env, SQL_ATTR_ODBC_VERSION, detail::OdbcIntAttr(SQL_OV_ODBC3), 0);
    SQLAllocHandle(SQL_HANDLE_DBC, handles.env, &handles.dbc);
    connection = handles;
}

std::expected<void, SqlErrorInfo> Close(Connection& connection, CloseDiagnostic diagnostic) noexcept
{
    ::Lightweight::detail::UnregisterAnsiOnlyHandle(connection.dbc);
    auto closed = std::expected<void, SqlErrorInfo> {};
    auto disconnected = SQLDisconnect(connection.dbc);
    if (!SQL_SUCCEEDED(disconnected))
    {
        // An open transaction makes the driver refuse (25000), and the handles could not be freed either: the
        // session would live on, with its locks, until the process ends.
        SQLEndTran(SQL_HANDLE_DBC, connection.dbc, SQL_ROLLBACK);
        disconnected = SQLDisconnect(connection.dbc);
    }
    if (!SQL_SUCCEEDED(disconnected) && diagnostic == CloseDiagnostic::Read)
        closed = std::unexpected(LastError(connection)); // read before the handle that holds it is freed
    SQLFreeHandle(SQL_HANDLE_DBC, connection.dbc);
    SQLFreeHandle(SQL_HANDLE_ENV, connection.env);
    connection = Connection {};
    return closed;
}

std::string DriverNameOf(Connection const& connection, SqlConnectionString const& connectionString)
{
    auto const attributes = ParseConnectionString(connectionString);
    if (auto const driver = attributes.find("DRIVER"); driver != attributes.end())
        return driver->second;
    auto const dataSource = attributes.find("DSN");
    if (dataSource == attributes.end() || connection.env == SQL_NULL_HENV)
        return {};
    auto const sameName = [&](std::string_view name) {
        return Lightweight::detail::EqualsIgnoreAsciiCase(name, dataSource->second);
    };
    auto name = std::array<SQLCHAR, SQL_MAX_DSN_LENGTH + 1> {};
    auto description = std::array<SQLCHAR, 256> {};
    auto direction = SQLUSMALLINT { SQL_FETCH_FIRST };
    while (true)
    {
        SQLSMALLINT nameLength = 0;
        SQLSMALLINT descriptionLength = 0;
        if (!SQL_SUCCEEDED(SQLDataSources(connection.env,
                                          direction,
                                          name.data(),
                                          static_cast<SQLSMALLINT>(name.size()),
                                          &nameLength,
                                          description.data(),
                                          static_cast<SQLSMALLINT>(description.size()),
                                          &descriptionLength)))
            return {};
        direction = SQL_FETCH_NEXT;
        if (sameName(std::string_view { reinterpret_cast<char const*>(name.data()) }))
            return std::string { reinterpret_cast<char const*>(description.data()) };
    }
}

SqlResult Disconnect(Connection& connection) noexcept
{
    if (!connection.dbc)
        return SqlResult::Success;
    auto const sqlResult = SQLDisconnect(connection.dbc);
    if (SQL_SUCCEEDED(sqlResult))
        ::Lightweight::detail::UnregisterAnsiOnlyHandle(connection.dbc);
    return ToResult(sqlResult);
}

bool ReadsBoundColumnsAgain(Connection const& connection) noexcept
{
    SQLUINTEGER getDataExtensions = 0;
    return SQL_SUCCEEDED(
               SQLGetInfo(connection.dbc, SQL_GETDATA_EXTENSIONS, &getDataExtensions, sizeof(getDataExtensions), nullptr))
           && (getDataExtensions & SQL_GD_BOUND) != 0;
}

::Lightweight::detail::NarrowTextBinding NarrowTextBinding(Connection const& /*connection*/,
                                                           SqlServerType serverType,
                                                           [[maybe_unused]] SqlConnectInfo const& connectInfo)
{
#if defined(_WIN32) || defined(_WIN64)
    if (serverType == SqlServerType::SQLITE)
    {
        constexpr auto optionName = L"OEMCP"sv;
        auto const driverConverts = [&] {
            if (auto const* dataSource = std::get_if<SqlConnectionDataSource>(&connectInfo))
                return ReadDataSourceProfileValue(dataSource->datasource, optionName)
                    .transform(IsSqliteDriverOptionTrue)
                    .value_or(true);
            auto const* connectionString = std::get_if<SqlConnectionString>(&connectInfo);
            if (!connectionString)
                return false;
            auto const options = ParseConnectionString(*connectionString);
            if (auto const option = options.find("OEMCP"); option != options.end())
                return IsSqliteDriverOptionTrue(option->second);
            if (auto const dataSource = options.find("DSN"); dataSource != options.end())
                return ReadDataSourceProfileValue(dataSource->second, optionName)
                    .transform(IsSqliteDriverOptionTrue)
                    .value_or(false);
            return false;
        }();
        if (driverConverts)
            return ::Lightweight::detail::NarrowTextBinding::WideFromProcessCodePage;
    }
#endif
    return ::Lightweight::detail::NarrowTextBindingOf(serverType);
}

StatementErrorEffect EffectOfStatementError(Connection const& /*connection*/,
                                            SqlServerType serverType,
                                            SqlConnectInfo const& connectInfo)
{
    if (serverType != SqlServerType::POSTGRESQL)
        return StatementErrorEffect::AskServer;

    auto protocol = std::string {};
    if (auto const* connectionString = std::get_if<SqlConnectionString>(&connectInfo))
    {
        auto const options = ParseConnectionString(*connectionString);
        // The driver knows the option under its short name as well.
        for (auto const* const name: { "PROTOCOL", "A1" })
            if (auto const option = options.find(name); option != options.end() && protocol.empty())
                protocol = option->second;
#if defined(_WIN32) || defined(_WIN64)
        if (auto const dataSource = options.find("DSN"); dataSource != options.end() && protocol.empty())
            protocol = ReadDataSourceProfileValue(dataSource->second, L"Protocol").value_or(std::string {});
#endif
    }
#if defined(_WIN32) || defined(_WIN64)
    else if (auto const* dataSource = std::get_if<SqlConnectionDataSource>(&connectInfo))
        protocol = ReadDataSourceProfileValue(dataSource->datasource, L"Protocol").value_or(std::string {});
#endif
    return protocol.ends_with("-1") ? StatementErrorEffect::RollsBackTransaction : StatementErrorEffect::AskServer;
}

bool IsAlive(Connection const& connection) noexcept
{
    SQLUINTEGER state {};
    SQLRETURN const sqlResult = SQLGetConnectAttrW(connection.dbc, SQL_ATTR_CONNECTION_DEAD, &state, 0, nullptr);
    return SQL_SUCCEEDED(sqlResult) && state == SQL_CD_FALSE;
}

SqlErrorInfo LastError(Connection const& connection)
{
    // The connection handle only: Diagnose(connection) would read the environment handle where the
    // connection handle is null.
    return Diagnose(Connection { .dbc = connection.dbc });
}

std::string ServerName(Connection const& connection)
{
    return GetInfoStringW(connection.dbc, SQL_DBMS_NAME);
}

std::string ServerVersion(Connection const& connection)
{
    return GetInfoStringW(connection.dbc, SQL_DBMS_VER);
}

std::string DriverName(Connection const& connection)
{
    return GetInfoStringW(connection.dbc, SQL_DRIVER_NAME);
}

std::string DatabaseName(Connection const& connection)
{
    return GetInfoStringW(connection.dbc, SQL_DATABASE_NAME);
}

std::string UserName(Connection const& connection)
{
    return GetInfoStringW(connection.dbc, SQL_USER_NAME);
}

bool AcceptsWideQueryText(Connection const& connection) noexcept
{
    return DriverAcceptsWideQueryText(connection.dbc);
}

bool TransactionActive(Connection const& connection) noexcept
{
    SQLUINTEGER state {};
    SQLRETURN const sqlResult = SQLGetConnectAttrW(connection.dbc, SQL_ATTR_AUTOCOMMIT, &state, 0, nullptr);
    return sqlResult == SQL_SUCCESS && state == SQL_AUTOCOMMIT_OFF;
}

bool TransactionsAllowed(Connection const& connection) noexcept
{
    SQLUSMALLINT txn {};
    SQLSMALLINT t {};
    SQLRETURN const rv = SQLGetInfoW(connection.dbc, (SQLUSMALLINT) SQL_TXN_CAPABLE, &txn, sizeof(txn), &t);
    return rv == SQL_SUCCESS && txn != SQL_TC_NONE;
}

SqlResult SetAutoCommit(Connection& connection, bool enabled) noexcept
{
    auto const value = enabled ? SQL_AUTOCOMMIT_ON : SQL_AUTOCOMMIT_OFF;
    return ToResult(SQLSetConnectAttr(connection.dbc, SQL_ATTR_AUTOCOMMIT, detail::OdbcIntAttr(value), SQL_IS_UINTEGER));
}

SqlResult RestoreAutoCommitAfterRollback(Connection& connection) noexcept
{
    // The wide entry point, as this call site has always used (SetAutoCommit() keeps SqlTransaction's ANSI one).
    return ToResult(
        SQLSetConnectAttrW(connection.dbc, SQL_ATTR_AUTOCOMMIT, detail::OdbcIntAttr(SQL_AUTOCOMMIT_ON), SQL_IS_UINTEGER));
}

SqlResult Commit(Connection& connection) noexcept
{
    return ToResult(SQLEndTran(SQL_HANDLE_DBC, connection.dbc, SQL_COMMIT));
}

SqlResult Rollback(Connection& connection) noexcept
{
    return ToResult(SQLEndTran(SQL_HANDLE_DBC, connection.dbc, SQL_ROLLBACK));
}

SqlResult SetIsolation(Connection& connection, SqlIsolationMode mode) noexcept
{
    auto const value = static_cast<SQLULEN>(mode);
    return ToResult(SQLSetConnectAttr(connection.dbc, SQL_ATTR_TXN_ISOLATION, detail::OdbcIntAttr(value), SQL_IS_UINTEGER));
}

std::optional<SqlIsolationMode> Isolation(Connection const& connection) noexcept
{
    SQLUINTEGER value = 0;
    if (!SQL_SUCCEEDED(SQLGetConnectAttr(connection.dbc, SQL_ATTR_TXN_ISOLATION, &value, SQL_IS_UINTEGER, nullptr)))
        return std::nullopt;
    switch (value)
    {
        case SQL_TXN_READ_UNCOMMITTED:
        case SQL_TXN_READ_COMMITTED:
        case SQL_TXN_REPEATABLE_READ:
        case SQL_TXN_SERIALIZABLE:
            return static_cast<SqlIsolationMode>(value);
        default:
            return std::nullopt;
    }
}

bool RollbackOpenTransaction(Connection& connection) noexcept
{
    return Succeeded(Rollback(connection)) && Succeeded(RestoreAutoCommitAfterRollback(connection));
}

std::expected<void, SqlErrorInfo> Connect(Connection& connection,
                                          SqlConnectionString const& connectionString,
                                          std::source_location location)
{
    // Prepare both forms of the connection string *before* the scoped lock. The wide one,
    // through `SQLDriverConnectW`, puts this DBC handle into Unicode-app mode for the rest of
    // its lifetime; without it psqlODBC on Windows drops into ANSI mode and runs every
    // SQL_C_CHAR / SQL_C_WCHAR payload through the system codepage. The UTF-8 one serves an
    // ANSI-only driver off Windows (see ConnectThroughDriverTextEntry). The try/catch keeps
    // std::bad_alloc from these allocations and SanitizePwd's a reported failure.
    ::Lightweight::detail::OdbcWideArg wConnectionString { std::string_view {} };
    ::Lightweight::detail::OdbcNarrowArg narrowConnectionString { std::string_view {} };
    auto driverKey = std::string {};
    try
    {
        // A zone of its own, since the zone text can only be attached to a zone opened in this scope.
        ZoneScopedN("Driver::Odbc::Connect(ConnectionString)");
        auto const sanitized = SqlConnectionString::SanitizePwd(connectionString.value);
        ZoneTextObject(sanitized);
        wConnectionString = ::Lightweight::detail::OdbcWideArg { connectionString.value };
        narrowConnectionString = ::Lightweight::detail::OdbcNarrowArg { connectionString.value };
        driverKey = DriverKey(connectionString);
    }
    catch (...)
    {
        return std::unexpected(SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "HY001", .message = "out of memory" });
    }

    SQLRETURN sqlResult {};
    {
        std::scoped_lock const lock(gConnectionMutex);
        sqlResult = ConnectThroughDriverTextEntry(
            connection.dbc, driverKey, HasNonAsciiText({ connectionString.value }), [&](OdbcTextEntry entry) {
                if (entry == OdbcTextEntry::Wide)
                    return SQLDriverConnectW(connection.dbc,
                                             (SQLHWND) nullptr,
                                             wConnectionString.data(),
                                             wConnectionString.length(),
                                             nullptr,
                                             0,
                                             nullptr,
                                             SQL_DRIVER_NOPROMPT);
                return SQLDriverConnect(connection.dbc,
                                        (SQLHWND) nullptr,
                                        narrowConnectionString.data(),
                                        narrowConnectionString.length(),
                                        nullptr,
                                        0,
                                        nullptr,
                                        SQL_DRIVER_NOPROMPT);
            });
    }
    // Through the fault seam rather than a bare SQL_SUCCEEDED, so a test can make an attempt fail
    // transiently and drive the retry loop in SqlConnection::Connect() without a server that drops
    // connections.
    if (auto const outcome = detail::CheckOdbcConnectionCall(sqlResult, connection.dbc, location); !outcome)
        return std::unexpected(outcome.EffectiveError([&connection] { return LastError(connection); }));

    if (auto const outcome = EnableAutoCommitAfterConnect(connection); !outcome)
        return AbandonDriverSession(connection, outcome.EffectiveError([&connection] { return LastError(connection); }));

    return {};
}

std::expected<void, SqlErrorInfo> Connect(Connection& connection,
                                          SqlConnectionDataSource const& dataSource,
                                          std::source_location location)
{
    // Prepare the three input strings once, *outside* the scoped lock: as UTF-16, so the
    // W-variant `SQLConnectW` call below marks this DBC handle as a Unicode application - which
    // flips psqlODBC out of its ANSI / cp1252 mode - and as UTF-8 for an ANSI-only driver off
    // Windows (see ConnectThroughDriverTextEntry). The try/catch keeps std::bad_alloc from these
    // allocations a reported failure.
    ::Lightweight::detail::OdbcWideArg wDataSource { std::string_view {} };
    ::Lightweight::detail::OdbcWideArg wUsername { std::string_view {} };
    ::Lightweight::detail::OdbcWideArg wPassword { std::string_view {} };
    ::Lightweight::detail::OdbcNarrowArg narrowDataSource { std::string_view {} };
    ::Lightweight::detail::OdbcNarrowArg narrowUsername { std::string_view {} };
    ::Lightweight::detail::OdbcNarrowArg narrowPassword { std::string_view {} };
    auto driverKey = std::string {};
    try
    {
        wDataSource = ::Lightweight::detail::OdbcWideArg { dataSource.datasource };
        wUsername = ::Lightweight::detail::OdbcWideArg { dataSource.username };
        wPassword = ::Lightweight::detail::OdbcWideArg { dataSource.password };
        narrowDataSource = ::Lightweight::detail::OdbcNarrowArg { dataSource.datasource };
        narrowUsername = ::Lightweight::detail::OdbcNarrowArg { dataSource.username };
        narrowPassword = ::Lightweight::detail::OdbcNarrowArg { dataSource.password };
        driverKey = DriverKey(dataSource);
    }
    catch (...)
    {
        return std::unexpected(SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "HY001", .message = "out of memory" });
    }

    SQLRETURN sqlReturn {};
    {
        std::scoped_lock const lock(gConnectionMutex);

        sqlReturn = SQLSetConnectAttrW(
            connection.dbc, SQL_LOGIN_TIMEOUT, detail::OdbcIntAttr(static_cast<SQLULEN>(dataSource.timeout.count())), 0);
        if (!SQL_SUCCEEDED(sqlReturn))
        {
            auto error = LastError(connection);
            ReportConnectError(error);
            return std::unexpected(std::move(error));
        }

        // SQL_COPT_SS_ENCRYPT is a pre-connect attribute, so it has to be set here rather than after
        // connecting — which also means the server type is not known yet and cannot be branched on.
        // Only an explicit opt-in touches the attribute, so non-SQL-Server drivers are unaffected by
        // default. When the caller *did* opt in and the driver rejects the attribute, the connection is
        // failed rather than established: silently downgrading a requested encrypted connection to
        // plaintext would be the wrong failure mode for a security setting.
        //
        // Caveat: the DBC handle is reused across Connect() calls (see Disconnect()), and ODBC
        // offers no way to restore a connection attribute to "driver default". So reconnecting the same
        // SqlConnection with SqlEncryptionMode::DriverDefault after an explicit opt-in keeps the
        // previously applied value. Use a fresh SqlConnection when the encryption request changes.
        if (auto const encryptValue = ToOdbcEncryptValue(dataSource.encryption))
        {
            sqlReturn =
                SQLSetConnectAttrW(connection.dbc, SqlCoptSsEncrypt, detail::OdbcIntAttr(*encryptValue), SQL_IS_UINTEGER);
            auto const encryptOutcome = detail::CheckOdbcConnectionCall(sqlReturn, connection.dbc, location);
            if (!encryptOutcome)
            {
                // No driver in the test matrix rejects SQL_COPT_SS_ENCRYPT at set time (both unixODBC
                // and the Windows driver manager defer driver-specific connection attributes until a
                // driver is loaded, and surface a refusal from SQLConnectW instead) - but going
                // through the seam above, rather than a bare SQL_SUCCEEDED(sqlReturn), lets a test
                // install a SqlFaultSource that forces this branch anyway (see #585). The reported
                // diagnostic comes from the outcome rather than the handle; see EffectiveError().
                auto error = encryptOutcome.EffectiveError([&connection] { return LastError(connection); });
                ReportConnectError(error);
                return std::unexpected(std::move(error));
            }
        }

        sqlReturn = ConnectThroughDriverTextEntry(
            connection.dbc,
            driverKey,
            HasNonAsciiText({ dataSource.datasource, dataSource.username, dataSource.password }),
            [&](OdbcTextEntry entry) {
                if (entry == OdbcTextEntry::Wide)
                    return SQLConnectW(connection.dbc,
                                       wDataSource.data(),
                                       wDataSource.length(),
                                       wUsername.data(),
                                       wUsername.length(),
                                       wPassword.data(),
                                       wPassword.length());
                return SQLConnect(connection.dbc,
                                  narrowDataSource.data(),
                                  narrowDataSource.length(),
                                  narrowUsername.data(),
                                  narrowUsername.length(),
                                  narrowPassword.data(),
                                  narrowPassword.length());
            });
    }
    // Through the fault seam rather than a bare SQL_SUCCEEDED, so a test can make an attempt fail
    // transiently and drive the retry loop in SqlConnection::Connect() without a server that drops
    // connections.
    if (auto const outcome = detail::CheckOdbcConnectionCall(sqlReturn, connection.dbc, location); !outcome)
    {
        auto error = outcome.EffectiveError([&connection] { return LastError(connection); });
        ReportConnectError(error);
        return std::unexpected(std::move(error));
    }

    if (auto const outcome = EnableAutoCommitAfterConnect(connection); !outcome)
    {
        auto error = outcome.EffectiveError([&connection] { return LastError(connection); });
        ReportConnectError(error);
        return AbandonDriverSession(connection, std::move(error));
    }

    return {};
}

void RegisterTextEntry(Connection const& connection, bool acceptsWideQueryText) noexcept
{
    if (acceptsWideQueryText)
        ::Lightweight::detail::UnregisterAnsiOnlyHandle(connection.dbc);
    else
        ::Lightweight::detail::RegisterAnsiOnlyHandle(connection.dbc, connection.dbc);
}

void RememberTextEntry(SqlConnectionString const& connectionString, bool acceptsWideQueryText) noexcept
{
    RememberDriverTextEntry(connectionString, acceptsWideQueryText);
}

void RememberTextEntry(SqlConnectionDataSource const& dataSource, bool acceptsWideQueryText) noexcept
{
    RememberDriverTextEntry(dataSource, acceptsWideQueryText);
}

} // namespace Lightweight::Driver::Odbc
