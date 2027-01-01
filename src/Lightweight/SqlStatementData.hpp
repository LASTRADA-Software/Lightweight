// SPDX-License-Identifier: Apache-2.0

#pragma once

// Private to the library: SqlStatement's state, shared by the translation units that define SqlStatement's members
// (SqlStatement.cpp, and Driver/Odbc/SqlStatementOdbc.cpp for the ODBC-only ones). Not installed.

#include "SqlStatement.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

namespace Lightweight
{

struct SqlStatement::Data
{
    std::optional<SqlConnection> ownedConnection; // The connection object (if owned)
    std::vector<SqlIndicator> indicators;         // Holds the indicators for the bound output columns
    // Holds the indicators of a batch's input parameters, and of a binder run outside a parameter binding.
    std::deque<std::vector<SqlIndicator>> batchIndicators;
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
        SqlIndicator firstIndicator = 0;                           // the binding's first indicator: most take one at most
        std::vector<std::unique_ptr<SqlIndicator>> moreIndicators; // the indicators after the first
        std::vector<std::vector<std::byte>> staging; // a reused buffer grows only when its next user needs more
        std::size_t indicatorsInUse = 0;             // the indicators the bank's binding took; those after them are free
        std::size_t stagingInUse = 0; // the staging buffers the bank's binding took; those after them are free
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
    std::unique_ptr<std::map<SqlColumnIndex, InputParameterSlots>> moreParameterSlots;
    InputParameterSlots* slotsBeingBound = nullptr; // the slots of the bind in progress, once it took one
    std::size_t bankBeingBound = 0;                 // the bank the bind in progress takes its slots from

