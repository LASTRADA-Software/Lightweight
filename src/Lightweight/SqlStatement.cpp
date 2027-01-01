// SPDX-License-Identifier: Apache-2.0

#include "DataBinder/UnicodeConverter.hpp"
#include "SqlQuery.hpp"
#include "SqlStatement.hpp"
#include "SqlStatementData.hpp"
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

SqlStatement::Data const SqlStatement::Data::NoData {};

static auto MakeUnexpected(SqlErrorInfo info, std::string_view query, std::source_location location)
{
    detail::ReportToLogger([&](SqlLogger& logger) { logger.OnStatementError(info, query, location); });
    return std::unexpected { std::move(info) };
}

/// @return @p query, moved into @p storage first when it views @p member, whose text the caller is about to drop.
static std::string_view DetachedFrom(std::string const& member, std::string_view query, std::string& storage)
{
    auto const* const begin = member.data();
    auto const* const end = begin + member.size();
    if (query.empty() || std::less<> {}(query.data(), begin) || !std::less<> {}(query.data(), end))
        return query;
    storage = std::string { query };
    return storage;
}

void SqlStatement::RequireIndicators()
{
    auto const count = NumColumnsAffected() + 1;
    if (m_data->indicators.size() <= count)
        m_data->indicators.resize(count + 1);
}

SqlIndicator* SqlStatement::GetIndicatorForColumn(SqlColumnIndex column) noexcept
{
    return &m_data->indicators[column];
}

void SqlStatement::AdoptParameterSlots() noexcept
{
    m_data->slotsBeingBound->bound = m_data->bankBeingBound;
}

SqlIndicator* SqlStatement::ProvideInputIndicator()
{
    if (m_parameterBeingBound == 0)
        return ProvideInputIndicators(1);

    auto& bank = m_data->SlotBankFor(m_parameterBeingBound, m_slotReuseBeingBound, m_parameterTookSlots);
    auto const index = bank.indicatorsInUse;
    auto* slot = &bank.firstIndicator;
    if (index > 0)
    {
        if (index > bank.moreIndicators.size())
            bank.moreIndicators.emplace_back(std::make_unique<SqlIndicator>());
        slot = bank.moreIndicators[index - 1].get();
    }
    // Counted only once it exists: an allocation that throws takes no slot.
    bank.indicatorsInUse = index + 1;
    *slot = 0;
    return slot;
}

SqlIndicator* SqlStatement::ProvideInputIndicators(size_t rowCount)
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
    RequireSuccess(Driver::ResetParameters(m_handle));
    DropInputParameterKeepAlives();
    m_parameterRoundBound = false;
}

std::optional<std::int16_t> SqlStatement::DescribeInputParameterType(SqlColumnIndex column) noexcept
{
    if (!m_data->describedParameterTypes)
        m_data->describedParameterTypes = DescribeInputParameterTypes();

    auto const& types = *m_data->describedParameterTypes;
    if (column == 0 || column > types.size() || types[column - 1] == SqlUnknownParameterType)
        return std::nullopt;
    return types[column - 1];
}

