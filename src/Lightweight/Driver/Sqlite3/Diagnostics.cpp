// SPDX-License-Identifier: Apache-2.0

#include "Diagnostics.hpp"
#include "State.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include <sqlite3.h>

namespace Lightweight::Driver::Sqlite3
{

namespace
{

    /// What part of a result code a row of the SQLSTATE table compares.
    enum class ResultCodeMatch : std::uint8_t
    {
        /// The full extended result code.
        Extended,
        /// The primary result code: the low 8 bits, so every extended code of that primary code matches.
        Primary,
    };

    /// One row of the SQLSTATE table.
    struct SqlStateMapping
    {
        /// The result code the row matches.
        int resultCode {};
        /// Whether @ref resultCode is compared with the extended or the primary code.
        ResultCodeMatch match {};
        /// A fragment the message must contain; empty matches every message.
        std::string_view messageFragment {};
        /// The SQLSTATE of a matching failure.
        std::string_view sqlState {};
    };

    /// The mask that reduces an extended result code to its primary result code.
    constexpr int PrimaryResultCodeMask = 0xFF;

    /// The SQLSTATE of a failure no row matches.
    constexpr std::string_view GeneralError = "HY000";

    using enum ResultCodeMatch;

    /// The SQLSTATE table, most specific row first.
    constexpr auto SqlStateMappings = std::array {
        SqlStateMapping {
            .resultCode = SQLITE_CONSTRAINT_UNIQUE, .match = Extended, .messageFragment = {}, .sqlState = "23505" },
        SqlStateMapping {
            .resultCode = SQLITE_CONSTRAINT_PRIMARYKEY, .match = Extended, .messageFragment = {}, .sqlState = "23505" },
        SqlStateMapping {
            .resultCode = SQLITE_CONSTRAINT_ROWID, .match = Extended, .messageFragment = {}, .sqlState = "23505" },
        SqlStateMapping {
            .resultCode = SQLITE_CONSTRAINT_FOREIGNKEY, .match = Extended, .messageFragment = {}, .sqlState = "23503" },
        SqlStateMapping {
            .resultCode = SQLITE_CONSTRAINT_NOTNULL, .match = Extended, .messageFragment = {}, .sqlState = "23502" },
        SqlStateMapping {
            .resultCode = SQLITE_CONSTRAINT_CHECK, .match = Extended, .messageFragment = {}, .sqlState = "23514" },
        SqlStateMapping { .resultCode = SQLITE_CONSTRAINT, .match = Primary, .messageFragment = {}, .sqlState = "23000" },
        SqlStateMapping { .resultCode = SQLITE_BUSY, .match = Primary, .messageFragment = {}, .sqlState = "40001" },
        SqlStateMapping { .resultCode = SQLITE_LOCKED, .match = Primary, .messageFragment = {}, .sqlState = "40001" },
        SqlStateMapping { .resultCode = SQLITE_RANGE, .match = Extended, .messageFragment = {}, .sqlState = "07009" },
        SqlStateMapping { .resultCode = SQLITE_READONLY, .match = Primary, .messageFragment = {}, .sqlState = "25006" },
        SqlStateMapping { .resultCode = SQLITE_NOMEM, .match = Extended, .messageFragment = {}, .sqlState = "HY001" },
        SqlStateMapping { .resultCode = SQLITE_INTERRUPT, .match = Extended, .messageFragment = {}, .sqlState = "HY008" },
        SqlStateMapping { .resultCode = SQLITE_IOERR, .match = Primary, .messageFragment = {}, .sqlState = "58030" },
        SqlStateMapping { .resultCode = SQLITE_FULL, .match = Extended, .messageFragment = {}, .sqlState = "53100" },
        SqlStateMapping { .resultCode = SQLITE_CORRUPT, .match = Primary, .messageFragment = {}, .sqlState = "XX001" },
        SqlStateMapping { .resultCode = SQLITE_NOTADB, .match = Extended, .messageFragment = {}, .sqlState = "XX001" },
        SqlStateMapping { .resultCode = SQLITE_TOOBIG, .match = Extended, .messageFragment = {}, .sqlState = "22001" },
        SqlStateMapping { .resultCode = SQLITE_MISUSE, .match = Extended, .messageFragment = {}, .sqlState = "HY010" },
        SqlStateMapping { .resultCode = SQLITE_PERM, .match = Extended, .messageFragment = {}, .sqlState = "42501" },
        SqlStateMapping { .resultCode = SQLITE_AUTH, .match = Primary, .messageFragment = {}, .sqlState = "42501" },
        SqlStateMapping {
            .resultCode = SQLITE_ERROR, .match = Extended, .messageFragment = "no such table", .sqlState = "42S02" },
        SqlStateMapping {
            .resultCode = SQLITE_ERROR, .match = Extended, .messageFragment = "no such column", .sqlState = "42S22" },
        SqlStateMapping {
            .resultCode = SQLITE_ERROR, .match = Extended, .messageFragment = "already exists", .sqlState = "42S01" },
        SqlStateMapping {
            .resultCode = SQLITE_ERROR, .match = Extended, .messageFragment = "syntax error", .sqlState = "42000" },
    };

    /// Tells whether @p mapping describes a failure with @p extendedResultCode and @p message.
    [[nodiscard]] constexpr bool Matches(SqlStateMapping const& mapping,
                                         int extendedResultCode,
                                         std::string_view message) noexcept
    {
        auto const code = mapping.match == Primary ? extendedResultCode & PrimaryResultCodeMask : extendedResultCode;
        return code == mapping.resultCode && message.contains(mapping.messageFragment);
    }

} // namespace

std::string_view SqlStateFromResultCode(int extendedResultCode, std::string_view message) noexcept
{
    // A loop rather than find_if: the table's iterator is a raw pointer on some standard libraries and a class on
    // others, which no single spelling of the result's type fits.
    for (auto const& row: SqlStateMappings)
        if (Matches(row, extendedResultCode, message))
            return row.sqlState;
    return GeneralError;
}

SqlErrorInfo MakeErrorInfo(int extendedResultCode, std::string_view message)
{
    return SqlErrorInfo {
        .nativeErrorCode = extendedResultCode,
        .sqlState = std::string { SqlStateFromResultCode(extendedResultCode, message) },
        .message = std::string { message },
    };
}

SqlErrorInfo ErrorInfoOf(::sqlite3* database)
{
    if (!database)
        return MakeErrorInfo(SQLITE_NOMEM, sqlite3_errstr(SQLITE_NOMEM));
    return MakeErrorInfo(sqlite3_extended_errcode(database), sqlite3_errmsg(database));
}

} // namespace Lightweight::Driver::Sqlite3
