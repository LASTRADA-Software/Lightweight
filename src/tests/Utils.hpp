// SPDX-License-Identifier: Apache-2.0

#pragma once

#if defined(_WIN32) || defined(_WIN64)
    #include <cstdlib>

    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <Windows.h>
#endif

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include <Lightweight/Driver/Odbc/SqlOdbcWide.hpp>
#endif
#include <Lightweight/Lightweight.hpp>

#include <catch2/catch_session.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <ostream>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <yaml-cpp/yaml.h>

#if __has_include(<stacktrace>)
    #include <stacktrace>
#endif

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    #include <sql.h>
    #include <sqlext.h>
    #include <sqlspi.h>
    #include <sqltypes.h>
#endif

// NOTE: I've done this preprocessor stuff only to have a single test for UTF-16 (UCS-2) regardless of platform.
using WideChar = std::conditional_t<sizeof(wchar_t) == 2, wchar_t, char16_t>;
using WideString = std::basic_string<WideChar>;
using WideStringView = std::basic_string_view<WideChar>;

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    /// @brief marco to define a member to the structure, in case of C++26 reflection this
    /// will create reflection, in case of C++20 reflection this will create a member pointer
    #define Member(x) ^^x

#else
    /// @brief marco to define a member to the structure, in case of C++26 reflection this
    /// will create reflection, in case of C++20 reflection this will create a member pointer
    #define Member(x) &x
#endif

#if !defined(_WIN32)
    #define WTEXT(x) (u##x)
#else
    #define WTEXT(x) (L##x)
#endif

#define UNSUPPORTED_DATABASE(stmt, dbType)                                                           \
    if ((stmt).Connection().ServerType() == (dbType))                                                \
    {                                                                                                \
        WARN(std::format("TODO({}): This database is currently unsupported on this test.", dbType)); \
        return;                                                                                      \
    }

/// Skips the test (or the SECTION, or the generated value) when @p stmt runs on driver @p driverId, so that it is
/// reported as skipped. For an intrinsic limit of that driver only (e.g. a test about ODBC connection strings or ODBC
/// handles); for something the driver cannot do yet, use @ref PENDING_ON_DRIVER.
#define UNSUPPORTED_DRIVER(stmt, driverId)                                            \
    if ((stmt).DriverId() == (driverId))                                              \
    {                                                                                 \
        SKIP(std::format("UNSUPPORTED({}): this test does not apply to this driver.", \
                         Lightweight::Driver::NameOf(driverId)));                     \
        return;                                                                       \
    }

/// Skips the test when @p stmt runs on driver @p driverId, which does not support it yet; @p reason names the
/// task or phase that brings it.
#define PENDING_ON_DRIVER(stmt, driverId, reason)                                            \
    if ((stmt).DriverId() == (driverId))                                                     \
    {                                                                                        \
        SKIP(std::format("PENDING({}): {}", Lightweight::Driver::NameOf(driverId), reason)); \
    }

/// Skips the test, so that it is reported as skipped, when the default connection is the native SQLite3 driver:
/// SqlBackup, the dbtool backup commands and profiles connect through ODBC only, by design (driver-seam design,
/// Non-goals). Probes the default connect info (std::holds_alternative<SqliteConnectInfo>); opens no connection.
#define REQUIRES_ODBC_DRIVER()                                                                                        \
    if (std::holds_alternative<::Lightweight::SqliteConnectInfo>(::Lightweight::SqlConnection::DefaultConnectInfo())) \
    {                                                                                                                 \
        SKIP("UNSUPPORTED(SQLite3): SqlBackup, dbtool and profiles connect through ODBC only.");                      \
        return;                                                                                                       \
    }

template <>
struct std::formatter<std::u8string>: std::formatter<std::string>
{
    auto format(std::u8string const& value, std::format_context& ctx) const -> std::format_context::iterator
    {
        return std::formatter<std::string>::format(
            std::format("{}", (char const*) value.c_str()), // NOLINT(readability-redundant-string-cstr)
            ctx);
    }
};

namespace std
{

// Add support for std::basic_string<WideChar> and std::basic_string_view<WideChar> to std::ostream,
// so that we can get them pretty-printed in REQUIRE() and CHECK() macros.

template <typename WideStringT>
    requires(Lightweight::detail::OneOf<WideStringT,
                                        std::wstring,
                                        std::wstring_view,
                                        std::u16string,
                                        std::u16string_view,
                                        std::u32string,
                                        std::u32string_view>)
ostream& operator<<(ostream& os, WideStringT const& str)
{
    auto constexpr BitsPerChar = sizeof(typename WideStringT::value_type) * 8;
    auto const u8String = Lightweight::ToUtf8(str);
    return os << "UTF-" << BitsPerChar << '{' << "length: " << str.size() << ", characters: " << '"'
              << string_view((char const*) u8String.data(), u8String.size()) << '"' << '}';
}

inline ostream& operator<<(ostream& os, Lightweight::SqlGuid const& guid)
{
    return os << format("SqlGuid({})", guid);
}

inline ostream& operator<<(ostream& os, Lightweight::SqlDynamicNumeric const& value)
{
    return os << format("SqlDynamicNumeric({}, precision {}, scale {})", value.ToString(), value.precision, value.scale);
}

/// Unwraps an optional that a preceding REQUIRE has already established to be engaged.
///
/// Static analysis does not see through Catch2's REQUIRE, so the check is repeated here and reported as a
/// test failure (via the exception) should it ever be violated.
///
/// @param value The optional to unwrap.
/// @return The contained value.
template <typename T>
[[nodiscard]] T const& UnwrapOptional(std::optional<T> const& value)
{
    if (!value.has_value())
        throw std::logic_error("UnwrapOptional: the optional holds no value");
    return *value;
}

inline std::string EscapedBinaryText(std::string_view binary)
{
    std::string hexEncodedString;
    for (auto const& b: binary)
    {
        if (std::isprint(b))
            hexEncodedString += static_cast<char>(b);
        else
            hexEncodedString += std::format("\\x{:02x}", static_cast<unsigned char>(b));
    }
    return hexEncodedString;
}

template <size_t N>
inline ostream& operator<<(ostream& os, Lightweight::SqlDynamicBinary<N> const& binary)
{
    auto const hexEncodedString = EscapedBinaryText(std::string_view((char const*) binary.data(), binary.size()));
    return os << std::format("SqlDynamicBinary<{}>(length: {}, characters: {})", N, binary.size(), hexEncodedString);
}

} // namespace std

namespace std
{
template <std::size_t Precision, std::size_t Scale>
std::ostream& operator<<(std::ostream& os, Lightweight::SqlNumeric<Precision, Scale> const& value)
{
    // The unscaled value is a 128-bit integer, which std::format handles for neither the native
    // __int128_t nor the software stand-in — render it through the carrier's own formatter.
    return os << std::format("SqlNumeric<{}, {}>({}, {}, {}, {})",
                             Precision,
                             Scale,
                             value.sqlValue.sign,
                             value.sqlValue.precision,
                             value.sqlValue.scale,
                             Lightweight::detail::Int128ToString(value.ToUnscaledValue()));
}
} // namespace std

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
// Refer to an in-memory SQLite database (and assuming the sqliteodbc driver is installed)
// See:
// - https://www.sqlite.org/inmemorydb.html
// - http://www.ch-werner.de/sqliteodbc/
// - https://github.com/softace/sqliteodbc
//

// clang-format off
auto inline const DefaultTestConnectionString = Lightweight::SqlConnectionString {
    // clang-format on
    .value = std::format("DRIVER={};Database={}",
    #if defined(_WIN32) || defined(_WIN64)
                         "SQLite3 ODBC Driver",
    #else
                         "SQLite3",
    #endif
                         "test.db"),
};
#else
/// The database a build without ODBC tests by default: a file opened by the native SQLite3 driver (driver-seam
/// design, phase 4).
inline Lightweight::SqliteConnectInfo const DefaultTestConnectInfo { .database = "test-native.db" };
#endif

class TestSuiteSqlLogger: public Lightweight::SqlLogger::Null
{
  private:
    mutable std::mutex m_mutex;
    std::string m_lastPreparedQuery;

    /// Thread running the current test case. Catch2's message macros are not thread-safe, so only this
    /// thread may forward to them; all other threads fall back to a serialized write to stderr.
    static inline std::atomic<std::thread::id> m_testThread {};

    /// Returns true if the calling thread is the one running the current test case.
    [[nodiscard]] static bool IsTestThread() noexcept
    {
        return m_testThread.load() == std::this_thread::get_id();
    }