std::vector<std::int16_t> SqlStatement::DescribeInputParameterTypes() noexcept
{
    if (m_preparedQuery.empty() || m_preparedParameterCount <= 0)
        return {};

    auto const describeAll = [count = static_cast<std::size_t>(m_preparedParameterCount)](SqlStatement const& stmt) {
        return Driver::DescribeParameterTypes(stmt.m_handle, count);
    };

    // Nothing bound yet (a NULL in the first slot, or the first NULL a caller binds before any other
    // parameter): this handle can answer for itself, without a second prepare.
    auto const boundParameterCount = Driver::BoundParameterCount(m_handle);
    if (boundParameterCount == 0)
        return describeAll(*this);

    try
    {
        auto describer = SqlStatement { *m_connection };
        describer.Prepare(m_preparedQuery);
        return describeAll(describer);
    }
    catch (...)
    {
        // E.g. the connection is busy with another statement's results. The caller falls back to
        // its default type, which is what it would have bound without a description at all.
        return std::vector<std::int16_t>(static_cast<std::size_t>(m_preparedParameterCount), SqlUnknownParameterType);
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

void SqlStatement::ResetParameterArrayBinding() noexcept
{
    // Restore single-row, column-bound parameter binding (the ODBC default). Invoked from Prepare() and,
    // via a scope guard, after a native row-wise batch — including the exception path, which is why this
    // is noexcept and ignores the return codes (resetting to defaults on a live handle does not
    // meaningfully fail, and a cleanup running during stack unwinding must never throw).
    Driver::ResetParameterArrays(m_handle);
}

void SqlStatement::RequireExecuteSucceededOrNoData(SqlResult result, std::source_location sourceLocation) const
{
    // A searched UPDATE/DELETE that matched no rows returns SQL_NO_DATA (per the ODBC spec): the
    // statement executed, it simply changed nothing. Treat it as success, matching Execute().
    if (result != SqlResult::NoData && result != SqlResult::Success && result != SqlResult::SuccessWithInfo)
        ThrowFailedStatement(sourceLocation);
}

void SqlStatement::ThrowFailedStatement(std::source_location sourceLocation) const
{
    auto error = LastError();
    m_connection->NoteFailedStatement(error);
    throw SqlException(std::move(error), sourceLocation);
}

void SqlStatement::PlanPostExecuteCallback(std::function<void()>&& cb)
{
    m_data->postExecuteCallbacks.emplace_back(std::move(cb));
}

void SqlStatement::KeepInputParameterAlive(SqlColumnIndex column, std::shared_ptr<void const> buffer)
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
    m_connection->NoteExecutedStatement();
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

void SqlStatement::BeginOutputColumnBinding(SqlColumnIndex column) noexcept
{
    DropOutputColumnCallbacks(column);
    m_data->outputColumnBeingBound = column;
}

void SqlStatement::DropOutputColumnCallbacks(SqlColumnIndex column) noexcept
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

void SqlStatement::PlanNullReset(SqlColumnIndex column, SqlIndicator const* indicator, void* target, NullResetFunction reset)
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

SqlOutputColumnStaging* SqlStatement::ProvideOutputColumnStaging(SqlColumnIndex column)
{
    auto& slots = m_data->outputColumnStaging;
    if (slots.size() < column)
        slots.resize(column);
    return &slots[column - 1U];
}

// SqlStatement::MakePrefetchVariantCell (Driver/Odbc/SqlStatementOdbc.cpp) spells out this body on its per-cell path:
// a change here must be made there too.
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
                 .batchRowsAffected = {},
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
    if (Driver::IsAllocated(m_connection->DriverHandle()))
    {
        RequireSuccess(AllocateHandle());
        RegisterHandleTextEntry();
    }
}

SqlStatement::SqlStatement(SqlStatement&& other) noexcept:
    m_data { std::move(other.m_data) },
    m_connection { other.m_connection },
    m_handle { std::move(other.m_handle) },
    m_sessionId { other.m_sessionId },
    m_preparedQuery { std::move(other.m_preparedQuery) },
    m_numColumns { std::exchange(other.m_numColumns, std::nullopt) },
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
    m_handle = std::move(other.m_handle);
    m_sessionId = other.m_sessionId;
    m_preparedQuery = std::move(other.m_preparedQuery);
    m_expectedParameterCount = other.m_expectedParameterCount;
    m_preparedParameterCount = other.m_preparedParameterCount;
    m_reusedPreparedQuery = other.m_reusedPreparedQuery;
    m_projectedFieldNames = std::move(other.m_projectedFieldNames);
    m_projectionHasWildcard = other.m_projectionHasWildcard;
    m_executeAttempts = other.m_executeAttempts;
    m_numColumns = std::exchange(other.m_numColumns, std::nullopt);
    m_parameterRoundBound = other.m_parameterRoundBound;
    m_preparedStatementCaching = other.m_preparedStatementCaching;

    other.m_data.reset();
    other.m_connection = nullptr;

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
    RequireSuccess(AllocateHandle());
    RegisterHandleTextEntry();
}

SqlResult SqlStatement::AllocateHandle() noexcept
{
    return Driver::AllocateStatement(m_connection->DriverHandle(), m_handle);
}

SqlStatement::SqlStatement(std::nullopt_t /*nullopt*/):
    m_data { const_cast<Data*>(&Data::NoData), [](Data* /*data*/) {} }
{
}

SqlStatement::~SqlStatement() noexcept
{
    detail::ReportToLogger([](SqlLogger& logger) { logger.OnFetchEnd(); });
    ReleaseHandle();
}

void SqlStatement::ReleaseHandle() noexcept
{
    if (m_handle.IsEmpty())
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
    //
    // Whether the statement died with its connection is a property of the driver. Where it did (ODBC), the
    // handle is only forgotten, as on master: it is not even unregistered from the ANSI-only registry, because
    // the driver may already have handed out the same address to a statement of another connection, whose
    // registration that would erase. Where it did not (a driver whose statements outlive a closed connection),
    // it is released here (Driver::Abandon), and never pooled, as the cache belongs to the closed connection.
    if (m_connection && !Driver::IsAllocated(m_connection->DriverHandle()))
    {
        if (Driver::StatementsDieWithConnection(m_handle.DriverId()))
            m_handle.Reset();
        else
            Driver::Abandon(m_handle);
        return;
    }

    // Likewise when the connection has connected again since (Connect() ends the session first), was bound
    // to another driver by that connect, or was replaced by move assignment: the handle ended with the
    // session it was allocated in, and must neither be freed again nor handed to the new session's cache.
    ForgetHandleOfEndedSession();
    if (m_handle.IsEmpty())
        return;

    // Hand the prepared handle back to the connection's pool, so the next statement preparing the same
    // query text can re-execute it. Falls through to freeing it when the pool declines to take it.
    if (ReleasePreparedHandle())
        return;

    if (m_connection)
        m_connection->UntrackStatementHandle(m_handle);
    Driver::Free(m_handle);
}

