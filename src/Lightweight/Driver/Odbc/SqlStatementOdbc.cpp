// SPDX-License-Identifier: Apache-2.0

// The definitions of SqlStatement's ODBC-only members: they bind ODBC parameter arrays and row arrays, and read the
// block prefetch's row-array cursor, which only the ODBC driver has, so they are built only with that driver.

#include "../../DataBinder/SqlGuid.hpp"
#include "../../DataBinder/SqlRawColumn.hpp"
#include "../../DataBinder/SqlVariant.hpp"
#include "../../SqlLogger.hpp"
#include "../../SqlStatement.hpp"
#include "../../SqlStatementData.hpp"
#include "../../SqlStatistics.hpp"
#include "../../TracyProfiler.hpp"
#include "../../Utils.hpp"
#include "RowArrayCursor.hpp"
#include "Statement.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace Lightweight
{

using detail::MakeShortBatchError;

void SqlStatement::StartRawBatchRound(std::span<SqlRawColumn const> columns)
{
    if (m_expectedParameterCount != static_cast<std::int16_t>(columns.size()))
        throw std::invalid_argument { "Invalid number of columns" };
    m_parameterRoundBound = true;
}

void SqlStatement::RequireSuccessfulBatchExecute(SqlResult result,
                                                 ParameterSetOutcome const& outcome,
                                                 std::source_location sourceLocation) const
{
    RequireExecuteSucceededOrNoData(result, sourceLocation);

    // SQL_SUCCESS_WITH_INFO may hide failed rows: only their status tells. The diagnostics are taken
    // before anything else runs on the handle, which would clear them.
    if (std::ranges::contains(outcome.status, Driver::Odbc::ParamStatusError))
        throw SqlException(LastError(), sourceLocation);

    // Guard against a driver that silently honours fewer parameter sets than requested. One that ignores the
    // processed-count pointer leaves the initial count, which is the number of sets.
    if (Succeeded(result) && outcome.processedCount != outcome.status.size())
        throw SqlException(MakeShortBatchError(outcome.processedCount, outcome.status.size()), sourceLocation);
}

void SqlStatement::BindRawBatchColumns(std::span<SqlRawColumn const> columns,
                                       std::size_t rowCount,
                                       std::source_location sourceLocation)
{
    static std::ptrdiff_t ZeroOffset = 0;
    Driver::VisitRequired(m_handle, "ExecuteBatch(SqlRawColumn)", [&](Driver::Odbc::Statement& stmt) {
        Driver::Odbc::SetColumnWiseParameterArray(
            stmt, rowCount, &ZeroOffset, [&](SqlResult result) { RequireSuccess(result, sourceLocation); });
    });

    Driver::Visit(m_handle, [&](auto& stmt) {
        for (auto const index: std::views::iota(size_t { 0 }, columns.size()))
            RequireSuccess(Driver::BindInputParameter(stmt, static_cast<SqlColumnIndex>(index + 1), columns[index], *this),
                           sourceLocation);
    });
}

SqlResultCursor SqlStatement::ExecuteBatch(std::span<SqlRawColumn const> columns, size_t rowCount)
{
    auto outcome = ParameterSetOutcome { rowCount };
    return ExecuteBatch(columns, rowCount, outcome.status, outcome.processedCount);
}

SqlResultCursor SqlStatement::ExecuteBatch(std::span<SqlRawColumn const> columns,
                                           std::size_t rowCount,
                                           std::span<Driver::Odbc::RowStatus> paramStatus,
                                           Driver::Odbc::ProcessedCount& paramsProcessed)
{
    ZoneScopedN("SqlStatement::ExecuteBatch(status)");
    ZoneTextObject(m_preparedQuery);
    RequireCurrentSession();
    ZoneValue(rowCount);
    SqlLogger::GetLogger().OnExecute(m_preparedQuery);

    if (paramStatus.size() < rowCount)
        throw std::invalid_argument { "The parameter status array is smaller than the batch" };

    // A driver that ignores either pointer leaves these values, so the checks below never false-trip on it.
    std::ranges::fill(paramStatus.first(rowCount), Driver::Odbc::ParamStatusUnused);
    paramsProcessed = rowCount;

    // Refused before the guard below is installed, so a refused batch releases no copy of a parameter bound by hand.
    StartRawBatchRound(columns);
    if (rowCount == 0)
        return SqlResultCursor { *this }; // nothing to execute; a driver may take a set size of 0 for 1

    // Unbind the caller's status and processed storage on EVERY exit, so that a later execution on this
    // handle can never write through them after they went out of scope.
    auto const unbindStatus = detail::Finally([this] {
        ResetParameterArrayBinding();
        ClearBatchIndicators();
        DropInputParameterKeepAlives();
    });
    auto const location = std::source_location::current();
    Driver::VisitRequired(m_handle, "ExecuteBatch(SqlRawColumn)", [&](Driver::Odbc::Statement& stmt) {
        Driver::Odbc::SetParameterStatusArrays(
            stmt, paramStatus.data(), &paramsProcessed, [&](SqlResult result) { RequireSuccess(result, location); });
    });
    BindRawBatchColumns(columns, rowCount, std::source_location::current());

    {
        LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::ExecuteBatch);
        ++m_executeAttempts;
        RequireExecuteSucceededOrNoData(Driver::Execute(m_handle));
    }

    // SQL_SUCCESS_WITH_INFO may hide failed rows: only their status tells. The diagnostics are taken
    // before anything else runs on the handle, which would clear them.
    if (std::ranges::contains(paramStatus.first(rowCount), Driver::Odbc::ParamStatusError))
        throw SqlException(LastError());
    if (paramsProcessed < rowCount)
        throw SqlException(MakeShortBatchError(paramsProcessed, rowCount));

    ProcessPostExecuteCallbacks();
    return SqlResultCursor { *this };
}

