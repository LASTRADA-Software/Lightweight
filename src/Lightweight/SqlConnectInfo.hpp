// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Api.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace Lightweight
{

/// @brief Default block-prefetch depth for new connections: the number of rows a classic per-row
/// fetch loop requests per @c SQLFetchScroll round-trip on the transparent prefetch path.
///
/// Suffixed (not @c DefaultPrefetchDepth) so it does not collide with the
/// @c SqlConnection::DefaultPrefetchDepth() accessor. A connection's depth can be overridden via
/// @c SqlConnection::SetDefaultPrefetchDepth or @ref SqlConnectionDataSource::defaultPrefetchDepth;
/// a value <= 1 disables prefetch.
inline constexpr std::size_t PrefetchDepthDefault = 1000;

/// @brief Default capacity of a connection's prepared-statement cache: the number of already-prepared
/// ODBC statement handles kept alive for reuse.
///
/// Zero — the cache is opt-in. Reusing a prepared handle also reuses the query plan the driver derived
/// from the schema at preparation time, so enabling it is a deliberate per-connection decision. See
/// @c SqlConnection::SetPreparedStatementCacheCapacity and
/// @ref SqlConnectionDataSource::preparedStatementCacheCapacity.
inline constexpr std::size_t PreparedStatementCacheCapacityDefault = 0;

/// @brief A sensible capacity for enabling the prepared-statement cache on a connection serving a
/// bounded set of recurring queries (the typical DataMapper workload).
inline constexpr std::size_t PreparedStatementCacheCapacitySuggested = 64;

#if defined(LIGHTWEIGHT_DRIVER_ODBC)

/// @ingroup CoreApi
/// @brief Whether the client/server connection is TLS-encrypted.
///
/// Maps onto the Microsoft SQL Server ODBC connection attribute @c SQL_COPT_SS_ENCRYPT, which must be
/// set on the connection handle *before* connecting. This is the only way to request encryption on the
/// DSN-based connect path (@c SQLConnect), where there is no connection string for an @c Encrypt=
/// keyword to live in.
///
/// @see https://learn.microsoft.com/en-us/sql/relational-databases/native-client-odbc-api/sqlsetconnectattr
enum class SqlEncryptionMode : std::uint8_t
{
    /// Leave the attribute untouched — whatever the driver, DSN, or connection string configures wins.
    ///
    /// This is the default, so an application that does not opt in behaves exactly as before.
    DriverDefault = 0,

    /// Request an unencrypted connection (@c SQL_EN_OFF).
    Disabled = 1,

    /// Request an encrypted connection (@c SQL_EN_ON).
    Enabled = 2,
};

/// Parses an ODBC @c Encrypt= connection-string value into a @ref SqlEncryptionMode.
///
/// Recognizes the spellings the SQL Server drivers accept, case-insensitively: @c yes / @c no,
/// @c true / @c false, @c 1 / @c 0, and the ODBC Driver 18 synonyms @c mandatory / @c optional.
///
/// @warning @c SqlEncryptionMode has no representation for ODBC Driver 18's @c strict (TDS 8.0 with
///          mandatory certificate validation), so @c Encrypt=strict parses as
///          @c SqlEncryptionMode::DriverDefault and is *dropped* by a subsequent
///          @ref SqlConnectionDataSource::ToConnectionString(). Keep such connection strings as a raw
///          @ref SqlConnectionString instead of round-tripping them through a data source.
///
/// @param value The raw keyword value.
/// @return The matching mode, or @c SqlEncryptionMode::DriverDefault if @p value is not recognized.
[[nodiscard]] LIGHTWEIGHT_API SqlEncryptionMode ParseEncryptionMode(std::string_view value) noexcept;

/// Renders a @ref SqlEncryptionMode as the ODBC @c Encrypt= connection-string value.
///
/// @param mode The mode to render.
/// @return @c "yes" or @c "no", or an empty view for @c SqlEncryptionMode::DriverDefault (which is
///         expressed by omitting the keyword entirely).
[[nodiscard]] LIGHTWEIGHT_API std::string_view FormatEncryptionMode(SqlEncryptionMode mode) noexcept;

#endif

/// @ingroup CoreApi
/// @brief The SQLite journal mode a connection requests when it is established.
///
/// Each enumerator other than @c Unchanged maps onto the matching @c PRAGMA @c journal_mode value.
/// See https://sqlite.org/pragma.html#pragma_journal_mode for the semantics of each mode.
///
/// @note SQLite may decline a requested mode without reporting an error, e.g. an in-memory database
///       can only use @c MEMORY or @c OFF, so asking it for @c Wal leaves it in @c MEMORY.
enum class SqliteJournalMode : uint8_t
{
    /// Leave the journal mode alone: whatever the database file (or the driver) already uses stays in
    /// effect. This is the default, so a connection that does not opt in behaves exactly as before.
    Unchanged,

    /// @c PRAGMA @c journal_mode=DELETE — the rollback journal, deleted at the end of each transaction
    /// (SQLite's own default).
    Delete,

    /// @c PRAGMA @c journal_mode=TRUNCATE — the rollback journal, truncated rather than deleted.
    Truncate,

    /// @c PRAGMA @c journal_mode=PERSIST — the rollback journal, kept and its header zeroed.
    Persist,

    /// @c PRAGMA @c journal_mode=MEMORY — the rollback journal, kept in memory.
    Memory,

    /// @c PRAGMA @c journal_mode=WAL — write-ahead logging, in which readers and writers do not block
    /// each other. The mode is persistent: it is recorded in the database file and stays in effect for
    /// every later connection to it. Requires a file database.
    Wal,

    /// @c PRAGMA @c journal_mode=OFF — no rollback journal; a crash or ROLLBACK can corrupt the
    /// database.
    Off,
};

/// @brief Default SQLite busy timeout: how long a statement waits on a database file locked by another
/// connection before failing with "database is locked".
inline constexpr std::chrono::milliseconds SqliteBusyTimeoutDefault { 60'000 };

/// @ingroup CoreApi
/// @brief What SqlConnection::SetSqliteSettings() made effective on an open connection.
enum class SqliteSettingsEffect : std::uint8_t
{
    Applied,                  //!< Everything took effect (or was only stored: unconnected, or not SQLite).
    BusyTimeoutAtNextConnect, //!< The busy timeout governs the driver's own waits only from the next Connect().
};

/// @ingroup CoreApi
/// @brief Connection-level settings applied when a connection to a SQLite database is established.
///
/// Inert on every other backend: no statement is issued for them there. The defaults reproduce the
/// behaviour Lightweight has always had, a 60 second busy timeout and an untouched journal mode.
///
/// @see SqlConnection::SetDefaultSqliteSettings, SqlConnection::SetSqliteSettings
struct SqliteConnectionSettings
{
    /// @brief How long a statement waits on a locked database file before failing, applied as the SQLite
    /// ODBC driver's @c Timeout connection attribute when connecting (unless the connection string names
    /// one) and via @c PRAGMA @c busy_timeout.
    ///
    /// Zero, or a negative value, asks for no wait: the driver gets its shortest, one millisecond, because
    /// it reads a @c Timeout below 1 as 1000000 ms. The driver reads its @c Timeout only when connecting, so
    /// a change through SqlConnection::SetSqliteSettings() governs its waits from the next Connect() on. A
    /// connect through a DSN with SqlConnectionDataSource passes no attribute: the DSN's own @c Timeout
    /// (100000 ms when it sets none) applies; the driver offers no attribute to change it after connecting.
    ///
    /// The native SQLite3 driver applies it with @c sqlite3_busy_timeout, when connecting and at once on a
    /// change: zero or a negative value means no wait there.
    std::chrono::milliseconds busyTimeout = SqliteBusyTimeoutDefault;

    /// The journal mode to switch the database to, see @ref SqliteJournalMode.
    SqliteJournalMode journalMode = SqliteJournalMode::Unchanged;

    /// Equality comparison operator.
    bool operator==(SqliteConnectionSettings const&) const noexcept = default;
};

/// @ingroup CoreApi
/// @brief How a SQLite database is opened (see @c SqliteConnectInfo).
///
/// The flags combine with @c operator| and are tested with @c operator&. They mirror SQLite's own open
/// flags, so a native driver can pass them on unchanged in meaning.
enum class SqliteOpenFlags : std::uint8_t
{
    /// Open the database for reading only; it must exist.
    ReadOnly = 1,

    /// Open the database for reading and writing; it must exist unless @c Create is given too.
    ReadWrite = 2,

    /// Create the database if it does not exist (together with @c ReadWrite).
    Create = 4,

    /// Interpret @ref SqliteConnectInfo::database as a @c file: URI. A name starting with @c file: is a URI only
    /// when this flag is set; without it the name is always opened as a plain file of that name, on every SQLite
    /// build.
    Uri = 8,
};

/// @brief Combines two sets of SQLite open flags.
/// @param lhs The first set.
/// @param rhs The second set.
/// @return Every flag set in either.
[[nodiscard]] constexpr SqliteOpenFlags operator|(SqliteOpenFlags lhs, SqliteOpenFlags rhs) noexcept
{
    return static_cast<SqliteOpenFlags>(static_cast<std::uint8_t>(lhs) | static_cast<std::uint8_t>(rhs));
}

/// @brief Intersects two sets of SQLite open flags.
/// @param lhs The first set.
/// @param rhs The second set.
/// @return Every flag set in both; compare with a value-initialized @ref SqliteOpenFlags to test for none.
[[nodiscard]] constexpr SqliteOpenFlags operator&(SqliteOpenFlags lhs, SqliteOpenFlags rhs) noexcept
{
    return static_cast<SqliteOpenFlags>(static_cast<std::uint8_t>(lhs) & static_cast<std::uint8_t>(rhs));
}

/// @ingroup CoreApi
/// @brief What a connection to a SQLite database is opened from through the native SQLite3 driver.
///
/// Plain data that exists in every build, so naming it needs no conditional compilation: connecting from it
/// succeeds only in a build whose enabled drivers include one that connects from it, and otherwise fails
/// with SQLSTATE @c IM001 (see @c SqlConnection::Connect(SqliteConnectInfo const&)).
struct SqliteConnectInfo
{
    /// The database: a file path (UTF-8), @c ":memory:", or a @c file: URI together with
    /// @ref SqliteOpenFlags::Uri. Without that flag a name starting with @c file: is not a URI: it is opened as a
    /// plain file of that name, on every SQLite build.
    std::string database;

    /// How the database is opened.
    SqliteOpenFlags flags = SqliteOpenFlags::ReadWrite | SqliteOpenFlags::Create;

    /// When set, replaces the connection's SQLite settings at Connect (see
    /// @c SqlConnection::SqliteSettings()); when unset, the connection keeps its own.
    std::optional<SqliteConnectionSettings> settings {};

    /// Equality comparison operator.
    bool operator==(SqliteConnectInfo const&) const = default;
};

#if defined(LIGHTWEIGHT_DRIVER_ODBC)

/// @ingroup CoreApi
/// Represents an ODBC connection string.
struct SqlConnectionString
{
    /// The raw ODBC connection string value.
    std::string value;

    /// Three-way comparison operator.
    auto operator<=>(SqlConnectionString const&) const noexcept = default;

    /// Returns a copy of the connection string with every password value masked, see @ref SanitizePwd.
    [[nodiscard]] LIGHTWEIGHT_API std::string Sanitized() const;

    /// Returns a copy of @p input with the values of its @c PWD= and @c Password= attributes replaced
    /// by @c ***, for logging and diagnostics.
    ///
    /// The string is parsed attribute-wise following the ODBC quoting rules (see
    /// @c ParseConnectionString()), so a brace-quoted password such as @c PWD={p;w} is masked as a
    /// whole and a @c ; inside another quoted value does not start a new attribute. Attribute names
    /// match case-insensitively and only as a whole (@c MyPWD= and @c Database=PasswordVault are left
    /// alone); everything that is not a password value, including the spelling of the keys and any
    /// whitespace, is copied verbatim.
    ///
    /// @param input The raw connection string.
    /// @return The masked copy.
    [[nodiscard]] LIGHTWEIGHT_API static std::string SanitizePwd(std::string_view input);
};

using SqlConnectionStringMap = std::map<std::string, std::string>;

/// Parses an ODBC connection string into a map.
///
/// Keys are upper-cased. Values follow the driver managers' quoting rules: a value that starts
/// with @c { runs to the matching @c } even across @c ; characters, and a doubled @c }} inside it
/// stands for one literal @c }. A value without a closing brace runs to the end of the string.
LIGHTWEIGHT_API SqlConnectionStringMap ParseConnectionString(SqlConnectionString const& connectionString);

/// Builds an ODBC connection string from a map.
///
/// Every value is rendered through @c FormatConnectionStringValue(), so the result parses back
/// into the same map whatever characters the values contain.
LIGHTWEIGHT_API SqlConnectionString BuildConnectionString(SqlConnectionStringMap const& map);

/// Renders @p value so that it can be spliced after @c KEY= in an ODBC connection string.
///
/// A value containing one of the connection-string metacharacters @c ; @c = @c { @c }, or starting
/// or ending with whitespace (which every parser trims away), is wrapped in braces with every
/// embedded @c } doubled — @c p;w becomes @c {p;w} and @c a}b becomes @c {a}}b}. That is the quoting
/// ODBC defines for attribute values: the driver managers and the SQL Server and PostgreSQL drivers
/// read it back, whereas the SQLite ODBC driver takes a braced @c Database= path literally. Any
/// other value is returned verbatim, so the common case keeps its plain spelling.
///
/// @param value The raw attribute value.
/// @return The spelling to splice after @c KEY=.
[[nodiscard]] LIGHTWEIGHT_API std::string FormatConnectionStringValue(std::string_view value);

/// If `connectionString` targets a file-based SQLite database, ensures the
/// parent directory exists and touches an empty file when missing.
///
/// An empty file is a valid zero-table SQLite database, so this lets callers
/// bootstrap a fresh SQLite deployment from scratch without requiring the
/// user to pre-create the file. In-memory databases (`:memory:`,
/// `file::memory:`, URIs with `mode=memory`) and non-SQLite drivers are
/// left untouched.
///
/// Returns true on success or when no action was needed. Returns false only
/// when the parent directory could not be created or the file could not be
/// opened for writing.
[[nodiscard]] LIGHTWEIGHT_API bool EnsureSqliteDatabaseFileExists(SqlConnectionString const& connectionString);

/// @ingroup CoreApi
/// Represents a connection data source as a DSN, username, password, and timeout.
struct [[nodiscard]] SqlConnectionDataSource
{
    /// The ODBC data source name (DSN).
    std::string datasource;
    /// The username for authentication.
    std::string username;
    /// The password for authentication.
    std::string password;
    /// The connection timeout duration.
    std::chrono::seconds timeout { 5 };
    /// @brief Default block-prefetch depth applied to statements created on the resulting connection
    /// (rows requested per @c SQLFetchScroll round-trip on the transparent per-row fetch path).
    ///
    /// A value <= 1 disables prefetch (every classic loop keeps issuing one @c SQLFetch per row).
    /// Defaults to @c PrefetchDepthDefault. Has effect only on backends whose driver supports
    /// native row-array fetching (see @c SqlConnection::SupportsNativeRowArrayFetch).
    std::size_t defaultPrefetchDepth = PrefetchDepthDefault;

    /// @brief Whether to request a TLS-encrypted connection.
    ///
    /// Defaults to @c SqlEncryptionMode::DriverDefault, which leaves the driver's own configuration in
    /// charge. Any other value is applied to the connection handle before connecting, and a driver that
    /// rejects it fails the connection rather than silently downgrading to plaintext.
    SqlEncryptionMode encryption = SqlEncryptionMode::DriverDefault;

    /// @brief Capacity of the prepared-statement cache on the resulting connection: how many
    /// already-prepared ODBC statement handles are kept alive so that re-preparing the same SQL text
    /// re-executes one instead of paying the server-side parse again.
    ///
    /// Defaults to @c PreparedStatementCacheCapacityDefault (zero, i.e. disabled). See
    /// @c SqlConnection::SetPreparedStatementCacheCapacity for the implications of enabling it.
    std::size_t preparedStatementCacheCapacity = PreparedStatementCacheCapacityDefault;

    /// Constructs a SqlConnectionDataSource from the given connection string.
    LIGHTWEIGHT_API static SqlConnectionDataSource FromConnectionString(SqlConnectionString const& value);

    /// Converts this data source to an ODBC connection string.
    ///
    /// The @c Encrypt= keyword is emitted only when @ref encryption is not
    /// @c SqlEncryptionMode::DriverDefault, so the rendering of a data source that did not opt in is
    /// byte-for-byte what it always was.
    ///
    /// @ref datasource, @ref username and @ref password go through @c FormatConnectionStringValue(),
    /// so a password such as @c p;w reaches the driver intact while plain credentials keep their
    /// unquoted spelling.
    [[nodiscard]] LIGHTWEIGHT_API SqlConnectionString ToConnectionString() const;

    /// Three-way comparison operator.
    auto operator<=>(SqlConnectionDataSource const&) const noexcept = default;
};

#endif

/// @ingroup CoreApi
/// @brief What a connection is opened from: an ODBC data source, an ODBC connection string, or a SQLite
/// database for the native SQLite3 driver.
///
/// The ODBC alternatives exist only in a build with the ODBC driver, where they keep their indices;
/// @ref SqliteConnectInfo is the last one, present in every build (the only one without ODBC).
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
using SqlConnectInfo = std::variant<SqlConnectionDataSource, SqlConnectionString, SqliteConnectInfo>;
#else
using SqlConnectInfo = std::variant<SqliteConnectInfo>;
#endif

/// @brief What a connection was, or is to be, opened from, fit for logs and diagnostics.
/// @param info The connect info.
/// @return The connection string with every password masked (@c PWD=***, see
///         @ref SqlConnectionString::SanitizePwd) — for a data source, the one it flattens to — or
///         @c "sqlite3:<database>" for a @ref SqliteConnectInfo.
[[nodiscard]] LIGHTWEIGHT_API std::string Sanitized(SqlConnectInfo const& info);

/// @brief Whether @p info names a private in-memory SQLite database, which every connection opens anew and empty:
/// a @c database of ":memory:" or "", or a @c file: URI (SqliteOpenFlags::Uri) with @c mode=memory or with the
/// path ":memory:" - and without @c cache=shared - or with an empty path (a private temporary database whatever its
/// @c cache says, as SQLite ignores shared cache for it). As SQLite does, the last @c mode and @c cache
/// parameter wins and a @c #fragment ends the query. Matched literally, so not recognised: percent-encoded parameter
/// names or values, and an in-memory VFS (@c vfs=memdb). Without SqliteOpenFlags::Uri a @c file: name is a plain file
/// name: the native SQLite3 driver opens it as such even where the SQLite library enables URIs globally.
/// @param info The connect info.
/// @return @c true for such a SqliteConnectInfo; @c false for every other connect info, ODBC ones included.
[[nodiscard]] LIGHTWEIGHT_API bool IsPrivateInMemoryDatabase(SqlConnectInfo const& info) noexcept;

} // namespace Lightweight

template <>
struct std::formatter<Lightweight::SqlConnectInfo>: std::formatter<std::string>
{
    auto format(Lightweight::SqlConnectInfo const& info, format_context& ctx) const -> format_context::iterator
    {
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
        if (auto const* dsn = std::get_if<Lightweight::SqlConnectionDataSource>(&info))
            return formatter<string>::format(dsn->ToConnectionString().value, ctx);
        if (auto const* connectionString = std::get_if<Lightweight::SqlConnectionString>(&info))
            return formatter<string>::format(connectionString->value, ctx);
#endif
        if (auto const* sqlite = std::get_if<Lightweight::SqliteConnectInfo>(&info))
            return formatter<string>::format(std::format("sqlite3:{}", sqlite->database), ctx);
        return formatter<string>::format("Invalid connection info", ctx);
    }
};
