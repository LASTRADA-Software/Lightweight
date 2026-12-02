// SPDX-License-Identifier: Apache-2.0

#include "DataBinder/SqlRawColumn.hpp"
#include "DataBinder/UnicodeConverter.hpp"
#include "SqlOdbcWide.hpp"
#include "SqlQuery.hpp"
#include "SqlStatement.hpp"
#include "SqlStatistics.hpp"
#include "TracyProfiler.hpp"
#include "Utils.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Lightweight
{

struct SqlStatement::Data
{
    std::optional<SqlConnection> ownedConnection; // The connection object (if owned)
    std::vector<SQLLEN> indicators;               // Holds the indicators for the bound output columns
    // Holds the indicators of a batch's input parameters, and of a binder run outside a parameter binding.
    std::deque<std::vector<SQLLEN>> batchIndicators;
    // Holds the scratch buffers of a batch's input parameters, and of a binder run outside a parameter binding.
    std::deque<std::vector<std::byte>> batchStagingBuffers;
    // The row-strided indicators of a row-wise fetch's columns (see SqlStatement::ProvideRowWiseFetchIndicators()).
    std::deque<std::vector<std::byte>> fetchIndicatorBuffers;
    /// The staging of each output column (see SqlStatement::ProvideOutputColumnStaging()). A deque, so a staging
    /// bound to the driver never moves when a later column adds one.
    std::deque<SqlOutputColumnStaging> outputColumnStaging;
    std::vector<std::function<void()>> postExecuteCallbacks;

    /// @brief The buffers the binders bound one input parameter to, and the execution they were bound for.
    struct InputParameterKeepAlive
    {
        std::vector<std::shared_ptr<void const>> buffers;
        std::uint64_t execution = 0; // SqlStatement::m_executeAttempts when the buffers were handed over
    };
    // Indexed by parameter (slot 0 unused). A slot lives as long as the parameter binding: the first
    // buffer handed over after an execution replaces the slot's buffers, and dropping the parameter
    // bindings clears every slot, so re-executing a binding never reads a released buffer.
    std::vector<InputParameterKeepAlive> inputParameterKeepAlives;

    /// @brief The indicator and staging slots that one binding of an input parameter took.
    ///
    /// The driver keeps the addresses of these slots, so none may move while a binding reads it. The bank itself
    /// never moves (see inlineParameterSlots and moreParameterSlots), so neither does @c firstIndicator; each
    /// further indicator is an allocation of its own, which growing @c moreIndicators does not move; and growing
    /// @c staging moves the inner vectors, whose buffers stay where they are. An empty vector allocates nothing in
    /// release builds of libstdc++, libc++ and the MSVC STL (MSVC's debug iterators allocate a proxy for each).
    struct InputParameterSlotBank
    {
        SQLLEN firstIndicator = 0;                           // the binding's first indicator: most take one at most
        std::vector<std::unique_ptr<SQLLEN>> moreIndicators; // the indicators after the first
        std::vector<std::vector<std::byte>> staging;         // a reused buffer grows only when its next user needs more
        std::size_t indicatorsInUse = 0; // the indicators the bank's binding took; those after them are free
        std::size_t stagingInUse = 0;    // the staging buffers the bank's binding took; those after them are free
    };
    /// @brief The slots of one input parameter. A bind by hand fills the bank its binding does not read, so a
    /// failed bind leaves the bound slots alone, and a successful one makes that bank the bound one: the next bind
    /// by hand reuses the other. An execute that binds every parameter anew reuses the bound bank in place (see
    /// SqlStatement::ParameterSlotReuse::InPlace). Either way a parameter holds at most two bindings' slots, and
    /// never a slot of another parameter.
    struct InputParameterSlots
    {
        std::array<InputParameterSlotBank, 2> banks;
        std::size_t bound = 0; // the bank the parameter's binding reads
    };
    /// The parameters whose slots live in the statement's own data, which never moves: a statement with no more
    /// parameters than this takes no allocation for its slots but a staging buffer's or a second indicator's, on
    /// any standard library (the map below is created only for a parameter after these).
    static constexpr std::size_t InlineParameterSlotCount = 8;
    std::array<InputParameterSlots, InlineParameterSlotCount> inlineParameterSlots; // parameters 1 to 8
    // The parameters after those, created on the parameter's first slot request: an absurd parameter index costs
    // one entry. A map's entries never move, so a parameter's slots keep their addresses when another is added.
    // Held by pointer and created on first use, as some standard libraries' maps allocate when constructed.
    std::unique_ptr<std::map<SQLUSMALLINT, InputParameterSlots>> moreParameterSlots;
    InputParameterSlots* slotsBeingBound = nullptr; // the slots of the bind in progress, once it took one
    std::size_t bankBeingBound = 0;                 // the bank the bind in progress takes its slots from

    /// @brief The slot bank a bind of parameter @p column takes its slots from, chosen at the bind's first slot
    /// request (@p tookSlots still false), from which on the bind takes the bank's slots from the first one.
    InputParameterSlotBank& SlotBankFor(SQLUSMALLINT column, ParameterSlotReuse reuse, bool& tookSlots)
    {
        if (!tookSlots)
        {
            if (column <= InlineParameterSlotCount)
                slotsBeingBound = &inlineParameterSlots[column - 1];
            else
            {
                if (!moreParameterSlots)
                    moreParameterSlots = std::make_unique<std::map<SQLUSMALLINT, InputParameterSlots>>();
                slotsBeingBound = &(*moreParameterSlots)[column];
            }
            bankBeingBound = reuse == ParameterSlotReuse::InPlace ? slotsBeingBound->bound : 1 - slotsBeingBound->bound;
            auto& bank = slotsBeingBound->banks[bankBeingBound];
            bank.indicatorsInUse = 0;
            bank.stagingInUse = 0;
            // Only once the slots were found: a lookup that throws leaves the next request to choose them anew.
            tookSlots = true;
        }
        return slotsBeingBound->banks[bankBeingBound];
    }

    /// @brief What the binders planned for one bound output column. Re-binding the column clears the
    /// slot (keeping the vectors' capacity), so binding a column anew for every row neither grows the
    /// slot nor searches other columns' entries.
    struct OutputColumnCallbacks
    {
        std::vector<SqlOutputColumnPreFetch> preFetch;  // run before every fetch, last planned first
        std::vector<std::function<void()>> postProcess; // run after every fetch, in planning order
        bool listed = false;                            // whether the column is in columnsWithCallbacks
    };
    // Planned by the output-column binders; they live as long as the column binding (until the column
    // is bound again, or its binding is dropped with SQL_UNBIND), so a column bound once is served on
    // every row of every execution. Indexed by column (slot 0: a binder run outside a column binding).
    std::vector<OutputColumnCallbacks> outputColumnCallbacks;
    // The columns whose slot may hold callbacks: the fetch loop visits only these.
    std::vector<SQLUSMALLINT> columnsWithCallbacks;
    /// @brief A bound output variable reset to its default value on a NULL row (see SqlStatement::PlanNullReset()).
    struct NullReset
    {
        SQLLEN const* indicator = nullptr;          //!< the column's length indicator
        void* target = nullptr;                     //!< the value to reset
        SqlStatement::NullResetFunction reset = {}; //!< resets the value; none planned while null
    };
    // Indexed by column; run after every per-row fetch, after the post-process callbacks.
    std::vector<NullReset> nullResets;
    SQLUSMALLINT outputColumnBeingBound = 0; // column the running OutputColumn binder plans callbacks for
    // The bound buffer size each column's declared lengths ask for (by SqlOutputColumnLength), asked of
    // the driver once per result set and column, so binding a column again for every row asks nothing
    // (0: not asked yet). Only filled where the driver cannot read a bound column again.
    std::vector<std::array<std::size_t, 2>> declaredOutputColumnSizes;
    // The precision and scale each result column declares, asked of the driver once per result set and column (see
    // SqlStatement::DeclaredDynamicNumericDigits()).
    std::vector<std::optional<SqlDataBinder<SqlDynamicNumeric>::DeclaredDigits>> declaredNumericDigits;
    // The SQL type of each result column, asked of the driver once per result set and column (see
    // SqlStatement::DescribeResultColumnType()).
    std::vector<std::optional<SQLSMALLINT>> resultColumnTypes;

    /// @brief Drops the result set's column types and declared digits: every execute may produce columns of other
    /// types (a re-executed `SELECT ?` takes its parameter's type).
    void ForgetResultSetColumns() noexcept
    {
        declaredNumericDigits.clear();
        resultColumnTypes.clear();
    }

    /// @brief Drops what was asked of the driver about the result set's columns, since the next query's may differ.
    void ForgetResultColumnDescriptions() noexcept
    {
        declaredOutputColumnSizes.clear();
        ForgetResultSetColumns();
    }

    /// @brief The callback slot of @p column, listed for the fetch loop.
    OutputColumnCallbacks& OutputColumnSlot(SQLUSMALLINT column)
    {
        if (outputColumnCallbacks.size() <= column)
            outputColumnCallbacks.resize(static_cast<std::size_t>(column) + 1);
        auto& slot = outputColumnCallbacks[column];
        if (!slot.listed)
        {
            slot.listed = true;
            columnsWithCallbacks.push_back(column);
        }
        return slot;
    }

    // Declared SQL type of each parameter of the prepared query, described on first demand (a NULL
    // being bound) and dropped whenever the handle is given a different query.
    std::optional<std::vector<SQLSMALLINT>> describedParameterTypes;
    std::optional<SqlErrorInfo> inputParameterError; // a binder's refusal, raised by the next failed RequireSuccess()

    /// @brief Lifecycle of the transparent block-prefetch on the current result set.
    enum class PrefetchMode : std::uint8_t
    {
        Unarmed,  //!< not yet decided (before the first FetchRow of a result set)
        Active,   //!< serving rows from the RowArrayCursor block buffer
        Disabled, //!< per-row SQLFetch path (prefetch off, or result set ineligible)
    };
    PrefetchMode prefetchMode = PrefetchMode::Unarmed;
    // unique_ptr keeps the cursor's address stable: RowArrayCursor is non-movable and binds raw
    // pointers into its own members, so it must never be relocated after construction.
    std::unique_ptr<RowArrayCursor> prefetch;
    std::size_t prefetchBlockRows = 0;                        // rows materialized by the last FetchArray()
    std::size_t prefetchRowInBlock = 0;                       // 0-based offset of the current logical row within that block
    std::vector<std::function<void()>> prefetchScatters;      // copy current block cell -> bound output
    std::vector<std::function<void()>> prefetchDeferredBinds; // real SQLBindCol thunks for the fallback
    std::vector<PrefetchTarget> prefetchTargets;              // class of each bound column's destination
    bool prefetchBindingUnsupported = false;                  // a bound output column's target type cannot be served
                                                              // from the block buffer, so the set keeps the per-row path
    bool prefetchDeferredBindsIssued = false;                 // the deferred binds are issued for this result set
    bool outputColumnsBoundDirectly = false;                  // a column is bound with SQLBindCol outside the recorded
                                                              // bindings, so only the per-row path fills it
    std::chrono::seconds queryTimeout {};                     // what SetQueryTimeout() asked for, to carry across handles

    static Data const NoData;

    /// @brief Whether the block buffer serves a column of @p sqlType bound to a destination of class
    /// @p target with the value the per-row @c SQLGetData path reads into it. Internal: a member of the
    /// private Data only so it can name the private PrefetchTarget.
    /// @param target The class of the bound destination.
    /// @param sqlType The column's @c SQL_* type code.
    /// @return @c true when prefetch and the per-row path read the same value.
    static bool PrefetchTargetAccepts(PrefetchTarget target, SQLSMALLINT sqlType) noexcept
    {
        auto const isTemporal =
            sqlType == SQL_TYPE_DATE || sqlType == SQL_DATE || sqlType == SQL_TYPE_TIMESTAMP || sqlType == SQL_TIMESTAMP;
        auto const isGuid = sqlType == SQL_GUID;
        // Text renders an integer exactly as the driver does; a floating-point value it would render through
        // std::format (REAL 0.1 as "0.10000000149011612" where the driver gives "0.1"), so those keep the
        // per-row path.
        auto const isIntegerOrBit = sqlType == SQL_BIT || sqlType == SQL_TINYINT || sqlType == SQL_SMALLINT
                                    || sqlType == SQL_INTEGER || sqlType == SQL_BIGINT;
        switch (target)
        {
            case SqlStatement::PrefetchTarget::Any:
                return true;
            case SqlStatement::PrefetchTarget::Numeric:
                return !isTemporal && !isGuid;
            case SqlStatement::PrefetchTarget::Text:
            case SqlStatement::PrefetchTarget::Exact:
                return isIntegerOrBit;
            case SqlStatement::PrefetchTarget::Temporal:
                return isTemporal;
            case SqlStatement::PrefetchTarget::Guid:
                return isGuid;
        }
        return false;
    }
};

SqlStatement::Data const SqlStatement::Data::NoData {};

static auto MakeUnexpected(SqlErrorInfo info, std::string_view query, std::source_location location)
{
    SqlLogger::GetLogger().OnStatementError(info, query, location);
    return std::unexpected { std::move(info) };
}

namespace
{
    /// Packs an integral ODBC statement-attribute value into the SQLPOINTER ABI slot.
    ///
    /// @c SQLSetStmtAttr takes its value argument as @c SQLPOINTER. For attributes whose value is an
    /// integer (e.g. @c SQL_ATTR_ROW_ARRAY_SIZE, @c SQL_ATTR_ROW_BIND_TYPE), ODBC's documented
    /// convention is to pass the integer in the pointer slot. We copy the bit-pattern with
    /// @c std::memcpy instead of @c reinterpret_cast so there is no integer-to-pointer conversion to
    /// reason about (and clang-tidy's @c performance-no-int-to-ptr has nothing to flag).
    ///
    /// @param value The integral attribute value to convey to ODBC.
    /// @return A @c SQLPOINTER carrying the same bit-pattern as @p value.
    [[nodiscard]] SQLPOINTER OdbcIntAttr(SQLULEN value) noexcept
    {
        static_assert(sizeof(SQLPOINTER) >= sizeof(SQLULEN),
                      "SQLPOINTER must be wide enough to carry an integral ODBC attribute value");
        SQLPOINTER ptr = nullptr;
        std::memcpy(static_cast<void*>(&ptr), &value, sizeof(value));
        return ptr;
    }

    /// Hands @p query to the ODBC W entry point @p wideCall, or, for a driver that does not accept wide
    /// query text, to the ANSI entry point @p ansiCall with the UTF-8 bytes unchanged.
    ///
    /// @param connection Decides the entry point, see SqlConnection::AcceptsWideQueryText().
    /// @param query The query text, UTF-8.
    /// @param wideCall Called as `wideCall(SQLWCHAR* text, SQLINTEGER length)`.
    /// @param ansiCall Called as `ansiCall(SQLCHAR* text, SQLINTEGER length)`.
    /// @return What the called entry point returned.
    template <typename WideCall, typename AnsiCall>
    SQLRETURN CallWithQueryText(SqlConnection const& connection,
                                std::string_view query,
                                WideCall const& wideCall,
                                AnsiCall const& ansiCall)
    {
        if (connection.AcceptsWideQueryText())
        {
            auto wQuery = detail::OdbcWideArg { query };
            return wideCall(wQuery.data(), static_cast<SQLINTEGER>(wQuery.buffer.size()));
        }
        auto narrowQuery = std::string { query };
        return ansiCall(reinterpret_cast<SQLCHAR*>(narrowQuery.data()), static_cast<SQLINTEGER>(narrowQuery.size()));
    }
} // namespace

void SqlStatement::RequireIndicators()
{
    auto const count = NumColumnsAffected() + 1;
    if (m_data->indicators.size() <= count)
        m_data->indicators.resize(count + 1);
}

SQLLEN* SqlStatement::GetIndicatorForColumn(SQLUSMALLINT column) noexcept
{
    return &m_data->indicators[column];
}

void SqlStatement::AdoptParameterSlots() noexcept
{
    m_data->slotsBeingBound->bound = m_data->bankBeingBound;
}

SQLLEN* SqlStatement::ProvideInputIndicator()
{
    if (m_parameterBeingBound == 0)
        return ProvideInputIndicators(1);

    auto& bank = m_data->SlotBankFor(m_parameterBeingBound, m_slotReuseBeingBound, m_parameterTookSlots);
    auto const index = bank.indicatorsInUse;
    auto* slot = &bank.firstIndicator;
    if (index > 0)
    {
        if (index > bank.moreIndicators.size())
            bank.moreIndicators.emplace_back(std::make_unique<SQLLEN>());
        slot = bank.moreIndicators[index - 1].get();
    }
    // Counted only once it exists: an allocation that throws takes no slot.
    bank.indicatorsInUse = index + 1;
    *slot = 0;
    return slot;
}

SQLLEN* SqlStatement::ProvideInputIndicators(size_t rowCount)
{
    m_data->batchIndicators.emplace_back(rowCount); // Emplaces a vector of rowCount elements.
    return m_data->batchIndicators.back().data();
}

std::byte* SqlStatement::ProvideBatchStagingBuffer(std::size_t byteCount)
{
    // std::vector<std::byte> allocates via operator new, which yields max_align_t-aligned storage.
    if (m_parameterBeingBound == 0)
        return m_data->batchStagingBuffers.emplace_back(byteCount).data();

    auto& bank = m_data->SlotBankFor(m_parameterBeingBound, m_slotReuseBeingBound, m_parameterTookSlots);
    if (bank.stagingInUse < bank.staging.size())
    {
        // Growing moves the buffer. Only this parameter's binding can point at it: a bind by hand fills the bank
        // the binding does not read, and an execute that binds every parameter anew replaces that binding before
        // any execute reads it again (see ParameterSlotReuse::InPlace).
        auto& slot = bank.staging[bank.stagingInUse];
        if (slot.size() < byteCount)
            slot.resize(byteCount);
        ++bank.stagingInUse; // counted only once it holds the bytes: a resize that throws takes no slot
        return slot.data();
    }
    auto& slot = bank.staging.emplace_back(byteCount);
    bank.stagingInUse = bank.staging.size();
    return slot.data();
}

void SqlStatement::DropRoundBindings()
{
    // A parameter that is not bound again then fails the execute instead of reading a value that is gone.
    RequireSuccess(SQLFreeStmt(m_hStmt, SQL_RESET_PARAMS));
    DropInputParameterKeepAlives();
    m_parameterRoundBound = false;
}

std::optional<SQLSMALLINT> SqlStatement::DescribeInputParameterType(SQLUSMALLINT column) noexcept
{
    if (!m_data->describedParameterTypes)
        m_data->describedParameterTypes = DescribeInputParameterTypes();

    auto const& types = *m_data->describedParameterTypes;
    if (column == 0 || column > types.size() || types[column - 1] == SQL_UNKNOWN_TYPE)
        return std::nullopt;
    return types[column - 1];
}

std::vector<SQLSMALLINT> SqlStatement::DescribeInputParameterTypes() noexcept
{
    if (m_preparedQuery.empty() || m_preparedParameterCount <= 0)
        return {};

    auto const describeAll = [count = static_cast<std::size_t>(m_preparedParameterCount)](SQLHSTMT handle) {
        auto types = std::vector<SQLSMALLINT>(count, SQL_UNKNOWN_TYPE);
        for (auto const index: std::views::iota(std::size_t { 0 }, count))
        {
            auto const column = static_cast<SQLUSMALLINT>(index + 1);
            if (!SQL_SUCCEEDED(SQLDescribeParam(handle, column, &types[index], nullptr, nullptr, nullptr)))
                types[index] = SQL_UNKNOWN_TYPE;
        }
        return types;
    };

    // Nothing bound yet (a NULL in the first slot, or the first NULL a caller binds before any other
    // parameter): this handle can answer for itself, without a second prepare.
    auto boundParameterCount = SQLSMALLINT { -1 };
    SQLHDESC parameterDescriptor {};
    if (SQL_SUCCEEDED(
            SQLGetStmtAttr(m_hStmt, SQL_ATTR_APP_PARAM_DESC, static_cast<SQLPOINTER>(&parameterDescriptor), 0, nullptr)))
        if (!SQL_SUCCEEDED(SQLGetDescField(parameterDescriptor, 0, SQL_DESC_COUNT, &boundParameterCount, 0, nullptr)))
            boundParameterCount = -1;
    if (boundParameterCount == 0)
        return describeAll(m_hStmt);

    try
    {
        auto describer = SqlStatement { *m_connection };
        describer.Prepare(m_preparedQuery);
        return describeAll(describer.NativeHandle());
    }
    catch (...)
    {
        // E.g. the connection is busy with another statement's results. The caller falls back to
        // its default type, which is what it would have bound without a description at all.
        return std::vector<SQLSMALLINT>(static_cast<std::size_t>(m_preparedParameterCount), SQL_UNKNOWN_TYPE);
    }
}

std::byte* SqlStatement::ProvideRowWiseFetchIndicators(std::size_t byteCount)
{
    // std::vector<std::byte> allocates via operator new, which yields max_align_t-aligned storage.
    return m_data->fetchIndicatorBuffers.emplace_back(byteCount).data();
}

void SqlStatement::ReleaseRowWiseFetchIndicators() noexcept
{
    m_data->fetchIndicatorBuffers.clear();
}

void SqlStatement::ClearBatchIndicators()
{
    m_data->batchIndicators.clear();
    m_data->batchIndicators.shrink_to_fit();
    m_data->batchStagingBuffers.clear();
    m_data->batchStagingBuffers.shrink_to_fit();
}

namespace
{
    /// The error of a batch execution the driver did not apply to every parameter set.
    /// @param processedCount The parameter sets the driver reports processed.
    /// @param expectedCount The parameter sets of the batch.
    /// @return The error.
    SqlErrorInfo MakeShortBatchError(SQLULEN processedCount, SQLULEN expectedCount)
    {
        return SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "HY000",
            .message = std::format("Batch processed {} of {} parameter sets; the ODBC driver did not honour the full "
                                   "parameter array.",
                                   processedCount,
                                   expectedCount),
        };
    }
} // namespace

