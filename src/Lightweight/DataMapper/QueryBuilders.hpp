// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../SqlConnection.hpp"
#include "../SqlQueryFormatter.hpp"
#include "../SqlStatement.hpp"
#include "../Utils.hpp"
#include "BelongsTo.hpp"
#include "Field.hpp"
#include "Record.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace Lightweight
{

class DataMapper;

/// Structural type for options for DataMapper queries.
/// This allows to configure behavior of the queries at compile time
/// when using query builder directly from the DataMapper
struct DataMapperOptions
{
    /// Whether to automatically load relations when querying records.
    bool loadRelations { true };

    /// @brief How many levels of relations to eagerly batch-load after a query materializes.
    ///
    /// `0` (the default) leaves every relation to load on demand, one query per record touched.
    /// A value of `N` resolves every `BelongsTo` and `HasMany` reachable within `N` levels for the
    /// whole result set at once, at a bounded number of queries per relation per level:
    ///
    /// @code
    /// // Tracks, their albums, and those albums' artists - a constant number of queries.
    /// auto tracks = dm.Query<Track, DataMapperOptions { .eagerLoadDepth = 2 }>().All();
    /// @endcode
    ///
    /// Use `With<>()` instead when only some relations are needed: this option descends into
    /// *every* relation of every record it reaches, which is more queries and more rows than a
    /// named path, and instantiates the loader for the whole reachable relation graph. The depth is
    /// what bounds that: a cyclic graph (a self-referencing record, or A -> B -> A) terminates
    /// because the recursion is cut at a compile-time constant.
    ///
    /// `HasOneThrough`, `HasManyThrough` and `CompositeForeignKey` are not batch-loadable and keep
    /// their on-demand behaviour.
    size_t eagerLoadDepth { 0 };
};

/// Selects whether a query builder's finisher methods execute synchronously or asynchronously.
///
/// In @c Synchronous mode a finisher (e.g. @c All(), @c First(n)) runs immediately and returns its
/// plain result. In @c Asynchronous mode the very same finisher offloads its work to the connection's
/// async backend and returns a @c Async::Task of that result instead, to be @c co_await -ed.
enum class SqlQueryExecutionMode : std::uint8_t
{
    /// The finisher runs on the calling thread and returns its result directly.
    Synchronous,
    /// The finisher returns an @c Async::Task that offloads the work and resumes the awaiting coroutine.
    Asynchronous,
};

/// Main API for mapping records to C++ from the database using high level C++ syntax.
///
/// @ingroup DataMapper
template <typename Record, typename Derived, DataMapperOptions QueryOptions = {}>
class [[nodiscard]] SqlCoreDataMapperQueryBuilder: public SqlBasicSelectQueryBuilder<Derived>
{
  private:
    DataMapper& _dm;
    SqlQueryFormatter const& _formatter;

    std::string _fields;
    std::vector<SqlVariant> _boundInputs;

    /// One batched relation loader, as requested by `With<&Record::relation>()`.
    ///
    /// A plain function pointer rather than a `std::function`: every `With<>()` names its relation at
    /// compile time, so the loader is a single stateless instantiation and the builder pays one pointer
    /// per requested relation, with no type-erasure allocation and no change to the builder's type -
    /// which keeps the fluent chain and the asynchronous execution mode working unchanged.
    using RelationPreloader = void (*)(DataMapper&, std::span<Record* const>);
    std::vector<RelationPreloader> _relationPreloaders;

    friend class SqlWhereClauseBuilder<Derived>;

    LIGHTWEIGHT_FORCE_INLINE SqlSearchCondition& SearchCondition() noexcept
    {
        return this->_query.searchCondition;
    }

    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE SqlQueryFormatter const& Formatter() const noexcept
    {
        return _formatter;
    }

  protected:
    /// Constructs a query builder with the given data mapper and field list.
    LIGHTWEIGHT_FORCE_INLINE explicit SqlCoreDataMapperQueryBuilder(DataMapper& dm, std::string fields) noexcept;

  public:
    // The search condition points at this builder's own _boundInputs, so the implicit copy and move
    // would leave a new builder binding its values into the source's list (#620). Both re-point it.
    // Assignment stays unavailable, as the reference members already made it.

    /// Copies the builder; the copy binds further values into its own list.
    SqlCoreDataMapperQueryBuilder(SqlCoreDataMapperQueryBuilder const& other);

    /// Moves the builder; the new builder binds further values into its own list.
    SqlCoreDataMapperQueryBuilder(SqlCoreDataMapperQueryBuilder&& other) noexcept;

    SqlCoreDataMapperQueryBuilder& operator=(SqlCoreDataMapperQueryBuilder const&) = delete;
    SqlCoreDataMapperQueryBuilder& operator=(SqlCoreDataMapperQueryBuilder&&) = delete;
    ~SqlCoreDataMapperQueryBuilder() = default;

    // The public finisher methods below are thin dispatchers: each forwards to its synchronous
    // implementation (the *Impl members) through RunFinisher(), which either calls it directly
    // (Synchronous mode) or offloads it to the connection's async backend and returns an
    // Async::Task (Asynchronous mode). The execution mode is carried by the Derived type
    // (Derived::QueryExecution), so the same fluent builder serves both Query() and QueryAsync().

    /// Executes a SELECT 1 ... query and returns true if a record exists.
    ///
    /// The query selects a constant instead of the record's columns and carries no ORDER BY, so a
    /// preceding @c GroupBy (and @c Having) is honored on every database: it then tells whether any
    /// group survives.
    [[nodiscard]] auto Exist()
    {
        return RunFinisher([this] { return ExistImpl(); });
    }

    /// Executes a SELECT COUNT query and returns the number of records found.
    ///
    /// A preceding @c GroupBy is honored, making the query count per group. Since only a single
    /// value is returned, the caller receives the count of one arbitrary group: the emitted
    /// SELECT COUNT query carries no ORDER BY (a preceding @c OrderBy does not apply to it), so
    /// which group's count is read back is unspecified and may differ between database systems
    /// and between runs.
    [[nodiscard]] auto Count()
    {
        return RunFinisher([this] { return CountImpl(); });
    }

    /// Executes a SELECT query and returns all records found.
    ///
    /// @throws std::logic_error if the query has a @c GroupBy: the whole record is selected, and
    ///         SQL Server and PostgreSQL reject columns that are not grouped. Select the grouped
    ///         fields with @c All<&Record::field...>() instead.
    [[nodiscard]] auto All()
    {
        return RunFinisher([this] { return AllImpl(); });
    }

    /// @brief Eagerly loads the given relation for every record the query returns, in a bounded
    ///        number of queries instead of one per record.
    ///
    /// Touching a relation on a query result normally loads it on demand, one query per record - the
    /// N+1 problem. `With<>()` instead resolves the relation for the whole result set after it has
    /// been materialized: the keys are collected, the related rows are fetched with `WHERE ... IN
    /// (...)` (chunked, see @ref SqlQueryFormatter::MaxInPredicateValues), and the rows are
    /// distributed to the records in memory.
    ///
    /// Call it once per relation to load; the calls chain.
    ///
    /// Naming several relations forms a *path*: the first is resolved for the result set, the records
    /// it loaded are then gathered and the next relation resolved for all of them at once. A path of
    /// any length still costs a constant number of queries per level, never one per record - which is
    /// what a nested `BelongsTo` needs, since each record holds its own copy of the target and
    /// touching that copy's own relation would otherwise be an N+1 one level down.
    ///
    /// @tparam RelationPath One or more relations, in the form of `&Record::FieldName`. The first
    ///         must be a member of the queried record, each subsequent one a member of the preceding
    ///         relation's target. Supported for `BelongsTo` and `HasMany`; naming any other member is
    ///         a compile error.
    ///
    /// @code
    /// auto tracks = dm.Query<Track>()
    ///                 .With<&Track::album>()                  // one extra SELECT ... WHERE id IN (...)
    ///                 .With<&Track::album, &Album::artist>()  // one more, for every album at once
    ///                 .All();
    ///
    /// for (auto& track: tracks)
    ///     std::println("{} - {}", track.album->title, track.album->artist->name);  // no queries here
    /// @endcode
    ///
    /// @note Relations that were not named keep their usual on-demand behaviour. Combining `With<>()`
    ///       with `DataMapperOptions { .loadRelations = false }` therefore makes any *unrequested*
    ///       relation throw `SqlRequireLoadedError` on access rather than quietly issuing a query.
    ///       To eagerly load everything instead of naming paths, see
    ///       @ref DataMapperOptions::eagerLoadDepth.
    ///
    /// @note Only the finishers that read whole records load the named relations. Those that select fields,
    ///       such as `All<&Record::a, &Record::b>()`, do not: the keys that the relations are found by may
    ///       not be among the selected fields. Relations of such records load on demand.
    ///
    /// @return This builder, for chaining.
    template <auto... RelationPath>
        requires DataMapperRecord<Record> && (sizeof...(RelationPath) >= 1)
    [[nodiscard]] Derived& With();

    /// Executes a DELETE query.
    /// @throws std::logic_error A join was added, which only SQL Server supports: use a sub-select in WhereIn().
    [[nodiscard]] auto Delete()
    {
        return RunFinisher([this] { return DeleteImpl(); });
    }

    /// @brief Executes a SELECT query and returns all records found for the specified field.
    ///
    /// @tparam Field The field to select from the record, in the form of &Record::FieldName.
    ///
    /// @returns A vector of values of the type of the specified field.
    ///
    /// @code
    /// auto dm = DataMapper {};
    /// auto const ages = dm.Query<Person>()
    ///                     .OrderBy(FieldNameOf<&Person::age>, SqlResultOrdering::ASCENDING)
    ///                     .All<&Person::age>();
    /// @endcode
    template <auto Field>
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
        requires(is_aggregate_type(parent_of(Field)))
#else
        requires std::is_member_object_pointer_v<decltype(Field)>
#endif
    [[nodiscard]] auto All()
    {
        return RunFinisher([this] { return this->template AllImpl<Field>(); });
    }

    /// @brief Executes a SELECT query and returns all records found for the specified field,
    ///        only having the specified fields queried and populated.
    ///
    /// @tparam ReferencedFields The fields to select from the record, in the form of &Record::FieldName.
    ///
    /// @returns A vector of records with the given fields populated.
    ///
    /// @code
    /// auto dm = DataMapper {};
    /// auto const ages = dm.Query<Person>()
    ///                     .OrderBy(FieldNameOf<&Person::age>, SqlResultOrdering::ASCENDING)
    ///                     .All<&Person::name, &Person::age>();
    /// @endcode
    template <auto... ReferencedFields>
        requires(sizeof...(ReferencedFields) >= 2)
    [[nodiscard]] auto All()
    {
        return RunFinisher([this] { return this->template AllImpl<ReferencedFields...>(); });
    }

    /// Executes a SELECT query for the first record found and returns it.
    ///
    /// @throws std::logic_error if the query has a @c GroupBy, as @ref All() does.
    [[nodiscard]] auto First()
    {
        return RunFinisher([this] { return FirstImpl(); });
    }

    /// @brief Executes the query to get a single scalar value from the first record found.
    ///
    /// @tparam Field The field to select from the record, in the form of &Record::FieldName.
    ///
    /// @returns an optional value of the type of the field, or an empty optional if no record was found.
    template <auto Field>
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
        requires(is_aggregate_type(parent_of(Field)))
#else
        requires std::is_member_object_pointer_v<decltype(Field)>
#endif
    [[nodiscard]] auto First()
    {
        return RunFinisher([this] { return this->template FirstImpl<Field>(); });
    }

    /// @brief Executes a SELECT query for the first record found and returns it with only the specified fields populated.
    ///
    /// @tparam ReferencedFields The fields to select from the record, in the form of &Record::FieldName.
    ///
    /// @returns an optional record with only the specified fields populated, or an empty optional if no record was found.
    template <auto... ReferencedFields>
        requires(sizeof...(ReferencedFields) >= 2)
    [[nodiscard]] auto First()
    {
        return RunFinisher([this] { return this->template FirstImpl<ReferencedFields...>(); });
    }

    /// Executes a SELECT query for the first n records found and returns them.
    ///
    /// @throws std::logic_error if the query has a @c GroupBy, as @ref All() does.
    [[nodiscard]] auto First(size_t n)
    {
        return RunFinisher([this, n] { return FirstImpl(n); });
    }

    /// Executes a SELECT query for the first n records with only the specified fields populated.
    template <auto... ReferencedFields>
    [[nodiscard]] auto First(size_t n)
    {
        return RunFinisher([this, n] { return this->template FirstImpl<ReferencedFields...>(n); });
    }

    /// Executes a SELECT query for a range of records and returns them.
    ///
    /// @throws std::logic_error if the query has a @c GroupBy, as @ref All() does.
    [[nodiscard]] auto Range(size_t offset, size_t limit)
    {
        return RunFinisher([this, offset, limit] { return RangeImpl(offset, limit); });
    }

    /// Executes a SELECT query for a range of records with only the specified fields populated.
    template <auto... ReferencedFields>
    [[nodiscard]] auto Range(size_t offset, size_t limit)
    {
        return RunFinisher([this, offset, limit] { return this->template RangeImpl<ReferencedFields...>(offset, limit); });
    }

  private:
    /// Dispatches a finisher according to the builder's execution mode.
    ///
    /// In @c Synchronous mode the finisher is invoked directly and its result returned. In
    /// @c Asynchronous mode it is offloaded to the connection's async backend and an
    /// @c Async::Task wrapping its result is returned instead.
    ///
    /// @param finisher A nullary callable running one of the synchronous @c *Impl methods.
    /// @return The finisher's result (Synchronous) or an @c Async::Task of it (Asynchronous).
    ///
    /// @note Defined out-of-line in DataMapper.hpp, where @c DataMapper is a complete type (the
    ///       async branch dereferences it via @c _dm.Connection().AsyncBackend()).
    template <typename Finisher>
    auto RunFinisher(Finisher finisher);

    // Synchronous implementations shared by both execution modes. The public finishers above
    // forward to these; the SQL building and result mapping live here exactly once.

    /// Runs every loader registered through `With<>()` over the materialized result set.
    ///
    /// @param records The records to resolve the requested relations for.
    void RunRelationPreloaders(std::span<Record> records);

    /// Refuses a @c GroupBy for a finisher that selects the whole record.
    ///
    /// Such a query selects columns that are not grouped. SQLite accepts it and reads an arbitrary row
    /// of each group, while SQL Server and PostgreSQL reject it in the driver; failing here gives the
    /// same, explained result on every database.
    ///
    /// @param finisher The name of the refusing finisher, for the message.
    /// @throws std::logic_error if the query has a @c GroupBy.
    void RequireNoGroupByForWholeRecord(std::string_view finisher) const;

    /// Completes a record that a finisher has just read: marks its fields unmodified, as they hold what the
    /// database holds, and prepares the on-demand loading of its relations.
    void FinishLoadedRecord(Record& record);

    /// The ORDER BY clause of Range(): the caller's, or else one that gives every row a defined place, as
    /// pages would overlap otherwise.
    ///
    /// @tparam SelectedFields The selected fields, or none when whole records are read.
    /// @return The clause, starting with a space.
    template <auto... SelectedFields>
    [[nodiscard]] std::string OrderForRange() const;

    /// The most records a finisher makes room for before it knows how many rows there are.
    static constexpr std::size_t MaxReservedRecords = 1024;

    [[nodiscard]] bool ExistImpl();
    [[nodiscard]] size_t CountImpl();
    [[nodiscard]] std::vector<Record> AllImpl();
    void DeleteImpl();

    template <auto Field>
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
        requires(is_aggregate_type(parent_of(Field)))
#else
        requires std::is_member_object_pointer_v<decltype(Field)>
#endif
    [[nodiscard]] auto AllImpl() -> std::vector<ReferencedFieldTypeOf<Field>>;

    template <auto... ReferencedFields>
        requires(sizeof...(ReferencedFields) >= 2)
    [[nodiscard]] auto AllImpl() -> std::vector<Record>;

    [[nodiscard]] std::optional<Record> FirstImpl();

    template <auto Field>
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
        requires(is_aggregate_type(parent_of(Field)))
#else
        requires std::is_member_object_pointer_v<decltype(Field)>
#endif
    [[nodiscard]] auto FirstImpl() -> std::optional<ReferencedFieldTypeOf<Field>>;

    template <auto... ReferencedFields>
        requires(sizeof...(ReferencedFields) >= 2)
    [[nodiscard]] auto FirstImpl() -> std::optional<Record>;

    [[nodiscard]] std::vector<Record> FirstImpl(size_t n);

    template <auto... ReferencedFields>
    [[nodiscard]] std::vector<Record> FirstImpl(size_t n);

    [[nodiscard]] std::vector<Record> RangeImpl(size_t offset, size_t limit);

    template <auto... ReferencedFields>
    [[nodiscard]] std::vector<Record> RangeImpl(size_t offset, size_t limit);
};

/// @brief Represents a query builder that retrieves all fields of a record.
///
/// @ingroup DataMapper
///
/// @tparam Execution Whether the finisher methods execute synchronously or asynchronously.
///         @c DataMapper::Query selects @c Synchronous, @c DataMapper::QueryAsync selects
///         @c Asynchronous; the rest of the fluent builder is identical for both.
template <typename Record,
          DataMapperOptions QueryOptions,
          SqlQueryExecutionMode Execution = SqlQueryExecutionMode::Synchronous>
class [[nodiscard]] SqlAllFieldsQueryBuilder final:
    public SqlCoreDataMapperQueryBuilder<Record, SqlAllFieldsQueryBuilder<Record, QueryOptions, Execution>, QueryOptions>
{
  private:
    friend class DataMapper;
    friend class SqlCoreDataMapperQueryBuilder<Record,
                                               SqlAllFieldsQueryBuilder<Record, QueryOptions, Execution>,
                                               QueryOptions>;

    /// The execution mode (synchronous/asynchronous) read by the CRTP base to dispatch finishers.
    static constexpr SqlQueryExecutionMode QueryExecution = Execution;

    LIGHTWEIGHT_FORCE_INLINE explicit SqlAllFieldsQueryBuilder(DataMapper& dm, std::string fields) noexcept:
        SqlCoreDataMapperQueryBuilder<Record, SqlAllFieldsQueryBuilder<Record, QueryOptions, Execution>, QueryOptions> {
            dm, std::move(fields)
        }
    {
    }

    static void ReadResults(SqlConnection const& connection, SqlResultCursor reader, std::vector<Record>* records);
    static void ReadResult(SqlConnection const& connection, SqlResultCursor reader, std::optional<Record>* optionalRecord);
};

/// @brief Specialization of SqlAllFieldsQueryBuilder for the case when we return std::tuple
/// of two records
///
/// @ingroup DataMapper
/// @todo deprecate this in favor of a more generic tuple support
template <typename FirstRecord, typename SecondRecord, DataMapperOptions QueryOptions, SqlQueryExecutionMode Execution>
class [[nodiscard]] SqlAllFieldsQueryBuilder<std::tuple<FirstRecord, SecondRecord>, QueryOptions, Execution> final:
    public SqlCoreDataMapperQueryBuilder<
        std::tuple<FirstRecord, SecondRecord>,
        SqlAllFieldsQueryBuilder<std::tuple<FirstRecord, SecondRecord>, QueryOptions, Execution>,
        QueryOptions>
{
  private:
    using RecordType = std::tuple<FirstRecord, SecondRecord>;
    friend class DataMapper;
    friend class SqlCoreDataMapperQueryBuilder<RecordType,
                                               SqlAllFieldsQueryBuilder<RecordType, QueryOptions, Execution>,
                                               QueryOptions>;

    /// The execution mode (synchronous/asynchronous) read by the CRTP base to dispatch finishers.
    static constexpr SqlQueryExecutionMode QueryExecution = Execution;

    LIGHTWEIGHT_FORCE_INLINE explicit SqlAllFieldsQueryBuilder(DataMapper& dm, std::string fields) noexcept:
        SqlCoreDataMapperQueryBuilder<RecordType,
                                      SqlAllFieldsQueryBuilder<RecordType, QueryOptions, Execution>,
                                      QueryOptions> { dm, std::move(fields) }
    {
    }

    static void ReadResults(SqlConnection const& connection, SqlResultCursor reader, std::vector<RecordType>* records);
};

} // namespace Lightweight