RowArrayCursor SqlStatement::ExecuteBatchFetch(std::string_view queryText, std::size_t arrayDepth)
{
    ZoneScopedN("SqlStatement::ExecuteBatchFetch");
    ZoneTextObject(queryText);
    ZoneValue(arrayDepth);

    if (arrayDepth == 0)
        throw std::invalid_argument { "arrayDepth must be greater than zero" };

    // A driver without block fetch refuses before anything runs on the handle.
    Driver::VisitRequired(m_handle, "ExecuteBatchFetch", [](Driver::Odbc::Statement const& /*stmt*/) {});

    // The text may be that of the prepared query itself, which is dropped below.
    auto detachedQuery = std::string {};
    auto const query = DetachedFromPreparedQuery(queryText, detachedQuery);

    auto const leavesPreparedQuery = !m_preparedQuery.empty();
    ReleasePreparedHandleForDirectExecution();

    m_preparedQuery.clear();
    m_reusedPreparedQuery = false;
    m_data->describedParameterTypes.reset();
    m_numColumns.reset();

    // See the note in Prepare(): raw SQL must not inherit a previous query's column names.
    m_projectedFieldNames.clear();
    m_projectionHasWildcard = false;

    RequireSuccess(Driver::UnbindColumns(m_handle));
    DropOutputColumnBindings();

    // Parameters bound by hand for this direct query stay bound for it and keep their slots, which go back only at
    // Prepare() or where every parameter is bound anew, and their copies, which a parameter bound again after this
    // execution replaces (ODBC keeps parameter bindings across statements). The parameters bound for a prepared
    // query this call replaces end with it, as they do above when the prepared-statement cache parks the handle:
    // reset, so the driver reads none of the released copies.
    if (leavesPreparedQuery)
    {
        RequireSuccess(Driver::ResetParameters(m_handle));
        DropInputParameterKeepAlives();
        m_parameterRoundBound = false;
    }
    m_data->batchIndicators.clear();

    SqlLogger::GetLogger().OnExecuteDirect(query);
    LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::ExecuteDirect);

    // An executed binding, whatever the outcome: a parameter bound again from here on replaces its copies.
    ++m_executeAttempts;
    auto const rc = ExecDirectOnHandle(query);
    if (rc != SqlResult::NoData)
        RequireSuccess(rc);

    return RowArrayCursor { *this, arrayDepth };
}

// The block prefetch's reads of the row-array cursor.

RowArrayCursor const& SqlStatement::PrefetchCursorRef() const noexcept
{
    return *m_data->prefetch;
}

void SqlStatement::RequirePrefetchColumnInRange(RowArrayCursor const& cursor, SqlColumnIndex column) const
{
    if (column == 0 || static_cast<std::size_t>(column) > cursor.ColumnCount())
        throw std::invalid_argument { std::format(
            "SqlStatement: result column index {} is out of range (1..{})", column, cursor.ColumnCount()) };
}

