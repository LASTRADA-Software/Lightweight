// SPDX-License-Identifier: Apache-2.0
//
// Cross-driver test support: a value written by one driver into a SQLite database file must read back the same
// through the other driver, and be stored the same whichever driver wrote it. Needs both drivers in the build.

#pragma once

#if !defined(LIGHTWEIGHT_DRIVER_ODBC) || !defined(LIGHTWEIGHT_DRIVER_SQLITE3)
    #error "CrossDriverSupport.hpp needs a build with both the ODBC and the SQLite3 driver"
#endif

#include "SchemaTestSupport.hpp"
#include "UniqueTempPath.hpp"
#include "Utils.hpp"

#include <Lightweight/DataBinder/SqlVariant.hpp>
#include <Lightweight/Driver/Dispatch.hpp>
#include <Lightweight/Driver/Sqlite3/Statement.hpp>
#include <Lightweight/SqlColumnTypeDefinitions.hpp>
#include <Lightweight/SqlConnectInfo.hpp>
#include <Lightweight/SqlConnection.hpp>
#include <Lightweight/SqlSchema.hpp>
#include <Lightweight/SqlStatement.hpp>

#include <reflection-cpp/reflection.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <filesystem>
#include <format>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

/// A fresh database file created by running @p setupSql natively; removed in the destructor. Open() returns a
/// connection of @p driver on it. The one place two connections share a file — both of the SAME driver.
class TemporaryDatabase
{
  public:
    /// Creates the database file, unique to this object, and runs @p setupSql on it through the native driver.
    /// @param setupSql The statements to run, separated by semicolons; none when empty.
    explicit TemporaryDatabase(std::string_view setupSql = {}):
        m_native { setupSql }
    {
    }

    TemporaryDatabase(TemporaryDatabase const&) = delete;
    TemporaryDatabase(TemporaryDatabase&&) = delete;
    TemporaryDatabase& operator=(TemporaryDatabase const&) = delete;
    TemporaryDatabase& operator=(TemporaryDatabase&&) = delete;
    ~TemporaryDatabase() = default;

    /// Opens a connection of @p driver on the database file.
    ///
    /// SKIPs the test when @p driver is ODBC and the test environment file has no @c sqlite3 entry: a SKIP ends the
    /// test, so a loop over drivers runs the native one first (@ref CrossDriverDetail::Drivers), and only the ODBC leg
    /// is lost.
    ///
    /// @param driver The driver to connect through.
    /// @param settings The SQLite settings of the connection.
    /// @return The open connection.
    [[nodiscard]] Lightweight::SqlConnection Open(Lightweight::SqlDriverId driver,
                                                  Lightweight::SqliteConnectionSettings settings = {}) const
    {
        if (driver == Lightweight::SqlDriverId::Sqlite3)
            return m_native.Open(settings);
        auto const odbc = SqlTestFixture::OdbcSqliteConnectionString(Path());
        if (!odbc)
            SKIP("no sqlite3 entry in the test environment file");
        // The ODBC SQLite driver waits on a locked database for its own Timeout= attribute (100 s unless given),
        // whatever busy timeout the settings apply; the connection string carries the settings' timeout as well (at least
        // 1 ms: there, 0 waits without end).
        auto attributes = Lightweight::ParseConnectionString(UnwrapOptional(odbc));
        attributes.insert_or_assign("TIMEOUT",
                                    std::to_string(std::max(settings.busyTimeout, std::chrono::milliseconds { 1 }).count()));
        return Lightweight::SqlConnection { Lightweight::BuildConnectionString(attributes), settings };
    }

    /// @return The database file.
    [[nodiscard]] std::filesystem::path const& Path() const noexcept
    {
        return m_native.Path();
    }

  private:
    NativeTemporaryDatabase m_native;
};

/// The stored `typeof:quote` text per writing driver, without the read-back comparison in C++ — for values
/// the storage legitimately normalizes.
struct StoredForms
{
    /// `typeof(c) || ':' || quote(c)` of the cell the ODBC driver wrote.
    std::string writtenByOdbc;
    /// `typeof(c) || ':' || quote(c)` of the cell the native driver wrote.
    std::string writtenByNative;
};

