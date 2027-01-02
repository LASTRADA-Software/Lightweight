// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../Async/Executor.hpp"
#include "../Async/Task.hpp"
#include "../SqlConnectInfo.hpp"
#include "../SqlLogger.hpp"
#include "../SqlStatistics.hpp"
#include "DataMapper.hpp"

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstdint>
#include <deque>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <ranges>
#include <shared_mutex>
#include <stdexcept>
#include <vector>

/// @defgroup ConnectionPool Connection Pooling
/// @brief A thread-safe pool of @c DataMapper instances, configured at compile time.
///
/// The growth strategy, initial size and maximum size are supplied as a @c PoolConfig
/// template parameter, so the policy is fixed at the type level rather than at runtime.

namespace Lightweight
{

/// @ingroup ConnectionPool
/// Enum to define growth strategies of the pool
///
enum class GrowthStrategy : uint8_t
{
    /// Pre-create initialSize objects.  Allow the total count
    /// to grow up to maxSize.  Once maxSize objects exist, callers BLOCK
    /// until one is returned.
    BoundedWait,

    /// Pre-create initialSize objects.  The pool stores up to maxSize
    /// objects.  If none are idle, a fresh object is ALWAYS created (no
    /// waiting).  On return: kept if the idle set is below maxSize, otherwise
    /// destroyed.
    BoundedOverflow,

    /// Pre-create initialSize objects.  Grow without limit.  Every returned
    /// object is always kept in the pool.
    UnboundedGrow,
};

/// @ingroup ConnectionPool
/// Whether the pool checks that a connection is still live before handing it to a caller.
enum class ValidateOnBorrow : uint8_t
{
    /// Hand the connection out without checking it.
    No,

    /// Check SqlConnection::IsAlive() first and discard a connection reported dead, transparently
    /// serving the caller from the next idle connection or a freshly created one.
    ///
    /// The check reads a driver-local flag (with ODBC, the @c SQL_ATTR_CONNECTION_DEAD attribute), so
    /// it costs no round trip to the server. By the same token it is only as good as the driver's own
    /// bookkeeping: several drivers mark a connection dead only after an operation has already failed,
    /// so a connection whose peer vanished silently (a firewall or NAT dropping the flow without
    /// sending FIN or RST) can still pass this check. Pair it with @ref PoolConfig::maxIdleTimeMs to
    /// retire such connections before they are ever handed out.
    Yes,
};

/// @ingroup ConnectionPool
/// Reason an @ref Pool::Acquire call with a timeout failed to produce a data mapper.
enum class PoolError : uint8_t
{
    /// The timeout elapsed before a data mapper became available.
    Timeout,
};

/// @ingroup ConnectionPool
/// Structure to hold the configuration of the pool, including the initial size, maximum size and growth strategy.
/// Structure is used as a template parameter for the Pool class to configure its behavior at compile time.
///
/// @note The lifetime bounds are expressed as plain millisecond counts rather than
///       @c std::chrono::milliseconds because this structure is used as a non-type template
///       parameter: @c std::chrono::duration keeps its representation private and is therefore not a
///       structural type. Use @ref PoolConfig::MaxIdleTime and @ref PoolConfig::MaxLifetime to read
///       them back as durations.
struct PoolConfig
{
    /// Initial number of data mappers to pre-create and store in the pool, must be less than or equal to maxSize
    size_t initialSize {};
    /// Maximum number of data mappers that can exist in the pool, must be greater than or equal to initialSize
    /// this is used for the  Bounded* strategies to determine when to block or when to stop accepting returned data mappers,
    /// for the UnboundedGrow strategy this is ignored
    size_t maxSize {};
    /// Strategy to determine how the pool should grow when there are no idle data mappers available, default is BoundedWait
    /// which blocks until a data mapper is returned to the pool
    GrowthStrategy growthStrategy { GrowthStrategy::BoundedWait };

    /// Whether a connection is checked for liveness before it is handed to a caller, enabled by default.
    ///
    /// @see ValidateOnBorrow
    ValidateOnBorrow validateOnBorrow { ValidateOnBorrow::Yes };

    /// Maximum time in milliseconds a connection may sit idle in the pool before it is retired
    /// instead of handed out again; 0 (the default) disables the bound.
    ///
    /// Set this below any idle timeout imposed by the network path (a firewall or NAT dropping idle
    /// flows) or by the server, so a connection is never idle long enough to be reaped behind the
    /// pool's back. This removes the failure mode that @ref ValidateOnBorrow can only detect, and
    /// then only when the driver has noticed.
    ///
    /// @note Retirement is lazy: it happens when the pool is next used, so a pool that goes
    ///       completely idle keeps its connections until the next @ref Pool::Acquire. Correctness is
    ///       unaffected — an expired connection is discarded rather than handed out — but the pool
    ///       does not shrink on its own.
    std::chrono::milliseconds::rep maxIdleTimeMs {};

    /// Maximum total age in milliseconds of a connection, counted from when it was created, after
    /// which it is retired rather than reused; 0 (the default) disables the bound.
    ///
    /// Unlike @ref validateOnBorrow, this retires connections that are perfectly alive but no longer
    /// appropriate: after a failover or a rolling restart a pooled connection stays bound to the old
    /// node, and nothing else in the pool will ever move it. Setting this shorter than any
    /// connection-age ceiling imposed by the database or the infrastructure also means connections
    /// are retired while idle, which is free, rather than being cut mid-query by something else.
    ///
    /// @note Retirement is lazy, as described for @ref maxIdleTimeMs.
    std::chrono::milliseconds::rep maxLifetimeMs {};

    /// Prepared-statement cache capacity given to the connection of every data mapper this pool creates,
    /// i.e. how many already-prepared ODBC statement handles that connection keeps for reuse. Zero (the
    /// default) leaves the cache disabled, exactly as an unpooled connection.
    ///
    /// The bound is per connection, not per pool: a pool may hold up to `maxSize` connections, each with
    /// its own cache of this size, so the live prepared handles a fully warmed pool holds on the server
    /// are `maxSize * preparedStatementCacheCapacity`. Size it against the backend's per-session limit
    /// on prepared statements, not against the number of distinct queries alone.
    ///
    /// @see SqlConnection::SetPreparedStatementCacheCapacity for what enabling the cache implies.
    size_t preparedStatementCacheCapacity { PreparedStatementCacheCapacityDefault };

    /// @return @ref maxIdleTimeMs as a duration.
    [[nodiscard]] constexpr std::chrono::milliseconds MaxIdleTime() const noexcept
    {
        return std::chrono::milliseconds { maxIdleTimeMs };
    }

    /// @return @ref maxLifetimeMs as a duration.
    [[nodiscard]] constexpr std::chrono::milliseconds MaxLifetime() const noexcept
    {
        return std::chrono::milliseconds { maxLifetimeMs };
    }
};

/// @ingroup ConnectionPool
/// A thread-safe pool of DataMapper instances with the policy configured by the PoolConfig template parameter.
/// The pool allows acquiring and returning DataMapper instances, and manages the lifecycle of these instances according to
/// the specified growth strategy.
template <PoolConfig Config>
class Pool
{
  private:
    /// Clock the idle-time and lifetime bounds are measured against. Monotonic, so the bounds are
    /// immune to wall-clock adjustments.
    using Clock = std::chrono::steady_clock;

    /// True when this configuration enables at least one time-based bound, and the pool therefore
    /// has to timestamp its connections. When false, no clock is ever read.
    static constexpr bool TracksTime = Config.maxIdleTimeMs > 0 || Config.maxLifetimeMs > 0;