void SqlStatement::ResetParameterArrayBinding() noexcept
{
    // Restore single-row, column-bound parameter binding (the ODBC default). Invoked from Prepare() and,
    // via a scope guard, after a native row-wise batch — including the exception path, which is why this
    // is noexcept and ignores the return codes (resetting to defaults on a live handle does not
    // meaningfully fail, and a cleanup running during stack unwinding must never throw).
    // clang-format off
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER) 1, 0);
    SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_BIND_TYPE, SQL_PARAM_BIND_BY_COLUMN, 0);
    SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_BIND_OFFSET_PTR, nullptr, 0);
    SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAMS_PROCESSED_PTR, nullptr, 0);
    SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_STATUS_PTR, nullptr, 0);
    // clang-format on
}

void SqlStatement::RequireExecuteSucceededOrNoData(SQLRETURN result, std::source_location sourceLocation) const
{
    // A searched UPDATE/DELETE that matched no rows returns SQL_NO_DATA (per the ODBC spec): the
    // statement executed, it simply changed nothing. Treat it as success, matching Execute().
    if (result != SQL_NO_DATA && result != SQL_SUCCESS && result != SQL_SUCCESS_WITH_INFO)
        throw SqlException(SqlErrorInfo::FromStatementHandle(m_hStmt), sourceLocation);
}

void SqlStatement::RequireSuccessfulBatchExecute(SQLRETURN result,
                                                 SQLULEN processedCount,
                                                 SQLULEN expectedCount,
                                                 std::source_location sourceLocation) const
{
    RequireExecuteSucceededOrNoData(result, sourceLocation);

    // Guard against a driver that silently honours fewer parameter sets than requested. The caller
    // initialises processedCount to expectedCount, so a driver that ignores SQL_ATTR_PARAMS_PROCESSED_PTR
    // never trips this; only one that reports a short count does.
    if (SQL_SUCCEEDED(result) && processedCount != expectedCount)
        throw SqlException(MakeShortBatchError(processedCount, expectedCount), sourceLocation);
}

void SqlStatement::PlanPostExecuteCallback(std::function<void()>&& cb)
{
    m_data->postExecuteCallbacks.emplace_back(std::move(cb));
}

void SqlStatement::KeepInputParameterAlive(SQLUSMALLINT column, std::shared_ptr<void const> buffer)
{
    auto& keepAlives = m_data->inputParameterKeepAlives;
    if (keepAlives.size() <= column)
        keepAlives.resize(static_cast<std::size_t>(column) + 1);
    auto& slot = keepAlives[column];
    if (slot.execution != m_executeAttempts)
    {
        // The parameter is bound anew since it was last executed: its previous buffers are no longer bound.
        slot.buffers.clear();
        slot.execution = m_executeAttempts;
    }
    slot.buffers.push_back(std::move(buffer));
}

void SqlStatement::DropInputParameterKeepAlives() noexcept
{
    // Cleared in place, so a statement bound and prepared again and again keeps its slots' capacity.
    for (auto& slot: m_data->inputParameterKeepAlives)
        slot.buffers.clear();
}

void SqlStatement::ProcessPostExecuteCallbacks()
{
    // Every execute of a prepared statement passes here (ExecuteDirect() and ExecuteBatchFetch() forget them in
    // DropOutputColumnBindings(), the next result set in ConsumePendingResults()): its result set is described anew.
    m_data->ForgetResultSetColumns();
    for (auto& cb: m_data->postExecuteCallbacks)
        cb();
    m_data->postExecuteCallbacks.clear();
}

void SqlStatement::PlanPostProcessOutputColumn(std::function<void()>&& cb)
{
    m_data->OutputColumnSlot(m_data->outputColumnBeingBound).postProcess.push_back(std::move(cb));
}

void SqlStatement::PlanPreFetchOutputColumn(SqlOutputColumnPreFetch const& step)
{
    m_data->OutputColumnSlot(m_data->outputColumnBeingBound).preFetch.push_back(step);
}

void SqlStatement::BeginOutputColumnBinding(SQLUSMALLINT column) noexcept
{
    DropOutputColumnCallbacks(column);
    m_data->outputColumnBeingBound = column;
}

void SqlStatement::DropOutputColumnCallbacks(SQLUSMALLINT column) noexcept
{
    if (column < m_data->outputColumnCallbacks.size())
    {
        auto& slot = m_data->outputColumnCallbacks[column];
        slot.preFetch.clear();
        slot.postProcess.clear();
    }
    if (column < m_data->nullResets.size())
        m_data->nullResets[column] = {};
}

void SqlStatement::PlanNullReset(SQLUSMALLINT column, SQLLEN const* indicator, void* target, NullResetFunction reset)
{
    if (m_data->nullResets.size() <= column)
        m_data->nullResets.resize(static_cast<std::size_t>(column) + 1);
    m_data->nullResets[column] = { .indicator = indicator, .target = target, .reset = reset };
}

void SqlStatement::ResetOutputColumnCallbacks() noexcept
{
    for (auto const column: m_data->columnsWithCallbacks)
    {
        auto& slot = m_data->outputColumnCallbacks[column];
        slot.preFetch.clear();
        slot.postProcess.clear();
        slot.listed = false;
    }
    m_data->columnsWithCallbacks.clear();
    m_data->nullResets.clear();
}

SqlServerType SqlStatement::ServerType() const noexcept
{
    return m_connection->ServerType();
}

std::string const& SqlStatement::DriverName() const noexcept
{
    return m_connection->DriverName();
}

bool SqlStatement::ConvertsNarrowIntegerCTypes() const noexcept
{
    return m_connection == nullptr || m_connection->ConvertsNarrowIntegerCTypes();
}

SqlOutputColumnStaging* SqlStatement::ProvideOutputColumnStaging(SQLUSMALLINT column)
{
    auto& slots = m_data->outputColumnStaging;
    if (slots.size() < column)
        slots.resize(column);
    return &slots[column - 1U];
}

bool SqlStatement::BooleanTrueMayBeMinusOne() const noexcept
{
    return m_connection != nullptr && m_connection->BooleanTrueMayBeMinusOne();
}

detail::NarrowTextBinding SqlStatement::NarrowTextBindingMode() const noexcept
{
    return m_connection->NarrowTextBindingMode();
}