void SqlStatement::RegisterHandleTextEntry()
{
    m_sessionId = m_connection->SessionId();
    if (m_handle.IsEmpty())
        return;
    m_connection->TrackStatementHandle(m_handle);
    if (!m_connection->AcceptsWideQueryText())
        Driver::RegisterAnsiOnly(m_handle, m_connection->DriverHandle());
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
    RequireSuccess(Driver::SetQueryTimeout(m_handle, timeout));
    m_data->queryTimeout = timeout;
}

std::chrono::seconds SqlStatement::QueryTimeout() const
{
    RequireLiveHandle();
    auto timeout = std::chrono::seconds {};
    RequireSuccess(Driver::QueryTimeout(m_handle, timeout));
    return timeout;
}

void SqlStatement::ApplyQueryTimeoutToNewHandle()
{
    if (m_data->queryTimeout != std::chrono::seconds::zero())
        RequireSuccess(Driver::SetQueryTimeout(m_handle, m_data->queryTimeout));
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
    return m_connection == nullptr || (!m_handle.IsEmpty() && m_connection->SessionId() == m_sessionId);
}

void SqlStatement::RequireLiveHandle() const
{
    // A moved-from statement, or one constructed without a connection, has no handle and no state of its own:
    // nothing may be bound, executed or read through it.
    if (m_connection == nullptr && m_handle.IsEmpty())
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
    // The diagnostics of a handle that ended with its session are gone with it.
    if (!HasLiveHandle())
        return EndedSessionError();
    return Driver::Diagnose(m_handle);
}

void SqlStatement::ForgetHandleOfEndedSession() noexcept
{
    if (m_handle.IsEmpty() || m_connection == nullptr || m_connection->SessionId() == m_sessionId)
        return;

    // The handle ended together with the session it belonged to (Close(), a re-connect, a connect through
    // another driver, or the connection being move-assigned): it must be neither freed again nor pooled, and
    // what it was prepared for is gone with it. A driver whose statements outlive the session releases what it
    // still holds for this one (see Driver::Abandon).
    Driver::Abandon(m_handle);
    m_preparedQuery.clear();
    m_expectedParameterCount = 0;
    m_preparedParameterCount = 0;
    m_reusedPreparedQuery = false;
    m_numColumns.reset();
}

bool SqlStatement::ReleasePreparedHandle(SqlPreparedStatementCache& cache) noexcept
{
    ForgetHandleOfEndedSession();
    if (m_handle.IsEmpty() || m_preparedQuery.empty())
        return false;

    // BindInputParameter() replaces m_expectedParameterCount with the "count unknown" sentinel, so that
    // member no longer describes the query once a caller bound parameters by hand; pooling the sentinel
    // would make every later Execute(args...) on this query text reject its arguments.
    // m_preparedParameterCount is the untouched count for m_preparedQuery — the driver reported it
    // at prepare time, and a cache hit copies it off the pooled handle — so the real count is already
    // known here and asking the driver again would add an ODBC call to every release.
    auto const parameterCount = m_preparedParameterCount;

    // The pooled handle must come back neutral: cursor closed (CloseCursor also tears down any block
    // prefetch still referencing the handle), columns unbound, parameter buffers and the parameter-array
    // attributes reset. None of these unprepare the statement.
    CloseCursor();
    (void) Driver::UnbindColumns(m_handle);
    DropOutputColumnBindings();
    (void) Driver::ResetParameters(m_handle);
    DropInputParameterKeepAlives();
    m_parameterRoundBound = false;
    ResetParameterArrayBinding();

    // A statement attribute outlives SQLFreeStmt, so the handle's next user would inherit this timeout.
    if (m_data->queryTimeout != std::chrono::seconds::zero())
        (void) Driver::SetQueryTimeout(m_handle, std::chrono::seconds::zero());

    m_connection->UntrackStatementHandle(m_handle); // the cache owns it now
    cache.Release(
        m_preparedQuery,
        SqlPreparedStatementCache::PreparedHandle { .statement = std::move(m_handle), .parameterCount = parameterCount });

    m_preparedQuery.clear();
    m_expectedParameterCount = 0;
    m_numColumns.reset();
    return true;
}