    /// A pooled DataMapper together with the timestamps the health bounds are evaluated against.
    ///
    /// @c createdAt travels with the mapper across checkout and return, so @ref PoolConfig::maxLifetimeMs
    /// measures the connection's total age rather than the time since it was last idled.
    /// @c idleSince is refreshed each time the mapper is stored in the idle set.
    ///
    /// @c generation is the @ref SqlConnection::DefaultConnectInfoGeneration the connection was
    /// made under. Once the application replaces the default connect info, entries of an older
    /// generation point at a database it has switched away from, and are retired rather than reused.
    ///
    /// An entry whose @c mapper is null is the empty result of @ref TakeIdleLocked, not a pooled entry.
    /// Handed to a waiter, it transfers a checked-out slot without a connection (see
    /// @ref ReleaseSlotLocked): the waiter then connects for itself.
    struct Entry
    {
        std::unique_ptr<DataMapper> mapper;
        Clock::time_point createdAt {};
        Clock::time_point idleSince {};
        std::uint32_t generation {};
        /// The string-truncation mode the connection was opened with, which every borrower gets.
        SqlStringTruncationMode stringTruncationMode = SqlStringTruncationMode::Truncate;
        /// The prefetch depth the connection was opened with, which every borrower gets.
        std::size_t prefetchDepth = PrefetchDepthDefault;
        /// The statement cache capacity the connection was opened with, which every borrower gets.
        std::size_t preparedStatementCacheCapacity = PreparedStatementCacheCapacityDefault;
        /// Set on return when the connection could not be brought back to a clean state; such an
        /// entry is retired rather than idled or handed to a waiter.
        bool unusable = false;
    };

  public:
    /// @ingroup ConnectionPool
    /// A wrapper around a DataMapper that returns it to the pool when destroyed
    /// can be created only from the Pool and is move-only to ensure it is always
    /// returned to the pool when it goes out of scope
    ///
    /// On return, a transaction still open on the connection is rolled back, so the next caller
    /// starts outside any transaction (see @ref SqlConnection::RollbackOpenTransaction). Which
    /// transactions that covers depends on the driver. Through ODBC it covers those ODBC knows
    /// about - a @ref SqlTransaction, or autocommit switched off by hand; a transaction opened by
    /// executing a raw @c BEGIN statement is invisible to ODBC, and ending it is the caller's
    /// responsibility. The native SQLite3 driver sees a raw @c BEGIN too, and the pool rolls it back.
    /// @ref SqlTransaction is the way to have a transaction ended on every exit path, with any driver.
    ///
    /// The mapper must be returned only after every async operation on it was awaited: its
    /// connection, its statements and their destruction are used by one thread at a time.
    class PooledDataMapper
    {
      private:
        friend class Pool;

        explicit PooledDataMapper(Pool& pool, Entry entry) noexcept:
            _entry { std::move(entry) },
            _pool { pool }
        {
        }

      public:
        PooledDataMapper() = delete;
        PooledDataMapper(PooledDataMapper const&) = delete;

        /// Move constructor for the pooled data mapper, the only public
        /// constructor, allows moving the pooled data mapper but not copying it
        PooledDataMapper(PooledDataMapper&& other) noexcept:
            _entry { std::move(other._entry) },
            _pool { other._pool }
        {
        }
        PooledDataMapper& operator=(PooledDataMapper const&) = delete;
        PooledDataMapper& operator=(PooledDataMapper&&) = delete;
        ~PooledDataMapper() noexcept
        {
            if (_entry.mapper)
                ReturnToPool();
        }

        /// Access the underlying data mapper via pointer semantics
        DataMapper* operator->() const noexcept
        {
            return _entry.mapper.get();
        }

        /// Access the underlying data mapper via reference semantics
        /// This is useful for passing the pooled data mapper to functions
        /// that expect a DataMapper reference
        [[nodiscard]] DataMapper& Get() const noexcept
        {
            return *_entry.mapper;
        }

      private:
        void ReturnToPool() noexcept
        {
            _pool.Return(std::move(_entry));
            _entry.mapper = nullptr;
        }

        Entry _entry;
        Pool& _pool;
    };

  private:
    struct WaiterNode; // defined below; referenced by ReturnLocked's signature.

    /// Brings a returned mapper's connection back to the state a fresh one is in, before it is idled
    /// or handed off. Shared by every @c Return overload.
    ///
    /// - Detaches the async backend, so a recycled connection never carries references to executors
    ///   that may since have been destroyed (the next @c AcquireAsync re-enables it fresh).
    /// - Rolls back a transaction left open on it, so the next, unrelated caller does not silently run
    ///   inside it (#583). A connection where that fails is marked @c unusable and retired.
    ///
    /// - Puts back the string-truncation mode the connection was opened with, which the caller may have changed.
    ///
    /// - Puts back the prefetch depth and the statement cache capacity it was opened with.
    ///
    /// - Puts back the default timestamp clock: one the caller set may refer to objects that are gone.
    ///
    /// All of it runs on the returning thread, after the caller awaited every async operation: the
    /// connection, its statements and their destruction are used by one thread at a time, and this
    /// thread is the one using it now.
    ///
    /// @warning The caller must not return a mapper that still has an async operation in flight on it:
    /// dropping the backend destroys the strand/executors an outstanding offloaded step references and
    /// races the worker still using the connection. Await every async op before returning.
    /// @param entry The returned entry.
    static void ResetForReuse(Entry& entry) noexcept
    {
        auto& connection = entry.mapper->Connection();
        connection.DisableAsync();
        entry.mapper->SetTimestampClock({});
        connection.SetDefaultPrefetchDepth(entry.prefetchDepth);
        if (connection.PreparedStatementCacheCapacity() != entry.preparedStatementCacheCapacity)
            connection.SetPreparedStatementCacheCapacity(entry.preparedStatementCacheCapacity);
        if (!connection.RollbackOpenTransaction())
            entry.unusable = true;
        if (entry.unusable || connection.StringTruncationMode() == entry.stringTruncationMode)
            return;
        try
        {
            connection.SetStringTruncationMode(entry.stringTruncationMode);
        }
        catch (...)
        {
            entry.unusable = true; // the connection is retired, and the next borrower gets a new one
        }
    }

    /// @return The current time, or a default-constructed time point when this configuration enables
    ///         no time-based bound and therefore never inspects timestamps.
    [[nodiscard]] Clock::time_point NowIfTracking() const noexcept
    {
        if constexpr (!TracksTime)
            return {};
        else
        {
            if (_clock)
                return _clock();
            return Clock::now();
        }
    }

    /// The relation-load source a mapper this pool connected adopts.
    /// @param mapper The freshly connected mapper.
    /// @param poolSource The source borrowing from this pool.
    /// @param generation The @ref SqlConnection::DefaultConnectInfoGeneration read before @p mapper connected.
    /// @return The source that refuses every load for a private in-memory database, which no other connection - a
    ///         pooled one included - reaches; else @p poolSource, pinned to the connect info @p mapper was connected
    ///         from.
    [[nodiscard]] static std::shared_ptr<detail::RelationLoadSource> RelationLoadSourceOf(
        DataMapper const& mapper, std::shared_ptr<detail::RelationLoadSource> poolSource, std::uint32_t generation)
    {
        auto const& connectInfo = mapper.Connection().ConnectInfo();
        if (IsPrivateInMemoryDatabase(connectInfo))
            return detail::MakeUnsharedInMemoryLoadSource(); // one per pooled mapper, as for a plain one
        return detail::PinToDefaultConnectInfo(std::move(poolSource), connectInfo, generation);
    }