    /// Writes a message to stderr, serialized across threads.
    /// @param message The message to write.
    static void WriteToStderr(std::string_view message);

    void WriteRawInfo(std::string_view message);
    static void WriteRawWarning(std::string_view message);

    template <typename... Args>
    void WriteInfo(std::format_string<Args...> const& fmt, Args&&... args)
    {
        auto message = std::format(fmt, std::forward<Args>(args)...);
        message = std::format("[{}] {}", "Lightweight", message);
        WriteRawInfo(message);
    }

    template <typename... Args>
    void WriteWarning(std::format_string<Args...> const& fmt, Args&&... args)
    {
        WriteRawWarning(std::format(fmt, std::forward<Args>(args)...));
    }

  public:
    /// Marks the calling thread as the one that may forward log messages to Catch2.
    static void BindToCurrentThread() noexcept
    {
        m_testThread.store(std::this_thread::get_id());
    }

    static TestSuiteSqlLogger& GetLogger() noexcept
    {
        static TestSuiteSqlLogger theLogger;
        return theLogger;
    }

    void OnError(Lightweight::SqlError error, std::source_location sourceLocation) override
    {
        WriteWarning("SQL Error: {}", error);
        WriteDetails(sourceLocation);
    }

    void OnError(Lightweight::SqlErrorInfo const& errorInfo, std::source_location sourceLocation) override
    {
        WriteWarning("SQL Error: {}", errorInfo);
        WriteDetails(sourceLocation);
    }

    void OnStatementError(Lightweight::SqlErrorInfo const& errorInfo,
                          std::string_view query,
                          std::source_location sourceLocation) override
    {
        WriteWarning("SQL Error: {}", errorInfo);
        WriteDetails(sourceLocation, query);
    }

    void OnWarning(std::string_view const& message) override
    {
        WriteWarning("{}", message);
        WriteDetails(std::source_location::current());
    }

    void OnExecuteDirect(std::string_view const& query) override
    {
        WriteInfo("ExecuteDirect: {}", query);
    }

    void OnPrepare(std::string_view const& query) override
    {
        std::scoped_lock lock(m_mutex);
        m_lastPreparedQuery = query;
    }

    void OnExecute(std::string_view const& query) override
    {
        WriteInfo("Execute: {}", query);
    }

    void OnExecuteBatch() override
    {
        std::scoped_lock lock(m_mutex);
        WriteInfo("ExecuteBatch: {}", m_lastPreparedQuery);
    }

    void OnFetchRow() override
    {
        WriteInfo("Fetched row");
    }

    void OnFetchEnd() override
    {
        // WriteInfo("Fetch end");
    }

  private:
    void WriteDetails(std::source_location sourceLocation, std::string_view failedQuery = {})
    {
        std::scoped_lock lock(m_mutex);
        WriteInfo("  Source: {}:{}", sourceLocation.file_name(), sourceLocation.line());
        if (!failedQuery.empty())
            WriteInfo("  Query: {}", failedQuery);
        else if (!m_lastPreparedQuery.empty())
            WriteInfo("  Last logged query (not necessarily the failed one): {}", m_lastPreparedQuery);
        WriteInfo("  Stack trace:");

#if __has_include(<stacktrace>)
        auto stackTrace = std::stacktrace::current(1, 25);
        for (auto const& entry: stackTrace)
            WriteInfo("    {}", entry);
#endif
    }
};

/// Installs a logger for the lifetime of the scope and puts the previous one back when the scope ends, also when an
/// assertion fails, so that no later test logs to a logger that no longer exists. Declare it after the logger.
class ScopedSqlLogger
{
  public:
    /// @param replacement The logger to install; it must outlive this object.
    explicit ScopedSqlLogger(Lightweight::SqlLogger& replacement):
        m_previous { &Lightweight::SqlLogger::GetLogger() }
    {
        Lightweight::SqlLogger::SetLogger(replacement);
    }

    ScopedSqlLogger(ScopedSqlLogger const&) = delete;
    ScopedSqlLogger(ScopedSqlLogger&&) = delete;
    ScopedSqlLogger& operator=(ScopedSqlLogger const&) = delete;
    ScopedSqlLogger& operator=(ScopedSqlLogger&&) = delete;

    ~ScopedSqlLogger()
    {
        Lightweight::SqlLogger::SetLogger(*m_previous);
    }

  private:
    Lightweight::SqlLogger* m_previous;
};

/// Discards everything logged for the lifetime of the scope, and puts the previous logger back when it ends: a
/// ScopedSqlLogger of a null logger that is the object itself, so that a test can derive from it to observe what is logged
/// (and still have nothing reach the log).
class ScopedSqlNullLogger: public Lightweight::SqlLogger::Null
{
  private:
    ScopedSqlLogger m_scope { *this };
};

/// Saves the process-wide default connect info (`SqlConnection::DefaultConnectInfo()`) when constructed and puts it
/// back when the scope ends, also when an assertion fails: for a test that changes the default (connect info or
/// connection string) and must not leave it changed for the tests after it.
class ScopedDefaultConnectInfo
{
  public:
    ScopedDefaultConnectInfo() = default;
    ScopedDefaultConnectInfo(ScopedDefaultConnectInfo const&) = delete;
    ScopedDefaultConnectInfo(ScopedDefaultConnectInfo&&) = delete;
    ScopedDefaultConnectInfo& operator=(ScopedDefaultConnectInfo const&) = delete;
    ScopedDefaultConnectInfo& operator=(ScopedDefaultConnectInfo&&) = delete;

    ~ScopedDefaultConnectInfo()
    {
        Restore();
    }

    /// Puts the saved default back now (it is put back again when the scope ends).
    void Restore() const
    {
        Lightweight::SqlConnection::SetDefaultConnectInfo(m_saved);
    }

  private:
    Lightweight::SqlConnectInfo m_saved { Lightweight::SqlConnection::DefaultConnectInfo() };
};

/// Removes a SQLite database file and its journal, WAL and shared-memory files (`-journal`, `-wal`, `-shm`) when
/// constructed and again when the scope ends, on every exit path. Declare it before the connections and pools that use
/// the file, so that they are closed before it is removed. Driver-neutral: it only removes files.
class ScopedDatabaseFile
{
  public:
    /// @param path The database file.
    explicit ScopedDatabaseFile(std::filesystem::path path):
        m_path { std::move(path) }
    {
        Remove();
    }

    ScopedDatabaseFile(ScopedDatabaseFile const&) = delete;
    ScopedDatabaseFile(ScopedDatabaseFile&&) = delete;
    ScopedDatabaseFile& operator=(ScopedDatabaseFile const&) = delete;
    ScopedDatabaseFile& operator=(ScopedDatabaseFile&&) = delete;

    ~ScopedDatabaseFile()
    {
        Remove();
    }

    /// @return The database file.
    [[nodiscard]] std::filesystem::path const& Path() const noexcept
    {
        return m_path;
    }

    /// Removes the file and its side files, ignoring those that do not exist.
    void Remove() const noexcept
    {
        for (auto const* suffix: { "", "-journal", "-wal", "-shm" })
        {
            auto ec = std::error_code {};
            std::filesystem::remove(std::filesystem::path { m_path } += suffix, ec);
        }
    }

  private:
    std::filesystem::path m_path;
};

/// Another connect info for the database @p info names: for a native connect info the same file with other settings,
/// otherwise the connection string it is (or flattens to) with a trailing ';'.
/// @param info The connect info to derive from.
/// @return A connect info that differs from @p info but opens the same database.
inline Lightweight::SqlConnectInfo AnotherConnectInfoForTheSameDatabase(Lightweight::SqlConnectInfo const& info)
{
    if (auto const* sqlite = std::get_if<Lightweight::SqliteConnectInfo>(&info))
    {
        auto other = *sqlite;
        other.settings = Lightweight::SqliteConnectionSettings { .busyTimeout = std::chrono::milliseconds { 1234 } };
        return other;
    }
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    if (auto const* odbc = std::get_if<Lightweight::SqlConnectionString>(&info))
        return Lightweight::SqlConnectionString { odbc->value + ";" };
    return Lightweight::SqlConnectionString { std::get<Lightweight::SqlConnectionDataSource>(info).ToConnectionString().value
                                              + ";" };
#else
    std::unreachable(); // without ODBC, a SqliteConnectInfo is the only connect info
#endif
}

/// Enables `Lightweight::SqlStatistics` collection for the lifetime of the scope, restoring whatever
/// state was in effect beforehand. Statistics collection is off by default and process-wide, so a
/// test that needs it enabled must not simply leave it on afterwards for whichever test runs next.
///
/// @note Does not `Reset()` on construction or destruction — call that explicitly if the test also
/// needs a clean counter baseline.
// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions)
class ScopedSqlStatisticsEnabled
{
  private:
    bool m_wasEnabled = Lightweight::SqlStatistics::IsEnabled();