void SqlStatement::EnsureStatementHandle()
{
    if (m_handle.IsEmpty() && m_connection != nullptr)
    {
        m_connection->RequireSuccess(AllocateHandle());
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

    auto pooled = cache.Acquire(query);
    if (!pooled)
    {
        EnsureStatementHandle();
        return false;
    }

    // Whatever we still hold was not worth pooling (it carries no prepared query), so it is surplus now. (Freeing
    // it runs the rest of a multi-statement ExecuteDirect() text the native SQLite3 driver still holds pending, as
    // an uncached Prepare() would: see Driver::Sqlite3::Free.)
    if (!m_handle.IsEmpty())
    {
        m_connection->UntrackStatementHandle(m_handle);
        Driver::Free(m_handle);
    }

    m_handle = std::move(pooled->statement);
    m_connection->TrackStatementHandle(m_handle);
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
    auto detachedQuery = std::string {};
    auto const queryText = DetachedFrom(m_preparedQuery, query, detachedQuery);
    auto resultStatement = SqlStatement { std::move(*this) };
    resultStatement.Prepare(queryText);
    return resultStatement;
}

void SqlStatement::Prepare(std::string_view query) &
{
    ZoneScopedN("SqlStatement::Prepare");
    ZoneTextObject(query);
    SqlLogger::GetLogger().OnPrepare(query);
    LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::Prepare);

    // A handle that ended with an earlier session of the connection is replaced by a fresh one, and the text it was
    // prepared for is dropped, which `query` may view (e.g. stmt.Prepare(stmt.PreparedQuery())).
    auto detachedQuery = std::string {};
    if (!HasLiveHandle())
        query = DetachedFrom(m_preparedQuery, query, detachedQuery);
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
    RequireSuccess(Driver::UnbindColumns(m_handle));
    DropOutputColumnBindings();

    // Drops the previous query's parameter bindings. SQLPrepare does not clear them, and they are not
    // inert: the MS SQL Server driver answers SQLDescribeParam from these descriptors once a describe
    // has failed, so a NULL bound for the new query would take the type the previous query had bound
    // in that slot - e.g. a datetime2 NULL sent into a float column (#616).
    RequireSuccess(Driver::ResetParameters(m_handle));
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
        // The own-handle fast path skipped asking the driver for the parameter count, so restore what it
        // would have reported.
        // BindInputParameter() overwrites m_expectedParameterCount with std::int16_t max to mean "the
        // caller bound the parameters by hand"; leaving that in place would make the next
        // Execute()/ExecuteBatch() reject its argument count (e.g. Create() followed by CreateAll(),
        // which prepare byte-identical INSERT text), and would size the indicator vector to 32768 entries.
        m_expectedParameterCount = m_preparedParameterCount;

    m_data->indicators.resize(static_cast<size_t>(m_expectedParameterCount) + 1);
}