SqlStatement::SqlStatement():
    m_data { new Data {
                 .ownedConnection = SqlConnection(),
                 .indicators = {},
                 .batchIndicators = {},
                 .batchStagingBuffers = {},
                 .fetchIndicatorBuffers = {},
                 .outputColumnStaging = {},
                 .postExecuteCallbacks = {},
                 .inputParameterKeepAlives = {},
                 .inlineParameterSlots = {},
                 .moreParameterSlots = {},
                 .slotsBeingBound = nullptr,
                 .bankBeingBound = 0,
                 .outputColumnCallbacks = {},
                 .columnsWithCallbacks = {},
                 .nullResets = {},
                 .outputColumnBeingBound = 0,
                 .declaredOutputColumnSizes = {},
                 .declaredNumericDigits = {},
                 .resultColumnTypes = {},
                 .describedParameterTypes = {},
                 .inputParameterError = {},
                 .prefetchMode = Data::PrefetchMode::Unarmed,
                 .prefetch = {},
                 .prefetchBlockRows = 0,
                 .prefetchRowInBlock = 0,
                 .prefetchScatters = {},
                 .prefetchDeferredBinds = {},
                 .prefetchTargets = {},
                 .prefetchBindingUnsupported = false,
                 .prefetchDeferredBindsIssued = false,
                 .outputColumnsBoundDirectly = false,
                 .queryTimeout = {},
             },

             [](Data* data) {
                 // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
                 delete data;
             } },
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    m_connection { &*m_data->ownedConnection }
{
    if (m_connection->NativeHandle())
    {
        RequireSuccess(SQLAllocHandle(SQL_HANDLE_STMT, m_connection->NativeHandle(), &m_hStmt));
        RegisterHandleTextEntry();
    }
}

SqlStatement::SqlStatement(SqlStatement&& other) noexcept:
    m_data { std::move(other.m_data) },
    m_connection { other.m_connection },
    m_hStmt { other.m_hStmt },
    m_sessionId { other.m_sessionId },
    m_preparedQuery { std::move(other.m_preparedQuery) },
    m_projectedFieldNames { std::move(other.m_projectedFieldNames) },
    m_projectionHasWildcard { other.m_projectionHasWildcard },
    m_executeAttempts { other.m_executeAttempts },
    m_parameterRoundBound { other.m_parameterRoundBound },
    m_expectedParameterCount { other.m_expectedParameterCount },
    m_preparedParameterCount { other.m_preparedParameterCount },
    m_reusedPreparedQuery { other.m_reusedPreparedQuery },
    m_preparedStatementCaching { other.m_preparedStatementCaching }
{
    other.m_data.reset();
    other.m_connection = nullptr;
    other.m_hStmt = SQL_NULL_HSTMT;
}

SqlStatement& SqlStatement::operator=(SqlStatement&& other) noexcept
{
    if (this == &other)
        return *this;

    // The handle this statement holds goes the way the destructor sends it; overwriting it leaked one
    // statement handle per assignment until the connection closed.
    ReleaseHandle();

    m_data = std::move(other.m_data);
    m_connection = other.m_connection;
    m_hStmt = other.m_hStmt;
    m_sessionId = other.m_sessionId;
    m_preparedQuery = std::move(other.m_preparedQuery);
    m_expectedParameterCount = other.m_expectedParameterCount;
    m_preparedParameterCount = other.m_preparedParameterCount;
    m_reusedPreparedQuery = other.m_reusedPreparedQuery;
    m_projectedFieldNames = std::move(other.m_projectedFieldNames);
    m_projectionHasWildcard = other.m_projectionHasWildcard;
    m_executeAttempts = other.m_executeAttempts;
    m_parameterRoundBound = other.m_parameterRoundBound;
    m_preparedStatementCaching = other.m_preparedStatementCaching;

    other.m_data.reset();
    other.m_connection = nullptr;
    other.m_hStmt = SQL_NULL_HSTMT;

    return *this;
}

// Construct a new SqlStatement object, using the given connection.
SqlStatement::SqlStatement(SqlConnection& relatedConnection):
    m_data { new Data(),
             [](Data* data) {
                 // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
                 delete data;
             } },
    m_connection { &relatedConnection }
{
    RequireSuccess(SQLAllocHandle(SQL_HANDLE_STMT, m_connection->NativeHandle(), &m_hStmt));
    RegisterHandleTextEntry();
}

SqlStatement::SqlStatement(std::nullopt_t /*nullopt*/):
    m_data { const_cast<Data*>(&Data::NoData), [](Data* /*data*/) {} }
{
}

SqlStatement::~SqlStatement() noexcept
{
    SqlLogger::GetLogger().OnFetchEnd();
    ReleaseHandle();
}

void SqlStatement::ReleaseHandle() noexcept
{
    if (m_hStmt == SQL_NULL_HSTMT)
        return; // moved-from, or constructed without a connection

    // A statement handle belongs to its connection: closing the connection frees the DBC handle, and
    // the driver manager invalidates every statement hanging off it at that point. Freeing this handle
    // afterwards reads released driver memory, which segfaults under unixODBC. Skip it when the
    // connection is already closed and the handle is therefore gone with it.
    //
    // This precedes the pooling below deliberately: a handle whose connection is gone must not be
    // handed to that connection's cache either. Close() clears the cache for the same reason.
    //
    // A moved-from SqlConnection also reports a null handle, and there the statement handle is still
    // live (owned by the connection it was moved into), so skipping the free leaks it. Distinguishing
    // the two is possible -- Close() leaves the connection's private data intact whereas the move
    // constructor clears it -- but needs a predicate SqlConnection does not currently expose. The
    // leak only arises if a statement outlives a move of the connection it was allocated from, which
    // already leaves the statement unusable, so the crash is the case worth handling here.
    if (m_connection && !m_connection->NativeHandle())
        return;

    // Likewise when the connection has connected again since (Connect() disconnects first) or was
    // replaced by move assignment: the handle died with the session it was allocated in, and must
    // neither be freed again nor handed to the new session's cache.
    ForgetHandleOfEndedSession();
    if (m_hStmt == SQL_NULL_HSTMT)
        return;

    // Hand the prepared handle back to the connection's pool, so the next statement preparing the same
    // query text can re-execute it. Falls through to freeing it when the pool declines to take it.
    if (ReleasePreparedHandle())
        return;

    if (m_connection)
        m_connection->UntrackStatementHandle(m_hStmt);
    detail::UnregisterAnsiOnlyHandle(m_hStmt);
    SQLFreeHandle(SQL_HANDLE_STMT, m_hStmt);
    m_hStmt = SQL_NULL_HSTMT;
}

void SqlStatement::RegisterHandleTextEntry()
{
    m_sessionId = m_connection->SessionId();
    if (m_hStmt != SQL_NULL_HSTMT)
        m_connection->TrackStatementHandle(m_hStmt);
    if (m_hStmt != SQL_NULL_HSTMT && !m_connection->AcceptsWideQueryText())
        detail::RegisterAnsiOnlyHandle(m_hStmt, m_connection->NativeHandle());
}

void SqlStatement::SetPreparedStatementCaching(SqlPreparedStatementCaching caching) noexcept
{
    m_preparedStatementCaching = caching;
}

void SqlStatement::SetQueryTimeout(std::chrono::seconds timeout)
{
    if (timeout < std::chrono::seconds::zero())
        throw std::invalid_argument("The query timeout must not be negative.");

    RequireCurrentSession();
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_QUERY_TIMEOUT, OdbcIntAttr(static_cast<SQLULEN>(timeout.count())), 0));
    m_data->queryTimeout = timeout;
}

std::chrono::seconds SqlStatement::QueryTimeout() const
{
    RequireLiveHandle();
    auto timeout = SQLULEN {};
    RequireSuccess(SQLGetStmtAttr(m_hStmt, SQL_ATTR_QUERY_TIMEOUT, &timeout, 0, nullptr));
    return std::chrono::seconds { static_cast<std::chrono::seconds::rep>(timeout) };
}

void SqlStatement::ApplyQueryTimeoutToNewHandle()
{
    if (m_data->queryTimeout != std::chrono::seconds::zero())
        RequireSuccess(SQLSetStmtAttr(
            m_hStmt, SQL_ATTR_QUERY_TIMEOUT, OdbcIntAttr(static_cast<SQLULEN>(m_data->queryTimeout.count())), 0));
}

SqlPreparedStatementCache* SqlStatement::UsablePreparedStatementCache() const noexcept
{
    if (m_preparedStatementCaching == SqlPreparedStatementCaching::Disabled || m_connection == nullptr)
        return nullptr;

    auto& cache = m_connection->PreparedStatementCache();
    return cache.IsEnabled() ? &cache : nullptr;
}

bool SqlStatement::ReleasePreparedHandle() noexcept
{
    auto* const cache = UsablePreparedStatementCache();
    return cache != nullptr && ReleasePreparedHandle(*cache);
}

namespace
{
    /// The error of executing or fetching through a statement whose connection session ended.
    SqlErrorInfo EndedSessionError()
    {
        return SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "08003",
            .message = "The statement was prepared in a connection session that has ended (the connection was closed "
                       "or connected again): prepare it again.",
        };
    }
} // namespace

void SqlStatement::RequireCurrentSession()
{
    ForgetHandleOfEndedSession();
    RequireLiveHandle();
}

bool SqlStatement::HasLiveHandle() const noexcept
{
    return m_connection == nullptr || (m_hStmt != SQL_NULL_HSTMT && m_connection->SessionId() == m_sessionId);
}

void SqlStatement::RequireLiveHandle() const
{
    // A moved-from statement, or one constructed without a connection, has no handle and no state of its own:
    // nothing may be bound, executed or read through it.
    if (m_connection == nullptr && m_hStmt == SQL_NULL_HSTMT)
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "HY000",
            .message = "The statement has no statement handle (it was moved from, or constructed without a connection).",
        });

    if (HasLiveHandle())
        return;

    // A statement with a connection holds a handle unless its session ended (or the connection was never
    // connected): every execution fails the same way until it is prepared again on a live session.
    throw SqlException(EndedSessionError());
}

SqlErrorInfo SqlStatement::LastError() const
{
    // The diagnostics of a handle that died with an ended session are gone with it.
    if (!HasLiveHandle())
        return EndedSessionError();
    return SqlErrorInfo::FromStatementHandle(m_hStmt);
}

void SqlStatement::ForgetHandleOfEndedSession() noexcept
{
    if (m_hStmt == SQL_NULL_HSTMT || m_connection == nullptr || m_connection->SessionId() == m_sessionId)
        return;

    // The driver freed this handle together with the session it belonged to (Close(), a re-connect, or
    // the connection being move-assigned): it must be neither freed again nor pooled, and what it was
    // prepared for is gone with it.
    detail::UnregisterAnsiOnlyHandle(m_hStmt);
    m_hStmt = SQL_NULL_HSTMT;
    m_preparedQuery.clear();
    m_expectedParameterCount = 0;
    m_preparedParameterCount = 0;
    m_reusedPreparedQuery = false;
    m_numColumns.reset();
}

bool SqlStatement::ReleasePreparedHandle(SqlPreparedStatementCache& cache) noexcept
{
    ForgetHandleOfEndedSession();
    if (m_hStmt == SQL_NULL_HSTMT || m_preparedQuery.empty())
        return false;

    // BindInputParameter() replaces m_expectedParameterCount with the "count unknown" sentinel, so that
    // member no longer describes the query once a caller bound parameters by hand; pooling the sentinel
    // would make every later Execute(args...) on this query text reject its arguments.
    // m_preparedParameterCount is the untouched count for m_preparedQuery — SQLNumParams() reported it
    // at prepare time, and a cache hit copies it off the pooled handle — so the real count is already
    // known here and asking the driver again would add an ODBC call to every release.
    auto const parameterCount = m_preparedParameterCount;

    // The pooled handle must come back neutral: cursor closed (CloseCursor also tears down any block
    // prefetch still referencing the handle), columns unbound, parameter buffers and the parameter-array
    // attributes reset. None of these unprepare the statement.
    CloseCursor();
    SQLFreeStmt(m_hStmt, SQL_UNBIND);
    DropOutputColumnBindings();
    SQLFreeStmt(m_hStmt, SQL_RESET_PARAMS);
    DropInputParameterKeepAlives();
    m_parameterRoundBound = false;
    ResetParameterArrayBinding();

    // A statement attribute outlives SQLFreeStmt, so the handle's next user would inherit this timeout.
    if (m_data->queryTimeout != std::chrono::seconds::zero())
        SQLSetStmtAttr(m_hStmt, SQL_ATTR_QUERY_TIMEOUT, OdbcIntAttr(0), 0);

    m_connection->UntrackStatementHandle(m_hStmt); // the cache owns it now
    cache.Release(m_preparedQuery,
                  SqlPreparedStatementCache::PreparedHandle { .nativeHandle = m_hStmt, .parameterCount = parameterCount });

    m_hStmt = SQL_NULL_HSTMT;
    m_preparedQuery.clear();
    m_expectedParameterCount = 0;
    m_numColumns.reset();
    return true;
}

void SqlStatement::EnsureStatementHandle()
{
    if (m_hStmt == SQL_NULL_HSTMT && m_connection != nullptr)
    {
        m_connection->RequireSuccess(SQLAllocHandle(SQL_HANDLE_STMT, m_connection->NativeHandle(), &m_hStmt));
        RegisterHandleTextEntry();
        ApplyQueryTimeoutToNewHandle();
    }
}

void SqlStatement::ReleasePreparedHandleForDirectExecution()
{
    // SQLExecDirect discards whatever this handle was prepared for, so park it in the connection's pool
    // first: a later Prepare() of that query text then still finds it. This matters for the DataMapper,
    // which drives its INSERT through one statement and immediately reuses it for the direct
    // last-insert-id query.
    ForgetHandleOfEndedSession();
    ReleasePreparedHandle();
    EnsureStatementHandle();
}