  public:
    ScopedSqlStatisticsEnabled()
    {
        Lightweight::SqlStatistics::Enable();
    }

    ~ScopedSqlStatisticsEnabled()
    {
        if (!m_wasEnabled)
            Lightweight::SqlStatistics::Disable();
    }
};

template <typename Getter, typename Callable>
constexpr void FixedPointIterate(Getter const& getter, Callable const& callable)
{
    auto a = getter();
    for (;;)
    {
        callable(a);
        auto b = getter();
        if (a == b)
            break;
        a = std::move(b);
    }
}

/// The UTF-8 spelling of @p path, as SQLite and the SQLite ODBC driver take file names.
/// @param path The file path.
/// @return Its UTF-8 bytes (@c path.string() would be the ANSI code page on Windows).
inline std::string Utf8Path(std::filesystem::path const& path)
{
    auto const utf8 = path.u8string();
    return { utf8.begin(), utf8.end() };
}

/// A connect info whose connect fails before any session exists: with ODBC a connection string naming a driver no
/// driver manager has; without ODBC a native SQLite database file in a directory that does not exist (SQLite creates
/// a missing file, never a missing directory, so the attempt creates nothing).
/// @return The connect info.
inline Lightweight::SqlConnectInfo UnconnectableConnectInfo()
{
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    return Lightweight::SqlConnectionString { "DRIVER={Lightweight No Such Driver}" };
#else
    return Lightweight::SqliteConnectInfo {
        .database = Utf8Path(std::filesystem::temp_directory_path() / "lightweight-no-such-directory" / "unconnectable.db"),
    };
#endif
}

/// Whether the default connection reports SQLite text as wide: always on the native driver (one mapping on every
/// platform, Decision 1); through ODBC as the driver build does (wide on Windows, narrow with unixODBC).
/// Reads SqlConnection::DefaultConnectInfo() (a SqliteConnectInfo means native); opens no connection.
/// @return Whether SQLite text columns are reported as wide text (SQL_WCHAR / SQL_WVARCHAR and their C++ types).
[[nodiscard]] inline bool SqliteDriverReportsTextAsUnicode()
{
#if defined(_WIN32)
    constexpr auto odbcReportsTextAsUnicode = true;
#else
    constexpr auto odbcReportsTextAsUnicode = false;
#endif
    return odbcReportsTextAsUnicode
           || std::holds_alternative<Lightweight::SqliteConnectInfo>(Lightweight::SqlConnection::DefaultConnectInfo());
}

/// @param narrow The text (a C++ type name) where the default connection reports SQLite text as narrow.
/// @param wide The text where it reports it as wide.
/// @return @p wide where SqliteDriverReportsTextAsUnicode(), else @p narrow.
[[nodiscard]] inline std::string_view SqliteText(std::string_view narrow, std::string_view wide)
{
    return SqliteDriverReportsTextAsUnicode() ? wide : narrow;
}

/// Whether @p info is what a driver reports when no error is kept: a default-constructed SqlErrorInfo.
/// @param info The error a driver reported, e.g. @c SqlStatement::LastError().
/// @return @c true when it carries no native code, no SQLSTATE and no message.
inline bool IsNoError(Lightweight::SqlErrorInfo const& info)
{
    return info.nativeErrorCode == 0 && info.sqlState == Lightweight::SqlErrorInfo {}.sqlState && info.message.empty();
}

/// Whether the ODBC outcomes measured on the Windows build of the SQLite ODBC driver only apply to this build: the
/// outcomes of the driver's own conversions of text (to a number, a @c bool, a date), which another build may make
/// differently. Pinned exactly on Windows; elsewhere a different outcome is reported (WARN), not failed.
#if defined(_WIN32)
inline constexpr bool OdbcSqliteWindowsMeasurementsApply = true;
#else
inline constexpr bool OdbcSqliteWindowsMeasurementsApply = false;
#endif

/// Checks an ODBC outcome measured on the Windows build of the SQLite ODBC driver only (see
/// @ref OdbcSqliteWindowsMeasurementsApply): exactly on Windows, elsewhere reported when it differs.
/// @param what What was read, for the report.
/// @param actual What the read gave.
/// @param windows What the Windows build of the driver gives.
inline void CheckWindowsMeasuredOdbcOutcome(std::string_view what, std::string_view actual, std::string_view windows)
{
    if constexpr (OdbcSqliteWindowsMeasurementsApply)
    {
        INFO(what);
        CHECK(actual == windows);
    }
    else if (actual != windows)
        WARN(std::format("{}: this build of the SQLite ODBC driver gives {}, the Windows build {}", what, actual, windows));
}

// Searches upward from current working directory for .test-env.local.yml then .test-env.yml
// Stops at directory containing .git (project root boundary) or filesystem root
// Also checks scripts/tests/ at project root
inline std::optional<std::filesystem::path> FindTestEnvFile()
{
    auto currentDir = std::filesystem::current_path();
    std::filesystem::path projectRoot;

    // First pass: search for .test-env.local.yml (local overrides)
    auto searchDir = currentDir;
    while (true)
    {
        auto localEnvPath = searchDir / ".test-env.local.yml";
        if (std::filesystem::exists(localEnvPath))
            return localEnvPath;

        auto gitPath = searchDir / ".git";
        if (std::filesystem::exists(gitPath))
        {
            projectRoot = searchDir;
            break;
        }

        auto parentDir = searchDir.parent_path();
        if (parentDir == searchDir)
            break;
        searchDir = parentDir;
    }

    // Check scripts/tests/.test-env.local.yml at project root
    if (!projectRoot.empty())
    {
        auto scriptsLocalEnvPath = projectRoot / "scripts" / "tests" / ".test-env.local.yml";
        if (std::filesystem::exists(scriptsLocalEnvPath))
            return scriptsLocalEnvPath;
    }

    // Second pass: search for .test-env.yml (default config)
    searchDir = currentDir;
    while (true)
    {
        auto testEnvPath = searchDir / ".test-env.yml";
        if (std::filesystem::exists(testEnvPath))
            return testEnvPath;

        auto gitPath = searchDir / ".git";
        if (std::filesystem::exists(gitPath))
        {
            projectRoot = searchDir;
            break;
        }

        auto parentDir = searchDir.parent_path();
        if (parentDir == searchDir)
            return std::nullopt;
        searchDir = parentDir;
    }

    // Check scripts/tests/.test-env.yml at project root
    auto scriptsTestEnvPath = projectRoot / "scripts" / "tests" / ".test-env.yml";
    if (std::filesystem::exists(scriptsTestEnvPath))
        return scriptsTestEnvPath;

    return std::nullopt;
}

/// The retry sleeper of the tests: it never waits, it records the delays it is asked for, so a full retry loop finishes
/// at once and the backoff schedule is directly assertable. It can also run a callback on call number N, to change the
/// world between two attempts (release a lock the next attempt would meet, for instance).
class RecordingRetrySleeper final: public Lightweight::SqlRetrySleeper
{
  public:
    /// A sleeper that only records.
    RecordingRetrySleeper() noexcept = default;

    /// A sleeper that records and runs @p callback in place of waiting on call number @p callbackOnCall.
    /// @param callbackOnCall The call (counting from 1) that runs the callback.
    /// @param callback What to run on that call, with no argument.
    RecordingRetrySleeper(int callbackOnCall, std::function<void()> callback):
        m_callbackOnCall { callbackOnCall },
        m_callback { std::move(callback) }
    {
    }

    /// Records the call; on call number @c callbackOnCall runs the callback.
    /// @param duration The requested delay, recorded: a test never sleeps.
    void Sleep(std::chrono::milliseconds duration) override
    {
        m_slept.push_back(duration);
        if (m_callback && std::cmp_equal(m_slept.size(), m_callbackOnCall))
            m_callback();
    }

    /// @return How often Sleep was called.
    [[nodiscard]] int Calls() const noexcept
    {
        return static_cast<int>(m_slept.size());
    }

    /// @return The delays Sleep was asked for, in order.
    [[nodiscard]] std::vector<std::chrono::milliseconds> const& Slept() const noexcept
    {
        return m_slept;
    }

  private:
    int m_callbackOnCall = 0;
    std::function<void()> m_callback;
    std::vector<std::chrono::milliseconds> m_slept;
};