namespace CrossDriverDetail
{

/// The table every cross-driver check writes its one value into.
inline constexpr auto TableName = std::string_view { "cross_driver" };

/// The one (nullable) column of @ref TableName.
inline constexpr auto ColumnName = std::string_view { "value" };

/// Creates the table through the migration builder (so the declared type is the one the SQLite formatter emits)
/// on a connection of @p driver, and inserts @p value through `Execute(value)`; closes the connection.
/// @param database The database file.
/// @param driver The writing driver.
/// @param columnType The column's declared type.
/// @param value The value to insert.
template <typename T>
void Write(TemporaryDatabase const& database,
           Lightweight::SqlDriverId driver,
           Lightweight::SqlColumnTypeDefinition const& columnType,
           T const& value)
{
    auto connection = database.Open(driver);
    auto stmt = Lightweight::SqlStatement { connection };
    auto migration = connection.Migration();
    migration.CreateTable(std::string { TableName }).Column(std::string { ColumnName }, columnType);
    for (auto const& sql: migration.GetPlan().ToSql())
        (void) stmt.ExecuteDirect(sql);
    stmt.Prepare(std::format(R"(INSERT INTO "{}" ("{}") VALUES (?))", TableName, ColumnName));
    (void) stmt.Execute(value);
}

/// Reads `typeof(c) || ':' || quote(c)` of the one stored cell through the native driver's @c ReadText, which no
/// leaf binder is involved in.
/// @param database The database file.
/// @return The stored form.
inline std::string StoredForm(TemporaryDatabase const& database)
{
    auto connection = database.Open(Lightweight::SqlDriverId::Sqlite3);
    auto stmt = Lightweight::SqlStatement { connection };
    auto cursor =
        stmt.ExecuteDirect(std::format(R"(SELECT typeof("{0}") || ':' || quote("{0}") FROM "{1}")", ColumnName, TableName));
    REQUIRE(cursor.FetchRow());
    auto form = std::string {};
    stmt.VisitDriver("reading the stored form", [&](Lightweight::Driver::Sqlite3::Statement& native) {
        auto text = std::string_view {};
        auto indicator = Lightweight::SqlIndicator {};
        Lightweight::Driver::Sqlite3::RequireSuccess(
            native, Lightweight::Driver::Sqlite3::ReadText(native, Lightweight::SqlColumnIndex { 1 }, text, &indicator));
        form = text;
    });
    CHECK_FALSE(cursor.FetchRow());
    return form;
}

/// Whether ODBC reads a blob stored in a text column (@c VARCHAR, @c TEXT) as @c SqlVariant into a @c std::string
/// holding the value's SQL literal text (@c X'0102'): the variant takes the column's described type, text, and the
/// SQLite ODBC driver renders the blob as its literal. The bytes are lost (written back, the variant stores text), so
/// the native driver does not copy it: it reads @c SqlBinary by the value's storage class. A blob in a BLOB or
/// VARBINARY column reads as @c SqlBinary on both. Set to @c false once the ODBC path reads such a cell as bytes.
inline constexpr bool OdbcSqliteVariantReadsBlobInTextColumnAsLiteralText = true;

/// Whether ODBC reads a real in an INTEGER column, per row, as something other than the @c double it is: the column's
/// alternative is an integer, and the SQLite ODBC driver either reports the cell as NULL, which the variant then reads
/// again as its text (the Windows build: @c std::string "1.5"), or converts it (expected on the Linux sqliteodbc
/// build: @c int 1, unverified; the test's INFO reports the actual value). The native driver reads it by its storage
/// class, @c double 1.5. Set to @c false once the ODBC path reads the real as a @c double.
inline constexpr bool OdbcSqliteVariantReadsRealInIntegerColumnAsTextOrInt = true;

/// Whether ODBC reads a real in a BOOLEAN column (1.5) as @c SqlVariant into something other than the @c double it is:
/// the column's alternative is @c bool; the Windows build of the SQLite ODBC driver reports the cell as NULL, which the
/// variant reads again as its text "1.5" (measured; from the block prefetch NULL), the Linux build is expected to
/// convert it to 1, @c true (unverified). The native driver reads it by its storage class, @c double 1.5. Set to
/// @c false once the ODBC path reads the real as a @c double.
inline constexpr bool OdbcSqliteVariantReadsRealInBooleanColumnAsTextOrBool = true;

/// Whether ODBC's raw @c GetColumn<SqlVariant> of a SQLite cell its column type cannot convert, on a result set that
/// was already block-prefetched, reads NULL: the block cannot be read again as text, which the per-row read does. Such
/// a cell is one the block binds to a typed C type: text in an INTEGER or BOOLEAN column (@c SQL_C_SBIGINT), and text
/// in a DATE or TIMESTAMP column (@c SQL_C_TYPE_DATE, @c SQL_C_TYPE_TIMESTAMP; RowArrayCursor.cpp). Text in a TIME
/// column is kept: the block binds it as text. Measured on the Windows build of the driver. The documented ODBC limit
/// (docs/data-binder.md); the native driver has no block prefetch and reads the text. Set to @c false once the
/// prefetch keeps such a cell.
inline constexpr bool OdbcSqliteRawPrefetchedVariantReadsUnconvertibleCellAsNull = true;

/// Whether ODBC reads a number at the start of text as the number a number read gives ('12abc' as 12, '1e3' as the int
/// 1), per row (and from the block prefetch for a column described as text): the SQLite ODBC driver converts text to
/// a number with a prefix parse. The native driver reads only text that is one number in full ('1e3' as 1000) and any
/// other text as NULL. Set to @c false once the ODBC path reads such text as NULL.
inline constexpr bool OdbcSqliteReadsNumberAtStartOfText = true;

/// Whether what the SQLite ODBC driver's conversion through @c SQL_C_SBIGINT gives for a cell it cannot hold as an
/// integer depends on the driver's build: a real (1.5) or text that only starts with a number ('12abc') in a column
/// described as integer or bit, which the block prefetch, a @c bool read and the bool or integer alternative of a
/// @c SqlVariant read through @c SQL_C_SBIGINT. The Windows build of the driver answers NULL; the Linux build
/// (Ubuntu's libsqlite3odbc) gives the number truncated toward zero, @c true for 1.5 in a BOOLEAN column read as
/// @c bool (both measured for that cell, which is pinned exactly per platform through
/// @ref IsMeasuredOdbcSqliteSbigintConversion). The cells not yet measured on Linux (1, 12) accept either through
/// @ref IsOdbcSqliteSbigintConversion, and their INFO names the outcome. Set to @c false once the ODBC path reads such
/// a cell as the native driver does.
inline constexpr bool OdbcSqliteSbigintConversionDependsOnDriverBuild = true;

/// Whether ODBC reads text in a column described as text (VARCHAR, TEXT) as a @c bool by a lenient parse through
/// @c SQL_C_BIT: 'true', 'T', 'Y' and '1'..'9' as @c true, any other text ('0', 'no', '') as @c false. The native
/// driver reads text as a NULL @c bool in every column: no text is taken for a @c bool. Set to @c false once the ODBC
/// path reads such text as NULL.
inline constexpr bool OdbcSqliteReadsTextAsBoolLeniently = true;

/// Whether ODBC reads text that starts with a date but is no timestamp (@c '2025-03-14 x', @c '2025-03-14 13:5') as
/// that date when read as @c SqlDate, per row and from the block prefetch alike: the SQLite ODBC driver parses the
/// leading date and ignores the rest. The native driver reads only a well-formed timestamp as its date and fails
/// anything else with @c 22007, so a malformed cell is reported rather than read as a value. Set to @c false once the
/// ODBC path rejects such text (the pinning test in CrossDriverTests.cpp then inverts as well).
inline constexpr bool OdbcSqliteDateReadsMalformedTimestampTextAsItsDate = true;

/// Whether a column declared with a type name outside the native declared-type table (the names the SQLite formatter
/// emits), such as @c INT, @c NUMERIC, @c DOUBLE or @c CLOB, reads as @c SqlVariant by the storage class of its value
/// natively, while the ODBC driver maps more names (an @c INT holding 5 is @c long @c long natively, @c int through
/// ODBC). A deliberate limit of the table, not an artefact: set to @c false only if the table grows to the ODBC
/// driver's names.
inline constexpr bool UnlistedDeclaredTypeReadsByStorageClassNatively = true;

/// @return Whether @p value is SQL NULL: a disengaged optional or a NULL @c SqlVariant; never for any other type.
template <typename T>
[[nodiscard]] bool IsNullValue(T const& value)
{
    if constexpr (Lightweight::IsSpecializationOf<std::optional, T>)
        return !value.has_value();
    else if constexpr (std::same_as<T, Lightweight::SqlVariant>)
        return value.IsNull();
    else
        return false;
}

/// Reads the one stored value through a connection of @p driver, through @c GetColumn(index, T*) (CHECKing that
/// it reports NULL exactly for a NULL value), through the value-returning @c GetColumn<T>(index), and through a
/// bound output column, and CHECKs each against @p expected. Each target starts out as @p poison, a value that
/// differs from @p expected, so a read that writes nothing into it cannot pass.
/// @param database The database file.
/// @param driver The reading driver.
/// @param expected The value written.
/// @param poison The target's value before the read.
/// @param boundOutput Whether @p driver reads through a bound output column at all: ODBC has none for a few types
///        (SqlDynamicNumeric), and only that one read is then skipped.
template <typename T>
void CheckReadBack(TemporaryDatabase const& database,
                   Lightweight::SqlDriverId driver,
                   T const& expected,
                   T const& poison,
                   bool boundOutput = true)
{
    auto const query = std::format(R"(SELECT "{}" FROM "{}")", ColumnName, TableName);
    auto connection = database.Open(driver);
    {
        INFO("read through GetColumn");
        auto stmt = Lightweight::SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(query);
        REQUIRE(cursor.FetchRow());
        // A NULL makes the target its empty value on both drivers, on the per-row and the block-prefetched path.
        auto actual = poison;
        auto const notNull = cursor.GetColumn(1, &actual);
        CHECK(notNull == !IsNullValue(expected));
        CHECK(actual == expected);
        CHECK_FALSE(cursor.FetchRow());
    }
    {
        INFO("read through the value-returning GetColumn<T>");
        auto stmt = Lightweight::SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(query);
        REQUIRE(cursor.FetchRow());
        auto const actual = cursor.GetColumn<T>(1);
        CHECK(actual == expected);
        CHECK_FALSE(cursor.FetchRow());
    }
    if (boundOutput)
    {
        INFO("read through a bound output column");
        auto stmt = Lightweight::SqlStatement { connection };
        auto cursor = stmt.ExecuteDirect(query);
        auto actual = poison;
        cursor.BindOutputColumns(&actual); // bound once, before the first fetch, on both drivers
        REQUIRE(cursor.FetchRow());
        CHECK(actual == expected);
        CHECK_FALSE(cursor.FetchRow());
    }
}

/// The two drivers, the order in which a check runs through them: the native one first. A leg that needs the ODBC SQLite
/// driver SKIPs the test when the environment file has no @c sqlite3 entry, and a SKIP ends the test, so the native leg
/// must already have run by then: only the ODBC leg is lost.
inline constexpr auto Drivers = std::array { Lightweight::SqlDriverId::Sqlite3, Lightweight::SqlDriverId::Odbc };

/// @return The driver that is not @p driver.
constexpr Lightweight::SqlDriverId OtherDriver(Lightweight::SqlDriverId driver) noexcept
{
    return driver == Lightweight::SqlDriverId::Odbc ? Lightweight::SqlDriverId::Sqlite3 : Lightweight::SqlDriverId::Odbc;
}

/// SKIPs the test when the test environment file has no @c sqlite3 entry to open ODBC connections with.
inline void RequireOdbcSqlite()
{
    if (!SqlTestFixture::OdbcSqliteConnectionString("probe.db"))
        SKIP("no sqlite3 entry in the test environment file");
}

} // namespace CrossDriverDetail

