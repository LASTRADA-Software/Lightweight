# Connection pooling

`Pool` hands out `DataMapper` instances backed by reusable connections: ODBC connections, or connections of the
native SQLite3 driver, whichever the default connect info names. Its policy is a
`PoolConfig` supplied as a template parameter, so sizing, growth and health behaviour are fixed at
the type level rather than read from runtime configuration.

```cpp
using namespace Lightweight;

constexpr auto MyPoolConfig = PoolConfig {
    .initialSize = 4,
    .maxSize = 16,
    .growthStrategy = GrowthStrategy::BoundedWait,
};

auto pool = Pool<MyPoolConfig> {};

{
    auto mapper = pool.Acquire();          // returned to the pool when `mapper` goes out of scope
    auto users = mapper->Query<User>().All();
}
```

`DataMapperPool` is the pre-configured alias used by `GlobalDataMapperPool()`; its defaults come from
the `LIGHTWEIGHT_POOL_*` CMake options listed at the bottom of this page.

## Growth strategies

| Strategy | When no connection is idle | On return |
|---|---|---|
| `BoundedWait` | Creates one while below `maxSize`, otherwise **blocks** until one is returned | Handed to the longest-waiting acquirer, else idled |
| `BoundedOverflow` | Always creates a fresh one, ignoring `maxSize` | Kept while fewer than `maxSize` are idle, else closed |
| `UnboundedGrow` | Always creates a fresh one | Always kept |

`BoundedWait` is the only strategy that can make a caller wait, and therefore the only one for which
the acquire timeout below can expire.

## Acquire timeout

`Acquire()` on a `BoundedWait` pool waits indefinitely. If every connection is checked out and one is
never returned — a caller holding a mapper across a long operation, a deadlock, a burst that outruns
`maxSize` — the calling thread parks with no diagnostic and no way out.

Pass a timeout to bound that wait:

```cpp
if (auto mapper = pool.Acquire(std::chrono::milliseconds { 250 }))
    // `mapper` is the std::expected; `*mapper` is the PooledDataMapper it holds.
    Handle((*mapper)->Query<User>().All());
else
    // mapper.error() == PoolError::Timeout
    ReportOverload();
```

The result is a `std::expected<PooledDataMapper, PoolError>`, so it composes with the monadic style
used elsewhere in the library. A timed-out acquirer removes itself from the pool's waiter queue, so a
connection returned afterwards goes to the next real waiter rather than being lost.

The overload also exists on `BoundedOverflow` and `UnboundedGrow` pools, where it always succeeds —
those strategies create a connection rather than wait. That lets generic code take a timeout without
knowing which strategy it was instantiated with.

`AcquireAsync` has no timeout overload. It suspends a coroutine rather than occupying a thread, so
the failure this guards against does not arise in the same way.

## Keeping pooled connections healthy

A pooled connection is a long-lived socket, and plenty of things outside the process can invalidate
one while it sits idle: a firewall or NAT dropping the flow, a server restart, a failover, an
administrative disconnect. Three independent controls decide whether a connection is still fit to
hand out.

### Validation on borrow

`validateOnBorrow` (**enabled by default**) checks `SqlConnection::IsAlive()` before a connection
leaves the pool. A connection reported dead is discarded and the caller is transparently served from
the next idle connection or a fresh one, instead of receiving a broken connection and a driver error
on its first statement.

Through ODBC the check reads the driver-local `SQL_ATTR_CONNECTION_DEAD` attribute, so it costs no round trip to
the server. That also bounds what it can detect: several drivers only mark a connection dead once an
operation has already failed, so a connection whose peer vanished silently — a firewall dropping the
flow without sending `FIN` or `RST`, leaving a half-open socket — can still pass. On the native SQLite3 driver a
connection counts as alive while its database handle is open, so a connection that was closed while it was
borrowed is discarded the next time it is borrowed. Set
`validateOnBorrow` to `ValidateOnBorrow::No` if you would rather handle failures at the call site
than pay even that cost.

### `maxIdleTimeMs`

Retires a connection that has sat idle longer than the bound, rather than handing it out.

Set this below any idle timeout on the network path or the server, and the connection is never idle
long enough to be reaped behind the pool's back. That removes the failure mode entirely, which is
strictly stronger than detecting it afterwards — and it covers exactly the half-open case that
validation cannot see.

### `maxLifetimeMs`

Retires a connection older than the bound, measured from when it was created — total age, not time
since last use.