bool SqlStatement::AcquirePreparedHandle(SqlPreparedStatementCache& cache, std::string_view query)
{
    // Park the handle we hold before looking one up: re-preparing the same query then finds exactly the
    // handle just parked, which is what makes a repeated Prepare() of one query text free.
    ReleasePreparedHandle(cache);

    auto const pooled = cache.Acquire(query);
    if (!pooled)
    {
        EnsureStatementHandle();
        return false;
    }

    // Whatever we still hold was not worth pooling (it carries no prepared query), so it is surplus now.
    if (m_hStmt != SQL_NULL_HSTMT)
    {
        m_connection->UntrackStatementHandle(m_hStmt);
        detail::UnregisterAnsiOnlyHandle(m_hStmt);
        SQLFreeHandle(SQL_HANDLE_STMT, m_hStmt);
    }

    m_hStmt = pooled->nativeHandle;
    m_connection->TrackStatementHandle(m_hStmt);
    m_sessionId = m_connection->SessionId(); // pooled handles belong to the current session
    ApplyQueryTimeoutToNewHandle();
    // Both counts: m_expectedParameterCount is what Execute() validates against, m_preparedParameterCount
    // is what a later release pools again (and what the own-handle reuse path restores).
    m_expectedParameterCount = pooled->parameterCount;
    m_preparedParameterCount = pooled->parameterCount;
    return true;
}

SqlStatement SqlStatement::Prepare(std::string_view query) &&
{
    auto resultStatement = SqlStatement { std::move(*this) };
    resultStatement.Prepare(query);
    return resultStatement;
}

void SqlStatement::Prepare(std::string_view query) &
{
    ZoneScopedN("SqlStatement::Prepare");
    ZoneTextObject(query);
    SqlLogger::GetLogger().OnPrepare(query);
    LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::Prepare);

    // A handle that died with an earlier session of the connection is replaced by a fresh one.
    ForgetHandleOfEndedSession();
    EnsureStatementHandle();

    // Preparing the very same query text again is a wasted round-trip: the handle already holds that
    // prepared statement. It is a common shape - one loader, one INSERT or one QuerySingle repeated
    // per record - and the saving is dialect-dependent but large where it applies: measured over 1000
    // identical single-row selects, skipping the re-prepare took PostgreSQL from 1053 ms to 190 ms
    // (psqlODBC prepares server-side, one round-trip per call), while MS SQL Server and SQLite are
    // unaffected because their drivers already fold it away.
    //
    // Everything below this decision still runs unconditionally: the handle carries column bindings,
    // indicators, post-execute callbacks and possibly parameter-array attributes from the previous
    // execution, and those must be torn down whether or not the query text changed.
    bool const reusePreparedQuery = !m_preparedQuery.empty() && m_preparedQuery == query;

    // Repeating the query text this statement already holds is served from its own handle, cache or no
    // cache. Routing it through the pool instead - park the handle, look the same text straight back up -
    // reaches the same handle without a SQLPrepare, but pays a cursor close, a parameter reset and two
    // string allocations for the trip; measured over 1000 DataMapper::QuerySingle calls, which re-prepare
    // one query text through the mapper's own statement, that trip cost 10% on MS SQL Server and 6% on
    // SQLite. The pool is consulted only when this statement cannot answer from the handle it holds.
    // The reuse is still counted, as Statistics::directReuses, so "no SQLPrepare was issued" stays
    // observable for every prepare the cache is responsible for.
    auto* const cache = UsablePreparedStatementCache();
    if (cache != nullptr && reusePreparedQuery)
        cache->RecordDirectReuse();

    // m_preparedQuery names what the handle holds, so a new text is committed to it only once the handle
    // holds it: straight away for a pooled handle prepared for it, otherwise by PrepareOnHandle() once
    // SQLPrepare succeeded. Copied up front because `query` may view m_preparedQuery itself (e.g.
    // stmt.Prepare(stmt.PreparedQuery())), which AcquirePreparedHandle() clears when it parks the handle.
    // Reusing needs neither: m_preparedQuery already holds exactly this text, and that is the hot path
    // a repeated Prepare() of one query takes.
    auto acquiredFromCache = false;
    auto queryText = std::string {};
    if (!reusePreparedQuery)
    {
        queryText = std::string(query);
        if (cache != nullptr)
            acquiredFromCache = AcquirePreparedHandle(*cache, queryText);
    }

    bool const skipReprepare = acquiredFromCache || reusePreparedQuery;

    // Either form of reuse can go stale server-side (a schema change invalidates the cached plan), so
    // both are covered by the same retry below.
    m_reusedPreparedQuery = skipReprepare;
    const_cast<SqlStatement*>(this)->m_numColumns.reset();

    // Raw SQL carries no column-name mapping; drop the previous one so its names cannot resolve
    // against the new query's result columns. The query-object overloads re-adopt afterwards.
    m_projectedFieldNames.clear();
    m_projectionHasWildcard = false;

    if (!reusePreparedQuery)
        m_data->describedParameterTypes.reset();

    m_data->postExecuteCallbacks.clear();

    // Reset parameter-array binding attributes that a preceding batch execution may have left on the
    // handle. SqlStatement handles are reused (e.g. by DataMapper) across single and batched executes;
    // without this reset a subsequent single Execute() would inherit a stale PARAMSET_SIZE and a
    // dangling row-wise PARAM_BIND_OFFSET_PTR/PARAM_BIND_TYPE.
    ResetParameterArrayBinding();

    // Unbinds the columns, if any
    RequireSuccess(SQLFreeStmt(m_hStmt, SQL_UNBIND));
    DropOutputColumnBindings();

    // Drops the previous query's parameter bindings. SQLPrepare does not clear them, and they are not
    // inert: the MS SQL Server driver answers SQLDescribeParam from these descriptors once a describe
    // has failed, so a NULL bound for the new query would take the type the previous query had bound
    // in that slot - e.g. a datetime2 NULL sent into a float column (#616).
    RequireSuccess(SQLFreeStmt(m_hStmt, SQL_RESET_PARAMS));
    // Only now that no parameter reads them: a throw above leaves the parameters bound, with their copies, their
    // batch storage and their round still in place. Each parameter's slots stay allocated for its next binding,
    // so re-preparing (as DataMapper's Create() does) reallocates nothing.
    DropInputParameterKeepAlives();
    m_data->batchIndicators.clear();
    m_data->batchStagingBuffers.clear();
    m_parameterRoundBound = false;

    // Prepares the statement on the W (Unicode) entry point so the ODBC driver stays
    // on the same Unicode-app track that SQLDriverConnectW set up. Mixing A and W
    // calls on the same handle works in theory (the Driver Manager auto-translates),
    // but psqlODBC has historically treated SQL_C_CHAR parameter binds differently
    // depending on the variant of the most recent statement-text call — so we keep
    // the path uniformly W to side-step that.
    if (acquiredFromCache)
        // The pooled handle holds exactly this text, and AcquirePreparedHandle() already restored
        // m_expectedParameterCount from its recorded (never-sentinel) parameter count; see
        // ReleasePreparedHandle().
        m_preparedQuery = std::move(queryText);
    else if (!skipReprepare)
        PrepareOnHandle(std::move(queryText));
    else
        // The own-handle fast path skipped SQLNumParams(), so restore what it would have reported.
        // BindInputParameter() overwrites m_expectedParameterCount with SQLSMALLINT max to mean "the
        // caller bound the parameters by hand"; leaving that in place would make the next
        // Execute()/ExecuteBatch() reject its argument count (e.g. Create() followed by CreateAll(),
        // which prepare byte-identical INSERT text), and would size the indicator vector to 32768 entries.
        m_expectedParameterCount = m_preparedParameterCount;

    m_data->indicators.resize(static_cast<size_t>(m_expectedParameterCount) + 1);
}

bool SqlStatement::RetryStalePreparedStatement(SQLRETURN result)
{
    // Going through the seam here, rather than a bare SQL_SUCCEEDED(result), lets a test install a
    // SqlFaultSource that forces this gate to treat an actually-successful SQLExecute as a failure,
    // so the recovery arms below are reachable without a driver that will fail on demand (see #585).
    auto const executeOutcome = detail::CheckOdbcCall(result, m_hStmt);
    if (executeOutcome || result == SQL_NO_DATA || !m_reusedPreparedQuery)
        return false;

    // SQLSTATEs that mean "the prepared statement this handle holds can no longer be executed", as
    // opposed to "this statement ran and the data was rejected". Only these are worth a second
    // attempt: re-running a constraint violation would just fail again.
    //
    // - 42S02 The plan names a table that no longer resolves. MS SQL Server compiles a prepared
    //         statement against the object *ids* it saw, so dropping and recreating a table between
    //         two executions of the same handle invalidates the plan while the SQL text stays valid -
    //         exactly the shape a schema migration produces.
    // - 42P01 The PostgreSQL spelling of the same condition (`undefined_table`).
    // - 0A000 PostgreSQL raises `cached plan must not change result type` when DDL changed a table
    //         the cached plan reads.
    // - 26000 The server no longer knows the prepared statement (e.g. after a `DISCARD ALL`).
    // - 42P05 A duplicate prepared-statement name on the PostgreSQL side.
    //
    // Re-preparing a statement whose table is genuinely absent costs one extra round-trip and then
    // reports the same error, so a real failure is still a failure.
    static constexpr auto StalePreparedStatementStates =
        std::array<std::string_view, 5> { "42S02", "42P01", "0A000", "26000", "42P05" };

    // An injected failure carries its own diagnostic, because the real SQLExecute succeeded and so
    // left none on the handle; reading the handle regardless would match no stale-plan state and
    // return before re-preparing, defeating the seam. See EffectiveError().
    auto const errorInfo = executeOutcome.EffectiveError([this] { return SqlErrorInfo::FromStatementHandle(m_hStmt); });
    if (!std::ranges::contains(StalePreparedStatementStates, std::string_view { errorInfo.sqlState }))
        return false;

    SqlLogger::GetLogger().OnWarning(std::format(
        "Re-preparing statement after the server rejected the cached one ({}): {}", errorInfo.sqlState, m_preparedQuery));

    PrepareOnHandle(std::string { m_preparedQuery });
    m_reusedPreparedQuery = false;
    m_data->describedParameterTypes.reset();
    return true;
}

void SqlStatement::PrepareOnHandle(std::string queryText)
{
    try
    {
        RequireSuccess(CallWithQueryText(
            *m_connection,
            queryText,
            [this](SQLWCHAR* text, SQLINTEGER length) { return SQLPrepareW(m_hStmt, text, length); },
            [this](SQLCHAR* text, SQLINTEGER length) { return SQLPrepare(m_hStmt, text, length); }));
        RequireSuccess(SQLNumParams(m_hStmt, &m_expectedParameterCount));
        m_preparedParameterCount = m_expectedParameterCount;
        m_preparedQuery = std::move(queryText);
    }
    catch (...)
    {
        // After a failed prepare (SQLite prepares eagerly and fails right here) the handle holds no
        // known statement, so no text may stay recorded for it: the next Prepare() of that text would
        // take the reuse fast path, skip SQLPrepare, and execute whatever the handle last held with a
        // stale parameter count - and the handle must not be parked in the prepared-statement cache
        // under it either.
        m_preparedQuery.clear();
        m_expectedParameterCount = 0;
        m_preparedParameterCount = 0;
        m_reusedPreparedQuery = false;
        throw;
    }
}

SQLUSMALLINT SqlStatement::ResolveColumnName(std::string_view name) const
{
    if (m_projectedFieldNames.empty())
        throw std::invalid_argument {
            m_projectionHasWildcard
                ? std::format("Cannot resolve column \"{}\" by name: the query projects a wildcard, so the "
                              "number of result columns is not known at build time. Project the columns "
                              "explicitly to address them by name.",
                              name)
                : std::format("Cannot resolve column \"{}\" by name: this statement was not composed from a "
                              "query builder, so it carries no column-name mapping. Use the column index "
                              "instead, or build the query with SqlQueryBuilder.",
                              name)
        };

    // An unnamed projection is stored as an empty slot, so an empty lookup name must not match one.
    if (name.empty())
        throw std::invalid_argument { std::format("Cannot resolve a column by an empty name. Projected "
                                                  "columns are: {}.",
                                                  DescribeProjectedFieldNames()) };

    auto const match = std::ranges::find(m_projectedFieldNames, name);
    if (match == m_projectedFieldNames.end())
        throw std::invalid_argument { std::format(
            "Unknown column \"{}\". Projected columns are: {}.", name, DescribeProjectedFieldNames()) };

    if (std::ranges::find(std::ranges::next(match), m_projectedFieldNames.end(), name) != m_projectedFieldNames.end())
        throw std::invalid_argument { std::format(
            "Column \"{}\" is ambiguous: it is projected more than once. Alias the duplicates with "
            "Field(...).As(\"alias\") to address them individually.",
            name) };

    return static_cast<SQLUSMALLINT>(std::ranges::distance(m_projectedFieldNames.begin(), match) + 1);
}

std::string SqlStatement::DescribeProjectedFieldNames() const
{
    auto description = std::string {};
    for (auto const& projectedName: m_projectedFieldNames)
    {
        if (!description.empty())
            description += ", ";
        description += projectedName.empty() ? std::string { "<unnamed>" } : std::format("\"{}\"", projectedName);
    }
    return description;
}

SqlResultCursor SqlStatement::ExecuteDirect(std::string_view const& query, std::source_location location)
{
    ZoneScopedN("SqlStatement::ExecuteDirect");
    ZoneTextObject(query);
    if (query.empty())
        return SqlResultCursor { *this };

    auto const leavesPreparedQuery = !m_preparedQuery.empty();
    ReleasePreparedHandleForDirectExecution();

    m_preparedQuery.clear();
    m_reusedPreparedQuery = false;
    m_data->describedParameterTypes.reset();
    m_numColumns.reset();

    // See the note in Prepare(): raw SQL must not inherit a previous query's column names.
    m_projectedFieldNames.clear();
    m_projectionHasWildcard = false;

    RequireSuccess(SQLFreeStmt(m_hStmt, SQL_UNBIND));
    DropOutputColumnBindings();

    // Parameters bound by hand for this direct query stay bound for it and keep their slots, which go back only at
    // Prepare() or where every parameter is bound anew, and their copies, which a parameter bound again after this
    // execution replaces. The parameters bound for a prepared query this call replaces end with it, as they do
    // above when the prepared-statement cache parks the handle: reset, so the driver reads none of the released
    // copies.
    if (leavesPreparedQuery)
    {
        RequireSuccess(SQLFreeStmt(m_hStmt, SQL_RESET_PARAMS));
        DropInputParameterKeepAlives();
        m_parameterRoundBound = false;
    }
    m_data->batchIndicators.clear();

    SqlLogger::GetLogger().OnExecuteDirect(query);
    LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::ExecuteDirect);

    // An executed binding, whatever the outcome: a parameter bound again from here on replaces its copies.
    ++m_executeAttempts;
    auto const rc = ExecDirectOnHandle(query);
    // SQL_NO_DATA from SQLExecDirect signals "searched UPDATE/DELETE affected no rows"
    // (per ODBC spec) — and the SQLite ODBC driver also returns it for INSERT … SELECT
    // that copies zero rows. That is not a failure: the statement executed, it simply
    // produced no row changes. Treat it as success.
    if (rc != SQL_NO_DATA)
        RequireSuccess(rc, location);
    return SqlResultCursor { *this };
}