/// The stored `typeof:quote` text of @p value written into a column of @p columnType, once per writing driver.
/// SKIPs when .test-env.yml has no `sqlite3` entry.
/// @param columnType The column's declared type.
/// @param value The value to write.
/// @return The stored form per writing driver.
template <typename T>
[[nodiscard]] StoredForms StoredFormsOf(Lightweight::SqlColumnTypeDefinition const& columnType, T const& value)
{
    CrossDriverDetail::RequireOdbcSqlite();
    auto forms = StoredForms {};
    for (auto const writer: CrossDriverDetail::Drivers)
    {
        auto const database = TemporaryDatabase {};
        CrossDriverDetail::Write(database, writer, columnType, value);
        (writer == Lightweight::SqlDriverId::Odbc ? forms.writtenByOdbc : forms.writtenByNative) =
            CrossDriverDetail::StoredForm(database);
    }
    return forms;
}

/// Writes @p value through one driver into a fresh database file, closes it, reads it back through the other
/// driver, for both directions, and CHECKs: (1) the value read equals @p value in both directions, read once
/// through GetColumn and once through a bound output column (bound once), each into a target
/// that holds @p other before the read; (2) `typeof(c) || ':' || quote(c)` of the stored cell is identical whichever
/// driver wrote it. (2) is the proof of "same on-disk representation". The two connections are never open at the
/// same time. SKIPs when .test-env.yml has no `sqlite3` entry.
/// @param columnType The column's declared type.
/// @param value The value to write and expect back.
/// @param other A value that differs from @p value: what the read targets hold before the read.
/// @param odbcHasBoundOutput False for a type whose ODBC binder has no bound output column (SqlDynamicNumeric): the
///        ODBC read through one is skipped, every other read and check stays.
/// @param location The caller, shown with a failure.
template <typename T>
void CheckCrossDriverRoundTrip(Lightweight::SqlColumnTypeDefinition const& columnType,
                               T const& value,
                               T const& other,
                               bool odbcHasBoundOutput,
                               std::source_location location = std::source_location::current())
{
    CrossDriverDetail::RequireOdbcSqlite();
    INFO(std::format("CheckCrossDriverRoundTrip<{}> called from {}:{}",
                     Reflection::TypeNameOf<T>,
                     location.file_name(),
                     location.line()));
    REQUIRE_FALSE(other == value);
    auto forms = StoredForms {};
    for (auto const writer: CrossDriverDetail::Drivers)
    {
        auto const reader = CrossDriverDetail::OtherDriver(writer);
        INFO(std::format(
            "written by {}, read by {}", Lightweight::Driver::NameOf(writer), Lightweight::Driver::NameOf(reader)));
        auto const database = TemporaryDatabase {};
        CrossDriverDetail::Write(database, writer, columnType, value);
        (writer == Lightweight::SqlDriverId::Odbc ? forms.writtenByOdbc : forms.writtenByNative) =
            CrossDriverDetail::StoredForm(database);
        CrossDriverDetail::CheckReadBack(
            database, reader, value, other, odbcHasBoundOutput || reader != Lightweight::SqlDriverId::Odbc);
    }
    INFO("stored form (typeof:quote) per writing driver");
    CHECK(forms.writtenByOdbc == forms.writtenByNative);
}