    /// Creates a fresh entry, stamped with the current time.
    /// @return The new entry; its mapper is never null.
    [[nodiscard]] Entry MakeEntry() const
    {
        auto const now = NowIfTracking();
        // Read before the mapper reads the default connect info: the setter publishes the connect info
        // first and the generation second, so this order can only stamp an entry older than it is
        // (retired early, harmlessly), never newer (reused against the wrong database).
        auto const generation = SqlConnection::DefaultConnectInfoGeneration();
        auto mapper = std::make_unique<DataMapper>();
        // The one place a pooled connection comes into existence, so a pool-wide connection setting is
        // applied here rather than at each call site. Compile-time gated, so a pool left at the default
        // capacity emits exactly the code it did before the setting existed.
        if constexpr (Config.preparedStatementCacheCapacity != 0)
            mapper->Connection().SetPreparedStatementCacheCapacity(Config.preparedStatementCacheCapacity);
        // Records read through this mapper load their relations from this pool, not from the mapper
        // itself, which goes back to the pool (and to other callers) long before a record dies.
        detail::AdoptRelationLoadSource(*mapper, RelationLoadSourceOf(*mapper, _relationLoadSource, generation));
        auto const& connection = mapper->Connection();
        auto const stringTruncationMode = connection.StringTruncationMode();
        auto const prefetchDepth = connection.DefaultPrefetchDepth();
        auto const preparedStatementCacheCapacity = connection.PreparedStatementCacheCapacity();
        return Entry { .mapper = std::move(mapper),
                       .createdAt = now,
                       .idleSince = now,
                       .generation = generation,
                       .stringTruncationMode = stringTruncationMode,
                       .prefetchDepth = prefetchDepth,
                       .preparedStatementCacheCapacity = preparedStatementCacheCapacity };
    }

    /// Decides whether an idle connection may still be handed to a caller.
    ///
    /// Applied only to connections coming out of the idle set. A connection handed straight from
    /// @ref Return to a parked waiter deliberately bypasses this: see @ref ReturnLocked.
    ///
    /// @param entry The idle entry under consideration.
    /// @param now The current time, as returned by @ref NowIfTracking.
    /// @return true when the entry is within both configured bounds and, if validation is enabled,
    ///         its connection is still reported alive.
    [[nodiscard]] bool IsUsable(Entry const& entry, Clock::time_point now) const noexcept
    {
        if (MustRetire(entry, now))
            return false;
        if constexpr (Config.maxIdleTimeMs > 0)
        {
            if (now - entry.idleSince >= Config.MaxIdleTime())
                return false;
        }
        if constexpr (Config.validateOnBorrow == ValidateOnBorrow::Yes)
        {
            if (!entry.mapper->Connection().IsAlive())
                return false;
        }
        return true;
    }

    /// Pops the most recently idled usable connection, retiring any expired or dead entries it passes.
    ///
    /// Retired entries are moved into @p retired rather than destroyed here, so the ODBC disconnect
    /// they trigger happens after the caller has released @c _mutex instead of blocking every other
    /// thread for the duration of a network teardown.
    ///
    /// @pre @c _mutex is held by the caller.
    /// @param retired Collects the retired entries; must outlive the caller's lock.
    /// @return A usable entry, or an entry with a null mapper when the idle set holds none.
    [[nodiscard]] Entry TakeIdleLocked(std::vector<Entry>& retired)
    {
        auto const now = NowIfTracking();
        while (!_idleDataMappers.empty())
        {
            auto entry = std::move(_idleDataMappers.back());
            _idleDataMappers.pop_back();
            if (IsUsable(entry, now))
                return entry;
            retired.push_back(std::move(entry));
        }
        return {};
    }

    /// @param entry The entry under consideration.
    /// @return true when @p entry was made from the current default connect info.
    [[nodiscard]] static bool IsCurrentGeneration(Entry const& entry) noexcept
    {
        return entry.generation == SqlConnection::DefaultConnectInfoGeneration();
    }

    /// The retirement rules that hold whether a connection is being borrowed or returned. Checking
    /// them on return as well as on borrow releases the connection as soon as it is no longer
    /// wanted, rather than holding it until the next acquire. The idle bound and the liveness check
    /// apply to borrowing only (see @ref IsUsable): a returned entry has been idle for zero time.
    ///
    /// @param entry The entry under consideration.
    /// @param now The current time, as returned by @ref NowIfTracking.
    /// @return true when the connection has outlived @ref PoolConfig::maxLifetimeMs, was made from
    ///         a default connect info the application has since replaced, or could not be reset
    ///         on return (see @ref ResetForReuse).
    [[nodiscard]] static bool MustRetire(Entry const& entry, [[maybe_unused]] Clock::time_point now) noexcept
    {
        if (entry.unusable || !IsCurrentGeneration(entry))
            return true;
        if constexpr (Config.maxLifetimeMs > 0)
            return now - entry.createdAt >= Config.MaxLifetime();
        else
            return false;
    }

    /// always return the data mapper to the pool for this strategy
    void Return(Entry entry) noexcept
        requires(Config.growthStrategy == GrowthStrategy::UnboundedGrow)
    {
        ResetForReuse(entry);
        auto const now = NowIfTracking();
        if (MustRetire(entry, now))
        {
            // Retired rather than idled: destroyed here, so it counts as a discarded release. The
            // idle set is untouched, so the occupancy gauge needs no update (and _mutex is not held).
            LIGHTWEIGHT_STATS_POOL_RELEASE(true);
            return; // retired here, outside the lock
        }
        entry.idleSince = now;
        SqlLogger::GetLogger().OnConnectionIdle(entry.mapper->Connection());
        std::scoped_lock lock(_mutex);
        _idleDataMappers.push_back(std::move(entry));
        LIGHTWEIGHT_STATS_POOL_RELEASE(false);
        LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
    }

    /// for bounded wait strategy, return the data mapper to the pool: hand it to the next FIFO waiter
    /// (sync or async) or idle it.
    void Return(Entry entry) noexcept
        requires(Config.growthStrategy == GrowthStrategy::BoundedWait)
    {
        ResetForReuse(entry);
        Entry retired; // declared before the lock so its disconnect runs after the lock is released
        std::shared_ptr<WaiterNode> toResume;
        {
            std::scoped_lock const lock(_mutex);
            toResume = ReturnLocked(std::move(entry), retired);
        }
        // Resume outside the lock to avoid re-entrancy (the resumed coroutine may call back into the pool).
        if (toResume)
            toResume->resume->Resume(toResume->handle);
    }

    /// Takes what @ref ReturnLocked or @ref ReleaseSlotLocked handed a fulfilled sync waiter: a
    /// connection, or a bare slot to connect for (outside @c _mutex, see @ref ConnectForReservedSlot).
    ///
    /// @param node The fulfilled waiter node.
    /// @param lock The caller's lock on @c _mutex; released before a connect.
    /// @param acquireStartedAt When the caller began to acquire, for the statistics.
    /// @return The pooled data mapper.
    PooledDataMapper TakeHandedOff(WaiterNode& node,
                                   std::unique_lock<std::mutex>& lock,
                                   [[maybe_unused]] std::chrono::steady_clock::time_point acquireStartedAt)
        requires(Config.growthStrategy == GrowthStrategy::BoundedWait)
    {
        LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
        // Only this path actually blocked, so only this path contributes a wait-latency sample. The wait
        // ends here; a connect made below is not part of it.
        [[maybe_unused]] auto const waited =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - acquireStartedAt);
        auto entry = std::move(node.entry);
        lock.unlock();
        [[maybe_unused]] auto const reused = entry.mapper != nullptr;
        if (!entry.mapper)
            entry = ConnectForReservedSlot();
        // Counted only now that there is a connection to hand out: a failed connect is no acquisition.
        LIGHTWEIGHT_STATS_POOL_ACQUIRE(waited, reused, true);
        return PooledDataMapper(*this, std::move(entry));
    }

    /// What @ref AcquireReadyLocked found for a caller that has not waited.
    struct ReadyResult
    {
        Entry entry {};            ///< A usable idle connection; its mapper is null when there is none.
        bool slotReserved = false; ///< A slot was reserved: connect for it with @ref ConnectForReservedSlot.
    };