SQLRETURN SqlStatement::ExecDirectOnHandle(std::string_view query)
{
    return CallWithQueryText(
        *m_connection,
        query,
        [this](SQLWCHAR* text, SQLINTEGER length) { return SQLExecDirectW(m_hStmt, text, length); },
        [this](SQLCHAR* text, SQLINTEGER length) { return SQLExecDirect(m_hStmt, text, length); });
}

SqlResultCursor SqlStatement::ExecuteWithVariants(std::vector<SqlVariant> const& args)
{
    ZoneScopedN("SqlStatement::ExecuteWithVariants");
    ZoneTextObject(m_preparedQuery);
    RequireCurrentSession();
    SqlLogger::GetLogger().OnExecute(m_preparedQuery);

    if (!(m_expectedParameterCount == (std::numeric_limits<decltype(m_expectedParameterCount)>::max)() && args.empty())
        && !(static_cast<size_t>(m_expectedParameterCount) == args.size()))
        throw std::invalid_argument { "Invalid argument count" };

    // Every parameter is bound below, each reusing its slots; without arguments, those bound by hand stay bound.
    if (!args.empty())
        m_parameterRoundBound = true;

#if !defined(__cpp_lib_ranges_enumerate)
    int i { -1 };
    for (auto const& arg: args)
    {
        ++i;
#else
    for (auto const& [i, arg]: args | std::views::enumerate)
    {
#endif
        RequireSuccess(BindParameterValue(static_cast<SQLUSMALLINT>(1 + i), arg, ParameterSlotReuse::InPlace));
    }

    {
        LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::Execute);
        ++m_executeAttempts;
        auto rc = SQLExecute(m_hStmt);

        // A prepared statement Prepare() reused rather than re-issued can have gone stale server-side.
        if (RetryStalePreparedStatement(rc))
            rc = SQLExecute(m_hStmt);

        if (rc != SQL_NO_DATA)
            RequireSuccess(rc);
    }
    ProcessPostExecuteCallbacks();
    return SqlResultCursor { *this };
}

void SqlStatement::StartRawBatchRound(std::span<SqlRawColumn const> columns)
{
    if (m_expectedParameterCount != static_cast<SQLSMALLINT>(columns.size()))
        throw std::invalid_argument { "Invalid number of columns" };
    m_parameterRoundBound = true;
}

void SqlStatement::BindRawBatchColumns(std::span<SqlRawColumn const> columns,
                                       std::size_t rowCount,
                                       std::source_location sourceLocation)
{
    static SQLLEN ZeroOffset = 0;
    // clang-format off
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER) rowCount, 0), sourceLocation);
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_BIND_OFFSET_PTR, &ZeroOffset, 0), sourceLocation);
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_BIND_TYPE, SQL_PARAM_BIND_BY_COLUMN, 0), sourceLocation);
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_OPERATION_PTR, SQL_PARAM_PROCEED, 0), sourceLocation);
    // clang-format on

    for (auto const index: std::views::iota(size_t { 0 }, columns.size()))
        RequireSuccess(SqlDataBinder<SqlRawColumn>::InputParameter(
                           m_hStmt, static_cast<SQLUSMALLINT>(index + 1), columns[index], *this),
                       sourceLocation);
}

SqlResultCursor SqlStatement::ExecuteBatch(std::span<SqlRawColumn const> columns, size_t rowCount)
{
    ZoneScopedN("SqlStatement::ExecuteBatch");
    ZoneTextObject(m_preparedQuery);
    RequireCurrentSession();
    ZoneValue(rowCount);
    SqlLogger::GetLogger().OnExecute(m_preparedQuery);

    // Refused before the guard below is installed, so a refused batch releases no copy of a parameter bound by hand.
    StartRawBatchRound(columns);

    // Restore single-row parameter binding on every exit, as the other batches do: a parameter-set size left
    // on the handle would run the next single-row execute through that many sets of one-row buffers.
    auto const restoreParameterBinding = detail::Finally([this] {
        ResetParameterArrayBinding();
        ClearBatchIndicators();
        DropInputParameterKeepAlives();
    });
    BindRawBatchColumns(columns, rowCount, std::source_location::current());

    {
        LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::ExecuteBatch);
        ++m_executeAttempts;
        RequireSuccess(SQLExecute(m_hStmt));
    }
    ProcessPostExecuteCallbacks();
    return SqlResultCursor { *this };
}

SqlResultCursor SqlStatement::ExecuteBatch(std::span<SqlRawColumn const> columns,
                                           std::size_t rowCount,
                                           std::span<SQLUSMALLINT> paramStatus,
                                           SQLULEN& paramsProcessed)
{
    ZoneScopedN("SqlStatement::ExecuteBatch(status)");
    ZoneTextObject(m_preparedQuery);
    RequireCurrentSession();
    ZoneValue(rowCount);
    SqlLogger::GetLogger().OnExecute(m_preparedQuery);

    if (paramStatus.size() < rowCount)
        throw std::invalid_argument { "The parameter status array is smaller than the batch" };

    // A driver that ignores either pointer leaves these values, so the checks below never false-trip on it.
    std::ranges::fill(paramStatus.first(rowCount), static_cast<SQLUSMALLINT>(SQL_PARAM_UNUSED));
    paramsProcessed = rowCount;

    // Refused before the guard below is installed, so a refused batch releases no copy of a parameter bound by hand.
    StartRawBatchRound(columns);

    // Unbind the caller's status and processed storage on EVERY exit, so that a later execution on this
    // handle can never write through them after they went out of scope.
    auto const unbindStatus = detail::Finally([this] {
        ResetParameterArrayBinding();
        ClearBatchIndicators();
        DropInputParameterKeepAlives();
    });
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_STATUS_PTR, paramStatus.data(), 0));
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAMS_PROCESSED_PTR, &paramsProcessed, 0));
    BindRawBatchColumns(columns, rowCount, std::source_location::current());

    {
        LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::ExecuteBatch);
        ++m_executeAttempts;
        RequireSuccess(SQLExecute(m_hStmt));
    }

    // SQL_SUCCESS_WITH_INFO may hide failed rows: only their status tells. The diagnostics are taken
    // before anything else runs on the handle, which would clear them.
    if (std::ranges::contains(paramStatus.first(rowCount), static_cast<SQLUSMALLINT>(SQL_PARAM_ERROR)))
        throw SqlException(SqlErrorInfo::FromStatementHandle(m_hStmt));
    if (paramsProcessed < rowCount)
        throw SqlException(MakeShortBatchError(paramsProcessed, rowCount));

    ProcessPostExecuteCallbacks();
    return SqlResultCursor { *this };
}

RowArrayCursor SqlStatement::ExecuteBatchFetch(std::string_view query, std::size_t arrayDepth)
{
    ZoneScopedN("SqlStatement::ExecuteBatchFetch");
    ZoneTextObject(query);
    ZoneValue(arrayDepth);

    if (arrayDepth == 0)
        throw std::invalid_argument { "arrayDepth must be greater than zero" };

    auto const leavesPreparedQuery = !m_preparedQuery.empty();
    ReleasePreparedHandleForDirectExecution();

    m_preparedQuery.clear();
    m_reusedPreparedQuery = false;
    m_data->describedParameterTypes.reset();
    m_numColumns.reset();

    // See the note in Prepare(): raw SQL must not inherit a previous query's column names.
    m_projectedFieldNames.clear();
    m_projectionHasWildcard = false;

    RequireSuccess(SQLFreeStmt(m_hStmt, SQL_UNBIND));
    DropOutputColumnBindings();

    // Parameters bound by hand for this direct query stay bound for it and keep their slots, which go back only at
    // Prepare() or where every parameter is bound anew, and their copies, which a parameter bound again after this
    // execution replaces. The parameters bound for a prepared query this call replaces end with it, as they do
    // above when the prepared-statement cache parks the handle: reset, so the driver reads none of the released
    // copies.
    if (leavesPreparedQuery)
    {
        RequireSuccess(SQLFreeStmt(m_hStmt, SQL_RESET_PARAMS));
        DropInputParameterKeepAlives();
        m_parameterRoundBound = false;
    }
    m_data->batchIndicators.clear();

    SqlLogger::GetLogger().OnExecuteDirect(query);
    LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::ExecuteDirect);

    // An executed binding, whatever the outcome: a parameter bound again from here on replaces its copies.
    ++m_executeAttempts;
    auto const rc = ExecDirectOnHandle(query);
    if (rc != SQL_NO_DATA)
        RequireSuccess(rc);

    return RowArrayCursor { *this, arrayDepth };
}

// Retrieves the number of rows affected by the last query.
size_t SqlStatement::NumRowsAffected() const
{
    RequireLiveHandle();
    SQLLEN numRowsAffected {};
    RequireSuccess(SQLRowCount(m_hStmt, &numRowsAffected));
    return static_cast<size_t>(numRowsAffected);
}

// Retrieves the number of columns affected by the last query.
size_t SqlStatement::NumColumnsAffected() const
{
    RequireLiveHandle();
    if (!m_numColumns)
    {
        SQLSMALLINT numColumns {};
        RequireSuccess(SQLNumResultCols(m_hStmt, &numColumns));
        const_cast<SqlStatement*>(this)->m_numColumns = numColumns;
    }

    return static_cast<size_t>(m_numColumns.value()); // NOLINT(bugprone-unchecked-optional-access)
}

// Retrieves the last insert ID of the last query's primary key.
size_t SqlStatement::LastInsertId(std::string_view tableName)
{
    return ExecuteDirectScalar<size_t>(Query(tableName).LastInsertId()).value_or(0);
}

namespace
{
    /// Sentinel for "no current row yet" in the block-prefetch row cursor (before the first row of a
    /// result set is served).
    constexpr std::size_t NoPrefetchRow = (std::numeric_limits<std::size_t>::max)();

    /// @brief Whether a column's reported SQL type maps to a representation the block-prefetch path can
    /// serve faithfully on the current backend — the natural-mapping allowlist.
    ///
    /// The fixed-width classes (integer, floating-point, DATE, TIMESTAMP) and @c SQL_GUID are bound by
    /// @ref RowArrayCursor as a dedicated, encoding-independent C representation (@c Int64 / @c Double /
    /// @c Date / @c Timestamp / @c Guid) that @ref SqlStatement::ConvertCell reconstructs exactly on every
    /// backend.
    ///
    /// Character columns deliberately keep the per-row @c SQLFetch path. Faithful block reconstruction of
    /// text is not achievable uniformly across the supported backends: MS SQL Server's narrow reads return
    /// the client codepage (not UTF-8) with a target-width-dependent representation, and SQLite's dynamic
    /// typing reports text columns with an unreliable (often too-small, and unenforced) column size, which
    /// would truncate a longer value during a bulk fetch. NUMERIC/DECIMAL (which several drivers surface as
    /// text), TIME, binary and LOB columns likewise keep the per-row path, where the dedicated single-row
    /// binders already handle their representation. See docs/best-practices.md.
    /// @param sqlType The @c SQL_* type code reported by @c SQLDescribeCol.
    constexpr bool PrefetchableSqlType(SQLSMALLINT sqlType) noexcept
    {
        switch (sqlType)
        {
            case SQL_BIT:
            case SQL_TINYINT:
            case SQL_SMALLINT:
            case SQL_INTEGER:
            case SQL_BIGINT:
            case SQL_REAL:
            case SQL_FLOAT:
            case SQL_DOUBLE:
            case SQL_TYPE_DATE:
            case SQL_DATE:
            case SQL_TYPE_TIMESTAMP:
            case SQL_TIMESTAMP:
            case SQL_GUID:
                return true;
            default:
                return false;
        }
    }

} // namespace

std::size_t SqlStatement::EffectivePrefetchDepth() const noexcept
{
    // Gate the connection's configured depth by the driver's row-array capability; on backends that do
    // not honour SQL_ATTR_ROW_ARRAY_SIZE this collapses to 1 (disabled), so the per-row path is kept.
    if (!m_connection || !m_connection->SupportsNativeRowArrayFetch())
        return 1;
    return m_connection->DefaultPrefetchDepth();
}

bool SqlStatement::IsPrefetchActive() const noexcept
{
    return m_data->prefetchMode == Data::PrefetchMode::Active;
}

RowArrayCursor const& SqlStatement::PrefetchCursorRef() const noexcept
{
    return *m_data->prefetch;
}

std::size_t SqlStatement::PrefetchRowInBlock() const noexcept
{
    return m_data->prefetchRowInBlock;
}

bool SqlStatement::ShouldRecordPrefetchBinding() const noexcept
{
    // Record scatter/deferred closures (rather than binding immediately) whenever prefetch is enabled
    // and has not already fallen back to the per-row path for this result set.
    return EffectivePrefetchDepth() > 1 && m_data->prefetchMode != Data::PrefetchMode::Disabled;
}

void SqlStatement::ResetPrefetchBindings() noexcept
{
    m_data->prefetchScatters.clear();
    m_data->prefetchDeferredBinds.clear();
    m_data->prefetchTargets.clear();
    m_data->prefetchBindingUnsupported = false;
}