/// How much of an exception OutcomeOf puts into the text it returns.
enum class OutcomeDetail : std::uint8_t
{
    /// Only the SQLSTATE of an SqlException: "throws 08001"; "throws" for any other exception.
    StateOnly,
    /// The state as above, then the message the exception carries: "throws 08001: the message".
    WithMessage,
};

/// What @p action did, as a text a test can compare between drivers: the text it returns (an action that returns nothing
/// gives "ok"), or "throws <SQLSTATE>" for an SqlException and "throws" for any other exception, followed by ": <what()>"
/// when @p detail asks for the message.
/// @param action What to run: it returns nothing, or a text that is the outcome of a run that did not throw.
/// @param detail How much of a thrown exception to report.
/// @return The outcome as text.
template <typename F>
std::string OutcomeOf(F&& action, OutcomeDetail detail = OutcomeDetail::StateOnly)
{
    auto const thrown = [&](std::string state, std::exception const& e) {
        return detail == OutcomeDetail::WithMessage ? std::format("throws{}: {}", state, e.what())
                                                    : std::format("throws{}", state);
    };
    try
    {
        if constexpr (std::is_void_v<std::invoke_result_t<F>>)
        {
            std::forward<F>(action)();
            return "ok";
        }
        else
            return std::string { std::forward<F>(action)() };
    }
    catch (Lightweight::SqlException const& e)
    {
        return thrown(std::format(" {}", e.info().sqlState), e);
    }
    catch (std::exception const& e)
    {
        return thrown({}, e);
    }
}

// NOLINTNEXTLINE(cppcoreguidelines-special-member-functions)
class SqlTestFixture
{
  public:
    static inline std::string testDatabaseName = "LightweightTest";
    static inline bool odbcTrace = false;
    static inline std::atomic<bool> running = false;

    using MainProgramArgs = std::tuple<int, char**>;

    // NOLINTNEXTLINE(readability-function-cognitive-complexity)
    static std::variant<MainProgramArgs, int> Initialize(int argc, char** argv)
    {
        Lightweight::SqlLogger::SetLogger(TestSuiteSqlLogger::GetLogger());

        using namespace std::string_view_literals;
        std::optional<std::string> testEnvName;
        int i = 1;
        for (; i < argc; ++i)
        {
            if (argv[i] == "--trace-sql"sv)
                Lightweight::SqlLogger::SetLogger(Lightweight::SqlLogger::TraceLogger());
            else if (argv[i] == "--trace-odbc"sv)
            {
                odbcTrace = true;
                if (!Lightweight::Driver::IsEnabled(Lightweight::SqlDriverId::Odbc))
                    std::println("Note: --trace-odbc does nothing in a build without ODBC in LIGHTWEIGHT_DRIVERS");
            }
            else if (std::string_view(argv[i]).starts_with("--test-env="))
                testEnvName = std::string_view(argv[i]).substr(11);
            else if (argv[i] == "--help"sv || argv[i] == "-h"sv)
            {
                std::println("{} [--test-env=NAME] [--trace-sql] [--trace-odbc] [[--] [Catch2 flags ...]]", argv[0]);
                std::println("");
                std::println("Options:");
                std::println("  --test-env=NAME   Use connection string from .test-env.yml (e.g., pgsql, mssql, sqlite)");
                std::println("  --trace-sql       Enable SQL tracing");
                std::println("  --trace-odbc      Enable ODBC tracing");
                return { EXIT_SUCCESS };
            }
            else if (argv[i] == "--"sv)
            {
                ++i;
                break;
            }
            else
                break;
        }

        if (i < argc)
            argv[i - 1] = argv[0];

        // Connection string priority:
        // 1. --test-env=NAME (must find valid entry, error if not found)
        // 2. Environment variable ODBC_CONNECTION_STRING (an error in a build without ODBC)
        // 3. Default SQLite3: through the SQLite ODBC driver, or without ODBC natively (DefaultTestConnectInfo)

        if (testEnvName)
        {
            auto configPath = FindTestEnvFile();
            if (!configPath)
            {
                std::println(stderr,
                             "Error: .test-env.yml not found (searched from '{}' to project root)",
                             std::filesystem::current_path().string());
                return { EXIT_FAILURE };
            }

            if (!SelectTestEnvironment(*testEnvName, *configPath))
                return { EXIT_FAILURE };
        }
        else
        {
#if defined(_MSC_VER)
            char* envBuffer = nullptr;
            size_t envBufferLen = 0;
            _dupenv_s(&envBuffer, &envBufferLen, "ODBC_CONNECTION_STRING");
            if (auto const* s = envBuffer; s && *s)
#else
            if (auto const* s = std::getenv("ODBC_CONNECTION_STRING"); s && *s)
#endif

            {
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
                std::println("Using ODBC connection string: '{}'", Lightweight::SqlConnectionString::SanitizePwd(s));
                Lightweight::SqlConnection::SetDefaultConnectionString(Lightweight::SqlConnectionString { s });
#else
                std::println(stderr,
                             "Error: ODBC_CONNECTION_STRING is set; it needs a build with ODBC in LIGHTWEIGHT_DRIVERS");
                return { EXIT_FAILURE };
#endif
            }
            else
            {
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
                // Use an in-memory SQLite3 database by default (for testing purposes)
                std::println("Using default ODBC connection string: '{}'", DefaultTestConnectionString.value);
                Lightweight::SqlConnection::SetDefaultConnectionString(DefaultTestConnectionString);
#else
                std::println("Using default native SQLite3 database: '{}'", DefaultTestConnectInfo.database);
                Lightweight::SqlConnection::SetDefaultConnectInfo(DefaultTestConnectInfo);
#endif
            }
        }

        Lightweight::SqlConnection::SetPostConnectedHook(&SqlTestFixture::PostConnectedHook);

        try
        {
            auto sqlConnection = Lightweight::SqlConnection();
            if (!sqlConnection.IsAlive())
            {
                std::println(stderr, "Failed to connect to the database: {}", sqlConnection.LastError());
                return { EXIT_FAILURE };
            }

            std::println("Running test cases against: {} ({}) (identified as: {})",
                         sqlConnection.ServerName(),
                         sqlConnection.ServerVersion(),
                         sqlConnection.ServerType());
        }
        catch (std::exception const& e)
        {
            // Catch here so an unhandled exception does not call std::terminate ->
            // abort(), which on Windows can pop a modal "Abort/Retry/Ignore" dialog
            // and break unattended runs (CI, scripted/AI agents).
            std::println(stderr, "Failed to connect to the database: {}", e.what());
            return { EXIT_FAILURE };
        }

        return MainProgramArgs { argc - (i - 1), argv + (i - 1) };
    }