/// @ref CheckCrossDriverRoundTrip for a type that has a bound output column on both drivers.
/// @param columnType The column's declared type.
/// @param value The value to write and expect back.
/// @param other A value that differs from @p value.
/// @param location The caller, shown with a failure.
template <typename T>
void CheckCrossDriverRoundTrip(Lightweight::SqlColumnTypeDefinition const& columnType,
                               T const& value,
                               T const& other,
                               std::source_location location = std::source_location::current())
{
    CheckCrossDriverRoundTrip(columnType, value, other, true, location);
}

/// A value of @p T that differs from @p value, where one is trivially at hand: the other truth value, 1 (or 0 when
/// @p value is 1) for the other arithmetic types, and an empty optional for an engaged one or the reverse.
/// @param value The value to differ from.
/// @return The different value.
template <typename T>
[[nodiscard]] T DifferentValue(T const& value)
{
    if constexpr (std::same_as<T, bool>)
        return !value;
    else if constexpr (std::is_arithmetic_v<T>)
        return value == T { 1 } ? T { 0 } : T { 1 };
    else if constexpr (Lightweight::IsSpecializationOf<std::optional, T>)
        return value.has_value() ? T {} : T { DifferentValue(typename T::value_type {}) };
    else
        static_assert(sizeof(T) == 0, "no DifferentValue for this type: pass the different value explicitly");
}