std::size_t SqlStatement::MinimumOutputColumnSize(SQLUSMALLINT column, SqlOutputColumnLength length)
{
    // A driver that reads a bound column again serves a longer value through SQLGetData: keep the small
    // default, which costs no driver call and no memory for short values.
    if (m_connection == nullptr || m_connection->ReadsBoundColumnsAgain())
        return detail::DefaultBoundColumnSize;

    auto& sizes = m_data->declaredOutputColumnSizes;
    if (sizes.size() <= column)
        sizes.resize(static_cast<std::size_t>(column) + 1, std::array<std::size_t, 2> {});
    auto& size = sizes[column][static_cast<std::size_t>(length)];
    if (size == 0)
        size = detail::DeclaredBoundColumnSize(m_hStmt, column, length);
    return size;
}

SqlDataBinder<SqlDynamicNumeric>::DeclaredDigits SqlStatement::DeclaredDynamicNumericDigits(SQLUSMALLINT column) const
{
    auto& digits = m_data->declaredNumericDigits;
    if (digits.size() <= column)
        digits.resize(static_cast<std::size_t>(column) + 1);
    auto& declared = digits[column];
    if (!declared)
        declared = SqlDataBinder<SqlDynamicNumeric>::ColumnDigits(m_hStmt, column);
    return *declared;
}

std::optional<SQLSMALLINT> SqlStatement::DescribeResultColumnType(SQLUSMALLINT column) const noexcept
{
    try
    {
        auto& types = m_data->resultColumnTypes;
        if (types.size() <= column)
            types.resize(static_cast<std::size_t>(column) + 1);
        auto& type = types[column];
        if (!type)
            type = detail::DescribeResultColumnSqlType(m_hStmt, column);
        return type;
    }
    catch (...)
    {
        return std::nullopt; // the binder then asks the driver itself
    }
}

void SqlStatement::DropOutputColumnBindings() noexcept
{
    m_data->ForgetResultColumnDescriptions(); // the next query's result set may differ
    ResetPrefetchBindings();
    ResetOutputColumnCallbacks();
    m_data->prefetchDeferredBindsIssued = false;
    m_data->outputColumnsBoundDirectly = false;
}

void SqlStatement::NoteOutputColumnBoundDirectly() noexcept
{
    m_data->outputColumnsBoundDirectly = true;
}

void SqlStatement::MarkPrefetchBindingUnsupported() noexcept
{
    m_data->prefetchBindingUnsupported = true;
}

void SqlStatement::KeepVariantReadsPerRow() noexcept
{
    if (m_connection != nullptr && m_connection->ReportsUnconvertibleCellsAsNull())
        MarkPrefetchBindingUnsupported();
}

void SqlStatement::RecordPrefetchColumn(SQLUSMALLINT column,
                                        PrefetchTarget target,
                                        std::function<void()> scatter,
                                        std::function<void()> deferredBind)
{
    // Slots are indexed by (column - 1); re-binding a column overwrites its slot instead of appending.
    // The two vectors are resized independently: once prefetch is armed Active the deferred-bind vector
    // is emptied (its thunks are unused on the fast path) while the scatter vector is retained, so they
    // can legitimately differ in size when a column is re-bound mid-iteration.
    auto const index = static_cast<std::size_t>(column - 1);
    if (m_data->prefetchScatters.size() <= index)
        m_data->prefetchScatters.resize(index + 1);
    if (m_data->prefetchDeferredBinds.size() <= index)
        m_data->prefetchDeferredBinds.resize(index + 1);
    RecordPrefetchColumnTarget(column, target);
    m_data->prefetchScatters[index] = std::move(scatter);
    m_data->prefetchDeferredBinds[index] = std::move(deferredBind);
}

void SqlStatement::RecordPrefetchColumnTarget(SQLUSMALLINT column, PrefetchTarget target)
{
    auto const index = static_cast<std::size_t>(column - 1);
    if (m_data->prefetchTargets.size() <= index)
        m_data->prefetchTargets.resize(index + 1, PrefetchTarget::Any);
    m_data->prefetchTargets[index] = target;
}

void SqlStatement::ResetPrefetchState() noexcept
{
    // The recorded bindings (scatters, deferred binds, targets) stay: like a column bound with
    // SQLBindCol, they serve the next execution of the prepared statement too. They are dropped where
    // the columns are unbound (DropOutputColumnBindings) or bound anew.
    m_data->prefetch.reset(); // dtor restores SQL_ATTR_ROW_ARRAY_SIZE/bind state on the handle
    m_data->prefetchBlockRows = 0;
    m_data->prefetchRowInBlock = NoPrefetchRow;
    m_data->prefetchDeferredBindsIssued = false;
    m_data->prefetchMode = Data::PrefetchMode::Unarmed;
}

void SqlStatement::ArmPrefetchOnFirstFetch() noexcept
{
    if (m_data->prefetchMode != Data::PrefetchMode::Unarmed)
        return;

    // Disable the fast path for this result set: the deferred real-bind thunks drive the per-row path
    // (TryFetchRow issues them, which can surface a bind error). The scatters stay for a later
    // execution whose result set the block buffer can serve.
    auto const disablePrefetch = [this] {
        m_data->prefetchMode = Data::PrefetchMode::Disabled;
    };

    auto const depth = EffectivePrefetchDepth();
    if (depth <= 1 || m_data->prefetchBindingUnsupported || m_data->outputColumnsBoundDirectly)
    {
        // Disabled outright, a bound output column has a target type the block buffer cannot
        // reconstruct (e.g. SqlNumeric, SqlTime, binary, or a user type), or a column is bound with
        // SQLBindCol rather than recorded (no scatter would fill it) — keep the per-row path.
        disablePrefetch();
        return;
    }

    try
    {
        // Decide eligibility from result-set metadata only (SQLDescribeCol — no SQLBindCol, no cursor
        // close). Constructing a RowArrayCursor just to inspect it and then destroying it would close the
        // cursor (its destructor calls SQLFreeStmt(SQL_CLOSE)), breaking the per-row fallback; so the
        // cursor is built only once the result set is known to be eligible.
        SQLSMALLINT numColumns = 0;
        if (!SQL_SUCCEEDED(SQLNumResultCols(m_hStmt, &numColumns)) || numColumns <= 0)
        {
            disablePrefetch();
            return;
        }
        for (auto const column: std::views::iota(SQLUSMALLINT(1), static_cast<SQLUSMALLINT>(numColumns + 1)))
        {
            SQLSMALLINT sqlType = 0;
            SQLULEN columnSize = 0;
            SQLSMALLINT decimalDigits = 0;
            SQLSMALLINT nullable = 0;
            SQLSMALLINT nameLen = 0;
            SQLWCHAR nameBuffer[256] = {};
            if (!SQL_SUCCEEDED(SQLDescribeColW(m_hStmt,
                                               column,
                                               nameBuffer,
                                               static_cast<SQLSMALLINT>(std::size(nameBuffer)),
                                               &nameLen,
                                               &sqlType,
                                               &columnSize,
                                               &decimalDigits,
                                               &nullable)))
            {
                disablePrefetch();
                return;
            }
            if (!PrefetchableSqlType(sqlType))
            {
                disablePrefetch();
                return;
            }
            // A column bound to a destination that reads this SQL type differently on the per-row path
            // (a driver-specific conversion, or an error) keeps the per-row path, so both agree.
            auto const index = static_cast<std::size_t>(column - 1);
            if (index < m_data->prefetchTargets.size()
                && !Data::PrefetchTargetAccepts(m_data->prefetchTargets[index], sqlType))
            {
                disablePrefetch();
                return;
            }
        }

        // Eligible by type: bind the block buffers. A RowArrayCursor ctor failure here throws before it
        // mutates the statement, so the catch below leaves the cursor open for the per-row fallback.
        m_data->prefetch = std::make_unique<RowArrayCursor>(*this, depth);
        m_data->prefetchBlockRows = 0;
        m_data->prefetchRowInBlock = NoPrefetchRow;
        m_data->prefetchMode = Data::PrefetchMode::Active;
        // The block buffers replaced any column binding an earlier result set's deferred binds made
        // (and the cursor unbinds them when it goes), so that binding's callbacks go with it.
        ResetOutputColumnCallbacks();
    }
    catch (...)
    {
        // The RowArrayCursor ctor declined the set (RowArrayCursorUnsupported) or failed mid-setup. Drop
        // any cursor and defensively restore single-row attributes WITHOUT closing the cursor, so the
        // per-row path still sees the open result set.
        m_data->prefetch.reset();
        SQLFreeStmt(m_hStmt, SQL_UNBIND);
        ResetOutputColumnCallbacks(); // the deferred binds bind the columns again for the per-row path
        SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROW_ARRAY_SIZE, OdbcIntAttr(1), 0);
        SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROW_BIND_TYPE, OdbcIntAttr(SQL_BIND_BY_COLUMN), 0);
        SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROW_STATUS_PTR, nullptr, 0);
        SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROWS_FETCHED_PTR, nullptr, 0);
        disablePrefetch();
    }
}

void SqlStatement::RequirePrefetchColumnInRange(RowArrayCursor const& cursor, SQLUSMALLINT column) const
{
    if (column == 0 || static_cast<std::size_t>(column) > cursor.ColumnCount())
        throw std::invalid_argument { std::format(
            "SqlStatement: result column index {} is out of range (1..{})", column, cursor.ColumnCount()) };
}

SqlVariant SqlStatement::MakePrefetchVariantCell(RowArrayCursor const& cursor, std::size_t row, SQLUSMALLINT column) const
{
    // Mirror SqlDataBinder<SqlVariant>::GetColumn's alternative selection so a prefetched SqlVariant
    // compares equal to one read on the per-row path. Only the prefetch allowlist's SQL types reach
    // here (binary/LOB/TIME/NUMERIC keep the per-row binder), so the switch is intentionally narrow.
    if (cursor.IsCellNull(row, column))
        return SqlVariant { SqlNullValue };

    auto const serverType = m_connection ? m_connection->ServerType() : SqlServerType::UNKNOWN;

    switch (cursor.ColumnSqlType(column))
    {
        case SQL_BIT:
            // The rule of the per-row bool read: 0 and 1 (and -1 where the driver reports a boolean true so), else 22003.
            return SqlVariant { SqlVariant::InnerType {
                detail::BoolFromInteger(cursor.GetI64(row, column).value_or(0), column, BooleanTrueMayBeMinusOne()) } };
        case SQL_TINYINT:
            // Unsigned 0..255 on SQL Server; int8_t would wrap 128..255 to negatives. Widen to short,
            // matching the per-row SqlVariant path so a prefetched cell compares equal to a per-row one.
            return SqlVariant { SqlVariant::InnerType { static_cast<short>(cursor.GetI64(row, column).value_or(0)) } };
        case SQL_SMALLINT:
            return SqlVariant { SqlVariant::InnerType { static_cast<short>(cursor.GetI64(row, column).value_or(0)) } };
        case SQL_INTEGER: {
            // An int when it fits, as the per-row read gives it; SQLite stores wider integers in INTEGER columns.
            auto const value = cursor.GetI64(row, column).value_or(0);
            if (std::in_range<int>(value))
                return SqlVariant { SqlVariant::InnerType { static_cast<int>(value) } };
            return SqlVariant { SqlVariant::InnerType { static_cast<long long>(value) } };
        }
        case SQL_BIGINT:
            return SqlVariant { SqlVariant::InnerType { static_cast<long long>(cursor.GetI64(row, column).value_or(0)) } };
        case SQL_REAL:
            return SqlVariant { SqlVariant::InnerType { static_cast<float>(cursor.GetF64(row, column).value_or(0.0)) } };
        case SQL_FLOAT:
        case SQL_DOUBLE:
            return SqlVariant { SqlVariant::InnerType { cursor.GetF64(row, column).value_or(0.0) } };
        case SQL_CHAR:
        case SQL_VARCHAR:
        case SQL_WCHAR:
        case SQL_WVARCHAR: {
            auto text = cursor.GetString(row, column).value_or(std::string {});
            // The SQLite driver surfaces GUID columns as (W)VARCHAR; match the binder's heuristic.
            if (serverType == SqlServerType::SQLITE)
                if (auto const maybeGuid = SqlGuid::TryParse(text); maybeGuid)
                    return SqlVariant { SqlVariant::InnerType { *maybeGuid } };
            return SqlVariant { SqlVariant::InnerType { std::move(text) } };
        }
        case SQL_TYPE_DATE:
        case SQL_DATE:
            return SqlVariant { SqlVariant::InnerType { cursor.GetDate(row, column).value_or(SqlDate {}) } };
        case SQL_TYPE_TIMESTAMP:
        case SQL_TIMESTAMP:
            return SqlVariant { SqlVariant::InnerType { cursor.GetTimestamp(row, column).value_or(SqlDateTime {}) } };
        case SQL_GUID:
            return SqlVariant { SqlVariant::InnerType { cursor.GetGuid(row, column).value_or(SqlGuid {}) } };
        default:
            // Unreachable: arming gates the prefetch path to the SQL types above.
            return SqlVariant { SqlNullValue };
    }
}

// Fetches the next row of the result set.
bool SqlStatement::FetchRow()
{
    ZoneScopedN("SqlStatement::FetchRow");
    auto result = TryFetchRow();
    if (result.has_value())
        return result.value();

    SqlErrorInfo const errorInfo = std::move(result.error());
    if (errorInfo.sqlState == "07009")
        throw std::invalid_argument(std::format("SQL error: {}", errorInfo));
    else
        throw SqlException(errorInfo);
}