bool SqlStatement::RetryStalePreparedStatement(SqlResult result)
{
    // Going through the seam here, rather than a bare SQL_SUCCEEDED(result), lets a test install a
    // SqlFaultSource that forces this gate to treat an actually-successful SQLExecute as a failure,
    // so the recovery arms below are reachable without a driver that will fail on demand (see #585).
    auto const location = std::source_location::current();
    auto const executeOutcome = Driver::CheckResult(m_handle, result, location);
    if (executeOutcome || result == SqlResult::NoData || !m_reusedPreparedQuery)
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
    //
    // On the native SQLite3 driver the re-prepare can only fail: SQLite re-prepares a statement whose
    // schema changed by itself (a table dropped and re-created executes again unnoticed), so a 42S02
    // that reaches this point means the table is really gone, and the re-prepare reports it again.
    static constexpr auto StalePreparedStatementStates =
        std::array<std::string_view, 5> { "42S02", "42P01", "0A000", "26000", "42P05" };

    // An injected failure carries its own diagnostic, because the real SQLExecute succeeded and so
    // left none on the handle; reading the handle regardless would match no stale-plan state and
    // return before re-preparing, defeating the seam. See EffectiveError().
    auto const errorInfo = executeOutcome.EffectiveError([this] { return LastError(); });
    // The SQLite ODBC driver steps the old statement, whose schema SQLite then compiles anew, and gives up when a
    // `SELECT *` has another number of columns than at its prepare. It has no SQLSTATE of its own for that.
    auto const isBrokenResultSet =
        errorInfo.sqlState == "HY000" && std::string_view { errorInfo.message }.contains("broken result set");
    if (!isBrokenResultSet && !std::ranges::contains(StalePreparedStatementStates, std::string_view { errorInfo.sqlState }))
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
        auto const wideQueryText = m_connection->AcceptsWideQueryText();
        RequireSuccess(Driver::Prepare(m_handle, queryText, wideQueryText));
        RequireSuccess(Driver::NumParameters(m_handle, m_expectedParameterCount));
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

SqlColumnIndex SqlStatement::ResolveColumnName(std::string_view name) const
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

    return static_cast<SqlColumnIndex>(std::ranges::distance(m_projectedFieldNames.begin(), match) + 1);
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

std::string_view SqlStatement::DetachedFromPreparedQuery(std::string_view query, std::string& storage) const
{
    return DetachedFrom(m_preparedQuery, query, storage);
}

SqlResultCursor SqlStatement::ExecuteDirect(std::string_view const& queryText, std::source_location location)
{
    ZoneScopedN("SqlStatement::ExecuteDirect");
    ZoneTextObject(queryText);
    if (queryText.empty())
        return SqlResultCursor { *this };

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

    // Parameters bound by hand for this direct query (no prepared query is current) stay bound for it on a driver
    // that keeps parameter bindings across statements (ODBC), and keep their slots, which go back only at Prepare()
    // or where every parameter is bound anew, and their copies, which a parameter bound again after this execution
    // replaces. The native SQLite3 driver binds a parameter to a prepared statement, so such a bind never reaches this
    // query: it fails with HY010 on a statement that has prepared nothing, and otherwise goes to the statement of the
    // earlier direct query (07009 for a parameter that one lacks). The parameters bound for a prepared query this
    // call replaces end with it on every driver, as they do above when the prepared-statement cache parks the handle:
    // reset, so the driver reads none of the released copies (natively a parameter of the new text is then unbound,
    // and the execution fails with 07002).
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
    // SQL_NO_DATA from SQLExecDirect signals "searched UPDATE/DELETE affected no rows"
    // (per ODBC spec) — and the SQLite ODBC driver also returns it for INSERT … SELECT
    // that copies zero rows. That is not a failure: the statement executed, it simply
    // produced no row changes. Treat it as success.
    if (rc != SqlResult::NoData)
        RequireSuccess(rc, location);
    m_connection->NoteExecutedStatement();
    return SqlResultCursor { *this };
}

SqlResult SqlStatement::ExecDirectOnHandle(std::string_view query)
{
    auto const wideQueryText = m_connection->AcceptsWideQueryText();
    return Driver::ExecuteDirect(m_handle, query, wideQueryText);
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
        Driver::Visit(m_handle, [&](auto& stmt) {
            RequireSuccess(BindParameterValue(stmt, static_cast<SqlColumnIndex>(1 + i), arg, ParameterSlotReuse::InPlace));
        });
    }

    {
        LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::Execute);
        ++m_executeAttempts;
        auto rc = Driver::Execute(m_handle);

        // A prepared statement Prepare() reused rather than re-issued can have gone stale server-side.
        if (RetryStalePreparedStatement(rc))
            rc = Driver::Execute(m_handle);

        if (rc != SqlResult::NoData)
            RequireSuccess(rc);
    }
    ProcessPostExecuteCallbacks();
    return SqlResultCursor { *this };
}

// Retrieves the number of rows affected by the last query.
size_t SqlStatement::NumRowsAffected() const
{
    RequireLiveHandle();
    if (m_data->batchRowsAffected)
        return *m_data->batchRowsAffected;
    auto numRowsAffected = std::ptrdiff_t {};
    RequireSuccess(Driver::NumRowsAffected(m_handle, numRowsAffected));
    return static_cast<size_t>(numRowsAffected);
}

void SqlStatement::AddRowsAffectedTo(std::size_t& total) const
{
    // A driver answers -1 where it does not know the count.
    auto count = std::ptrdiff_t {};
    if (Succeeded(Driver::NumRowsAffected(m_handle, count)) && count > 0)
        total += static_cast<std::size_t>(count);
}

void SqlStatement::SetBatchRowsAffected(std::size_t total) noexcept
{
    m_data->batchRowsAffected = total;
}

void SqlStatement::SumParameterSetRowsAffected()
{
    // One count per parameter set comes as a result each. A set that gives rows is the caller's to read.
    if (NumColumnsAffected() != 0)
        return;
    auto total = std::size_t { 0 };
    AddRowsAffectedTo(total);
    while (true)
    {
        auto const result = Driver::MoreResults(m_handle);
        if (result == SqlResult::NoData)
            break;
        RequireSuccess(result);
        AddRowsAffectedTo(total);
    }
    SetBatchRowsAffected(total);
}