/// @ref CheckCrossDriverRoundTrip with the different value derived by @ref DifferentValue.
/// @param columnType The column's declared type.
/// @param value The value to write and expect back.
/// @param location The caller, shown with a failure.
template <typename T>
void CheckCrossDriverRoundTrip(Lightweight::SqlColumnTypeDefinition const& columnType,
                               T const& value,
                               std::source_location location = std::source_location::current())
{
    CheckCrossDriverRoundTrip(columnType, value, DifferentValue(value), location);
}

/// Writes @p value natively into a one-column table of @p columnType on a fresh database file, and reads it back
/// natively through the value-returning @c GetColumn<T>: the native driver alone, for values the ODBC driver
/// cannot carry (an embedded NUL, say).
/// @param columnType The column's declared type.
/// @param value The value to write.
/// @return The value read back.
template <typename T>
[[nodiscard]] T NativeRoundTrip(Lightweight::SqlColumnTypeDefinition const& columnType, T const& value)
{
    auto const database = TemporaryDatabase {};
    CrossDriverDetail::Write(database, Lightweight::SqlDriverId::Sqlite3, columnType, value);
    auto connection = database.Open(Lightweight::SqlDriverId::Sqlite3);
    auto stmt = Lightweight::SqlStatement { connection };
    auto cursor = stmt.ExecuteDirect(
        std::format(R"(SELECT "{}" FROM "{}")", CrossDriverDetail::ColumnName, CrossDriverDetail::TableName));
    REQUIRE(cursor.FetchRow());
    auto result = cursor.GetColumn<T>(1);
    CHECK_FALSE(cursor.FetchRow());
    return result;
}