    /// Produces what a caller can have without waiting: a usable idle data mapper, otherwise a slot to
    /// connect for while the pool is below capacity. Connecting itself is left to the caller, after it
    /// has released @c _mutex, so that a slow server holds up nobody else.
    ///
    /// @pre @c _mutex is held by the caller.
    /// @param retired Collects entries retired while scanning the idle set; must outlive the lock.
    /// @return The idle connection or the reserved slot; neither when the pool is at capacity and the
    ///         caller must park.
    [[nodiscard]] ReadyResult AcquireReadyLocked(std::vector<Entry>& retired)
        requires(Config.growthStrategy == GrowthStrategy::BoundedWait)
    {
        if (auto entry = TakeIdleLocked(retired); entry.mapper)
        {
            ++_checkedOut;
            SqlLogger::GetLogger().OnConnectionReuse(entry.mapper->Connection());
            // Only ever reached before a caller parks, so the wait is zero by construction; the
            // parking paths record their own sample once they are handed a connection.
            LIGHTWEIGHT_STATS_POOL_ACQUIRE(std::chrono::microseconds { 0 }, true, false);
            LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
            return { .entry = std::move(entry) };
        }
        if (_checkedOut < Config.maxSize)
        {
            // Below capacity: reserve the slot. ConnectForReservedSlot() gives it back if connecting fails.
            ++_checkedOut;
            LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
            return { .slotReserved = true };
        }
        // At capacity: the caller parks and records its own acquire sample.
        return {};
    }

    /// Turns the result of @ref AcquireReadyLocked into a data mapper, connecting outside the lock.
    ///
    /// @param ready What was found; holds a connection or a reserved slot.
    /// @param lock The caller's lock on @c _mutex; released here.
    /// @return The pooled data mapper.
    PooledDataMapper TakeReady(ReadyResult ready, std::unique_lock<std::mutex>& lock)
        requires(Config.growthStrategy == GrowthStrategy::BoundedWait)
    {
        lock.unlock();
        if (ready.slotReserved)
        {
            ready.entry = ConnectForReservedSlot();
            LIGHTWEIGHT_STATS_POOL_ACQUIRE(std::chrono::microseconds { 0 }, false, false);
        }
        return PooledDataMapper(*this, std::move(ready.entry));
    }

    /// Hands @p entry to the next FIFO waiter (transferring the checked-out count) or idles it. Serving
    /// @c _waiters in arrival order keeps sync @ref Acquire and async @ref AcquireAsync waiters fair.
    ///
    /// @pre @c _mutex is held by the caller.
    /// @param entry The entry to return; its mapper's async backend must already be disabled.
    /// @param retired Receives the entry when it is retired for having outlived
    ///                @ref PoolConfig::maxLifetimeMs; must outlive the caller's lock.
    /// @return The async waiter node handed the mapper, to be resumed by the caller after releasing
    ///         @c _mutex; @c nullptr if a sync waiter was woken in place, or the entry was idled or
    ///         retired.
    std::shared_ptr<WaiterNode> ReturnLocked(Entry entry, Entry& retired) noexcept
        requires(Config.growthStrategy == GrowthStrategy::BoundedWait)
    {
        if (entry.unusable || !IsCurrentGeneration(entry))
        {
            // Made from a default connect info the application has replaced since, or left in a
            // transaction that could not be rolled back: it must reach neither the idle set nor a
            // waiter, who would silently talk to the old database or run inside that transaction. The
            // slot it held is passed on bare instead, and the waiter connects for itself.
            retired = std::move(entry); // destroyed by the caller, after _mutex is released
            LIGHTWEIGHT_STATS_POOL_RELEASE(true);
            return ReleaseSlotLocked();
        }
        if (auto node = NextParkedWaiterLocked())
        {
            // A direct hand-off deliberately skips the health bounds and the liveness check. A waiter
            // is blocked on a predicate only a hand-off satisfies, so retiring the connection here
            // would strand it, and manufacturing a replacement means a DataMapper construction that
            // may throw inside this noexcept path. The connection was in active use moments ago, and
            // it is still checked the next time it comes out of the idle set.
            //
            // Handed directly to a waiter, never idled: a reuse, not an idle transition.
            SqlLogger::GetLogger().OnConnectionReuse(entry.mapper->Connection());
            // The hand-off is both a release by the returner and a (reusing) acquire by the waiter.
            LIGHTWEIGHT_STATS_POOL_RELEASE(false);
            LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
            return FulfilLocked(std::move(node), std::move(entry));
        }
        // No waiter: the connection goes idle, so the lifetime bound applies. Releasing the slot
        // matters either way — a retired connection frees capacity just as an idled one does.
        --_checkedOut;
        auto const now = NowIfTracking();
        if (MustRetire(entry, now))
        {
            retired = std::move(entry); // destroyed by the caller, after _mutex is released
            // Retired rather than idled: the connection is destroyed, so it counts as a discard.
            // Without this an idle count reconstructed from these events alone would drift.
            LIGHTWEIGHT_STATS_POOL_RELEASE(true);
            LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
            return nullptr;
        }
        entry.idleSince = now;
        SqlLogger::GetLogger().OnConnectionIdle(entry.mapper->Connection());
        _idleDataMappers.push_back(std::move(entry));
        LIGHTWEIGHT_STATS_POOL_RELEASE(false);
        LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
        return nullptr;
    }

    /// Releases a checked-out slot that no connection comes back with: hands it to the next FIFO
    /// waiter as an entry with a null mapper (the waiter then connects for itself, see
    /// @ref ConnectForReservedSlot), or frees it when nobody waits.
    ///
    /// @pre @c _mutex is held by the caller.
    /// @return The async waiter node handed the slot, to be resumed by the caller after releasing
    ///         @c _mutex; @c nullptr if a sync waiter was woken in place, or the slot was freed.
    std::shared_ptr<WaiterNode> ReleaseSlotLocked() noexcept
        requires(Config.growthStrategy == GrowthStrategy::BoundedWait)
    {
        if (auto node = NextParkedWaiterLocked())
            return FulfilLocked(std::move(node), Entry {}); // the slot alone: _checkedOut stays (transferred)
        --_checkedOut;
        LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
        return nullptr;
    }

    /// Takes the longest-waiting parked acquirer off @c _waiters.
    ///
    /// @pre @c _mutex is held by the caller.
    /// @return The waiter, or @c nullptr when none is parked.
    [[nodiscard]] std::shared_ptr<WaiterNode> NextParkedWaiterLocked() noexcept
    {
        while (!_waiters.empty())
        {
            auto node = std::move(_waiters.front());
            _waiters.pop_front();
            // _waiters only ever holds parked nodes (an async awaitable de-registers itself on
            // abandonment, and so does a timed-out Acquire(timeout)), but guard defensively.
            if (node->state == WaiterNode::State::Parked)
                return node;
        }
        return nullptr;
    }

    /// Hands @p entry - a connection, or a bare slot - to @p node, transferring the checked-out slot.
    ///
    /// @pre @c _mutex is held by the caller.
    /// @param node The parked waiter to serve.
    /// @param entry What it receives.
    /// @return @p node when it is an async waiter, to be resumed by the caller after releasing
    ///         @c _mutex; @c nullptr for a sync waiter, which is woken here.
    [[nodiscard]] static std::shared_ptr<WaiterNode> FulfilLocked(std::shared_ptr<WaiterNode> node, Entry entry) noexcept
    {
        node->state = WaiterNode::State::Fulfilled;
        node->entry = std::move(entry);
        if (node->kind == WaiterNode::Kind::Async)
            return node;       // resumed by the caller outside the lock
        node->cv.notify_one(); // wake the blocked Acquire(); it consumes node->entry
        return nullptr;
    }

    /// Connects for a slot this acquirer holds without a connection: reserved by
    /// @ref AcquireReadyLocked, or handed over by @ref ReleaseSlotLocked. The slot is already counted in @c _checkedOut; if
    /// the connect fails, it is released again (to the next waiter, or freed) so the pool's capacity does not shrink.
    ///
    /// @pre @c _mutex is not held by the caller.
    /// @return The fresh entry; its mapper is never null.
    /// @throws Whatever @ref MakeEntry throws, after releasing the slot.
    [[nodiscard]] Entry ConnectForReservedSlot()
        requires(Config.growthStrategy == GrowthStrategy::BoundedWait)
    {
        try
        {
            return MakeEntry();
        }
        catch (...)
        {
            std::shared_ptr<WaiterNode> toResume;
            {
                std::scoped_lock const lock(_mutex);
                toResume = ReleaseSlotLocked();
            }
            if (toResume)
                toResume->resume->Resume(toResume->handle);
            throw;
        }
    }