// Retrieves the number of columns affected by the last query.
size_t SqlStatement::NumColumnsAffected() const
{
    RequireLiveHandle();
    if (!m_numColumns)
    {
        auto numColumns = std::int16_t {};
        RequireSuccess(Driver::NumResultColumns(m_handle, numColumns));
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
    /// @param type The column's type, as the driver describes it.
    constexpr bool PrefetchableColumnType(SqlResultColumnType type) noexcept
    {
        switch (type)
        {
            case SqlResultColumnType::Bit:
            case SqlResultColumnType::TinyInt:
            case SqlResultColumnType::SmallInt:
            case SqlResultColumnType::Integer:
            case SqlResultColumnType::BigInt:
            case SqlResultColumnType::Real:
            case SqlResultColumnType::Float:
            case SqlResultColumnType::Double:
            case SqlResultColumnType::Date:
            case SqlResultColumnType::Timestamp:
            case SqlResultColumnType::Guid:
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

std::size_t SqlStatement::MinimumOutputColumnSize(SqlColumnIndex column, SqlOutputColumnLength length)
{
    // A driver that reads a bound column again serves a longer value through its post-processing: keep the
    // small default, which costs no driver call and no memory for short values. That is every driver but the
    // ODBC one on a backend without SQL_GD_BOUND (MS SQL Server), the native SQLite3 driver included.
    if (m_connection == nullptr || m_connection->ReadsBoundColumnsAgain())
        return detail::DefaultBoundColumnSize;

    auto& sizes = m_data->declaredOutputColumnSizes;
    if (sizes.size() <= column)
        sizes.resize(static_cast<std::size_t>(column) + 1, std::array<std::size_t, 2> {});
    auto& size = sizes[column][static_cast<std::size_t>(length)];
    if (size == 0)
    {
        size = Driver::DeclaredBoundColumnSize(m_handle, column, length);
    }
    return size;
}

SqlDataBinder<SqlDynamicNumeric>::DeclaredDigits SqlStatement::DeclaredDynamicNumericDigits(SqlColumnIndex column) const
{
    auto& digits = m_data->declaredNumericDigits;
    if (digits.size() <= column)
        digits.resize(static_cast<std::size_t>(column) + 1);
    auto& declared = digits[column];
    if (!declared)
    {
        // Only the block prefetch asks, which only a driver with SQL descriptor attributes (ODBC) arms; the binder
        // reads them through its overload for that driver's statement, and a driver without one declares none.
        auto asked = SqlDataBinder<SqlDynamicNumeric>::DeclaredDigits { .precision = 0, .scale = 0 };
        Driver::VisitIfSupported(
            m_handle,
            [&]<typename Statement>(Statement const& stmt)
                requires requires {
                    SqlDataBinder<SqlDynamicNumeric>::ColumnDigits(std::declval<Statement const&>(), column);
                }
            { asked = SqlDataBinder<SqlDynamicNumeric>::ColumnDigits(stmt, column); });
        declared = asked;
    }
    return *declared;
}

std::optional<std::int16_t> SqlStatement::DescribeResultColumnType(SqlColumnIndex column) const noexcept
{
    try
    {
        auto& types = m_data->resultColumnTypes;
        if (types.size() <= column)
            types.resize(static_cast<std::size_t>(column) + 1);
        auto& type = types[column];
        // A driver without SQL type codes (the native SQLite3 driver, whose binders read the storage class) keeps
        // none: its binders never ask.
        if (!type)
            type = Driver::DescribeResultColumnSqlType(m_handle, column);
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

void SqlStatement::RecordPrefetchColumn(SqlColumnIndex column,
                                        PrefetchTarget target,
                                        PrefetchColumnStep scatter,
                                        PrefetchColumnStep deferredBind)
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

void SqlStatement::RecordPrefetchColumnTarget(SqlColumnIndex column, PrefetchTarget target)
{
    auto const index = static_cast<std::size_t>(column - 1);
    if (m_data->prefetchTargets.size() <= index)
        m_data->prefetchTargets.resize(index + 1, PrefetchTarget::Any);
    m_data->prefetchTargets[index] = target;
}

void SqlStatement::ResetPrefetchState() noexcept
{
    // The recorded bindings (scatters, deferred binds, targets) stay: like a column bound with the driver,
    // they serve the next execution of the prepared statement too. They are dropped where the columns are
    // unbound (DropOutputColumnBindings) or bound anew.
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
        // the driver rather than recorded (no scatter would fill it) — keep the per-row path.
        disablePrefetch();
        return;
    }

    try
    {
        // Decide eligibility from result-set metadata only (SQLDescribeCol — no SQLBindCol, no cursor
        // close). Constructing a RowArrayCursor just to inspect it and then destroying it would close the
        // cursor (its destructor releases it with SQL_CLOSE), breaking the per-row fallback; so the
        // cursor is built only once the result set is known to be eligible. A driver without block
        // fetch never gets here (EffectivePrefetchDepth() above is 1 for it).
        auto const armIfEligible = [&] {
            auto numColumns = std::int16_t { 0 };
            if (!Succeeded(Driver::NumResultColumns(m_handle, numColumns)) || numColumns <= 0)
            {
                disablePrefetch();
                return;
            }
            for (auto const column: std::views::iota(SqlColumnIndex(1), static_cast<SqlColumnIndex>(numColumns + 1)))
            {
                auto description = Driver::SqlColumnDescription {};
                if (!Succeeded(Driver::DescribeColumn(m_handle, column, description)))
                {
                    disablePrefetch();
                    return;
                }
                auto const columnType = description.type;
                if (!PrefetchableColumnType(columnType))
                {
                    disablePrefetch();
                    return;
                }
                // A column bound to a destination that reads this SQL type differently on the per-row path
                // (a driver-specific conversion, or an error) keeps the per-row path, so both agree.
                auto const index = static_cast<std::size_t>(column - 1);
                if (index < m_data->prefetchTargets.size()
                    && !Data::PrefetchTargetAccepts(m_data->prefetchTargets[index], columnType))
                {
                    disablePrefetch();
                    return;
                }
            }

            // Eligible by type: bind the block buffers. A RowArrayCursor ctor failure here throws before it
            // mutates the statement, so the catch below leaves the cursor open for the per-row fallback.
            m_data->CreatePrefetchCursor(*this, depth);
            m_data->prefetchBlockRows = 0;
            m_data->prefetchRowInBlock = NoPrefetchRow;
            m_data->prefetchMode = Data::PrefetchMode::Active;
            // The block buffers replaced any column binding an earlier result set's deferred binds made
            // (and the cursor unbinds them when it goes), so that binding's callbacks go with it.
            ResetOutputColumnCallbacks();
        };
        armIfEligible();
    }
    catch (...)
    {
        // The RowArrayCursor ctor declined the set (RowArrayCursorUnsupported) or failed mid-setup. Drop
        // any cursor and defensively restore single-row attributes WITHOUT closing the cursor, so the
        // per-row path still sees the open result set.
        m_data->prefetch.reset();
        (void) Driver::UnbindColumns(m_handle);
        ResetOutputColumnCallbacks(); // the deferred binds bind the columns again for the per-row path
        Driver::ResetRowArrayAttributes(m_handle);
        disablePrefetch();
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

namespace
{
    /// Tells whether @p error carries a SQLSTATE (a driver reports "no diagnostic" as an empty or blank one).
    bool HasSqlState(SqlErrorInfo const& error) noexcept
    {
        return error.sqlState.find_first_not_of(' ') != std::string::npos;
    }

    /// The error to report for the exception being handled: a SqlException's own, HY001 for a failed
    /// allocation, otherwise the statement's diagnostic — or, when the statement has none (the exception came
    /// from a binder's callback, not from a driver call), HY000 with the exception's message, which is what the
    /// native SQLite3 driver reports for a bound column's reader that throws. Call only inside a catch block.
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
        catch (std::exception const& error)
        {
            if (auto diagnostic = stmt.LastError(); HasSqlState(diagnostic))
                return diagnostic;
            return SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "HY000", .message = error.what() };
        }
        catch (...)
        {
            if (auto diagnostic = stmt.LastError(); HasSqlState(diagnostic))
                return diagnostic;
            return SqlErrorInfo { .nativeErrorCode = 0, .sqlState = "HY000", .message = "a binder callback threw" };
        }
    }
} // namespace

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
            m_data->prefetchBlockRows = m_data->FetchPrefetchBlock();
        }
        catch (...)
        {
            return MakeUnexpected(ErrorOfCurrentException(*this), m_preparedQuery, std::source_location::current());
        }
        detail::ReportToLogger([this](SqlLogger& logger) { logger.OnFetchBlock(m_data->prefetchBlockRows); });
        // RowArrayCursor::FetchArray() already counted the rows of the block, once per round-trip — the
        // per-row hand-outs below must not count again, or rowsFetched would come out at twice the real row
        // count.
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
            Driver::CloseCursor(m_handle);
            detail::ReportToLogger([](SqlLogger& logger) { logger.OnFetchEnd(); });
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
                scatter(*this);
    }
    catch (...)
    {
        return MakeUnexpected(ErrorOfCurrentException(*this), m_preparedQuery, std::source_location::current());
    }
    detail::ReportToLogger([](SqlLogger& logger) { logger.OnFetchRow(); });
    // No LIGHTWEIGHT_STATS_ROWS here: this row was already counted as part of its block above.
    return true;
}

std::expected<void, SqlErrorInfo> SqlStatement::IssueDeferredBinds(std::source_location location) noexcept
{
    // Disabled (prefetch off, or the result set was ineligible). A bound-column loop deferred its real
    // binds pending that decision; issue them once per result set now so this and every subsequent fetch
    // materializes into the caller's bound storage. They are kept, because a later execution may need them
    // again (a block-prefetched result set in between unbinds the columns). A bind error surfaces here so
    // FetchRow throws as it would have at BindOutputColumns time on the non-prefetch path.
    if (m_data->prefetchDeferredBindsIssued || m_data->prefetchDeferredBinds.empty())
        return {};
    m_data->prefetchDeferredBindsIssued = true;
    try
    {
        for (auto const& deferredBind: m_data->prefetchDeferredBinds)
            if (deferredBind)
                deferredBind(*this);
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
    // A step can throw: growing a buffer whose storage the caller moved out allocates. Only the ODBC
    // driver's binders plan steps, so on the native SQLite3 driver the loop has nothing to visit.
    try
    {
        for (auto const column: m_data->columnsWithCallbacks)
            for (auto& preFetch: m_data->outputColumnCallbacks[column].preFetch | std::views::reverse)
                if (auto const result = preFetch.run(preFetch, m_handle); !Succeeded(result))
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
    // it cannot read the row's value in full (see the ODBC driver's ThrowBoundValueNotReadable).
    try
    {
        for (auto const column: m_data->columnsWithCallbacks)
            for (auto const& postProcess: m_data->outputColumnCallbacks[column].postProcess)
                postProcess();
        // After the binders' own steps, which may write the value on a NULL row too.
        for (auto const& nullReset: m_data->nullResets)
            if (nullReset.reset != nullptr && *nullReset.indicator == SqlNullData)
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
    // A cursor kept across its connection's Close() (or Close() and Connect()) holds a handle that ended with
    // the session: one compare per row keeps the fetch loop from handing it to the driver, or reading a stale
    // block.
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

    auto const sqlResult = Driver::Fetch(m_handle);
    switch (sqlResult)
    {
        case SqlResult::NoData:
            // Closing the cursor keeps the column bindings, so their callbacks stay for the next execution.
            Driver::CloseCursor(m_handle);
            detail::ReportToLogger([](SqlLogger& logger) { logger.OnFetchEnd(); });
            return false;
        default:
            if (!Succeeded(sqlResult))
                return MakeUnexpected(LastError(), m_preparedQuery, location);

            if (auto processed = RunPostProcessCallbacks(location); !processed)
                return std::unexpected(std::move(processed.error()));
            detail::ReportToLogger([](SqlLogger& logger) { logger.OnFetchRow(); });
            LIGHTWEIGHT_STATS_ROWS(1, false);
            return true;
    }
}

bool SqlStatement::FetchRowOfResult(std::source_location location)
{
    RequireCurrentSession();
    auto const result = Driver::Fetch(m_handle);
    if (result == SqlResult::NoData)
    {
        detail::ReportToLogger([](SqlLogger& logger) { logger.OnFetchEnd(); });
        return false;
    }
    RequireSuccess(result, location);
    detail::ReportToLogger([](SqlLogger& logger) { logger.OnFetchRow(); });
    LIGHTWEIGHT_STATS_ROWS(1, false);
    return true;
}

bool SqlStatement::NextResult(std::source_location location)
{
    RequireCurrentSession();
    m_data->ForgetResultColumnDescriptions(); // the next result set's columns may differ
    m_numColumns.reset();
    auto const result = Driver::MoreResults(m_handle);
    if (result == SqlResult::NoData)
        return false;
    RequireSuccess(result, location);
    RequireIndicators();
    return true;
}

void SqlStatement::ConsumePendingResults(std::source_location location)
{
    // A cursor kept across its connection's Close() must not drain a freed handle: 08003 instead.
    RequireCurrentSession();
    m_data->ForgetResultColumnDescriptions(); // the next result set's columns may differ
    while (true)
    {
        auto const rc = Driver::MoreResults(m_handle);
        if (rc == SqlResult::NoData)
            return;
        RequireSuccess(rc, location);
    }
}

void SqlStatement::RequireSuccess(SqlResult result, std::source_location sourceLocation) const
{
    if (!Succeeded(result) && m_data->inputParameterError)
    {
        auto refusal = std::move(*m_data->inputParameterError);
        m_data->inputParameterError.reset();
        throw SqlException(std::move(refusal), sourceLocation);
    }
    try
    {
        Driver::RequireSuccess(m_handle, result, sourceLocation);
    }
    catch (SqlException const& error)
    {
        if (m_connection)
            m_connection->NoteFailedStatement(error.info());
        throw;
    }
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

std::expected<SqlResultColumnType, SqlErrorInfo> SqlResultCursor::ColumnSqlType(SqlColumnIndex column) const
{
    // Not left to the driver: unixODBC reads the name buffer back even when the SQLite driver fails the call.
    if (column == 0 || column > m_stmt->NumColumnsAffected())
        return std::unexpected(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "07009",
            .message = std::format("Invalid descriptor index: the result set has no column {}", column),
        });
    return Driver::ColumnType(m_stmt->DriverHandle(), column);
}

} // namespace Lightweight