namespace CrossDriverDetail
{

/// @return The index of the first alternative of @p Variant that is @p A; the alternative count when none is.
template <typename A, typename... Alternatives>
consteval std::size_t AlternativeIndex(std::type_identity<std::variant<Alternatives...>> /*variant*/) noexcept
{
    constexpr auto matches = std::array { std::same_as<A, Alternatives>... };
    return static_cast<std::size_t>(std::ranges::find(matches, true) - matches.begin());
}

/// Reads the one cell @p query yields as @c SqlVariant through a connection of @p driver.
/// @param database The database file.
/// @param driver The reading driver.
/// @param query The query, yielding one row of one column.
/// @param prefetchDepth The connection's prefetch depth: 1 reads per row, where the ODBC overload reads a cell its
///                      column type cannot convert again as text; the default depth reads from the ODBC block prefetch
///                      where the result set allows it, which cannot
///                      (OdbcSqliteRawPrefetchedVariantReadsUnconvertibleCellAsNull). The native driver has no block
///                      prefetch.
/// @return The variant read.
inline Lightweight::SqlVariant ReadVariant(TemporaryDatabase const& database,
                                           Lightweight::SqlDriverId driver,
                                           std::string const& query,
                                           std::size_t prefetchDepth = 1)
{
    auto connection = database.Open(driver);
    connection.SetDefaultPrefetchDepth(prefetchDepth);
    auto stmt = Lightweight::SqlStatement { connection };
    auto cursor = stmt.ExecuteDirect(query);
    REQUIRE(cursor.FetchRow());
    auto variant = cursor.GetColumn<Lightweight::SqlVariant>(1);
    CHECK_FALSE(cursor.FetchRow());
    return variant;
}

/// Reads the one stored cell as @c SqlVariant through a connection of @p driver and returns its @c value.index().
/// @param database The database file.
/// @param driver The reading driver.
/// @return The index of the alternative read.
/// @param prefetchDepth The connection's prefetch depth (see @ref ReadVariant).
inline std::size_t ReadVariantIndex(TemporaryDatabase const& database,
                                    Lightweight::SqlDriverId driver,
                                    std::size_t prefetchDepth = 1)
{
    return ReadVariant(database, driver, std::format(R"(SELECT "{}" FROM "{}")", ColumnName, TableName), prefetchDepth)
        .value.index();
}

} // namespace CrossDriverDetail

/// The index of alternative @p A in @c SqlVariant::InnerType.
template <typename A>
inline constexpr std::size_t VariantIndex =
    CrossDriverDetail::AlternativeIndex<A>(std::type_identity<Lightweight::SqlVariant::InnerType> {});

/// The variant alternative read from a column of a given type holding a given value, per reading driver.
struct VariantIndexes
{
    /// The @c value.index() of the @c SqlVariant read through ODBC, per row.
    std::size_t odbc;
    /// The @c value.index() of the @c SqlVariant read through ODBC at the default prefetch depth.
    std::size_t odbcPrefetched;
    /// The @c value.index() of the @c SqlVariant read through the native driver.
    std::size_t native;
};

/// The @c SqlVariant read from one cell, per reading driver.
struct Variants
{
    /// Read through ODBC, per row.
    Lightweight::SqlVariant odbc;
    /// Read through ODBC at the default prefetch depth.
    Lightweight::SqlVariant odbcPrefetched;
    /// Read through the native driver.
    Lightweight::SqlVariant native;
};

/// Runs @p setupSql natively on a fresh database file, closes it, then reads the one row of `SELECT "c" FROM "t"` as
/// @c SqlVariant through an ODBC connection and, after closing that, through a native one.
/// SKIPs when .test-env.yml has no `sqlite3` entry.
/// @param setupSql Creates table @c t and inserts one row into its column @c c.
/// @return The variant read through each driver.
[[nodiscard]] inline Variants VariantsOf(std::string_view setupSql)
{
    CrossDriverDetail::RequireOdbcSqlite();
    auto const database = TemporaryDatabase { setupSql };
    auto const query = std::string { R"(SELECT "c" FROM "t")" };
    auto odbc = CrossDriverDetail::ReadVariant(database, Lightweight::SqlDriverId::Odbc, query);
    auto odbcPrefetched =
        CrossDriverDetail::ReadVariant(database, Lightweight::SqlDriverId::Odbc, query, Lightweight::PrefetchDepthDefault);
    auto native = CrossDriverDetail::ReadVariant(database, Lightweight::SqlDriverId::Sqlite3, query);
    return Variants { .odbc = std::move(odbc), .odbcPrefetched = std::move(odbcPrefetched), .native = std::move(native) };
}

/// @return Whether @p actual holds the same alternative as @p expected, with the same value.
[[nodiscard]] inline bool SameVariant(Lightweight::SqlVariant const& actual, Lightweight::SqlVariant const& expected)
{
    return actual.value.index() == expected.value.index() && actual == expected;
}

/// @param outcome What a read through ODBC gave: "NULL", the value, or "error <SQLSTATE>".
/// @param truncated What the read gives where the driver truncates the cell toward zero (@c "1", @c "12", @c "true").
/// @return Whether @p outcome is one of the outcomes of @ref OdbcSqliteSbigintConversionDependsOnDriverBuild: NULL, or
///         @p truncated.
[[nodiscard]] inline bool IsOdbcSqliteSbigintConversion(std::string_view outcome, std::string_view truncated)
{
    return outcome == "NULL" || outcome == truncated;
}

