// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../../Api.hpp"
#include "../../SqlBindingTypes.hpp"
#include "../../SqlError.hpp"
#include "../Concept.hpp"
#include "Connection.hpp"
#include "Handles.hpp"

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

/// @file
/// The statement operations of the SQLite3 driver: the statement half of the @ref Lightweight::Driver::SqlDriver
/// concept, and the typed bind and read functions the leaf data binders call instead of SQLite's own.
///
/// A @ref Lightweight::Driver::Sqlite3::Statement is one pointer to a driver-owned @c StatementState (private
/// @c State.hpp), registered with its connection's state. SQLite yields the first row on the first step; the
/// driver hides that: @ref Lightweight::Driver::Sqlite3::Execute keeps that row pending and the first
/// @ref Lightweight::Driver::Sqlite3::Fetch hands it out.
///
/// Every failure is captured in the statement's state when it happens, so
/// @ref Lightweight::Driver::Sqlite3::Diagnose reports the statement's own failure even after another statement
/// of the same connection succeeded. A statement whose connection is closed (or not open yet) answers @c Error
/// with SQLSTATE @c 08003 to every operation that returns a @c Lightweight::SqlResult.
///
/// Parameters and columns are 1-based throughout.

namespace Lightweight
{
template <typename>
struct SqlDataBinder;

class SqlDataBinderCallback;
} // namespace Lightweight