This one is not about brokenness. After a failover or a rolling restart, a pooled connection stays
bound to the old node and reports itself perfectly alive; nothing else in the pool will ever move it.
A lifetime bound is what eventually rebalances the pool. Setting it shorter than any connection-age
ceiling imposed by the database or the infrastructure also means connections are retired while idle,
which costs nothing, rather than being cut mid-query at a moment not of your choosing. Long-lived
sessions also accumulate server-side state — temporary objects, cached plans, per-session memory —
that recycling bounds.

Both bounds are expressed in milliseconds and **disabled by default** (`0`). They are plain integer
counts rather than `std::chrono` durations because `PoolConfig` is a non-type template parameter and
`std::chrono::duration` is not a structural type; `PoolConfig::MaxIdleTime()` and
`PoolConfig::MaxLifetime()` read them back as durations.

```cpp
constexpr auto ResilientPoolConfig = PoolConfig {
    .initialSize = 4,
    .maxSize = 16,
    .growthStrategy = GrowthStrategy::BoundedWait,
    .validateOnBorrow = ValidateOnBorrow::Yes,
    .maxIdleTimeMs = 4 * 60 * 1000,   // stay under a 5-minute firewall idle timeout
    .maxLifetimeMs = 30 * 60 * 1000,  // rebalance across nodes every half hour
};
```

### Retirement is lazy

The pool has no background thread. Retirement happens when the pool is next used: expired connections
are dropped as they are taken from or placed into the idle set. A pool that goes completely idle
therefore keeps its sockets open until the next `Acquire`.

This does not affect correctness — an expired connection is discarded rather than handed out, however
long it has been sitting — but it does mean the pool is not a mechanism for releasing connections
during quiet periods.

One case deliberately bypasses both the bounds and the validation check: on a `BoundedWait` pool with
callers already waiting, a returned connection goes straight to the longest-waiting one. Retiring it
there would strand a waiter that can only be woken by a hand-off, and building a replacement inside
that path would mean a connection attempt that can fail on a code path that must not. Such a
connection was in active use moments earlier, and it is checked normally the next time it comes out
of the idle set.

## Following the default connect info

A pool connects every mapper from the default connect info (`SqlConnection::DefaultConnectInfo()`): an ODBC
connection string, an ODBC data source or, in a build with the native SQLite3 driver, a `SqliteConnectInfo`,
so a pool also works on the native driver. When the application replaces the default at runtime
(`SqlConnection::SetDefaultConnectInfo`, `SetDefaultConnectionString` or `SetDefaultDataSource`), connections made
from the old one are no longer handed out: each carries the `SqlConnection::DefaultConnectInfoGeneration` it was
made under, and a connection of an older generation is retired when it is next borrowed or returned. This happens
lazily, as described above.

The waiting hand-off of a `BoundedWait` pool is the one place that does not check connections, and a
stale one is not handed over there either: the waiter receives the returned connection's slot instead
and connects for itself, with the new default.

Records read before the switch stay with the old database: a relation of theirs that is not loaded yet
reports `RelationError::Outdated`, without a query, rather than loading from the new default (see
[Where an on-demand load runs](usage.md)).

## What a borrower may change

A mapper that goes back to the pool gets these settings back as they were when its connection was opened, so that the
next caller does not inherit a change: the string-truncation mode, the default prefetch depth, the capacity of the
prepared-statement cache, and the timestamp clock.

## Returning a connection inside a transaction

A mapper that goes back to the pool has any transaction still open on its connection rolled back, so the next
caller starts outside one. What counts as open depends on the driver. Through ODBC the pool sees a
`SqlTransaction` and autocommit switched off by hand; a transaction opened by executing a raw `BEGIN` statement is
invisible to ODBC and stays open on the pooled connection, so end it yourself or use `SqlTransaction`. The native
SQLite3 driver asks the database whether a transaction is open, so it also rolls back one opened by a raw `BEGIN`.
(`SqlConnection::RollbackOpenTransaction()` is what the pool calls.)

## Relation loads

Records read through a pooled mapper load their on-demand relations through the same pool: each load
borrows a mapper for the duration of one query and returns it straight away (see
[Where an on-demand load runs](usage.md)). Such a load never waits: at capacity, a `BoundedWait` pool
serves it with a one-off connection that is closed afterwards, because the caller commonly still holds
the mapper the record came from and waiting for it would never end.

A pool you create yourself must therefore outlive not only every mapper acquired from it, but also every
on-demand load still running on a record read through it: such a load holds one of the pool's mappers
until its query finishes. (`GlobalDataMapperPool()` lives until program exit, so this only concerns
pools of your own.)