    /// Makes test environment @p name of the environment file @p configPath the default connection.
    ///
    /// The name is looked up in @c ODBC_CONNECTION_STRING (an ODBC connection string) and then in
    /// @c NATIVE_SQLITE3 (a database file opened by the native SQLite3 driver).
    ///
    /// @param name The environment's name, as given by @c --test-env=.
    /// @param configPath The environment file found by @ref FindTestEnvFile.
    /// @return Whether the default was set; on @c false the reason has been printed to @c stderr.
    static bool SelectTestEnvironment(std::string const& name, std::filesystem::path const& configPath)
    {
        try
        {
            auto const config = YAML::LoadFile(configPath.string());
            auto const connectionStrings = config["ODBC_CONNECTION_STRING"];
            auto const nativeDatabases = config["NATIVE_SQLITE3"];
            if (connectionStrings && connectionStrings[name])
            {
                auto const connStr = connectionStrings[name].as<std::string>();
                if (connStr.empty())
                {
                    std::println(stderr, "Error: Connection string for '{}' is empty", name);
                    return false;
                }
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
                std::println("Using test environment '{}' from: {}", name, configPath.string());
                std::println("Using ODBC connection string: '{}'", Lightweight::SqlConnectionString::SanitizePwd(connStr));
                Lightweight::SqlConnection::SetDefaultConnectionString(Lightweight::SqlConnectionString { connStr });
                return true;
#else
                std::println(stderr, "Error: test environment '{}' needs a build with ODBC in LIGHTWEIGHT_DRIVERS", name);
                return false;
#endif
            }
            if (nativeDatabases && nativeDatabases[name])
            {
                if (!Lightweight::Driver::IsEnabled(Lightweight::SqlDriverId::Sqlite3))
                {
                    std::println(
                        stderr, "Error: test environment '{}' needs a build with SQLITE3 in LIGHTWEIGHT_DRIVERS", name);
                    return false;
                }
                auto database = nativeDatabases[name].as<std::string>();
                if (database.empty())
                {
                    std::println(stderr, "Error: Database for '{}' is empty", name);
                    return false;
                }
                std::println("Using test environment '{}' from: {}", name, configPath.string());
                std::println("Using native SQLite3 database: '{}'", database);
                Lightweight::SqlConnection::SetDefaultConnectInfo(
                    Lightweight::SqliteConnectInfo { .database = std::move(database) });
                return true;
            }

            std::println(stderr,
                         "Error: Key '{}' not found in ODBC_CONNECTION_STRING or NATIVE_SQLITE3 of {}",
                         name,
                         configPath.string());
            std::print(stderr, "Available environments:");
            for (auto const& section: { connectionStrings, nativeDatabases })
                if (section && section.IsMap())
                    for (auto const& entry: section)
                        std::print(stderr, " {}", entry.first.as<std::string>());
            std::println(stderr, "");
            if (configPath.filename() == ".test-env.local.yml")
                std::println(stderr,
                             "Note: {} replaces .test-env.yml as a whole, so it must carry every key the run needs "
                             "(NATIVE_SQLITE3 included).",
                             configPath.string());
            return false;
        }
        catch (YAML::Exception const& e)
        {
            std::println(stderr, "Error parsing {}: {}", configPath.string(), e.what());
            return false;
        }
    }

#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// An ODBC connection string to the SQLite database file @p database: the @c sqlite3 entry of the test
    /// environment file with its @c Database= replaced.
    /// @param database The database file.
    /// @return The connection string; @c std::nullopt when there is no environment file or it has no @c sqlite3 entry.
    static std::optional<Lightweight::SqlConnectionString> OdbcSqliteConnectionString(std::filesystem::path const& database)
    {
        auto const configPath = FindTestEnvFile();
        if (!configPath)
            return std::nullopt;
        try
        {
            auto const entry = YAML::LoadFile(configPath->string())["ODBC_CONNECTION_STRING"]["sqlite3"];
            if (!entry)
                return std::nullopt;
            auto map = Lightweight::ParseConnectionString(Lightweight::SqlConnectionString { entry.as<std::string>() });
            map.insert_or_assign("DATABASE", Utf8Path(database));
            return Lightweight::BuildConnectionString(map);
        }
        catch (YAML::Exception const&)
        {
            return std::nullopt;
        }
    }
#endif

    /// The default connect info pointed at another SQLite database file: for a native default a SqliteConnectInfo with
    /// @p database (UTF-8, flags and settings kept), for an ODBC connection-string default the string with its DATABASE
    /// replaced. Decided by SqlConnection {}.ServerType() == SqlServerType::SQLITE.
    /// @param database The other database file.
    /// @return std::nullopt when the default is not SQLite, or is an ODBC data source.
    static std::optional<Lightweight::SqlConnectInfo> DefaultConnectInfoOnDatabase(std::filesystem::path const& database)
    {
        if (Lightweight::SqlConnection {}.ServerType() != Lightweight::SqlServerType::SQLITE)
            return std::nullopt;
        auto const& info = Lightweight::SqlConnection::DefaultConnectInfo();
        if (auto const* sqlite = std::get_if<Lightweight::SqliteConnectInfo>(&info))
            return Lightweight::SqliteConnectInfo {
                .database = Utf8Path(database),
                .flags = sqlite->flags,
                .settings = sqlite->settings,
            };
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
        if (auto const* odbc = std::get_if<Lightweight::SqlConnectionString>(&info))
        {
            auto map = Lightweight::ParseConnectionString(*odbc);
            map.insert_or_assign("DATABASE", Utf8Path(database));
            return Lightweight::BuildConnectionString(map);
        }
#endif
        return std::nullopt;
    }

    static void PostConnectedHook(Lightweight::SqlConnection& connection)
    {
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
        if (odbcTrace && connection.DriverId() == Lightweight::SqlDriverId::Odbc)
        {
            // Stay on the W path so we don't mix variants on a Unicode-mode handle. The
            // file path here is ASCII so the conversion is trivial; we hold the buffer in
            // a local std::u16string so SQL_NTS sees it NUL-terminated.
    #if !defined(_WIN32) && !defined(_WIN64)
            auto wTraceFile = std::u16string { u"/dev/stdout" };
    #else
            auto wTraceFile = std::u16string { u"CONOUT$" };
    #endif
            SQLHDBC handle = Lightweight::Driver::Odbc::NativeHandle(connection);
            SQLSetConnectAttrW(handle, SQL_ATTR_TRACEFILE, Lightweight::detail::AsSqlWChar(wTraceFile.data()), SQL_NTS);
            SQLSetConnectAttrW(handle, SQL_ATTR_TRACE, (SQLPOINTER) SQL_OPT_TRACE_ON, SQL_IS_UINTEGER);
        }
#endif

        using Lightweight::SqlServerType;
        switch (connection.ServerType())
        {
            case SqlServerType::SQLITE: {
                auto stmt = Lightweight::SqlStatement { connection };
                // Enable foreign key constraints for SQLite
                (void) stmt.ExecuteDirect("PRAGMA foreign_keys = ON");
                break;
            }
            case SqlServerType::MICROSOFT_SQL:
            case SqlServerType::POSTGRESQL:
            case SqlServerType::MYSQL:
            case SqlServerType::UNKNOWN:
                break;
        }
    }

    SqlTestFixture()
    {
        running = true;
        TestSuiteSqlLogger::BindToCurrentThread();
        auto stmt = Lightweight::SqlStatement();
        REQUIRE(stmt.IsAlive());

        // SqlConnection already exposes a properly-decoded UTF-8 view of SQL_DATABASE_NAME
        // via DatabaseName() (W variant + ToUtf8 conversion). Reuse it instead of issuing
        // another raw SQLGetInfoA here, which would mix variants on the same handle.
        if (auto const dbName = stmt.Connection().DatabaseName(); !dbName.empty())
            testDatabaseName = dbName;

        DropAllTablesInDatabase(stmt);
    }

    virtual ~SqlTestFixture()
    {
        running = false;
        Lightweight::SqlLogger::SetLogger(Lightweight::SqlLogger::StandardLogger());
    }

    static std::string ToString(std::vector<std::string> const& values, std::string_view separator)
    {
        auto result = std::string {};
        for (auto const& value: values)
        {
            if (!result.empty())
                result += separator;
            result += value;
        }
        return result;
    }

    /// Bookkeeping for a single (possibly multi-rooted) recursive drop.
    ///
    /// A schema's foreign-key graph is not a tree. It contains self edges (Chinook's
    /// @c Employee.ReportsTo references @c Employee), longer cycles (@c A -> @c B -> @c A) and
    /// diamonds (two independent paths onto the same table). Walking it without remembering
    /// where we have been recurses forever on the first two and drops a table twice on the third.
    struct RecursiveDropState
    {
        /// Tables the traversal has already descended into; each is dropped at most once.
        std::set<Lightweight::SqlSchema::FullyQualifiedTableName> visited;

        /// Tables currently on the traversal stack. An edge onto one of them is a back edge,
        /// i.e. proof of a foreign-key cycle, and must not be followed.
        std::set<Lightweight::SqlSchema::FullyQualifiedTableName> onStack;

        /// The tables that were dropped, in the order they were dropped.
        std::vector<Lightweight::SqlSchema::FullyQualifiedTableName> dropped;
    };

    /// Drops @p table together with every table that (transitively) references it.
    ///
    /// Dependants are dropped before the table they depend on. Where the foreign-key graph
    /// contains a cycle no such order exists, so the incoming constraints of the table that
    /// closes the cycle are taken out of the way first — see @ref DropTableBreakingCycles.
    ///
    /// @param stmt  Statement to execute the DDL on.
    /// @param table The table to drop.
    /// @return The tables that were dropped, in the order they were dropped, without duplicates.
    static std::vector<Lightweight::SqlSchema::FullyQualifiedTableName> DropTableRecursively(
        Lightweight::SqlStatement& stmt, Lightweight::SqlSchema::FullyQualifiedTableName const& table)
    {
        auto state = RecursiveDropState {};
        DropTableRecursively(stmt, table, state);
        return std::move(state.dropped);
    }