/// Whether @p outcome is the measured outcome of a conversion of @ref OdbcSqliteSbigintConversionDependsOnDriverBuild,
/// for a cell measured on Windows and Linux (1.5 in a BOOLEAN column read as @c bool): NULL with the Windows build of
/// the SQLite ODBC driver, the truncated value with the Linux build (Ubuntu's libsqlite3odbc). On any other platform
/// (macOS) nothing is measured, so either is accepted.
/// @param outcome What the read gave.
/// @param truncated What the read gives where the driver truncates the cell toward zero.
/// @return Whether @p outcome is what this platform's driver build gives.
[[nodiscard]] inline bool IsMeasuredOdbcSqliteSbigintConversion(std::string_view outcome,
                                                                [[maybe_unused]] std::string_view truncated)
{
#if defined(_WIN32)
    return outcome == "NULL";
#elif defined(__linux__)
    return outcome == truncated;
#else
    return IsOdbcSqliteSbigintConversion(outcome, truncated);
#endif
}

/// Whether this build runs under AddressSanitizer.
#if defined(__SANITIZE_ADDRESS__)
inline constexpr bool UnderAddressSanitizer = true;
#elif defined(__has_feature)
    #if __has_feature(address_sanitizer)
inline constexpr bool UnderAddressSanitizer = true;
    #else
inline constexpr bool UnderAddressSanitizer = false;
    #endif
#else
inline constexpr bool UnderAddressSanitizer = false;
#endif

/// @param outcome What a @c SqlVariant read through ODBC gave.
/// @param truncated The variant where the driver truncates the cell toward zero (@c int 1, @c true).
/// @return Whether @p outcome is one of the outcomes of @ref OdbcSqliteSbigintConversionDependsOnDriverBuild: NULL, or
///         @p truncated.
[[nodiscard]] inline bool IsOdbcSqliteSbigintConversion(Lightweight::SqlVariant const& outcome,
                                                        Lightweight::SqlVariant const& truncated)
{
    return outcome.IsNull() || SameVariant(outcome, truncated);
}

/// Writes @p value natively into a one-column table of @p columnType on a fresh database file, closes it, then reads
/// the cell as @c SqlVariant through an ODBC connection and, after closing that, through a native one.
/// SKIPs when .test-env.yml has no `sqlite3` entry.
/// @param columnType The column's declared type.
/// @param value The value to write.
/// @return The @c value.index() read through each driver.
template <typename T>
[[nodiscard]] VariantIndexes VariantIndexesOf(Lightweight::SqlColumnTypeDefinition const& columnType, T const& value)
{
    CrossDriverDetail::RequireOdbcSqlite();
    auto const database = TemporaryDatabase {};
    CrossDriverDetail::Write(database, Lightweight::SqlDriverId::Sqlite3, columnType, value);
    auto const odbc = CrossDriverDetail::ReadVariantIndex(database, Lightweight::SqlDriverId::Odbc);
    auto const odbcPrefetched =
        CrossDriverDetail::ReadVariantIndex(database, Lightweight::SqlDriverId::Odbc, Lightweight::PrefetchDepthDefault);
    auto const native = CrossDriverDetail::ReadVariantIndex(database, Lightweight::SqlDriverId::Sqlite3);
    return VariantIndexes { .odbc = odbc, .odbcPrefetched = odbcPrefetched, .native = native };
}