    /// for bounded overflow strategy, only return to pool if we have capacity, otherwise just destroy the data mapper
    void Return(Entry entry) noexcept
        requires(Config.growthStrategy == GrowthStrategy::BoundedOverflow)
    {
        ResetForReuse(entry);
        auto const now = NowIfTracking();
        if (MustRetire(entry, now))
        {
            // Retired rather than idled: destroyed here, so it counts as a discarded release. The
            // idle set is untouched, so the occupancy gauge needs no update (and _mutex is not held).
            LIGHTWEIGHT_STATS_POOL_RELEASE(true);
            return; // retired here, outside the lock
        }
        entry.idleSince = now;
        std::scoped_lock lock(_mutex);
        if (_idleDataMappers.size() < Config.maxSize)
        {
            SqlLogger::GetLogger().OnConnectionIdle(entry.mapper->Connection());
            _idleDataMappers.push_back(std::move(entry));
            LIGHTWEIGHT_STATS_POOL_RELEASE(false);
        }
        else
        {
            // Over capacity: the mapper is destroyed here rather than idled. Without this counter an
            // idle-count reconstructed from idle/reuse events alone would silently drift.
            LIGHTWEIGHT_STATS_POOL_RELEASE(true);
        }
        LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
    }

  public:
    /// Default constructor that pre-creates the initial number of data mappers and stores them in the pool
    /// No other constructors are provided, as the pool is configured at compile time via the template parameter
    explicit Pool()
    {
        _idleDataMappers.reserve(Config.initialSize);
        for ([[maybe_unused]] auto const _: std::views::iota(0U, Config.initialSize))
            _idleDataMappers.push_back(MakeEntry());
    }

    /// Destructor. The pool manages the lifecycle of the idle data mappers; be aware that any
    /// acquired data mappers not returned to the pool are destroyed when the pool is destroyed,
    /// which may leak resources if not handled properly.
    ~Pool() noexcept
    {
        // Records read through this pool may outlive it; their relation loads fall back from now on.
        _relationLoadSource->Detach();
        // A parked AcquireAsync coroutine (or a thread blocked in Acquire) holds a reference back to this
        // pool, so destroying the pool out from under it is undefined: drive every AcquireAsync task to
        // completion and let every blocked Acquire() return first. The assert catches this in debug; the
        // warning surfaces it in release (where the later access would be a use-after-free).
        if (!_waiters.empty())
            SqlLogger::GetLogger().OnWarning(
                "Pool destroyed while acquirers are still waiting on it (coroutines parked in AcquireAsync "
                "and/or threads blocked in Acquire); the pool must outlive every acquirer (drive each "
                "AcquireAsync task to completion or destroy it first, and never destroy the pool while a "
                "thread is blocked in Acquire). This is undefined behavior.");
        assert(_waiters.empty() && "Pool destroyed while acquirers are still waiting on it");
    }

    Pool(Pool const&) = delete;
    Pool& operator=(Pool const&) = delete;
    Pool(Pool&&) = delete;
    Pool& operator=(Pool&&) = delete;

    /// Function to acquire a data mapper from the pool, the behavior of this function depends on the growth strategy
    /// this is a specific implementation for the BoundedWait strategy, which blocks until a data mapper is available if the
    /// pool is at maximum capacity
    ///
    /// Prefer the @ref Acquire(std::chrono::milliseconds) overload in production code: this one waits
    /// indefinitely, so an exhausted pool parks the calling thread with no diagnostic.
    PooledDataMapper Acquire()
        requires(Config.growthStrategy == GrowthStrategy::BoundedWait)
    {
        std::vector<Entry> retired; // declared before the lock: disconnects run after it is released
        auto const acquireStartedAt = std::chrono::steady_clock::now();
        std::unique_lock lock(_mutex);
        if (auto ready = AcquireReadyLocked(retired); ready.entry.mapper || ready.slotReserved)
            return TakeReady(std::move(ready), lock);

        // Pool exhausted: park as a FIFO waiter (fair with AcquireAsync waiters) and block until a
        // mapper is handed to this node. The hand-off transfers a checked-out slot, so no ++_checkedOut.
        auto node = std::make_shared<WaiterNode>(WaiterNode::Kind::Sync);
        _waiters.push_back(node);
        node->cv.wait(lock, [&node] { return node->state == WaiterNode::State::Fulfilled; });
        return TakeHandedOff(*node, lock, acquireStartedAt);
    }

    /// Acquires a data mapper, giving up if none becomes available within @p timeout.
    ///
    /// Bounds how long an exhausted BoundedWait pool may park the calling thread, so a stuck or
    /// overloaded pool surfaces as an error the caller can act on rather than as an indefinite hang.
    ///
    /// @param timeout How long to wait for a data mapper to be returned; `milliseconds::max()` waits without
    ///                a limit. A non-positive value makes
    ///                this a pure try-acquire. The time a new connection takes to stand up, when the
    ///                pool is below capacity, comes on top and is bounded by the connection's login timeout.
    /// @return The acquired data mapper, or @ref PoolError::Timeout if @p timeout elapsed first.
    [[nodiscard]] std::expected<PooledDataMapper, PoolError> Acquire(std::chrono::milliseconds timeout)
        requires(Config.growthStrategy == GrowthStrategy::BoundedWait)
    {
        std::vector<Entry> retired; // declared before the lock: disconnects run after it is released
        auto const acquireStartedAt = std::chrono::steady_clock::now();
        std::unique_lock lock(_mutex);
        if (auto ready = AcquireReadyLocked(retired); ready.entry.mapper || ready.slotReserved)
            return TakeReady(std::move(ready), lock);

        auto node = std::make_shared<WaiterNode>(WaiterNode::Kind::Sync);
        _waiters.push_back(node);
        // The deadline is the current time plus the timeout, which must not leave the range of the clock.
        auto const longestWait = std::chrono::floor<std::chrono::milliseconds>(
            (std::chrono::steady_clock::time_point::max) () - std::chrono::steady_clock::now());
        auto const wait = (std::min) (timeout, longestWait / 2);
        if (!node->cv.wait_for(lock, wait, [&node] { return node->state == WaiterNode::State::Fulfilled; }))
        {
            // wait_for evaluates the predicate under the lock and reports its final value, so a false
            // result proves this node is still Parked and no hand-off can be in flight. De-registering
            // it here is therefore race-free: a later Return will never see it.
            node->state = WaiterNode::State::Abandoned;
            std::erase(_waiters, node);
            // A timed-out acquire yields no connection, so it contributes no acquire sample.
            return std::unexpected { PoolError::Timeout };
        }
        return TakeHandedOff(*node, lock, acquireStartedAt);
    }

    /// Function to acquire a data mapper from the pool, the behavior of this function depends on the growth strategy
    /// this is a specific implementation for the strategies that do not block, which always creates a new data mapper if
    /// the pool is empty, regardless of the maximum capacity
    PooledDataMapper Acquire()
        requires(Config.growthStrategy != GrowthStrategy::BoundedWait)
    {
        std::vector<Entry> retired; // declared before the lock: disconnects run after it is released
        std::unique_lock lock(_mutex);
        auto entry = TakeIdleLocked(retired);
        if (!entry.mapper)
        {
            // no usable idle data mapper: create a new one and return it. Connecting may take long, so it
            // happens outside the lock, and it is counted only once it has succeeded.
            LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
            lock.unlock();
            auto fresh = MakeEntry();
            LIGHTWEIGHT_STATS_POOL_ACQUIRE(std::chrono::microseconds { 0 }, false, false);
            return PooledDataMapper(*this, std::move(fresh));
        }
        SqlLogger::GetLogger().OnConnectionReuse(entry.mapper->Connection());
        LIGHTWEIGHT_STATS_POOL_ACQUIRE(std::chrono::microseconds { 0 }, true, false);
        LIGHTWEIGHT_STATS_POOL_OCCUPANCY(_idleDataMappers.size(), _checkedOut);
        return PooledDataMapper(*this, std::move(entry));
    }