    /// Reduces @p name to the identity this fixture actually drops by: the bare table name.
    ///
    /// A name handed in by a caller carries no catalog/schema, while the very same table read
    /// back from a foreign-key constraint comes fully qualified (PostgreSQL fills in
    /// @c test/public, SQL Server @c master/dbo). Comparing the raw structs would make the
    /// visited set see two different tables and defeat the cycle detection, so both sides are
    /// normalized to the form the emitted @c DROP @c TABLE statement uses.
    ///
    /// @note This makes the traversal blind to schemas: two same-named tables in different
    ///       schemas (@c dbo.Foo and @c sales.Foo) collapse into one visited entry, so only
    ///       whichever the connection's default schema resolves gets dropped and the other
    ///       survives. The fixture is single-schema by construction — @ref GetAllTableNames
    ///       queries only the default schema — so this cannot arise today, and the drop
    ///       statement itself was already schema-blind before the visited set existed.
    ///
    /// @param name The table name to normalize.
    /// @return @p name with catalog and schema cleared.
    static Lightweight::SqlSchema::FullyQualifiedTableName CanonicalTableName(
        Lightweight::SqlSchema::FullyQualifiedTableName const& name)
    {
        return { .catalog = {}, .schema = {}, .table = name.table };
    }

    /// Drops @p table and its dependants, carrying @p state across the whole traversal.
    ///
    /// @param stmt  Statement to execute the DDL on.
    /// @param table The table to drop.
    /// @param state Visited / on-stack bookkeeping, also collecting the dropped tables.
    static void DropTableRecursively(Lightweight::SqlStatement& stmt,
                                     Lightweight::SqlSchema::FullyQualifiedTableName const& table,
                                     RecursiveDropState& state)
    {
        auto const canonicalTable = CanonicalTableName(table);
        if (!state.visited.insert(canonicalTable).second)
            return; // Already handled via another path of a diamond — never drop it twice.

        state.onStack.insert(canonicalTable);
        auto closesCycle = false;
        for (auto const& constraint: Lightweight::SqlSchema::AllForeignKeysTo(stmt, canonicalTable))
        {
            auto const dependantTable = CanonicalTableName(constraint.foreignKey.table);
            if (state.onStack.contains(dependantTable))
            {
                // Back edge (a self-reference when dependantTable == table): the dependant is
                // still being processed further up the stack, so it cannot be dropped first.
                closesCycle = true;
                continue;
            }
            DropTableRecursively(stmt, dependantTable, state);
        }
        state.onStack.erase(canonicalTable);

        DropTableBreakingCycles(stmt, canonicalTable, closesCycle);
        state.dropped.emplace_back(canonicalTable);
    }

    /// RAII switch that suspends SQLite's foreign-key enforcement for its lifetime.
    ///
    /// Mirrors the library-internal guard in @c SqlMigration.cpp, which lives in an anonymous
    /// namespace inside that translation unit and is therefore not reachable from here. The
    /// contract worth copying verbatim: read the previous value and restore *that* (a caller may
    /// deliberately have enforcement off), release the read cursor before issuing the next
    /// statement (reusing a statement with an open cursor is an invalid-cursor-state error on the
    /// SQLite ODBC driver), and never let the destructor throw.
    ///
    /// On every other backend the constructor is a no-op, because they express cascading drops in
    /// the DDL itself — see @ref DropTableBreakingCycles.
    class SqliteForeignKeysGuard
    {
      public:
        /// @param connection The connection whose foreign-key enforcement to suspend.
        explicit SqliteForeignKeysGuard(Lightweight::SqlConnection& connection):
            _connection { connection }
        {
            // Capability check rather than a server-type test: SQLite is the backend that rebuilds
            // tables for schema changes, and the only one whose formatter ignores `cascade`.
            if (!connection.RequiresTableRebuildForSchemaChange())
                return;

            auto enabled = false;
            {
                auto stmt = Lightweight::SqlStatement { connection };
                auto cursor = stmt.ExecuteDirect("PRAGMA foreign_keys");
                enabled = cursor.FetchRow() && cursor.GetColumn<int64_t>(1) != 0;
            }
            if (!enabled)
                return; // Already off — leave it that way, and restore nothing.

            auto stmt = Lightweight::SqlStatement { connection };
            (void) stmt.ExecuteDirect("PRAGMA foreign_keys = OFF");
            _restore = true;
        }

        ~SqliteForeignKeysGuard()
        {
            if (!_restore)
                return;
            try
            {
                auto stmt = Lightweight::SqlStatement { _connection };
                (void) stmt.ExecuteDirect("PRAGMA foreign_keys = ON");
            }
            catch (...)
            {
                WarnRestoreFailed();
            }
        }

        SqliteForeignKeysGuard(SqliteForeignKeysGuard const&) = delete;
        SqliteForeignKeysGuard& operator=(SqliteForeignKeysGuard const&) = delete;
        SqliteForeignKeysGuard(SqliteForeignKeysGuard&&) = delete;
        SqliteForeignKeysGuard& operator=(SqliteForeignKeysGuard&&) = delete;

      private:
        /// Reports a failed restore.
        ///
        /// A destructor must not propagate, but silently leaving foreign-key enforcement disabled
        /// would turn every later foreign-key assertion into a false pass — so the failure is
        /// routed to the active logger instead of being dropped. Marked @c noexcept so the "must
        /// not throw" requirement is enforced by the language rather than by a second empty
        /// @c catch block.
        static void WarnRestoreFailed() noexcept
        {
            Lightweight::SqlLogger::GetLogger().OnWarning(
                "SqliteForeignKeysGuard: failed to restore PRAGMA foreign_keys = ON");
        }

        Lightweight::SqlConnection& _connection;
        bool _restore = false;
    };

    /// Executes the @c DROP @c TABLE for @p table.
    ///
    /// The dialect lives in @c SqlQueryFormatter::DropTable, which already knows how each backend
    /// spells a cascading drop — PostgreSQL appends @c CASCADE, SQL Server emits dynamic SQL that
    /// drops every incoming foreign key through @c sys.foreign_keys first. Only SQLite needs
    /// anything here, because it has neither @c CASCADE nor @c DROP @c CONSTRAINT and its formatter
    /// consequently ignores the flag; suspending foreign-key enforcement is the one remaining way
    /// to drop a table that closes a cycle.
    ///
    /// @param stmt        Statement to execute the DDL on.
    /// @param table       The table to drop.
    /// @param closesCycle When true, @p table is still referenced by a table that cannot be dropped
    ///                    beforehand because it sits on the same foreign-key cycle, so the
    ///                    referencing constraints have to be broken as part of the drop.
    static void DropTableBreakingCycles(Lightweight::SqlStatement& stmt,
                                        Lightweight::SqlSchema::FullyQualifiedTableName const& table,
                                        bool closesCycle)
    {
        auto foreignKeysGuard = std::optional<SqliteForeignKeysGuard> {};
        if (closesCycle)
            foreignKeysGuard.emplace(stmt.Connection());

        // An empty schema means "the connection's default schema", which is what the formatter
        // resolves it to — deliberately not a hard-coded "dbo".
        for (auto const& query: stmt.Connection().QueryFormatter().DropTable(
                 /*schema=*/"", table.table, /*ifExists=*/true, /*cascade=*/closesCycle))
            (void) stmt.ExecuteDirect(query);
    }

    static void DropTableIfExists(Lightweight::SqlConnection& conn, std::string const& tableName)
    {
        Lightweight::SqlStatement stmt { conn };
        try
        {
            (void) stmt.ExecuteDirect(std::format("DROP TABLE IF EXISTS {}", tableName));
        }
        catch (...)
        {
            ; // ignore
        }
    }

    static void DropAllTablesInDatabase(Lightweight::SqlStatement& stmt)
    {
        using Lightweight::SqlServerType;
        // On the native driver the recursive drop through SqlSchema below runs with foreign-key enforcement
        // suspended; through ODBC it runs as it always did.
        auto foreignKeysGuard = std::optional<SqliteForeignKeysGuard> {};
        if (stmt.DriverId() == Lightweight::SqlDriverId::Sqlite3)
            foreignKeysGuard.emplace(stmt.Connection());
        switch (stmt.Connection().ServerType())
        {
            case SqlServerType::MICROSOFT_SQL:
            case SqlServerType::MYSQL:
                (void) stmt.ExecuteDirect(std::format("USE \"{}\"", testDatabaseName));
                [[fallthrough]];
            case SqlServerType::SQLITE:
            case SqlServerType::UNKNOWN: {
                // One shared state across the whole sweep: a table reached as a dependant of an
                // earlier root must not be visited (nor dropped) again when its own turn comes.
                auto state = RecursiveDropState {};
                auto const tableNames = GetAllTableNames(stmt);
                for (auto const& tableName: tableNames)
                {
                    if (tableName == "sqlite_sequence")
                        continue;

                    DropTableRecursively(stmt,
                                         Lightweight::SqlSchema::FullyQualifiedTableName {
                                             .catalog = {},
                                             .schema = {},
                                             .table = tableName,
                                         },
                                         state);
                }
                break;
            }
            case SqlServerType::POSTGRESQL:
                if (m_createdTables.empty())
                    m_createdTables = GetAllTableNames(stmt);
                for (auto& createdTable: std::views::reverse(m_createdTables))
                    (void) stmt.ExecuteDirect(std::format("DROP TABLE IF EXISTS {} CASCADE",
                                                          Lightweight::SqlQueryFormatter::QuoteIdentifier(createdTable)));
                break;
        }
        m_createdTables.clear();
    }