namespace Lightweight::Driver::Sqlite3
{

// {{{ The statement half of the SqlDriver concept

/// @brief Creates a statement state registered with @p connection's state.
///
/// Works on a connection that is allocated but not connected yet: the statement then answers @c Error
/// @c 08003 to everything until the connection is open. A @p stmt that already has a state keeps its memory,
/// but is reset to a new statement's state — prepared statement finalized, readers, bindings, error and row
/// forgotten — and registered with @p connection instead.
///
/// @param connection The connection; it must be allocated.
/// @param stmt Receives the state.
/// @return @c Success; @c Error when @p connection has no state or memory ran out (@p stmt is then unchanged).
[[nodiscard]] LIGHTWEIGHT_API SqlResult Allocate(Connection const& connection, Statement& stmt) noexcept;

/// @brief Finalizes the prepared statement, unregisters the state from its connection and destroys it; leaves
/// @p stmt empty. An orphaned state (its connection closed) is just destroyed; an empty @p stmt is left alone.
///
/// Statements of an @c ExecuteDirect text still pending are run first, as @c DiscardResults does, so freeing a
/// statement whose text is not exhausted runs the rest of it rather than dropping it. A statement of it that fails
/// stops the text; its diagnostics are reported to the @c SqlLogger (@c OnError), since this function returns nothing.
/// @param stmt The statement.
LIGHTWEIGHT_API void Free(Statement& stmt) noexcept;

/// @brief Gives up a statement whose connection session ended (the connection was closed or connected again),
/// and leaves @p stmt empty.
///
/// Usually ending the session finalized the native statement and orphaned the state, which the statement still owns.
/// The state may also still be attached to an open database (that of a moved-from @c SqlConnection, now owned by
/// another): this is @c Free without running a pending @c ExecuteDirect text — the rest is dropped unrun, so
/// nothing of the connection is touched.
/// @param stmt The statement; may be empty.
LIGHTWEIGHT_API void Abandon(Statement& stmt) noexcept;

/// @brief Prepares @p query (@c sqlite3_prepare_v3), finalizing what the statement held before.
///
/// Statements of an earlier @c ExecuteDirect text still pending are run first, as @c DiscardResults does.
/// Prepares exactly one statement, since a prepared statement has one parameter set: text holding a further
/// statement after the first is @c Error @c 42000 ("Prepare() takes one statement"); blanks, comments and
/// semicolons after it are not one. Text holding no statement at all prepares nothing and succeeds. SQLite stops
/// parsing at a NUL character: text left after one is @c Error @c 42000 ("the SQL text holds a NUL character").
/// A statement with more than 32767 parameters or result columns (what the @c std::int16_t counts can report)
/// is @c Error @c HY000. Registered output-column readers survive it, as @c SQLBindCol bindings do: the owner
/// unbinds them (@c UnbindColumns).
///
/// @param stmt The statement.
/// @param query The SQL text, UTF-8.
/// @param wideQueryText Ignored: SQLite takes UTF-8.
/// @return @c Success, or @c Error with the failure captured for @c Diagnose.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Prepare(Statement& stmt, std::string_view query, bool wideQueryText);

/// @brief Executes the prepared statement with the bound parameters.
///
/// Resets a statement that was stepped, then steps once. A statement with result columns keeps the first row
/// pending, for @c Fetch to hand out first. A statement without result columns runs to completion, records
/// its change count (@c NumRowsAffected) and is reset.
///
/// Every parameter must have been bound since the bindings were last cleared, else @c Error @c 07002 naming the
/// first unbound one (an unbound parameter is never a silent NULL; @c BindNull binds NULL on purpose). The
/// bindings stay across executions, as on ODBC, until @c ResetParameters or the next prepare: a statement bound
/// once executes again with the same values, and binding one parameter again changes only that one. The text and
/// blob bytes bound to a statement without result columns are referenced, so they must stay alive and unchanged as
/// long as the binding is executed; a statement with result columns copied them. A bind that fails leaves its
/// parameter unbound. With
/// numbered parameters SQLite counts up to the largest index (@c ?5 alone is 5 parameters): every index up to it
/// must be bound, gaps included (to NULL, say).
///
/// @param stmt The statement.
/// @return @c Success (never @c NoData), or @c Error with the failure captured for @c Diagnose.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Execute(Statement& stmt) noexcept;

/// @brief Runs the statements of @p query in order, each prepared and executed as @c Prepare and
/// @c Execute do.
///
/// Statements of an earlier text still pending are run first, as @c DiscardResults does. A statement without
/// result columns runs to completion at once; the first with result columns becomes the current result set and
/// the rest of the text is kept (a copy the statement owns) for @c MoreResults. A failing statement stops the
/// text: its error is returned and the statements after it do not run. The text takes no parameters: a statement
/// of it that has some fails with @c 07002. Text holding no statement succeeds without executing anything. Text
/// holding a NUL character fails with @c 42000 before any of it runs.
///
/// @param stmt The statement.
/// @param query The SQL text, UTF-8: any number of statements.
/// @param wideQueryText Ignored: SQLite takes UTF-8.
/// @return @c Success, or @c Error with the failure captured for @c Diagnose.
[[nodiscard]] LIGHTWEIGHT_API SqlResult ExecuteDirect(Statement& stmt, std::string_view query, bool wideQueryText);

/// @brief Makes the next row the current one and runs the registered readers on it in column order.
///
/// The row @c Execute left pending comes first. A reader that fails stops the row: the result is @c Error,
/// @c Diagnose reports the reader's diagnostic, and the row stays current, so its columns can still be read. A
/// reader that throws (a binder running out of memory, a user's binder refusing a value) fails the same way: the
/// exception is caught and kept as the diagnostic — a @c SqlException's own, @c HY001 for @c std::bad_alloc,
/// @c HY000 with the message of any other exception — and the statement stays usable.
///
/// @param stmt The statement.
/// @return @c Success on a row; @c NoData past the last row (and again on every further call); @c Error with
///         @c 24000 when the statement has no result set, else with the failure captured for @c Diagnose.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Fetch(Statement& stmt) noexcept;

/// @brief Moves to the next result set of an @c ExecuteDirect text: closes the current one and runs the
/// pending rest of the text as @c ExecuteDirect runs a text.
/// @param stmt The statement.
/// @return @c Success when a further statement with result columns became current; @c NoData when the text is
///         exhausted; @c Error when a statement of it failed (the statements after it do not run), and @c Error
///         @c 08003 on a statement whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult MoreResults(Statement& stmt) noexcept;

/// @brief Closes the cursor: resets the statement (bindings stay). The pending rest of an @c ExecuteDirect
/// text stays pending, for @c MoreResults. Nothing on an orphaned statement.
/// @param stmt The statement.
LIGHTWEIGHT_API void CloseCursor(Statement& stmt) noexcept;

/// @brief Discards the pending results: resets the statement (bindings stay) and runs the pending rest of an
/// @c ExecuteDirect text to its end or its first failing statement, dropping that failure (@c Diagnose keeps
/// reporting what it reported before). Nothing on an orphaned statement, whose pending text was dropped unrun.
/// @param stmt The statement.
LIGHTWEIGHT_API void DiscardResults(Statement& stmt) noexcept;

/// @brief Forgets every registered output reader (@c RegisterOutputReader).
/// @param stmt The statement.
/// @return @c Success; @c Error @c 08003 on a statement whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult UnbindColumns(Statement& stmt) noexcept;

/// @brief Clears the parameter bindings (@c sqlite3_clear_bindings): every parameter is NULL until bound again.
/// @param stmt The statement.
/// @return @c Success; @c Error @c 08003 on a statement whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult ResetParameters(Statement& stmt) noexcept;

/// @brief Nothing: this driver has no parameter arrays.
/// @param stmt The statement.
LIGHTWEIGHT_API void ResetParameterArrays(Statement& stmt) noexcept;

/// @brief The number of result columns of the prepared statement (@c sqlite3_column_count).
/// @param stmt The statement.
/// @param count Receives the count; 0 when nothing is prepared. SQLite caps it at 32767.
/// @return @c Success; @c Error @c 08003 on a statement whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult NumResultColumns(Statement const& stmt, std::int16_t& count) noexcept;

/// @brief The number of parameters of the prepared statement (@c sqlite3_bind_parameter_count).
/// @param stmt The statement.
/// @param count Receives the count (the largest parameter index); 0 when nothing is prepared. @c Prepare refuses
///              a statement with more than 32767 parameters, so it always fits.
/// @return @c Success; @c Error @c 08003 on a statement whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult NumParameters(Statement const& stmt, std::int16_t& count) noexcept;

/// @brief The number of rows the statement's last execution changed, known once that execution completed.
///
/// A statement without result columns completes inside @c Execute. A statement with result columns completes
/// when @c Execute or @c Fetch steps past its last row: an @c INSERT / @c UPDATE / @c DELETE with
/// @c RETURNING has written all its rows on the first step, but SQLite reports the count only at completion, so
/// it reads 0 until @c Fetch returned @c NoData. The count is @c sqlite3_changes64 when the connection's total
/// change count moved during the execution, else 0: a DDL statement, transaction control, a @c PRAGMA or a
/// @c SELECT reads 0, not the count of an earlier statement. After an @c ExecuteDirect text of several
/// statements (and after @c MoreResults) it is the count of the last statement of the text that completed,
/// also when a later statement of it failed.
///
/// @param stmt The statement.
/// @param count Receives the count; 0 before the execution completed.
/// @return @c Success; @c Error @c 08003 on a statement whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult NumRowsAffected(Statement const& stmt, std::ptrdiff_t& count) noexcept;

/// @brief The type of result column @p column.
///
/// A column declared with a type name the SQLite formatter emits has the type the SQLite ODBC driver reports for
/// that name (the name is matched in any case, without its "(size)"; @c DECIMAL, @c GUID and the character types
/// report @c WVarChar, @c TEXT @c WLongVarChar, @c REAL @c Double, @c BLOB @c Binary). Any other column (an
/// expression, or a type name the table lacks) has the type of the storage class of its value in the row at hand
/// (the pending or the current one): @c Integer is @c BigInt, @c Float @c Double, @c Text @c VarChar, @c Blob
/// @c VarBinary, and @c Null (or no row at hand) @c Unknown.
/// @param stmt The statement.
/// @param column The column.
/// @return The type; the diagnostics for an out-of-range column (@c 07009) or a closed connection (@c 08003).
[[nodiscard]] LIGHTWEIGHT_API std::expected<SqlResultColumnType, SqlErrorInfo> ColumnType(Statement const& stmt,
                                                                                          SqlColumnIndex column);

/// @brief Accepts a query timeout and stores nothing: as on the ODBC SQLite path it is not enforced.
/// @param stmt The statement.
/// @param timeout The timeout.
/// @return @c Success; @c Error @c 08003 on a statement whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult SetQueryTimeout(Statement& stmt, std::chrono::seconds timeout) noexcept;

/// @brief The query timeout: always none.
/// @param stmt The statement.
/// @param timeout Receives 0.
/// @return @c Success; @c Error @c 08003 on a statement whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult QueryTimeout(Statement const& stmt, std::chrono::seconds& timeout) noexcept;

/// @brief The diagnostics of the statement's last failure, captured in its state when the failing call
/// returned (never read later from the connection, where another statement may have replaced it).
/// @param stmt The statement.
/// @return The diagnostics; value-initialized fields when nothing failed since the last @c Prepare;
///         @c 08003 for a statement without state.
[[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo Diagnose(Statement const& stmt);

/// @brief Throws unless @p result is a success, as @c Driver::ClassifyResult decides from @c Diagnose:
/// @c std::invalid_argument for @c 07009, @c SqlException for any other failure.
/// @param stmt The statement @p result came from.
/// @param result The result to check.
/// @param location Where the check originated, for the message of @c std::invalid_argument.
LIGHTWEIGHT_API void RequireSuccess(Statement const& stmt,
                                    SqlResult result,
                                    std::source_location location = std::source_location::current());

/// @brief The non-throwing verdict on @p result; this driver has no fault seam, so nothing is ever injected.
/// @param stmt The statement @p result came from.
/// @param result The result to check.
/// @param location Where the check originated (unused).
/// @return @c { Succeeded(result), std::nullopt }.
[[nodiscard]] inline ::Lightweight::Driver::CallOutcome CheckResult([[maybe_unused]] Statement const& stmt,
                                                                    SqlResult result,
                                                                    [[maybe_unused]] std::source_location location) noexcept
{
    return ::Lightweight::Driver::CallOutcome { .succeeded = Succeeded(result), .injectedError = std::nullopt };
}

/// @brief Fails: this driver has no catalog functions (SqlSchema reads its catalog with the SQL of
/// @c SqlQueryFormatter::CatalogQueries()).
/// @param stmt The statement.
/// @param request The catalog function asked for (unused).
/// @return @c Error, with the statement's diagnostics @c NotSupportedByDriver(SqlDriverId::Sqlite3, "catalog access")
///         (SQLSTATE @c IM001); @c Error @c 08003 on a statement whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult OpenCatalog(Statement const& stmt, SqlCatalogRequest const& request) noexcept;

/// @brief The type a catalog @c DATA_TYPE code stands for: none, since this driver opens no catalog result set.
/// @param stmt The statement (unused).
/// @param dataType The code (unused).
/// @return @c SqlResultColumnType::Unknown.
[[nodiscard]] constexpr SqlResultColumnType CatalogColumnType([[maybe_unused]] Statement const& stmt,
                                                              [[maybe_unused]] int dataType) noexcept
{
    return SqlResultColumnType::Unknown;
}

/// @brief Describes result column @p column: its type as @c ColumnType reports it, and no column size (SQLite does
/// not bound a column's values).
/// @param stmt The statement.
/// @param column The column.
/// @param description Receives the description; left unchanged on failure.
/// @return @c Success; @c Error with the diagnostics of @c ColumnType (@c 07009, @c 08003).
[[nodiscard]] LIGHTWEIGHT_API SqlResult DescribeColumn(Statement const& stmt,
                                                       SqlColumnIndex column,
                                                       SqlColumnDescription& description);

/// @brief The driver's SQL type code of result column @p column: none, since this driver's leaf binders read the
/// storage class of the value instead and never ask.
/// @param stmt The statement (unused).
/// @param column The column (unused).
/// @return @c std::nullopt.
[[nodiscard]] constexpr std::optional<std::int16_t> DescribeResultColumnSqlType(
    [[maybe_unused]] Statement const& stmt, [[maybe_unused]] SqlColumnIndex column) noexcept
{
    return std::nullopt;
}

/// @brief The bound buffer size the declared length of result column @p column asks for: the default, since this
/// driver fills a bound column afresh for every row and so never cuts a value off.
/// @param stmt The statement (unused).
/// @param column The column (unused).
/// @param length Which declared length (unused).
/// @return @c detail::DefaultBoundColumnSize.
[[nodiscard]] LIGHTWEIGHT_API std::size_t DeclaredBoundColumnSize(Statement const& stmt,
                                                                  SqlColumnIndex column,
                                                                  SqlOutputColumnLength length) noexcept;

/// @brief Nothing: this driver has no row arrays.
/// @param stmt The statement.
LIGHTWEIGHT_API void ResetRowArrayAttributes(Statement& stmt) noexcept;

/// @brief Binds UTF-16 text to @p parameter (as @c BindText16), read from @p text for @p lengthIndicator bytes.
/// @param stmt The statement.
/// @param parameter The parameter.
/// @param text The text; must stay alive and unchanged as long as the binding is executed (see @c BindText).
/// @param columnSize The declared column size (unused: SQLite does not bound a parameter's value).
/// @param lengthIndicator The byte length of @p text, >= 0 only: ODBC's special lengths (@c SqlNullData, a
///                        NUL-terminated length) mean nothing here.
/// @return As for @c BindText16; @c Error with SQLSTATE @c HY090 for a negative @p lengthIndicator, nothing bound.
[[nodiscard]] LIGHTWEIGHT_API SqlResult BindUtf16TextParameter(Statement& stmt,
                                                               std::uint16_t parameter,
                                                               char16_t* text,
                                                               std::size_t columnSize,
                                                               SqlIndicator& lengthIndicator) noexcept;

// }}}

// {{{ Typed bind and read functions (what the leaf data binders call)

/// @brief Records a failure the driver did not produce itself (a leaf binder's conversion error) as the
/// statement's diagnostic, native error code 0.
/// @param stmt The statement.
/// @param sqlState The SQLSTATE.
/// @param message The message.
/// @return @c Error, so a binder can `return Fail(stmt, "22003", "numeric value out of range");`.
[[nodiscard]] LIGHTWEIGHT_API SqlResult Fail(Statement& stmt, std::string_view sqlState, std::string_view message) noexcept;

/// @brief Binds SQL NULL to @p parameter; it counts as bound for @c Execute (bind unused numbered parameters
/// this way).
/// @param stmt The statement.
/// @param parameter The parameter.
/// @return @c Success, or @c Error (@c 07009 for an out-of-range parameter) with the failure captured.
[[nodiscard]] LIGHTWEIGHT_API SqlResult BindNull(Statement& stmt, SqlColumnIndex parameter) noexcept;

/// @brief Binds an integer to @p parameter, by value.
/// @param stmt The statement.
/// @param parameter The parameter.
/// @param value The value.
/// @return @c Success, or @c Error (@c 07009 for an out-of-range parameter) with the failure captured.
[[nodiscard]] LIGHTWEIGHT_API SqlResult BindInt64(Statement& stmt, SqlColumnIndex parameter, std::int64_t value) noexcept;

/// @brief Binds a floating-point number to @p parameter, by value.
/// @param stmt The statement.
/// @param parameter The parameter.
/// @param value The value.
/// @return @c Success, or @c Error (@c 07009 for an out-of-range parameter) with the failure captured.
[[nodiscard]] LIGHTWEIGHT_API SqlResult BindDouble(Statement& stmt, SqlColumnIndex parameter, double value) noexcept;

/// @brief Binds UTF-8 text to @p parameter; an empty view binds empty text, never NULL.
///
/// On a statement without result columns the bytes are referenced, not copied: they must stay alive and unchanged
/// as long as the binding is executed (until the parameter is bound again, @c ResetParameters or the next prepare).
/// On a statement with result columns they are copied.
///
/// @param stmt The statement.
/// @param parameter The parameter.
/// @param utf8 The text; embedded NULs are kept.
/// @return @c Success, or @c Error (@c 07009 for an out-of-range parameter) with the failure captured.
[[nodiscard]] LIGHTWEIGHT_API SqlResult BindText(Statement& stmt, SqlColumnIndex parameter, std::string_view utf8) noexcept;

/// @brief Binds UTF-16 text (native byte order) to @p parameter; referenced or copied as by @c BindText.
/// @param stmt The statement.
/// @param parameter The parameter.
/// @param utf16 The text; embedded NULs are kept.
/// @return @c Success, or @c Error (@c 07009 for an out-of-range parameter) with the failure captured.
[[nodiscard]] LIGHTWEIGHT_API SqlResult BindText16(Statement& stmt,
                                                   SqlColumnIndex parameter,
                                                   std::u16string_view utf16) noexcept;

/// @brief Binds bytes to @p parameter; referenced or copied as by @c BindText. Empty bytes bind an empty
/// blob, never NULL.
/// @param stmt The statement.
/// @param parameter The parameter.
/// @param bytes The bytes.
/// @return @c Success, or @c Error (@c 07009 for an out-of-range parameter) with the failure captured.
[[nodiscard]] LIGHTWEIGHT_API SqlResult BindBlob(Statement& stmt,
                                                 SqlColumnIndex parameter,
                                                 std::span<std::byte const> bytes) noexcept;

/// @brief Reads result column @p column of the current row as an integer (SQLite converts other storage classes).
/// @param stmt The statement.
/// @param column The column.
/// @param value Receives the value; untouched for NULL.
/// @param indicator Receives the byte length of the value, or @c SqlNullData for NULL; may be null unless the
///                  value is NULL.
/// @return @c Success; @c Error with @c 07009 (column out of range), @c 24000 (no current row) or @c 22002
///         (NULL, but @p indicator is null).
[[nodiscard]] LIGHTWEIGHT_API SqlResult ReadInt64(Statement& stmt,
                                                  SqlColumnIndex column,
                                                  std::int64_t& value,
                                                  SqlIndicator* indicator) noexcept;

/// @brief Reads result column @p column of the current row as a floating-point number; as @c ReadInt64.
/// @param stmt The statement.
/// @param column The column.
/// @param value Receives the value; untouched for NULL.
/// @param indicator As for @c ReadInt64.
/// @return As for @c ReadInt64.
[[nodiscard]] LIGHTWEIGHT_API SqlResult ReadDouble(Statement& stmt,
                                                   SqlColumnIndex column,
                                                   double& value,
                                                   SqlIndicator* indicator) noexcept;

/// @brief Reads result column @p column of the current row as UTF-8 text, without copying it.
///
/// The view points into SQLite's buffer: it stays valid until the statement is stepped (@c Fetch), reset
/// (@c Execute, @c CloseCursor, ...) or finalized, or the same column is read as UTF-16 or as a blob.
///
/// @param stmt The statement.
/// @param column The column.
/// @param utf8 Receives the text, with its full length (embedded NULs kept); untouched for NULL.
/// @param indicator As for @c ReadInt64; the byte length.
/// @return As for @c ReadInt64; also @c Error @c HY001 when SQLite runs out of memory converting the value.
[[nodiscard]] LIGHTWEIGHT_API SqlResult ReadText(Statement& stmt,
                                                 SqlColumnIndex column,
                                                 std::string_view& utf8,
                                                 SqlIndicator* indicator) noexcept;

/// @brief Reads result column @p column of the current row as UTF-16 text (native byte order), without copying it.
///
/// The view points into SQLite's buffer, valid as long as that of @c ReadText (reading the column as UTF-8
/// ends it).
///
/// @param stmt The statement.
/// @param column The column.
/// @param utf16 Receives the text; untouched for NULL.
/// @param indicator As for @c ReadInt64; the byte length (twice the code units).
/// @return As for @c ReadText.
[[nodiscard]] LIGHTWEIGHT_API SqlResult ReadText16(Statement& stmt,
                                                   SqlColumnIndex column,
                                                   std::u16string_view& utf16,
                                                   SqlIndicator* indicator) noexcept;

/// @brief Reads result column @p column of the current row as bytes, without copying them.
///
/// The span points into SQLite's buffer, valid as long as that of @c ReadText (reading the column as text
/// ends it).
///
/// @param stmt The statement.
/// @param column The column.
/// @param bytes Receives the bytes; untouched for NULL.
/// @param indicator As for @c ReadInt64; the byte length.
/// @return As for @c ReadText.
[[nodiscard]] LIGHTWEIGHT_API SqlResult ReadBlob(Statement& stmt,
                                                 SqlColumnIndex column,
                                                 std::span<std::byte const>& bytes,
                                                 SqlIndicator* indicator) noexcept;

/// @brief The storage class of a SQLite value.
enum class StorageClass : std::uint8_t
{
    /// SQL NULL.
    Null,
    /// A signed integer of up to 8 bytes.
    Integer,
    /// An 8-byte IEEE floating-point number.
    Float,
    /// Text.
    Text,
    /// Bytes, stored as given.
    Blob,
};

/// @brief The driver-neutral type of a value of @p storageClass, as @c ColumnType reports a column whose declared
/// type does not name one: @c Integer is @c BigInt, @c Float @c Double, @c Text @c VarChar, @c Blob @c VarBinary,
/// @c Null @c Unknown.
/// @param storageClass The storage class.
/// @return The type.
[[nodiscard]] constexpr SqlResultColumnType TypeOfStorageClass(StorageClass storageClass) noexcept
{
    switch (storageClass)
    {
        case StorageClass::Integer:
            return SqlResultColumnType::BigInt;
        case StorageClass::Float:
            return SqlResultColumnType::Double;
        case StorageClass::Text:
            return SqlResultColumnType::VarChar;
        case StorageClass::Blob:
            return SqlResultColumnType::VarBinary;
        case StorageClass::Null:
            break;
    }
    return SqlResultColumnType::Unknown;
}

/// @brief The storage class of result column @p column's value in the row at hand (the pending or the current one).
/// @param stmt The statement.
/// @param column The column.
/// @return The storage class; @c Null when there is no row at hand, the column is out of range or the connection
///         is closed.
[[nodiscard]] LIGHTWEIGHT_API StorageClass ColumnStorageClass(Statement const& stmt, SqlColumnIndex column) noexcept;

/// @brief The prepared SQL text with the values currently bound in place of the parameters
/// (@c sqlite3_expanded_sql); unbound parameters read NULL.
///
/// It reads every value currently bound. A parameter stays bound across executions until it is bound again,
/// @c ResetParameters runs or another query is prepared, and on a statement without result columns text and blobs
/// are bound by reference: every currently bound value must still be alive when this is called. That includes
/// values bound by an @c SqlStatement::Execute(args...) or a batch, which may be gone once that call returned (the
/// statement resets them only at the next bind by hand). A statement with result columns copied its values when
/// they were bound. For tests of the driver; library code must not use it for logging (it would read the caller's
/// values at a moment the caller does not control).
///
/// @param stmt The statement.
/// @return The text; empty when nothing is prepared, memory ran out, or SQLite was built without it.
[[nodiscard]] LIGHTWEIGHT_API std::string ExpandedSql(Statement const& stmt);

/// @brief The type result column @p column is declared with (@c sqlite3_column_decltype).
///
/// The view stays valid until the statement is stepped again (SQLite re-prepares a statement whose schema
/// changed on its next step), prepared again or freed.
///
/// @param stmt The statement.
/// @param column The column.
/// @return The declared type as written in the schema; empty for an expression column, an out-of-range column,
///         or when nothing is prepared.
[[nodiscard]] LIGHTWEIGHT_API std::string_view ColumnDeclaredType(Statement const& stmt, SqlColumnIndex column) noexcept;

/// @brief A registered reader: reads one column of the current row into the bound target.
///
/// Called by @c Fetch with the statement, the column, and the target and indicator it was registered with.
/// It must store no pointer to anything but its target: the statement owning the handle may move.
using OutputReader = SqlResult (*)(Statement& stmt, SqlColumnIndex column, void* target, SqlIndicator* indicator);

/// @brief Registers @p reader as the reader of @p column, run on every row @c Fetch makes current.
///
/// Registering a column again replaces its reader. The reader table grows here, never during a fetch.
///
/// @param stmt The statement.
/// @param column The column; it is not checked against the prepared statement (a reader of a column the
///               result set lacks fails when it reads, with @c 07009).
/// @param reader The reader; null unregisters the column.
/// @param target Handed to @p reader on every row.
/// @param indicator Handed to @p reader on every row.
/// @return @c Success; @c Error with @c 07009 for column 0, @c HY001 when memory ran out, @c 08003 on a statement
///         whose connection is closed.
[[nodiscard]] LIGHTWEIGHT_API SqlResult RegisterOutputReader(
    Statement& stmt, SqlColumnIndex column, OutputReader reader, void* target, SqlIndicator* indicator) noexcept;

/// @brief The binder callback the readers of @c RegisterOutputColumn hand to @c SqlDataBinder<T>::GetColumn.
///
/// Answers @c ServerType() with @c SqlServerType::SQLITE and @c DriverName() with @c "sqlite3-native"; it
/// refers to no statement.
///
/// @return The one, stateless, callback.
[[nodiscard]] LIGHTWEIGHT_API SqlDataBinderCallback const& OutputReaderCallback() noexcept;

namespace detail
{
    /// @brief The reader @ref RegisterOutputColumn registers for a target of type @p T: @c SqlDataBinder<T>::GetColumn,
    /// and on a NULL the target's empty value @c T{}.
    /// @param stmt The statement.
    /// @param column The column.
    /// @param target The bound @p T.
    /// @param indicator The bound indicator.
    /// @return What @c GetColumn returns.
    template <typename T>
    SqlResult ReadOutputColumn(Statement& stmt, SqlColumnIndex column, void* target, SqlIndicator* indicator)
    {
        auto* const result = static_cast<T*>(target);
        auto const read = SqlDataBinder<T>::GetColumn(stmt, column, result, indicator, OutputReaderCallback());
        // GetColumn leaves the target untouched on NULL; a bound column is made its empty value instead, so a NULL
        // row never shows the row before it (what the ODBC path gives, and SqlStatement::GetColumn on both drivers).
        if constexpr (std::default_initializable<T> && std::is_move_assignable_v<T>)
            if (Succeeded(read) && indicator && *indicator == SqlNullData)
                *result = T {};
        return read;
    }
} // namespace detail

/// @brief Registers @c SqlDataBinder<T>::GetColumn as the reader of @p column, filling @p result on every row
/// (what every leaf binder's @c OutputColumn calls). A NULL row leaves @p result holding @c T{} (for a type that has
/// one: a disengaged optional, a NULL @c SqlVariant, 0, an empty string), never the previous row's value.
/// @param stmt The statement.
/// @param column The column.
/// @param result The bound target.
/// @param indicator The bound indicator.
/// @return As for @c RegisterOutputReader.
template <typename T>
[[nodiscard]] SqlResult RegisterOutputColumn(Statement& stmt,
                                             SqlColumnIndex column,
                                             T* result,
                                             SqlIndicator* indicator) noexcept
{
    return RegisterOutputReader(stmt, column, &detail::ReadOutputColumn<T>, result, indicator);
}

// }}}

static_assert(::Lightweight::Driver::SqlDriverStatementOperations<Driver>);
static_assert(::Lightweight::Driver::SqlDriver<Driver>);

} // namespace Lightweight::Driver::Sqlite3