    /// Acquires a data mapper, for the strategies that never wait.
    ///
    /// Provided so call sites can be written without knowing the strategy. These strategies create a
    /// fresh data mapper whenever no idle one is available, so the timeout can never elapse and the
    /// result always holds a value.
    ///
    /// @param timeout Ignored; see above.
    /// @return The acquired data mapper.
    [[nodiscard]] std::expected<PooledDataMapper, PoolError> Acquire([[maybe_unused]] std::chrono::milliseconds timeout)
        requires(Config.growthStrategy != GrowthStrategy::BoundedWait)
    {
        return Acquire();
    }

    /// Asynchronously acquires a DataMapper from the pool without blocking the calling thread.
    ///
    /// If the pool is exhausted (BoundedWait at capacity), the awaiting coroutine is suspended and
    /// resumed — via @p resume — when a mapper is returned, rather than parking a thread. The acquired
    /// mapper's connection is wired for async via SqlConnection::EnableAsync(@p dbWorkers, @p resume),
    /// so the caller can immediately co_await its async methods.
    ///
    /// @param dbWorkers The worker pool used to run the acquired mapper's blocking database calls.
    /// @param resume The scheduler used to resume coroutines (typically the app run loop).
    /// @return A Task yielding a pooled DataMapper.
    [[nodiscard]] Async::Task<PooledDataMapper> AcquireAsync(Async::IExecutor& dbWorkers, Async::IResumeScheduler& resume)
    {
        // Forward to a coroutine taking pointers (coroutines must not take reference parameters).
        return AcquireAsyncImpl(&dbWorkers, &resume);
    }

    /// Configures the executors that the no-argument @ref AcquireAsync() overload wires acquired
    /// mappers for, so async consumers of this pool no longer repeat the executors at every call.
    ///
    /// This is opt-in and scoped to the pool: only pools configured this way hand out async-enabled
    /// mappers via the no-arg overload; synchronous @ref Acquire and connections outside the pool are
    /// unaffected. Unlike a process-global default, the executors' lifetime is tied to this pool,
    /// which already must outlive every acquirer.
    ///
    /// @warning @p dbWorkers and @p resume must outlive this pool's async use (the same contract the
    ///          explicit-argument @ref AcquireAsync overload already implies). Only references are
    ///          retained. Intended to be called once during setup, before any concurrent
    ///          @ref AcquireAsync(); it is not synchronized against in-flight acquirers.
    /// @param dbWorkers The worker pool used to run acquired mappers' blocking database calls.
    /// @param resume The scheduler used to resume coroutines (typically the app run loop).
    void SetAsyncExecutors(Async::IExecutor& dbWorkers, Async::IResumeScheduler& resume) noexcept
    {
        _asyncDbWorkers = &dbWorkers;
        _asyncResume = &resume;
    }

    /// Asynchronously acquires a DataMapper using the executors previously set via
    /// @ref SetAsyncExecutors, without blocking the calling thread.
    ///
    /// Equivalent to the explicit-argument @ref AcquireAsync overload with the pool's stored
    /// executors; pass the executors to that overload to override them for a single call.
    ///
    /// @return A Task yielding a pooled DataMapper.
    /// @throws std::logic_error if @ref SetAsyncExecutors has not been called on this pool.
    [[nodiscard]] Async::Task<PooledDataMapper> AcquireAsync()
    {
        if (!_asyncDbWorkers || !_asyncResume)
            throw std::logic_error {
                "Pool::AcquireAsync(): no async executors configured; call Pool::SetAsyncExecutors(...) first "
                "or use the explicit AcquireAsync(dbWorkers, resume) overload."
            };
        return AcquireAsyncImpl(_asyncDbWorkers, _asyncResume);
    }

    /// Overrides the clock the idle-time and lifetime bounds are measured against, so eviction can be
    /// driven deterministically (from a test, or from a simulated clock) instead of by sleeping.
    ///
    /// @warning Like @ref SetAsyncExecutors, this is setup, not a runtime knob: it is not
    ///          synchronized against in-flight acquirers, so call it before any concurrent use of the
    ///          pool. Advancing whatever time @p clock reports is the caller's business afterwards.
    /// @param clock Source of the current time; pass @c {} to restore the real clock.
    void SetClock(std::function<Clock::time_point()> clock) noexcept
    {
        _clock = std::move(clock);
    }

    /// The source through which records read from this pool's mappers load their relations.
    ///
    /// Each lazy relation load borrows a mapper from this pool for its own duration, so it counts
    /// against the pool's capacity, is health-checked like any other checkout, and uses the pool's
    /// per-connection settings. A load never waits for a connection, though: when a
    /// @ref GrowthStrategy::BoundedWait pool is at capacity - typically because the caller still holds
    /// the mapper the record was read through - the load runs on a one-off connection instead.
    ///
    /// @return The source; never null. Outlives the pool as long as records hold it, falling back
    ///         to a fresh connection from the default connect info once the pool is destroyed.
    [[nodiscard]] std::shared_ptr<detail::RelationLoadSource> LoadSourceForRelations() const noexcept
    {
        return _relationLoadSource;
    }

#if defined(BUILD_TESTS)
    [[nodiscard]] size_t IdleCount() noexcept
    {
        std::scoped_lock lock(_mutex);
        return _idleDataMappers.size();
    }

    /// @return the number of parked acquirers (blocked Acquire() threads + suspended AcquireAsync
    ///         coroutines); lets tests observe parking/fairness deterministically.
    [[nodiscard]] size_t WaiterCount() noexcept
    {
        std::scoped_lock lock(_mutex);
        return _waiters.size();
    }
#endif

  private:
    /// Lends this pool's mappers to relation auto-loaders, one load at a time.
    ///
    /// @ref MakeEntry attaches it - pinned to the entry's connect info - to every mapper this pool
    /// creates; the loaders that mapper then installs on the records it reads call @c Borrow(). See
    /// @c detail::RelationLoadSource for the full call path.
    class PoolRelationLoadSource final:
        public detail::RelationLoadSource,
        public std::enable_shared_from_this<PoolRelationLoadSource>
    {
      public:
        explicit PoolRelationLoadSource(Pool& pool) noexcept:
            _pool { &pool }
        {
        }

        [[nodiscard]] RelationResult<std::shared_ptr<DataMapper>> Borrow() override
        {
            try
            {
                return Lend();
            }
            catch (std::exception const& error)
            {
                // Connecting failed (no idle connection to reuse): reported, not thrown.
                SqlLogger::GetLogger().OnWarning(std::format("Connecting for a relation load failed: {}", error.what()));
                return std::unexpected { RelationError::QueryFailed };
            }
        }

        /// Called by the pool's destructor; later loads connect on their own.
        void Detach() noexcept
        {
            auto const lock = std::unique_lock { _mutex };
            _pool = nullptr;
        }

      private:
        /// @return A mapper for one load; throws whatever connecting throws.
        [[nodiscard]] std::shared_ptr<DataMapper> Lend()
        {
            // Shared: concurrent loads borrow in parallel; only Detach() excludes them, so the pool
            // cannot be destroyed while one of them is still inside Acquire().
            auto const lock = std::shared_lock { _mutex };
            if (!_pool)
                return OwnConnection();
            if constexpr (Config.growthStrategy == GrowthStrategy::BoundedWait)
            {
                // Never wait: the caller commonly still holds the pooled mapper the record came from,
                // and a load nested in Each() holds one more, so waiting on a small pool for a slot the
                // caller itself occupies would deadlock. At capacity, a one-off connection serves this
                // load and is closed afterwards.
                if (auto pooled = _pool->Acquire(std::chrono::milliseconds { 0 }); pooled)
                    return Share(std::move(*pooled));
                return OwnConnection();
            }
            else
                return Share(_pool->Acquire());
        }

        /// @return @p pooled as a shared mapper that goes back to the pool with its last copy.
        [[nodiscard]] static std::shared_ptr<DataMapper> Share(PooledDataMapper pooled)
        {
            auto holder = std::make_shared<PooledDataMapper>(std::move(pooled));
            return { holder, &holder->Get() };
        }

        /// @return A connection of its own, for a load the pool cannot serve without waiting (or once
        ///         the pool is gone). Records read through it still load their relations from here.
        [[nodiscard]] std::shared_ptr<DataMapper> OwnConnection()
        {
            auto const generation = SqlConnection::DefaultConnectInfoGeneration();
            auto mapper = std::make_shared<DataMapper>();
            detail::AdoptRelationLoadSource(*mapper, RelationLoadSourceOf(*mapper, this->shared_from_this(), generation));
            return mapper;
        }

        std::shared_mutex _mutex;
        Pool* _pool;
    };