    static std::string GetDefaultSchemaName(Lightweight::SqlConnection const& connection)
    {
        using namespace std::string_literals;
        switch (connection.ServerType())
        {
            case Lightweight::SqlServerType::MICROSOFT_SQL:
                return "dbo"s;
            default:
                return ""s;
        }
    }

    /// Lists the names of all tables the connection's default schema currently holds.
    ///
    /// @param stmt Statement to run the catalog query on.
    /// @return The table names, as reported by @c SQLTables.
    static std::vector<std::string> GetAllTableNames(Lightweight::SqlStatement& stmt)
    {
#if !defined(LIGHTWEIGHT_DRIVER_ODBC)
        return NativeTableNames(stmt); // without ODBC, every statement is on the native SQLite3 driver
#else
        if (stmt.DriverId() == Lightweight::SqlDriverId::Sqlite3)
            return NativeTableNames(stmt);
        auto result = std::vector<std::string>();
        auto const schemaName = GetDefaultSchemaName(stmt.Connection());
        // Use the W variant to stay on the same Unicode-app path the library uses; the
        // OdbcWideArg buffers own their bytes across the call (SQL_NTS).
        auto wDatabase = Lightweight::detail::OdbcWideArg { testDatabaseName };
        auto wSchema = Lightweight::detail::OdbcWideArg { schemaName };
        auto wTableType = Lightweight::detail::OdbcWideArg { std::u16string { u"TABLE" } };
        auto const sqlResult = SQLTablesW(Lightweight::Driver::Odbc::NativeHandle(stmt),
                                          wDatabase.data(),
                                          wDatabase.length(),
                                          wSchema.data(),
                                          wSchema.length(),
                                          nullptr,
                                          0,
                                          wTableType.data(),
                                          SQL_NTS);
        if (SQL_SUCCEEDED(sqlResult))
        {
            auto cursor = Lightweight::SqlResultCursor(stmt);
            while (cursor.FetchRow())
            {
                // Read as UTF-16: a narrow read may hand back a non-ASCII name in the client code page.
                auto const utf8 = Lightweight::ToUtf8(std::u16string_view { cursor.GetColumn<std::u16string>(3) });
                result.emplace_back(reinterpret_cast<char const*>(utf8.data()), utf8.size());
            }
        }
        return result;
#endif
    }

    /// Lists the tables of a native SQLite connection from @c sqlite_master, without SQLite's own tables.
    ///
    /// @param stmt A statement on a native SQLite connection.
    /// @return The table names.
    static std::vector<std::string> NativeTableNames(Lightweight::SqlStatement& stmt)
    {
        auto result = std::vector<std::string> {};
        auto cursor =
            stmt.ExecuteDirect("SELECT name FROM sqlite_master WHERE type = 'table' AND substr(name, 1, 7) <> 'sqlite_'");
        while (cursor.FetchRow())
            result.emplace_back(cursor.GetColumn<std::string>(1));
        return result;
    }

  private:
    static inline std::vector<std::string> m_createdTables;
};

/// Installs a post-connected hook for the lifetime of the scope and puts the fixture's hook
/// (@ref SqlTestFixture::PostConnectedHook) back when the scope ends, also when an assertion fails: the hook is one
/// process-wide slot, and every later test relies on the fixture's.
class ScopedPostConnectedHook
{
  public:
    /// @param hook The hook to install.
    explicit ScopedPostConnectedHook(std::function<void(Lightweight::SqlConnection&)> hook)
    {
        Lightweight::SqlConnection::SetPostConnectedHook(std::move(hook));
    }

    ScopedPostConnectedHook(ScopedPostConnectedHook const&) = delete;
    ScopedPostConnectedHook(ScopedPostConnectedHook&&) = delete;
    ScopedPostConnectedHook& operator=(ScopedPostConnectedHook const&) = delete;
    ScopedPostConnectedHook& operator=(ScopedPostConnectedHook&&) = delete;

    ~ScopedPostConnectedHook()
    {
        Lightweight::SqlConnection::SetPostConnectedHook(&SqlTestFixture::PostConnectedHook);
    }
};

// {{{ ostream support for Lightweight, for debugging purposes
inline std::ostream& operator<<(std::ostream& os, Lightweight::SqlText const& value)
{
    return os << std::format("SqlText({})", value.value);
}

// In namespace Lightweight, so that argument-dependent lookup finds them from the optional printer below (in std).
namespace Lightweight
{
inline std::ostream& operator<<(std::ostream& os, Lightweight::SqlDate const& date)
{
    auto const ymd = date.value();
    return os << std::format("SqlDate {{ {}-{}-{} }}", ymd.year(), ymd.month(), ymd.day());
}

inline std::ostream& operator<<(std::ostream& os, Lightweight::SqlTime const& time)
{
    auto const value = time.value();
    return os << std::format("SqlTime {{ {:02}:{:02}:{:02}.{:06} }}",
                             value.hours().count(),
                             value.minutes().count(),
                             value.seconds().count(),
                             value.subseconds().count());
}

inline std::ostream& operator<<(std::ostream& os, Lightweight::SqlDateTime const& datetime)
{
    auto const value = datetime.value();
    auto const totalDays = std::chrono::floor<std::chrono::days>(value);
    auto const ymd = std::chrono::year_month_day { totalDays };
    auto const hms =
        std::chrono::hh_mm_ss<std::chrono::nanoseconds> { std::chrono::floor<std::chrono::nanoseconds>(value - totalDays) };
    return os << std::format("SqlDateTime {{ {:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:09} }}",
                             (int) ymd.year(),
                             (unsigned) ymd.month(),
                             (unsigned) ymd.day(),
                             hms.hours().count(),
                             hms.minutes().count(),
                             hms.seconds().count(),
                             hms.subseconds().count());
}
} // namespace Lightweight

template <std::size_t N, typename T, Lightweight::SqlFixedStringMode Mode>
inline std::ostream& operator<<(std::ostream& os, Lightweight::SqlFixedString<N, T, Mode> const& value)
{
    if constexpr (Mode == Lightweight::SqlFixedStringMode::FIXED_SIZE)
        return os << std::format("SqlFixedString<{}> {{ size: {}, data: '{}' }}", N, value.size(), value.data());
    else if constexpr (Mode == Lightweight::SqlFixedStringMode::FIXED_SIZE_RIGHT_TRIMMED)
        return os << std::format("SqlTrimmedFixedString<{}> {{ '{}' }}", N, value.data());
    else if constexpr (Mode == Lightweight::SqlFixedStringMode::VARIABLE_SIZE)
    {
        if constexpr (std::same_as<T, char>)
            return os << std::format("SqlVariableString<{}> {{ size: {}, '{}' }}", N, value.size(), value.data());
        else
        {
            auto u8String = ToUtf8(std::basic_string_view<T>(value.data(), value.size()));
            return os << std::format("SqlVariableString<{}, {}> {{ size: {}, '{}' }}",
                                     N,
                                     Reflection::TypeNameOf<T>,
                                     value.size(),
                                     (char const*) u8String.c_str()); // NOLINT(readability-redundant-string-cstr)
        }
    }
    else
        return os << std::format("SqlFixedString<{}> {{ size: {}, data: '{}' }}", N, value.size(), value.data());
}

template <std::size_t N, typename T>
inline std::ostream& operator<<(std::ostream& os, Lightweight::SqlDynamicString<N, T> const& value)
{
    if constexpr (std::same_as<T, char>)
        return os << std::format("SqlDynamicString<{}> {{ size: {}, '{}' }}", N, value.size(), value.data());
    else
    {
        auto u8String = ToUtf8(std::basic_string_view<T>(value.data(), value.size()));
        return os << std::format("SqlDynamicString<{}, {}> {{ size: {}, '{}' }}",
                                 N,
                                 Reflection::TypeNameOf<T>,
                                 value.size(),
                                 (char const*) u8String.c_str()); // NOLINT(readability-redundant-string-cstr)
    }
}