namespace CrossDriverDetail
{

using SchemaTestSupport::FindNamed;
using SchemaTestSupport::NamesOf;
using SchemaTestSupport::SchemaText;

/// Adds "<where>.<field>: odbc <a>, native <b>" to @p differences when @p odbc and @p native differ as text.
template <typename T>
void AddSchemaDifference(
    std::vector<std::string>& differences, std::string_view where, std::string_view field, T const& odbc, T const& native)
{
    auto odbcText = SchemaText(odbc);
    auto nativeText = SchemaText(native);
    if (odbcText != nativeText)
        differences.push_back(
            std::format("{}{}{}: odbc {}, native {}", where, where.empty() ? "" : ".", field, odbcText, nativeText));
}

/// Adds the differences of two readings of one column, field by field.
inline void AddColumnDifferences(std::vector<std::string>& differences,
                                 std::string_view where,
                                 Lightweight::SqlSchema::Column const& odbc,
                                 Lightweight::SqlSchema::Column const& native)
{
    AddSchemaDifference(differences, where, "type", odbc.type, native.type);
    AddSchemaDifference(differences,
                        where,
                        "dialectDependantTypeString",
                        odbc.dialectDependantTypeString,
                        native.dialectDependantTypeString);
    AddSchemaDifference(differences, where, "isNullable", odbc.isNullable, native.isNullable);
    AddSchemaDifference(differences, where, "isUnique", odbc.isUnique, native.isUnique);
    AddSchemaDifference(differences, where, "size", odbc.size, native.size);
    AddSchemaDifference(differences, where, "decimalDigits", odbc.decimalDigits, native.decimalDigits);
    AddSchemaDifference(differences, where, "isAutoIncrement", odbc.isAutoIncrement, native.isAutoIncrement);
    AddSchemaDifference(differences, where, "isPrimaryKey", odbc.isPrimaryKey, native.isPrimaryKey);
    AddSchemaDifference(differences, where, "isForeignKey", odbc.isForeignKey, native.isForeignKey);
    AddSchemaDifference(differences, where, "foreignKeyConstraint", odbc.foreignKeyConstraint, native.foreignKeyConstraint);
    AddSchemaDifference(differences, where, "defaultValue", odbc.defaultValue, native.defaultValue);
}

/// Adds the differences of two readings of one table: its fields, then its columns matched by name.
inline void AddTableDifferences(std::vector<std::string>& differences,
                                Lightweight::SqlSchema::Table const& odbc,
                                Lightweight::SqlSchema::Table const& native)
{
    auto const& where = odbc.name;
    AddSchemaDifference(differences, where, "schema", odbc.schema, native.schema);
    AddSchemaDifference(differences, where, "columns", NamesOf(odbc.columns), NamesOf(native.columns));
    AddSchemaDifference(differences, where, "primaryKeys", odbc.primaryKeys, native.primaryKeys);
    AddSchemaDifference(differences, where, "foreignKeys", odbc.foreignKeys, native.foreignKeys);
    AddSchemaDifference(differences, where, "externalForeignKeys", odbc.externalForeignKeys, native.externalForeignKeys);
    AddSchemaDifference(differences, where, "indexes", odbc.indexes, native.indexes);
    for (auto const& column: odbc.columns)
        if (auto const* other = FindNamed(native.columns, column.name))
            AddColumnDifferences(differences, std::format("{}.{}", where, column.name), column, *other);
}

} // namespace CrossDriverDetail

/// Every difference between two schema readings of one database, as "<table>[.<column>].<field>: odbc <a>, native <b>"
/// (tables matched by name, columns by name, everything else compared in order), field by field over Table and Column.
/// The name lists are compared in order too: "(tables)" for the tables, "<table>.columns" for a table's columns.
/// @param odbc The schema read through ODBC.
/// @param native The schema read through the native driver.
/// @return The differences; empty when the readings agree.
[[nodiscard]] inline std::vector<std::string> SchemaDifferences(Lightweight::SqlSchema::TableList const& odbc,
                                                                Lightweight::SqlSchema::TableList const& native)
{
    auto differences = std::vector<std::string> {};
    CrossDriverDetail::AddSchemaDifference(
        differences, "", "(tables)", CrossDriverDetail::NamesOf(odbc), CrossDriverDetail::NamesOf(native));
    for (auto const& table: odbc)
        if (auto const* other = CrossDriverDetail::FindNamed(native, table.name))
            CrossDriverDetail::AddTableDifferences(differences, table, *other);
    return differences;
}

/// Reads the whole schema of @p database through @p driver (ReadAllTables(stmt, "", "")), the connection closed after.
/// @param database The database to read.
/// @param driver The driver to read it through.
/// @return The tables.
[[nodiscard]] inline Lightweight::SqlSchema::TableList SchemaThrough(TemporaryDatabase const& database,
                                                                     Lightweight::SqlDriverId driver)
{
    auto connection = database.Open(driver);
    auto stmt = Lightweight::SqlStatement { connection };
    return Lightweight::SqlSchema::ReadAllTables(stmt, "", "");
}

/// Checks @p differences against @p justified: exactly equal where the Windows measurements apply
/// (OdbcSqliteWindowsMeasurementsApply); elsewhere each difference outside @p justified is reported with WARN.
/// @param differences What @ref SchemaDifferences found.
/// @param justified The differences that are ODBC driver artefacts or documented native rules.
inline void CheckSchemaParity(std::vector<std::string> const& differences, std::span<std::string_view const> justified)
{
    auto const isJustified = [justified](std::string const& difference) {
        return std::ranges::find(justified, std::string_view { difference }) != justified.end();
    };
    for (auto const& difference: differences)
    {
        if (isJustified(difference))
            continue;
        if constexpr (OdbcSqliteWindowsMeasurementsApply)
            FAIL_CHECK(std::format("unjustified schema difference: {}", difference));
        else
            WARN(std::format("schema difference this build of the SQLite ODBC driver gives: {}", difference));
    }
    if constexpr (OdbcSqliteWindowsMeasurementsApply)
        for (auto const& expected: justified)
            if (std::ranges::find(differences, expected) == differences.end())
                FAIL_CHECK(std::format("justified schema difference no longer measured: {}", expected));
}