std::expected<bool, SqlErrorInfo> SqlStatement::FetchRowPrefetched() noexcept
{
    // Advance to the next logical row. prefetchRowInBlock holds the *current* row (NoPrefetchRow before
    // the first fetch), so GetColumn/scatters can read it while inside the caller's loop body.
    auto const nextRow = m_data->prefetchRowInBlock == NoPrefetchRow ? std::size_t { 0 } : m_data->prefetchRowInBlock + 1;

    if (nextRow >= m_data->prefetchBlockRows)
    {
        // The current block is exhausted: pull the next one with a single SQLFetchScroll round-trip.
        try
        {
            m_data->prefetchBlockRows = m_data->prefetch->FetchArray();
        }
        catch (SqlException const& error)
        {
            return MakeUnexpected(error.info(), m_preparedQuery, std::source_location::current());
        }
        catch (...)
        {
            return MakeUnexpected(LastError(), m_preparedQuery, std::source_location::current());
        }
        SqlLogger::GetLogger().OnFetchBlock(m_data->prefetchBlockRows);
        // The whole block is accounted for here, once per round-trip — the per-row hand-outs below must
        // not count again, or rowsFetched would come out at twice the real row count. A zero-row block is
        // the end-of-result-set probe, which materialized nothing and so is not a block fetch either.
        if (m_data->prefetchBlockRows != 0)
            LIGHTWEIGHT_STATS_ROWS(m_data->prefetchBlockRows, true);
        if (m_data->prefetchBlockRows == 0)
        {
            // End of result set. Drop the array binding now and switch to Disabled so a stray fetch after
            // EOF takes the (closed-cursor) per-row path rather than re-arming on a dead handle. The full
            // reset to Unarmed happens in CloseCursor when the result cursor is torn down. The recorded
            // bindings stay for the next execution; should it run without CloseCursor, the per-row path
            // issues the deferred binds for it.
            m_data->prefetch.reset();
            m_data->prefetchRowInBlock = NoPrefetchRow;
            m_data->prefetchMode = Data::PrefetchMode::Disabled;
            m_data->prefetchDeferredBindsIssued = false;
            SQLCloseCursor(m_hStmt);
            SqlLogger::GetLogger().OnFetchEnd();
            return false;
        }
        m_data->prefetchRowInBlock = 0;
    }
    else
    {
        m_data->prefetchRowInBlock = nextRow;
    }

    // Copy the current block row into any bound output columns (the bound-column loop scatters).
    try
    {
        for (auto const& scatter: m_data->prefetchScatters)
            if (scatter)
                scatter();
    }
    catch (SqlException const& error)
    {
        return MakeUnexpected(error.info(), m_preparedQuery, std::source_location::current());
    }
    catch (...)
    {
        return MakeUnexpected(LastError(), m_preparedQuery, std::source_location::current());
    }
    SqlLogger::GetLogger().OnFetchRow();
    // No LIGHTWEIGHT_STATS_ROWS here: this row was already counted as part of its block above.
    return true;
}

namespace
{
    /// The error to report for the exception being handled: a SqlException's own, HY001 for a failed
    /// allocation, otherwise the statement's diagnostic. Call only inside a catch block.
    SqlErrorInfo ErrorOfCurrentException(SqlStatement const& stmt)
    {
        try
        {
            throw;
        }
        catch (SqlException const& error)
        {
            return error.info();
        }
        catch (std::bad_alloc const&)
        {
            return SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "HY001", .message = "Memory allocation error" };
        }
        catch (...)
        {
            return stmt.LastError();
        }
    }
} // namespace

std::expected<void, SqlErrorInfo> SqlStatement::IssueDeferredBinds(std::source_location location) noexcept
{
    // Disabled (prefetch off, or the result set was ineligible). A bound-column loop deferred its real
    // SQLBindCol calls pending that decision; issue them once per result set now so this and every
    // subsequent SQLFetch materializes into the caller's bound storage. They are kept, because a later
    // execution may need them again (a block-prefetched result set in between unbinds the columns). A
    // bind error surfaces here so FetchRow throws as it would have at BindOutputColumns time on the
    // non-prefetch path.
    if (m_data->prefetchDeferredBindsIssued || m_data->prefetchDeferredBinds.empty())
        return {};
    m_data->prefetchDeferredBindsIssued = true;
    try
    {
        for (auto const& deferredBind: m_data->prefetchDeferredBinds)
            if (deferredBind)
                deferredBind();
        return {};
    }
    catch (...)
    {
        return MakeUnexpected(ErrorOfCurrentException(*this), m_preparedQuery, location);
    }
}

std::expected<void, SqlErrorInfo> SqlStatement::RunPreFetchSteps(std::source_location location) noexcept
{
    // Restore what the previous row's post-processing changed in the bound buffers (and re-bind any
    // that moved). Reverse order: a wrapping binder registered after the binder it wraps prepares first.
    // A step can throw: growing a buffer whose storage the caller moved out allocates.
    try
    {
        for (auto const column: m_data->columnsWithCallbacks)
            for (auto& preFetch: m_data->outputColumnCallbacks[column].preFetch | std::views::reverse)
                if (auto const rc = preFetch.run(preFetch, m_hStmt); !SQL_SUCCEEDED(rc))
                    return MakeUnexpected(LastError(), m_preparedQuery, location);
        return {};
    }
    catch (...)
    {
        return MakeUnexpected(ErrorOfCurrentException(*this), m_preparedQuery, location);
    }
}

std::expected<void, SqlErrorInfo> SqlStatement::RunPostProcessCallbacks(std::source_location location) noexcept
{
    // Post-process the output columns (they stay planned for the following rows). A binder throws when
    // it cannot read the row's value in full (see ThrowBoundValueNotReadable).
    try
    {
        for (auto const column: m_data->columnsWithCallbacks)
            for (auto const& postProcess: m_data->outputColumnCallbacks[column].postProcess)
                postProcess();
        // After the binders' own steps, which may write the value on a NULL row too.
        for (auto const& nullReset: m_data->nullResets)
            if (nullReset.reset != nullptr && *nullReset.indicator == SQL_NULL_DATA)
                nullReset.reset(nullReset.target);
        return {};
    }
    catch (...)
    {
        return MakeUnexpected(ErrorOfCurrentException(*this), m_preparedQuery, location);
    }
}

std::expected<bool, SqlErrorInfo> SqlStatement::TryFetchRow(std::source_location location) noexcept
{
    // A cursor kept across its connection's Close() (or Close() and Connect()) holds a handle the driver freed:
    // one compare per row keeps the fetch loop from handing it to the driver, or reading a stale block.
    if (m_connection != nullptr && m_connection->SessionId() != m_sessionId)
    {
        ForgetHandleOfEndedSession();
        return MakeUnexpected(EndedSessionError(), m_preparedQuery, location);
    }

    if (m_data->prefetchMode == Data::PrefetchMode::Unarmed)
        ArmPrefetchOnFirstFetch();

    if (m_data->prefetchMode == Data::PrefetchMode::Active)
        return FetchRowPrefetched();

    if (auto issued = IssueDeferredBinds(location); !issued)
        return std::unexpected(std::move(issued.error()));
    if (auto restored = RunPreFetchSteps(location); !restored)
        return std::unexpected(std::move(restored.error()));

    auto const sqlResult = SQLFetch(m_hStmt);
    switch (sqlResult)
    {
        case SQL_NO_DATA:
            // SQLCloseCursor keeps the column bindings, so their callbacks stay for the next execution.
            SQLCloseCursor(m_hStmt);
            SqlLogger::GetLogger().OnFetchEnd();
            return false;
        default:
            if (!SQL_SUCCEEDED(sqlResult))
                return MakeUnexpected(LastError(), m_preparedQuery, location);

            if (auto processed = RunPostProcessCallbacks(location); !processed)
                return std::unexpected(std::move(processed.error()));
            SqlLogger::GetLogger().OnFetchRow();
            LIGHTWEIGHT_STATS_ROWS(1, false);
            return true;
    }
}

void SqlStatement::ConsumePendingResults(std::source_location location)
{
    // A cursor kept across its connection's Close() must not drain a freed handle: 08003 instead.
    RequireCurrentSession();
    m_data->ForgetResultColumnDescriptions(); // the next result set's columns may differ
    while (true)
    {
        auto const rc = SQLMoreResults(m_hStmt);
        if (rc == SQL_NO_DATA)
            return;
        RequireSuccess(rc, location);
    }
}

void SqlStatement::RequireSuccess(SQLRETURN error, std::source_location sourceLocation) const
{
    if (!SQL_SUCCEEDED(error) && m_data->inputParameterError)
    {
        auto refusal = std::move(*m_data->inputParameterError);
        m_data->inputParameterError.reset();
        throw SqlException(std::move(refusal), sourceLocation);
    }
    Lightweight::RequireSuccess(m_hStmt, error, sourceLocation);
}

void SqlStatement::ReportInputParameterError(SqlErrorInfo const& error) noexcept
{
    try
    {
        m_data->inputParameterError = error;
    }
    catch (...)
    {
        m_data->inputParameterError.reset(); // out of memory: the handle's diagnostic is all there is
    }
}

SqlQueryBuilder SqlStatement::Query(std::string_view const& table) const
{
    return Connection().Query(table);
}

SqlQueryBuilder SqlStatement::QueryAs(std::string_view const& table, std::string_view const& tableAlias) const
{
    return Connection().QueryAs(table, tableAlias);
}

// {{{ RowArrayCursor

namespace
{
    // Maps the SQL data type reported by SQLDescribeCol onto one of the three fixed-stride bound
    // representations. Integer SQL types collapse to int64, floating types to double, and
    // everything else is read textually via SQL_C_CHAR.
    constexpr bool IsIntegerSqlType(SQLSMALLINT sqlType) noexcept
    {
        switch (sqlType)
        {
            case SQL_BIT:
            case SQL_TINYINT:
            case SQL_SMALLINT:
            case SQL_INTEGER:
            case SQL_BIGINT:
                return true;
            default:
                return false;
        }
    }

    constexpr bool IsFloatingSqlType(SQLSMALLINT sqlType) noexcept
    {
        switch (sqlType)
        {
            case SQL_REAL:
            case SQL_FLOAT:
            case SQL_DOUBLE:
                return true;
            default:
                return false;
        }
    }

    constexpr bool IsWideCharSqlType(SQLSMALLINT sqlType) noexcept
    {
        switch (sqlType)
        {
            case SQL_WCHAR:
            case SQL_WVARCHAR:
            case SQL_WLONGVARCHAR:
                return true;
            default:
                return false;
        }
    }
} // namespace

RowArrayCursor::RowArrayCursor(SqlStatement& stmt, std::size_t arrayDepth):
    m_stmt { &stmt },
    m_arrayDepth { arrayDepth }
{
    SQLHSTMT const hStmt = m_stmt->NativeHandle();

    SQLSMALLINT numColumns = 0;
    m_stmt->RequireSuccess(SQLNumResultCols(hStmt, &numColumns));
    if (numColumns <= 0)
        throw RowArrayCursorUnsupported { "RowArrayCursor: query produced no result columns" };

    m_columns.reserve(static_cast<std::size_t>(numColumns));

    for (auto const i: std::views::iota(SQLUSMALLINT(1), static_cast<SQLUSMALLINT>(numColumns + 1)))
    {
        SQLSMALLINT sqlType = 0;
        SQLULEN columnSize = 0;
        SQLSMALLINT decimalDigits = 0;
        SQLSMALLINT nullable = 0;
        SQLSMALLINT nameLen = 0;
        SQLWCHAR nameBuffer[256] = {};
        m_stmt->RequireSuccess(SQLDescribeColW(hStmt,
                                               i,
                                               nameBuffer,
                                               static_cast<SQLSMALLINT>(std::size(nameBuffer)),
                                               &nameLen,
                                               &sqlType,
                                               &columnSize,
                                               &decimalDigits,
                                               &nullable));

        BoundColumn boundColumn;
        boundColumn.sqlType = sqlType;
        if (IsIntegerSqlType(sqlType))
        {
            boundColumn.type = BoundType::Int64;
            boundColumn.elementWidth = sizeof(std::int64_t);
        }
        else if (IsFloatingSqlType(sqlType))
        {
            boundColumn.type = BoundType::Double;
            boundColumn.elementWidth = sizeof(double);
        }
        else if (sqlType == SQL_TYPE_DATE || sqlType == SQL_DATE)
        {
            boundColumn.type = BoundType::Date;
            boundColumn.elementWidth = sizeof(SQL_DATE_STRUCT);
        }
        else if (sqlType == SQL_TYPE_TIMESTAMP || sqlType == SQL_TIMESTAMP)
        {
            boundColumn.type = BoundType::Timestamp;
            boundColumn.elementWidth = sizeof(SQL_TIMESTAMP_STRUCT);
        }
        else if (sqlType == SQL_GUID)
        {
            boundColumn.type = BoundType::Guid;
            boundColumn.elementWidth = sizeof(SQLGUID);
        }
        else if (IsWideCharSqlType(sqlType))
        {
            // Wide (UTF-16) character columns: SQLDescribeCol reports the maximum *character*
            // count; SQL_C_WCHAR buffers count bytes at 2 bytes per UTF-16 code unit (plus a NUL).
            // The LOB/oversize rejection mirrors the narrow path's character-count semantics.
            if (columnSize == 0 || columnSize >= MaxCharColumnBytes)
                throw RowArrayCursorUnsupported {
                    "RowArrayCursor: column is unbounded (LOB) or too wide for fixed-stride bulk fetch"
                };
            boundColumn.type = BoundType::WChar;
            boundColumn.elementWidth = (static_cast<std::size_t>(columnSize) + 1) * sizeof(SQLWCHAR);
        }
        else
        {
            // Character (and textual representations of decimal/date/time) columns. SQLDescribeCol
            // reports the maximum *character* count, but we bind as SQL_C_CHAR which counts *bytes*.
            // Multibyte/UTF-8 data (e.g. German umlauts) is wider in bytes than in characters, so a
            // buffer sized by character count would silently truncate. We therefore allocate the
            // UTF-8 worst case of 4 bytes per character (plus a NUL terminator).
            //
            // The LOB/unbounded rejection keeps its original *character*-count threshold semantics:
            // a reported size of 0 means the driver could not bound the column (LOB / unbounded),
            // and a size >= MaxCharColumnBytes is treated as too wide for fixed-stride bulk fetch.
            // A legitimately bounded column such as varchar(255) becomes 255*4+1 = 1021 bytes; a
            // varchar(8000) becomes ~32 KB per row. At high arrayDepth that is a known memory
            // tradeoff (arrayDepth * 32 KB) accepted in exchange for correct multibyte round-trips.
            if (columnSize == 0 || columnSize >= MaxCharColumnBytes)
                throw RowArrayCursorUnsupported {
                    "RowArrayCursor: column is unbounded (LOB) or too wide for fixed-stride bulk fetch"
                };
            boundColumn.type = BoundType::Char;
            boundColumn.elementWidth = (static_cast<std::size_t>(columnSize) * 4) + 1;
        }

        m_columns.emplace_back(std::move(boundColumn));
    }

    // Adapt the depth to the per-cursor memory budget: a wide row (many or large character
    // columns) binds fewer rows per round-trip instead of multiplying its width by the full
    // requested depth (the footprint otherwise grows with workers x columns x depth and has been
    // observed to exhaust physical RAM on wide production schemas).
    {
        auto rowWidth = std::size_t { 0 };
        for (auto const& column: m_columns)
            rowWidth += column.elementWidth + sizeof(SQLLEN); // value stride + length indicator
        auto const budgetDepth = MemoryBudgetBytes / std::max<std::size_t>(rowWidth, 1);
        auto const minDepth = std::min(MinArrayDepth, m_arrayDepth); // never raise above the request
        m_arrayDepth = std::clamp(budgetDepth, minDepth, m_arrayDepth);
    }

    m_rowStatus.resize(m_arrayDepth);
    for (auto& column: m_columns)
    {
        column.buffer.assign(column.elementWidth * m_arrayDepth, char {});
        column.indicators.assign(m_arrayDepth, SQLLEN {});
    }

    // Configure row-array (column-wise) fetching on the statement handle. These attributes take
    // integral values conveyed through the SQLPOINTER slot (see OdbcIntAttr).
    m_stmt->RequireSuccess(SQLSetStmtAttr(hStmt, SQL_ATTR_ROW_BIND_TYPE, OdbcIntAttr(SQL_BIND_BY_COLUMN), 0));
    m_stmt->RequireSuccess(SQLSetStmtAttr(hStmt, SQL_ATTR_ROW_ARRAY_SIZE, OdbcIntAttr(m_arrayDepth), 0));
    m_stmt->RequireSuccess(SQLSetStmtAttr(hStmt, SQL_ATTR_ROW_STATUS_PTR, m_rowStatus.data(), 0));
    m_stmt->RequireSuccess(SQLSetStmtAttr(hStmt, SQL_ATTR_ROWS_FETCHED_PTR, &m_rowsFetched, 0));

    // Bind each column to its contiguous buffer + indicator array.
    for (auto const i: std::views::iota(std::size_t { 0 }, m_columns.size()))
    {
        auto& column = m_columns[i];
        SQLSMALLINT cType = SQL_C_CHAR;
        SQLLEN bufferLength = 0;
        switch (column.type)
        {
            case BoundType::Int64:
                cType = SQL_C_SBIGINT;
                bufferLength = 0; // fixed-size C type: ODBC ignores buffer length
                break;
            case BoundType::Double:
                cType = SQL_C_DOUBLE;
                bufferLength = 0;
                break;
            case BoundType::Char:
                cType = SQL_C_CHAR;
                bufferLength = static_cast<SQLLEN>(column.elementWidth);
                break;
            case BoundType::WChar:
                cType = SQL_C_WCHAR;
                bufferLength = static_cast<SQLLEN>(column.elementWidth);
                break;
            case BoundType::Date:
                cType = SQL_C_TYPE_DATE;
                bufferLength = 0; // fixed-size C type: ODBC ignores buffer length
                break;
            case BoundType::Timestamp:
                cType = SQL_C_TYPE_TIMESTAMP;
                bufferLength = 0;
                break;
            case BoundType::Guid:
                cType = SQL_C_GUID;
                bufferLength = 0;
                break;
        }
        m_stmt->RequireSuccess(SQLBindCol(
            hStmt, static_cast<SQLUSMALLINT>(i + 1), cType, column.buffer.data(), bufferLength, column.indicators.data()));
    }
}