[[nodiscard]] inline std::string NormalizeText(std::string_view const& text)
{
    auto result = std::string(text);

    // Remove any newlines and reduce all whitespace to a single space
    result.erase(std::unique(result.begin(), // NOLINT(modernize-use-ranges)
                             result.end(),
                             [](char a, char b) {
                                 return std::isspace(static_cast<unsigned char>(a))
                                        && std::isspace(static_cast<unsigned char>(b));
                             }),
                 result.end());

    // trim lading and trailing whitespace
    while (!result.empty() && std::isspace(static_cast<unsigned char>(result.front())))
        result.erase(result.begin());

    while (!result.empty() && std::isspace(static_cast<unsigned char>(result.back())))
        result.pop_back();

    return result;
}

[[nodiscard]] inline std::string NormalizeText(std::vector<std::string> const& texts)
{
    auto result = std::string {};
    for (auto const& text: texts)
    {
        if (!result.empty())
            result += '\n';
        result += NormalizeText(text);
    }
    return result;
}

// }}}

/// Enables foreign keys for SQLite (no-op for other DBMS).
inline void EnableForeignKeysIfNeeded(Lightweight::SqlConnection& conn)
{
    if (conn.ServerType() == Lightweight::SqlServerType::SQLITE)
    {
        Lightweight::SqlStatement stmt { conn };
        (void) stmt.ExecuteDirect("PRAGMA foreign_keys = ON");
    }
}

/// Disables foreign keys for SQLite (no-op for other DBMS).
inline void DisableForeignKeysIfNeeded(Lightweight::SqlConnection& conn)
{
    if (conn.ServerType() == Lightweight::SqlServerType::SQLITE)
    {
        Lightweight::SqlStatement stmt { conn };
        (void) stmt.ExecuteDirect("PRAGMA foreign_keys = OFF");
    }
}

/// Wraps a function with IDENTITY_INSERT ON/OFF for MS SQL.
/// For other DBMS, the function is called directly.
template <typename Func>
inline void WithIdentityInsert(Lightweight::SqlStatement& stmt, std::string_view tableName, Func&& func)
{
    if (stmt.Connection().ServerType() == Lightweight::SqlServerType::MICROSOFT_SQL)
    {
        (void) stmt.ExecuteDirect(std::format("SET IDENTITY_INSERT \"{}\" ON", tableName));
        try
        {
            std::forward<Func>(func)();
            (void) stmt.ExecuteDirect(std::format("SET IDENTITY_INSERT \"{}\" OFF", tableName));
        }
        catch (...)
        {
            (void) stmt.ExecuteDirect(std::format("SET IDENTITY_INSERT \"{}\" OFF", tableName));
            throw;
        }
    }
    else
    {
        std::forward<Func>(func)();
    }
}

inline void CreateEmployeesTable(Lightweight::SqlStatement& stmt,
                                 std::source_location location = std::source_location::current())
{
    stmt.MigrateDirect(
        [](Lightweight::SqlMigrationQueryBuilder& migration) {
            migration.CreateTable("Employees")
                .PrimaryKeyWithAutoIncrement("EmployeeID")
                .RequiredColumn("FirstName", Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 50 })
                .Column("LastName", Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 50 })
                .RequiredColumn("Salary", Lightweight::SqlColumnTypeDefinitions::Integer {});
        },
        location);
}

inline void CreateLargeTable(Lightweight::SqlStatement& stmt)
{
    stmt.MigrateDirect([](Lightweight::SqlMigrationQueryBuilder& migration) {
        auto table = migration.CreateTable("LargeTable");
        for (char c = 'A'; c <= 'Z'; ++c)
        {
            table.Column(std::string(1, c), Lightweight::SqlColumnTypeDefinitions::Varchar { .size = 50 });
        }
    });
}

inline void FillEmployeesTable(Lightweight::SqlStatement& stmt)
{
    stmt.Prepare(stmt.Query("Employees")
                     .Insert()
                     .Set("FirstName", Lightweight::SqlWildcard)
                     .Set("LastName", Lightweight::SqlWildcard)
                     .Set("Salary", Lightweight::SqlWildcard));
    (void) stmt.Execute("Alice", "Smith", 50'000);
    (void) stmt.Execute("Bob", "Johnson", 60'000);
    (void) stmt.Execute("Charlie", "Brown", 70'000);
}

template <typename T = char>
inline auto MakeLargeText(size_t size)
{
    auto text = std::basic_string<T>(size, {});
    std::ranges::generate(text, [i = 0]() mutable { return static_cast<T>('A' + (i++ % 26)); });
    return text;
}

/// Reads an environment variable portably: through @c getenv_s on Windows, where @c std::getenv is
/// deprecated, and @c std::getenv elsewhere.
/// @param name The variable's name.
/// @return Its value, or @c std::nullopt when it is not set.
inline std::optional<std::string> ReadEnvironmentVariable(char const* name)
{
#if defined(_WIN32) || defined(_WIN64)
    auto size = std::size_t {};
    if (getenv_s(&size, nullptr, 0, name) != 0 || size == 0)
        return std::nullopt;
    auto value = std::string(size, '\0');
    if (getenv_s(&size, value.data(), value.size(), name) != 0)
        return std::nullopt;
    value.resize(size - 1); // size counts the terminating NUL
    return value;
#else
    if (auto const* const value = std::getenv(name); value != nullptr)
        return std::string { value };
    return std::nullopt;
#endif
}

inline bool IsGithubActions()
{
#if defined(_WIN32) || defined(_WIN64)
    char envBuffer[32] {};
    size_t requiredCount = 0;
    return getenv_s(&requiredCount, envBuffer, sizeof(envBuffer), "GITHUB_ACTIONS") == 0
           && std::string_view(envBuffer) == "true";
#else
    auto const* const githubActions = std::getenv("GITHUB_ACTIONS");
    return githubActions != nullptr && std::string_view(githubActions) == "true";
#endif
}

/// @p value as it should print in a failure message: an int8_t or uint8_t as its number, not as a character.
template <typename T>
decltype(auto) StreamableValue(T const& value)
{
    if constexpr (std::same_as<T, signed char> || std::same_as<T, unsigned char>)
        return static_cast<int>(value);
    else
        return (value);
}

namespace std
{

template <typename T>
ostream& operator<<(ostream& os, optional<T> const& opt)
{
    if (opt.has_value())
        return os << StreamableValue(*opt);
    else
        return os << "nullopt";
}

} // namespace std

namespace Lightweight::SqlColumnTypeDefinitions
{

/// @return @p type as text: its alternative's name and its size, precision, scale and legacyLob fields.
inline std::string ColumnTypeText(SqlColumnTypeDefinition const& type)
{
    static constexpr auto names = std::array<std::string_view, std::variant_size_v<SqlColumnTypeDefinition>> {
        "Bigint",   "Binary", "Bool",    "Char",     "Date", "DateTime", "Decimal",   "Guid",      "Integer", "NChar",
        "NVarchar", "Real",   "Tinyint", "Smallint", "Text", "Time",     "Timestamp", "VarBinary", "Varchar",
    };
    auto text = std::string { names.at(type.index()) };
    std::visit(
        [&text](auto const& alternative) {
            if constexpr (requires { alternative.size; })
                text += std::format(" size={}", alternative.size);
            if constexpr (requires { alternative.precision; })
                text += std::format(" precision={}", alternative.precision);
            if constexpr (requires { alternative.scale; })
                text += std::format(" scale={}", alternative.scale);
            if constexpr (requires { alternative.legacyLob; })
                text += std::format(" legacyLob={}", alternative.legacyLob);
        },
        type);
    return text;
}

/// Streams @p type as @ref ColumnTypeText does (Catch2's output of a failed comparison; found by ADL).
inline std::ostream& operator<<(std::ostream& os, SqlColumnTypeDefinition const& type)
{
    return os << ColumnTypeText(type);
}

} // namespace Lightweight::SqlColumnTypeDefinitions

template <typename T, auto P1, auto P2>
std::ostream& operator<<(std::ostream& os, Lightweight::Field<std::optional<T>, P1, P2> const& field)
{
    if (field.Value())
        return os << std::format("Field<{}> {{ {}, {} }}",
                                 Reflection::TypeNameOf<T>,
                                 *field.Value(),
                                 field.IsModified() ? "modified" : "not modified");
    else
        return os << "NULL";
}

template <typename T, auto P1, auto P2>
std::ostream& operator<<(std::ostream& os, Lightweight::Field<T, P1, P2> const& field)
{
    return os << std::format("Field<{}> {{ ", Reflection::TypeNameOf<T>) << "value: " << StreamableValue(field.Value())
              << "; " << (field.IsModified() ? "modified" : "not modified") << " }";
}