Where a load of a record read through a plain `DataMapper` goes is decided by comparing connect infos, not
connection strings:

- A mapper whose connect info equals the default one loads through `GlobalDataMapperPool()`.
- A mapper connected from any other connect info reconnects from that one. This includes a mapper connected from an
  ODBC data source other than the default's: it used to be treated as being on the default, because both have an
  empty connection string, and now loads from its own data source.
- A private in-memory SQLite database (`SqliteConnectInfo` with `":memory:"`, an empty name, or a `file:` URI opened
  with `SqliteOpenFlags::Uri` that has `mode=memory` or the path `:memory:` and no `cache=shared`, or that has an
  empty path) is never "the default": every
  other connection would open a new, empty database. A relation load on a record read from it, through a plain or
  a pooled mapper, fails at once with `RelationError::QueryFailed`, opens no connection, and warns through
  `SqlLogger`. Open the database as `file::memory:?cache=shared` with `SqliteOpenFlags::Uri` so that
  connections share it, or load the relations eagerly with `With<>()` or `LoadRelations()`. A `Database=:memory:` in an
  ODBC connection string is not recognised as private and behaves as it did before.

## Reusing prepared statements

`preparedStatementCacheCapacity` gives every connection the pool creates a
[prepared-statement cache](usage.md) of that size, so no call site has to remember to enable it:

```cpp
constexpr auto CachingPoolConfig = PoolConfig {
    .initialSize = 4,
    .maxSize = 16,
    .growthStrategy = GrowthStrategy::BoundedWait,
    .preparedStatementCacheCapacity = PreparedStatementCacheCapacitySuggested, // 64
};
```

The bound is **per connection**, not per pool: a prepared handle belongs to one connection's `SQLHDBC`
and can never be shared with another. Two consequences worth sizing for:

- A fully warmed pool holds up to `maxSize * preparedStatementCacheCapacity` prepared statements on the
  server. Size the capacity against the backend's per-session limit, not just against the number of
  distinct queries.
- Every connection warms up on its own — measured, exactly `connections × distinct query texts` prepares.
  That is a one-off: a pool that keeps its connections converges to zero re-prepares, and pool size does
  not dilute the steady-state win.

**Retirement discards a warmed cache along with the connection.** `maxIdleTimeMs`, `maxLifetimeMs`, a
failed `validateOnBorrow` check and `GrowthStrategy::BoundedOverflow` above the idle set all destroy the
connection, and its prepared handles with it, so the replacement starts cold. That is the right trade —
a stale or dead connection is worse than a cold one — but it does mean a recycle window set aggressively
short relative to how fast connections warm up will keep paying the warm-up. Measured against a pool
overflowing on every acquire, the gain fell from 2.5x to 1.4x on PostgreSQL and to nothing on SQLite.
Sizing `maxSize` to the real concurrency is worth more there than any cache capacity.

## Compile-time defaults

`DataMapperPool` and `GlobalDataMapperPool()` are configured through CMake:

| Option | Default | Meaning |
|---|---|---|
| `LIGHTWEIGHT_POOL_INITIAL_SIZE` | `4` | Connections pre-created at construction |
| `LIGHTWEIGHT_POOL_MAX_SIZE` | `16` | Upper bound for the `Bounded*` strategies |
| `LIGHTWEIGHT_POOL_GROWTH_STRATEGY` | `BoundedOverflow` | `BoundedWait`, `BoundedOverflow` or `UnboundedGrow` |
| `LIGHTWEIGHT_POOL_VALIDATE_ON_BORROW` | `Yes` | `Yes` or `No` |
| `LIGHTWEIGHT_POOL_MAX_IDLE_TIME_MS` | `0` (disabled) | Idle bound, in milliseconds |
| `LIGHTWEIGHT_POOL_MAX_LIFETIME_MS` | `0` (disabled) | Lifetime bound, in milliseconds |
| `LIGHTWEIGHT_POOL_PREPARED_STATEMENT_CACHE_CAPACITY` | `0` (disabled) | Prepared handles each pooled connection keeps for reuse |

The lifetime bounds default to disabled because a default recycle window would silently change the
behaviour of every existing deployment, and the right value depends on the infrastructure the
connections traverse.

## See also

- [async.md](async.md) — `Pool::AcquireAsync`, and which strategies can suspend a coroutine
- [best-practices.md](best-practices.md) — when to pool versus when to hold a connection
- [drivers.md](drivers.md#the-differences) — where the native SQLite3 driver and the SQLite ODBC driver differ