void RowArrayCursor::ResetStatementState() noexcept
{
    if (!m_stmt)
        return;

    // A cursor kept across its connection's Close() or re-connect must not touch the handle: the driver
    // freed it, and its address may belong to another statement by now.
    m_stmt->ForgetHandleOfEndedSession();
    if (m_stmt->NativeHandle() == SQL_NULL_HSTMT)
        return;

    // Restore the statement handle to a single-row, unbound state so it can be safely reused for
    // another query. Failures here are non-fatal (best-effort cleanup), so we don't go through
    // RequireSuccess which would throw.
    SQLHSTMT const hStmt = m_stmt->NativeHandle();
    SQLFreeStmt(hStmt, SQL_UNBIND);
    SQLFreeStmt(hStmt, SQL_CLOSE);
    SQLSetStmtAttr(hStmt, SQL_ATTR_ROW_ARRAY_SIZE, OdbcIntAttr(1), 0);
    SQLSetStmtAttr(hStmt, SQL_ATTR_ROW_BIND_TYPE, OdbcIntAttr(SQL_BIND_BY_COLUMN), 0);
    SQLSetStmtAttr(hStmt, SQL_ATTR_ROW_STATUS_PTR, nullptr, 0);
    SQLSetStmtAttr(hStmt, SQL_ATTR_ROWS_FETCHED_PTR, nullptr, 0);
}

RowArrayCursor::~RowArrayCursor() noexcept
{
    ResetStatementState();
}

std::size_t RowArrayCursor::FetchArray()
{
    ZoneScopedN("RowArrayCursor::FetchArray");
    m_stmt->RequireCurrentSession(); // one compare per block; 08003 once the session ended

    m_rowsFetched = 0;
    auto const rc = SQLFetchScroll(m_stmt->NativeHandle(), SQL_FETCH_NEXT, 0);
    if (rc == SQL_NO_DATA)
    {
        m_lastFetched = 0;
        return 0;
    }
    if (!SQL_SUCCEEDED(rc))
        m_stmt->RequireSuccess(rc);

    // SQL_SUCCESS_WITH_INFO is acceptable: it can flag e.g. truncation of one cell, but the row
    // count in m_rowsFetched is still valid. The bounded-column guard in the constructor keeps
    // fixed-stride columns from truncating in practice.
    m_lastFetched = static_cast<std::size_t>(m_rowsFetched);
    return m_lastFetched;
}

std::size_t RowArrayCursor::ColumnCount() const noexcept
{
    return m_columns.size();
}

RowArrayCursor::BoundType RowArrayCursor::ColumnBoundType(SQLUSMALLINT column) const
{
    return m_columns.at(column - 1).type;
}

std::expected<SQLSMALLINT, SqlErrorInfo> SqlResultCursor::ColumnSqlType(SQLUSMALLINT column) const
{
    // Not left to the driver: unixODBC reads the name buffer back even when the SQLite driver fails the call.
    if (column == 0 || column > m_stmt->NumColumnsAffected())
        return std::unexpected(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "07009",
            .message = std::format("Invalid descriptor index: the result set has no column {}", column),
        });
    auto sqlType = SQLSMALLINT {};
    auto columnSize = SQLULEN {};
    auto decimalDigits = SQLSMALLINT {};
    auto nullable = SQLSMALLINT {};
    // psqlODBC fails the call (HY001) without a name buffer; a truncated name is fine.
    auto nameBuffer = std::array<SQLWCHAR, 256> {};
    auto nameLength = SQLSMALLINT {};
    auto* const hStmt = m_stmt->NativeHandle();
    if (!SQL_SUCCEEDED(SQLDescribeColW(hStmt,
                                       column,
                                       nameBuffer.data(),
                                       static_cast<SQLSMALLINT>(nameBuffer.size()),
                                       &nameLength,
                                       &sqlType,
                                       &columnSize,
                                       &decimalDigits,
                                       &nullable)))
        return std::unexpected(SqlErrorInfo::FromStatementHandle(hStmt));
    return sqlType;
}

SQLSMALLINT RowArrayCursor::ColumnSqlType(SQLUSMALLINT column) const
{
    return m_columns.at(column - 1).sqlType;
}

bool RowArrayCursor::IsCellNull(std::size_t rowInBatch, SQLUSMALLINT column) const
{
    if (rowInBatch >= m_lastFetched)
        throw std::out_of_range { std::format(
            "RowArrayCursor: rowInBatch {} >= rowsFetched {}", rowInBatch, m_lastFetched) };
    return m_columns.at(column - 1).indicators[rowInBatch] == SQL_NULL_DATA;
}

std::size_t RowArrayCursor::ArrayDepth() const noexcept
{
    return m_arrayDepth;
}

char const* RowArrayCursor::CheckedCell(std::size_t rowInBatch,
                                        SQLUSMALLINT column,
                                        BoundType expected,
                                        char const* accessorName) const
{
    if (rowInBatch >= m_lastFetched)
        throw std::out_of_range { std::format(
            "RowArrayCursor: rowInBatch {} >= rowsFetched {}", rowInBatch, m_lastFetched) };
    auto const& boundColumn = m_columns.at(column - 1);
    if (boundColumn.type != expected)
        throw std::logic_error { std::format("RowArrayCursor::{} called on a mismatched column binding", accessorName) };
    if (boundColumn.indicators[rowInBatch] == SQL_NULL_DATA)
        return nullptr;
    return boundColumn.buffer.data() + (rowInBatch * boundColumn.elementWidth);
}

std::optional<std::int64_t> RowArrayCursor::GetI64(std::size_t rowInBatch, SQLUSMALLINT column) const
{
    auto const* cell = CheckedCell(rowInBatch, column, BoundType::Int64, "GetI64");
    if (!cell)
        return std::nullopt;
    std::int64_t value = 0;
    std::memcpy(&value, cell, sizeof(value));
    return value;
}

std::optional<double> RowArrayCursor::GetF64(std::size_t rowInBatch, SQLUSMALLINT column) const
{
    auto const* cell = CheckedCell(rowInBatch, column, BoundType::Double, "GetF64");
    if (!cell)
        return std::nullopt;
    double value = 0.0;
    std::memcpy(&value, cell, sizeof(value));
    return value;
}

std::optional<std::string> RowArrayCursor::GetString(std::size_t rowInBatch, SQLUSMALLINT column) const
{
    if (rowInBatch >= m_lastFetched)
        throw std::out_of_range { std::format(
            "RowArrayCursor: rowInBatch {} >= rowsFetched {}", rowInBatch, m_lastFetched) };
    auto const& boundColumn = m_columns.at(column - 1);
    if (boundColumn.type != BoundType::Char && boundColumn.type != BoundType::WChar)
        throw std::logic_error { "RowArrayCursor::GetString called on a non-character column" };

    auto const indicator = boundColumn.indicators[rowInBatch];
    if (indicator == SQL_NULL_DATA)
        return std::nullopt;

    if (boundColumn.type == BoundType::WChar)
    {
        // The indicator carries the value's byte length; the buffer holds UTF-16 code units. A
        // value wider than the bound buffer was truncated by the driver (indicator > usable width,
        // or SQL_NO_TOTAL when the driver can't report the full length). Silently clamping it would
        // write a half-row into the backup, so we fail loudly instead. The constructor sizes the
        // buffer to the column's full declared width, so this cannot fire for a legitimately
        // bounded column — reaching it means the column is wider than SQLDescribeCol reported.
        auto const usableUnits = (boundColumn.elementWidth / sizeof(char16_t)) - 1;
        if (indicator < 0 || std::cmp_greater(indicator, usableUnits * sizeof(char16_t)))
            throw std::runtime_error { std::format(
                "RowArrayCursor::GetString: value in column {} was truncated during bulk fetch "
                "(indicator byte length {}, buffer holds {} code units); aborting to avoid a corrupt backup",
                column,
                indicator,
                usableUnits) };
        auto const units = static_cast<std::size_t>(indicator) / sizeof(char16_t);
        auto const* cell =
            reinterpret_cast<char16_t const*>(boundColumn.buffer.data() + (rowInBatch * boundColumn.elementWidth));
        // GetString hands back UTF-8 bytes in a std::string (an opaque byte container for callers
        // such as the backup serializer); convert UTF-16 -> UTF-8 (std::u8string) then alias the bytes.
        auto const utf8 = ToUtf8(std::u16string_view { cell, units });
        return std::string { reinterpret_cast<char const*>(utf8.data()), utf8.size() };
    }

    // The indicator carries the byte length of the value (excluding the NUL terminator). As above,
    // a value wider than the usable buffer width was truncated — fail loudly rather than corrupt
    // the backup with a clamped value.
    auto const usableWidth = boundColumn.elementWidth - 1;
    if (indicator < 0 || std::cmp_greater(indicator, usableWidth))
        throw std::runtime_error { std::format(
            "RowArrayCursor::GetString: value in column {} was truncated during bulk fetch "
            "(indicator byte length {}, buffer holds {} bytes); aborting to avoid a corrupt backup",
            column,
            indicator,
            usableWidth) };
    char const* const cell = boundColumn.buffer.data() + (rowInBatch * boundColumn.elementWidth);
    return std::string { cell, static_cast<std::size_t>(indicator) };
}

std::optional<SqlDate> RowArrayCursor::GetDate(std::size_t rowInBatch, SQLUSMALLINT column) const
{
    auto const* cell = CheckedCell(rowInBatch, column, BoundType::Date, "GetDate");
    if (!cell)
        return std::nullopt;
    SqlDate value;
    std::memcpy(&value.sqlValue, cell, sizeof(value.sqlValue));
    return value;
}

std::optional<SqlDateTime> RowArrayCursor::GetTimestamp(std::size_t rowInBatch, SQLUSMALLINT column) const
{
    auto const* cell = CheckedCell(rowInBatch, column, BoundType::Timestamp, "GetTimestamp");
    if (!cell)
        return std::nullopt;
    SqlDateTime value;
    std::memcpy(&value.sqlValue, cell, sizeof(value.sqlValue));
    return value;
}

std::optional<SqlGuid> RowArrayCursor::GetGuid(std::size_t rowInBatch, SQLUSMALLINT column) const
{
    auto const* cell = CheckedCell(rowInBatch, column, BoundType::Guid, "GetGuid");
    if (!cell)
        return std::nullopt;
    // The cell holds the driver-filled SQLGUID in wire order; see SwapGuidWireByteOrder().
    SqlGuid value;
    static_assert(sizeof(value.data) == sizeof(SQLGUID));
    std::memcpy(value.data, cell, sizeof(value.data));
    detail::SwapGuidWireByteOrder(value.data);
    return value;
}

// }}} RowArrayCursor

} // namespace Lightweight