    /// @brief The slot bank a bind of parameter @p column takes its slots from, chosen at the bind's first slot
    /// request (@p tookSlots still false), from which on the bind takes the bank's slots from the first one.
    InputParameterSlotBank& SlotBankFor(SqlColumnIndex column, ParameterSlotReuse reuse, bool& tookSlots)
    {
        if (!tookSlots)
        {
            if (column <= InlineParameterSlotCount)
                slotsBeingBound = &inlineParameterSlots[column - 1];
            else
            {
                if (!moreParameterSlots)
                    moreParameterSlots = std::make_unique<std::map<SqlColumnIndex, InputParameterSlots>>();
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
    // is bound again, or its binding is dropped by unbinding the columns), so a column bound once is served
    // on every row of every execution. Indexed by column (slot 0: a binder run outside a column binding).
    // The native SQLite3 driver's binders plan none: its per-row readers fill a bound column afresh.
    std::vector<OutputColumnCallbacks> outputColumnCallbacks;
    // The columns whose slot may hold callbacks: the fetch loop visits only these.
    std::vector<SqlColumnIndex> columnsWithCallbacks;
    /// @brief A bound output variable reset to its default value on a NULL row (see SqlStatement::PlanNullReset()).
    struct NullReset
    {
        SqlIndicator const* indicator = nullptr;    //!< the column's length indicator
        void* target = nullptr;                     //!< the value to reset
        SqlStatement::NullResetFunction reset = {}; //!< resets the value; none planned while null
    };
    // Indexed by column; run after every per-row fetch, after the post-process callbacks.
    std::vector<NullReset> nullResets;
    SqlColumnIndex outputColumnBeingBound = 0; // column the running OutputColumn binder plans callbacks for
    // The bound buffer size each column's declared lengths ask for (by SqlOutputColumnLength), asked of
    // the driver once per result set and column, so binding a column again for every row asks nothing
    // (0: not asked yet). Only filled where the driver cannot read a bound column again.
    std::vector<std::array<std::size_t, 2>> declaredOutputColumnSizes;
    // The precision and scale each result column declares, asked of the driver once per result set and column (see
    // SqlStatement::DeclaredDynamicNumericDigits()).
    std::vector<std::optional<SqlDataBinder<SqlDynamicNumeric>::DeclaredDigits>> declaredNumericDigits;
    // The SQL type of each result column, asked of the driver once per result set and column (see
    // SqlStatement::DescribeResultColumnType()).
    std::vector<std::optional<std::int16_t>> resultColumnTypes;
    // The rows a batch affected, added up over its rows; none after any other execution, which the driver answers for.
    std::optional<std::size_t> batchRowsAffected;

    /// @brief Drops the result set's column types and declared digits: every execute may produce columns of other
    /// types (a re-executed `SELECT ?` takes its parameter's type).
    void ForgetResultSetColumns() noexcept
    {
        declaredNumericDigits.clear();
        resultColumnTypes.clear();
        batchRowsAffected.reset();
    }

    /// @brief Drops what was asked of the driver about the result set's columns, since the next query's may differ.
    void ForgetResultColumnDescriptions() noexcept
    {
        declaredOutputColumnSizes.clear();
        ForgetResultSetColumns();
    }

    /// @brief The callback slot of @p column, listed for the fetch loop.
    OutputColumnCallbacks& OutputColumnSlot(SqlColumnIndex column)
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
    std::optional<std::vector<std::int16_t>> describedParameterTypes;
    std::optional<SqlErrorInfo> inputParameterError; // a binder's refusal, raised by the next failed RequireSuccess()

    /// @brief Lifecycle of the transparent block-prefetch on the current result set.
    enum class PrefetchMode : std::uint8_t
    {
        Unarmed,  //!< not yet decided (before the first FetchRow of a result set)
        Active,   //!< serving rows from the RowArrayCursor block buffer
        Disabled, //!< per-row SQLFetch path (prefetch off, or result set ineligible)
    };
    PrefetchMode prefetchMode = PrefetchMode::Unarmed;
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
    /// The block-prefetch cursor: the ODBC driver's row-array cursor.
    using PrefetchCursor = RowArrayCursor;
#else
    /// Without ODBC no driver fetches row arrays, so no block-prefetch cursor is ever built.
    struct PrefetchCursor
    {
    };
#endif
    // unique_ptr keeps the cursor's address stable: RowArrayCursor is non-movable and binds raw
    // pointers into its own members, so it must never be relocated after construction.
    std::unique_ptr<PrefetchCursor> prefetch;
    std::size_t prefetchBlockRows = 0;  // rows materialized by the last FetchArray()
    std::size_t prefetchRowInBlock = 0; // 0-based offset of the current logical row within that block
    // Both take the statement when they run: a move of the statement carries them along.
    std::vector<PrefetchColumnStep> prefetchScatters;      // copy current block cell -> bound output
    std::vector<PrefetchColumnStep> prefetchDeferredBinds; // real bind thunks for the fallback
    std::vector<PrefetchTarget> prefetchTargets;           // class of each bound column's destination
    bool prefetchBindingUnsupported = false;               // a bound output column's target type cannot be served
                                                           // from the block buffer, so the set keeps the per-row path
    bool prefetchDeferredBindsIssued = false;              // the deferred binds are issued for this result set
    bool outputColumnsBoundDirectly = false;               // a column is bound with the driver outside the recorded
                                                           // bindings, so only the per-row path fills it
    std::chrono::seconds queryTimeout {};                  // what SetQueryTimeout() asked for, to carry across handles

    /// Builds the block-prefetch cursor over @p stmt's result set. Without ODBC no driver fetches row arrays, so
    /// arming never gets here (SqlStatement::EffectivePrefetchDepth() is 1); were it reached, the refusal makes
    /// arming keep the per-row path.
    /// @param stmt The statement whose result set the cursor fetches.
    /// @param depth The number of rows per block.
    /// @throws std::logic_error without ODBC; whatever the cursor's construction throws with it.
    LIGHTWEIGHT_FORCE_INLINE void CreatePrefetchCursor([[maybe_unused]] SqlStatement& stmt,
                                                       [[maybe_unused]] std::size_t depth)
    {
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
        prefetch = std::make_unique<RowArrayCursor>(stmt, depth);
#else
        throw std::logic_error("SqlStatement: no driver of this build fetches blocks of rows");
#endif
    }

    /// Fetches the next block of rows into the block-prefetch cursor (precondition: one was built). Const,
    /// because it advances the cursor this struct owns and changes no member of the struct itself.
    /// @return The number of rows the block holds; zero past the last row.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::size_t FetchPrefetchBlock() const
    {
#if defined(LIGHTWEIGHT_DRIVER_ODBC)
        return prefetch->FetchArray();
#else
        return 0;
#endif
    }

    static Data const NoData;

    /// @brief Whether the block buffer serves a column of @p type bound to a destination of class
    /// @p target with the value the per-row path reads into it. Internal: a member of the private Data only
    /// so it can name the private PrefetchTarget.
    /// @param target The class of the bound destination.
    /// @param type The column's type, as the driver describes it.
    /// @return @c true when prefetch and the per-row path read the same value.
    static bool PrefetchTargetAccepts(PrefetchTarget target, SqlResultColumnType type) noexcept
    {
        auto const isTemporal = type == SqlResultColumnType::Date || type == SqlResultColumnType::Timestamp;
        auto const isGuid = type == SqlResultColumnType::Guid;
        // Text renders an integer exactly as the driver does; a floating-point value it would render through
        // std::format (REAL 0.1 as "0.10000000149011612" where the driver gives "0.1"), so those keep the
        // per-row path.
        auto const isIntegerOrBit = type == SqlResultColumnType::Bit || type == SqlResultColumnType::TinyInt
                                    || type == SqlResultColumnType::SmallInt || type == SqlResultColumnType::Integer
                                    || type == SqlResultColumnType::BigInt;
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

namespace detail
{
    /// The error of a batch execution the driver did not apply to every parameter set.
    /// @param processedCount The parameter sets the driver reports processed.
    /// @param expectedCount The parameter sets of the batch.
    /// @return The error.
    inline SqlErrorInfo MakeShortBatchError(std::size_t processedCount, std::size_t expectedCount)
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
} // namespace detail

} // namespace Lightweight