    /// A parked acquirer awaiting a DataMapper — a suspended @ref AcquireAsync coroutine (@c Kind::Async)
    /// or a blocked synchronous @ref Acquire thread (@c Kind::Sync). Both share one FIFO queue
    /// (@c _waiters), served in arrival order so neither kind starves the other.
    ///
    /// Heap-allocated and shared with the pool. Holding the handed-off mapper and @c state in this node
    /// (not via a pointer into a coroutine frame) lets @ref Return and the awaitable's destructor
    /// coordinate purely through node state under @c _mutex, never touching a possibly-destroyed frame.
    struct WaiterNode
    {
        /// Whether this waiter is a suspended coroutine or a blocked synchronous Acquire() thread.
        enum class Kind : std::uint8_t
        {
            Sync,  ///< A blocked @ref Acquire thread; woken via @c cv.
            Async, ///< A suspended @ref AcquireAsync coroutine; resumed via @c resume / @c handle.
        };

        /// Liveness of the waiter, transitioned only under @c Pool::_mutex.
        enum class State : std::uint8_t
        {
            Parked,    ///< Registered in @c _waiters, awaiting a mapper.
            Fulfilled, ///< Return handed it a mapper (in @c mapper) and woke/scheduled it.
            Abandoned, ///< The awaiting async task was destroyed (or its entry consumed); inert.
        };

        Kind kind;
        State state = State::Parked;
        Entry entry {}; ///< Filled by Return on hand-off; lives outside any frame.

        // Async waiter only:
        std::coroutine_handle<> handle {};
        Async::IResumeScheduler* resume = nullptr;

        // Sync waiter only: the blocked Acquire() waits on this CV (under Pool::_mutex). One waiter per
        // CV, so Return's notify_one wakes exactly the served thread.
        std::condition_variable cv {};

        explicit WaiterNode(Kind nodeKind) noexcept:
            kind { nodeKind }
        {
        }
    };

    /// What an @ref AsyncAcquireAwaitable yields.
    struct AsyncAcquisition
    {
        Entry entry {};                      ///< The connection; its mapper is null for a bare slot.
        std::chrono::microseconds waited {}; ///< How long the coroutine was parked.
        bool parked = false;                 ///< Whether the coroutine was parked at all.
    };

    /// Awaitable that acquires a DataMapper, suspending only when the pool is at capacity.
    ///
    /// Non-copyable/non-movable: constructed in place in the co_await expression. On suspension it
    /// registers a shared @ref WaiterNode (@c Kind::Async) in pool._waiters; the node carries the
    /// handed-off mapper and liveness state so Return() and this destructor coordinate safely.
    struct AsyncAcquireAwaitable
    {
        Pool& pool;
        Async::IResumeScheduler& resume;
        Entry acquired {};                   ///< Idle entry obtained without suspending, if any.
        std::shared_ptr<WaiterNode> node {}; ///< Set only while parked; shared with the pool.
        std::vector<Entry> retired {};       ///< Entries retired while scanning the idle set.
        /// When this acquisition parked, used to attribute its wait latency. Only read when @c node
        /// is set, so it needs no value on the non-parking paths.
        std::chrono::steady_clock::time_point parkedAt {};

        AsyncAcquireAwaitable(Pool& poolRef, Async::IResumeScheduler& resumeRef) noexcept:
            pool { poolRef },
            resume { resumeRef }
        {
        }

        AsyncAcquireAwaitable(AsyncAcquireAwaitable const&) = delete;
        AsyncAcquireAwaitable& operator=(AsyncAcquireAwaitable const&) = delete;
        AsyncAcquireAwaitable(AsyncAcquireAwaitable&&) = delete;
        AsyncAcquireAwaitable& operator=(AsyncAcquireAwaitable&&) = delete;

        /// Cleans up if the awaiting coroutine is destroyed before it consumes its mapper.
        ///
        /// Under pool._mutex: if still parked, de-registers the node so a later Return() never hands
        /// off to a dead frame. If Return() already handed off a mapper (Fulfilled) that await_resume
        /// never consumed, reclaims it into the pool so the BoundedWait checked-out count is not
        /// leaked (possibly handing it straight to the next waiter, resumed after the lock is released).
        ///
        /// @warning A task that has already been handed a mapper must still be driven to completion:
        /// the resumption Return() scheduled cannot be cancelled, so a coroutine frame with a pending
        /// resumption must not be freed (do not destroy such a task concurrently with, or right after,
        /// the hand-off). Likewise the pool must outlive every task acquired from it.
        ~AsyncAcquireAwaitable()
        {
            if (!node)
                return;
            Entry reclaimed; // declared before the lock so its disconnect runs after the lock is released
            std::shared_ptr<WaiterNode> toResume;
            {
                std::scoped_lock const lock(pool._mutex);
                switch (node->state)
                {
                    case WaiterNode::State::Parked:
                        // Never fulfilled: remove ourselves so Return() won't hand off to a dead frame.
                        // Parking never incremented _checkedOut, so there is nothing to release.
                        node->state = WaiterNode::State::Abandoned;
                        std::erase(pool._waiters, node);
                        break;
                    case WaiterNode::State::Fulfilled:
                        // Handed a mapper but the task is dropped before consuming it: reclaim it,
                        // releasing this acquisition's checked-out count so the pool does not leak.
                        node->state = WaiterNode::State::Abandoned;
                        if constexpr (Config.growthStrategy == GrowthStrategy::BoundedWait)
                        {
                            if (node->entry.mapper)
                                toResume = pool.ReturnLocked(std::move(node->entry), reclaimed);
                            else
                                toResume = pool.ReleaseSlotLocked(); // handed a bare slot
                        }
                        break;
                    case WaiterNode::State::Abandoned:
                        break;
                }
            }
            if (toResume)
                toResume->resume->Resume(toResume->handle);
        }

        [[nodiscard]] bool await_ready() const noexcept
        {
            return false;
        }