SqlVariant SqlStatement::MakePrefetchVariantCell(RowArrayCursor const& cursor, std::size_t row, SqlColumnIndex column) const
{
    // Mirror SqlDataBinder<SqlVariant>::GetColumn's alternative selection so a prefetched SqlVariant
    // compares equal to one read on the per-row path. Only the prefetch allowlist's SQL types reach
    // here (binary/LOB/TIME/NUMERIC keep the per-row binder), so the switch is intentionally narrow.
    if (cursor.IsCellNull(row, column))
        return SqlVariant { SqlNullValue };

    auto const serverType = m_connection ? m_connection->ServerType() : SqlServerType::UNKNOWN;

    switch (cursor.ColumnResultType(column))
    {
        case SqlResultColumnType::Bit:
            // The rule of the per-row bool read: 0 and 1 (and -1 where the driver reports a boolean true so), else 22003.
            // The body of SqlStatement::BooleanTrueMayBeMinusOne() (SqlStatement.cpp) spelled out, so this per-cell
            // path does not call into another TU. Keep the two in step: a change there must be made here too.
            return SqlVariant { SqlVariant::InnerType {
                detail::BoolFromInteger(cursor.GetI64(row, column).value_or(0),
                                        column,
                                        m_connection != nullptr && m_connection->BooleanTrueMayBeMinusOne()) } };
        case SqlResultColumnType::TinyInt:
            // Unsigned 0..255 on SQL Server; int8_t would wrap 128..255 to negatives. Widen to short,
            // matching the per-row SqlVariant path so a prefetched cell compares equal to a per-row one.
        case SqlResultColumnType::SmallInt: {
            // SQLite stores wider integers in these columns too, as the per-row read gives them.
            auto const value = cursor.GetI64(row, column).value_or(0);
            if (std::in_range<short>(value))
                return SqlVariant { SqlVariant::InnerType { static_cast<short>(value) } };
            return SqlVariant { SqlVariant::InnerType { static_cast<long long>(value) } };
        }
        case SqlResultColumnType::Integer: {
            // An int when it fits, as the per-row read gives it; SQLite stores wider integers in INTEGER columns.
            auto const value = cursor.GetI64(row, column).value_or(0);
            if (std::in_range<int>(value))
                return SqlVariant { SqlVariant::InnerType { static_cast<int>(value) } };
            return SqlVariant { SqlVariant::InnerType { static_cast<long long>(value) } };
        }
        case SqlResultColumnType::BigInt:
            return SqlVariant { SqlVariant::InnerType { static_cast<long long>(cursor.GetI64(row, column).value_or(0)) } };
        case SqlResultColumnType::Real:
            return SqlVariant { SqlVariant::InnerType { static_cast<float>(cursor.GetF64(row, column).value_or(0.0)) } };
        case SqlResultColumnType::Float:
        case SqlResultColumnType::Double:
            return SqlVariant { SqlVariant::InnerType { cursor.GetF64(row, column).value_or(0.0) } };
        case SqlResultColumnType::Char:
        case SqlResultColumnType::VarChar:
        case SqlResultColumnType::WChar:
        case SqlResultColumnType::WVarChar: {
            auto text = cursor.GetString(row, column).value_or(std::string {});
            // The SQLite driver surfaces GUID columns as (W)VARCHAR; match the binder's heuristic.
            if (serverType == SqlServerType::SQLITE)
                if (auto const maybeGuid = SqlGuid::TryParse(text); maybeGuid)
                    return SqlVariant { SqlVariant::InnerType { *maybeGuid } };
            auto cell = SqlVariant { SqlVariant::InnerType { std::move(text) } };
            // The cursor reads a Unicode column as UTF-16 and returns it as UTF-8.
            auto const type = cursor.ColumnResultType(column);
            cell.isUtf8Text = type == SqlResultColumnType::WChar || type == SqlResultColumnType::WVarChar;
            return cell;
        }
        case SqlResultColumnType::Date:
            return SqlVariant { SqlVariant::InnerType { cursor.GetDate(row, column).value_or(SqlDate {}) } };
        case SqlResultColumnType::Timestamp:
            return SqlVariant { SqlVariant::InnerType { cursor.GetTimestamp(row, column).value_or(SqlDateTime {}) } };
        case SqlResultColumnType::Guid:
            return SqlVariant { SqlVariant::InnerType { cursor.GetGuid(row, column).value_or(SqlGuid {}) } };
        default:
            // Unreachable: arming gates the prefetch path to the SQL types above.
            return SqlVariant { SqlNullValue };
    }
}

} // namespace Lightweight