        bool await_suspend(std::coroutine_handle<> handle)
        {
            std::scoped_lock const lock(pool._mutex);
            // Retired entries land in `retired`, a member of this awaitable, so the disconnects they
            // trigger happen when the awaitable dies rather than under pool._mutex.
            acquired = pool.TakeIdleLocked(retired);
            if (acquired.mapper)
            {
                if constexpr (Config.growthStrategy == GrowthStrategy::BoundedWait)
                    ++pool._checkedOut;
                SqlLogger::GetLogger().OnConnectionReuse(acquired.mapper->Connection());
                LIGHTWEIGHT_STATS_POOL_OCCUPANCY(pool._idleDataMappers.size(), pool._checkedOut);
                return false; // do not suspend — resume immediately
            }
            // Only BoundedWait bounds the pool and parks coroutines on exhaustion. The non-blocking
            // strategies (BoundedOverflow — the default — and UnboundedGrow) always create a fresh
            // mapper here, matching the synchronous Acquire() overloads, which also never suspend.
            if constexpr (Config.growthStrategy == GrowthStrategy::BoundedWait)
            {
                if (pool._checkedOut >= Config.maxSize)
                {
                    node = std::make_shared<WaiterNode>(WaiterNode::Kind::Async);
                    node->handle = handle;
                    node->resume = &resume;
                    pool._waiters.push_back(node);
                    parkedAt = std::chrono::steady_clock::now();
                    return true; // suspend until a mapper is returned
                }
            }
            // Below capacity: only reserve the slot. AcquireAsyncImpl() connects for it, without the lock.
            if constexpr (Config.growthStrategy == GrowthStrategy::BoundedWait)
                ++pool._checkedOut;
            LIGHTWEIGHT_STATS_POOL_OCCUPANCY(pool._idleDataMappers.size(), pool._checkedOut);
            return false;
        }

        /// @return What was acquired. An entry with a null mapper means that the caller holds a slot (of a
        ///         BoundedWait pool) and has to connect for itself.
        AsyncAcquisition await_resume() noexcept
        {
            if (!node)
                return { .entry = std::move(acquired) };

            // We suspended, and Return() placed the entry in the shared node: take it here (on the
            // resuming thread, with no concurrent access per the destruction contract). Dropping the
            // node tells the destructor that it is consumed. Without that, the destructor would take the
            // emptied entry for an unused bare slot and release the slot a second time.
            auto entry = std::move(node->entry);
            node.reset();
            return { .entry = std::move(entry),
                     .waited =
                         std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - parkedAt),
                     .parked = true };
        }
    };

    Async::Task<PooledDataMapper> AcquireAsyncImpl(Async::IExecutor* dbWorkers, Async::IResumeScheduler* resume)
    {
        auto acquisition = co_await AsyncAcquireAwaitable { *this, *resume };
        auto entry = std::move(acquisition.entry);
        [[maybe_unused]] auto const reused = entry.mapper != nullptr;
        if (!entry.mapper)
        {
            // No idle connection was available, or the one returned for this waiter was stale (see
            // ReturnLocked): connect here, outside the lock.
            if constexpr (Config.growthStrategy == GrowthStrategy::BoundedWait)
                entry = ConnectForReservedSlot();
            else
                entry = MakeEntry();
        }
        // Counted only now that there is a connection to hand out: a failed connect is no acquisition.
        LIGHTWEIGHT_STATS_POOL_ACQUIRE(acquisition.waited, reused, acquisition.parked);
        // Wrap in the RAII PooledDataMapper BEFORE the throwing EnableAsync call: if EnableAsync
        // throws (e.g. bad_alloc), ~PooledDataMapper returns the mapper to the pool, decrementing
        // _checkedOut and avoiding a permanent BoundedWait capacity leak.
        auto pooled = PooledDataMapper(*this, std::move(entry));
        pooled->Connection().EnableAsync(*dbWorkers, *resume);
        co_return std::move(pooled);
    }

    std::mutex _mutex;
    std::vector<Entry> _idleDataMappers;
    size_t _checkedOut {};
    /// Shared with every record read through this pool; see @ref LoadSourceForRelations().
    std::shared_ptr<PoolRelationLoadSource> _relationLoadSource = std::make_shared<PoolRelationLoadSource>(*this);
    /// Injected clock; the real @c Clock::now is used when unset. @see SetClock
    ///
    /// Deliberately not compiled out in non-test builds: this is a data member of a class template
    /// instantiated both inside the library (@ref GlobalDataMapperPool) and in consumer translation
    /// units, so making its presence depend on a translation-unit-local macro would give the same
    /// specialization two different layouts and two different definitions.
    std::function<Clock::time_point()> _clock {};
    /// Executors used by the no-argument @ref AcquireAsync() overload; set via @ref SetAsyncExecutors.
    /// Null until configured. Only references are held; they must outlive the pool's async use.
    Async::IExecutor* _asyncDbWorkers = nullptr;
    Async::IResumeScheduler* _asyncResume = nullptr;
    /// FIFO of parked acquirers (sync @ref Acquire threads and async @ref AcquireAsync coroutines) in
    /// arrival order. Each sync waiter owns its CV inside its @ref WaiterNode, so no shared CV is needed.
    std::deque<std::shared_ptr<WaiterNode>> _waiters;
};

// Default pool configuration, configurable via CMake options:
//   LIGHTWEIGHT_POOL_INITIAL_SIZE       (default: 4)
//   LIGHTWEIGHT_POOL_MAX_SIZE           (default: 16)
//   LIGHTWEIGHT_POOL_GROWTH_STRATEGY    (default: BoundedOverflow)
//     Accepted values: BoundedWait, BoundedOverflow, UnboundedGrow
//   LIGHTWEIGHT_POOL_VALIDATE_ON_BORROW (default: Yes)
//     Accepted values: Yes, No
//   LIGHTWEIGHT_POOL_MAX_IDLE_TIME_MS   (default: 0, meaning no bound)
//   LIGHTWEIGHT_POOL_MAX_LIFETIME_MS    (default: 0, meaning no bound)
//   LIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY (default: 0, i.e. disabled)

#if !defined(LIGHTWEIGHT_POOL_INITIAL_SIZE)
    #define LIGHTWEIGHT_POOL_INITIAL_SIZE 4
#endif

#if !defined(LIGHTWEIGHT_POOL_MAX_SIZE)
    #define LIGHTWEIGHT_POOL_MAX_SIZE 16
#endif

#if !defined(LIGHTWEIGHT_POOL_GROWTH_STRATEGY)
    #define LIGHTWEIGHT_POOL_GROWTH_STRATEGY BoundedOverflow
#endif

#if !defined(LIGHTWEIGHT_POOL_VALIDATE_ON_BORROW)
    #define LIGHTWEIGHT_POOL_VALIDATE_ON_BORROW Yes
#endif

// The lifetime bounds default to 0 (disabled): a default recycle window would silently change the
// behaviour of every existing deployment, and the right value depends on the infrastructure the
// connections traverse. See PoolConfig for how to choose one.
#if !defined(LIGHTWEIGHT_POOL_MAX_IDLE_TIME_MS)
    #define LIGHTWEIGHT_POOL_MAX_IDLE_TIME_MS 0
#endif

#if !defined(LIGHTWEIGHT_POOL_MAX_LIFETIME_MS)
    #define LIGHTWEIGHT_POOL_MAX_LIFETIME_MS 0
#endif

#if !defined(LIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY)
    #define LIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY 0
#endif

inline constexpr PoolConfig DefaultPoolConfig {
    .initialSize = LIGHTWEIGHT_POOL_INITIAL_SIZE,
    .maxSize = LIGHTWEIGHT_POOL_MAX_SIZE,
    .growthStrategy = GrowthStrategy::LIGHTWEIGHT_POOL_GROWTH_STRATEGY,
    .validateOnBorrow = ValidateOnBorrow::LIGHTWEIGHT_POOL_VALIDATE_ON_BORROW,
    .maxIdleTimeMs = LIGHTWEIGHT_POOL_MAX_IDLE_TIME_MS,
    .maxLifetimeMs = LIGHTWEIGHT_POOL_MAX_LIFETIME_MS,
    .preparedStatementCacheCapacity = LIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY,
};

using DataMapperPool = Pool<DefaultPoolConfig>;

/// Returns the process-wide global DataMapper pool.
///
/// The pool is configured at compile time via the LIGHTWEIGHT_POOL_* defines.
/// Because the singleton lives inside the Lightweight library, it is shared
/// correctly across shared-library boundaries.
LIGHTWEIGHT_API DataMapperPool& GlobalDataMapperPool();

} // namespace Lightweight
