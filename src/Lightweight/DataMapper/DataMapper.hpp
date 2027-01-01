// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../Async/Backend.hpp"
#include "../SqlConnection.hpp"
#include "../SqlDataBinder.hpp"
#include "../SqlLogger.hpp"
#include "../SqlRealName.hpp"
#include "../SqlStatement.hpp"
#include "../Utils.hpp"
#include "BelongsTo.hpp"
#include "CollectDifferences.hpp"
#include "CompositeForeignKey.hpp"
#include "Field.hpp"
#include "HasMany.hpp"
#include "HasManyThrough.hpp"
#include "HasOneThrough.hpp"
#include "QueryBuilders.hpp"
#include "Record.hpp"
#include "RelationLoadSource.hpp"

#include <reflection-cpp/reflection.hpp>

#include <cassert>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <exception>
#include <expected>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace Lightweight
{

/// @defgroup DataMapper Data Mapper
///
/// @brief The data mapper is a high level API for mapping records to and from the database using high level C++ syntax.

namespace detail
{
    /// The first element of a non-empty pack of relation members, i.e. the head of a relation path.
    ///
    /// Declared up here because `With<>()` names it, and a non-dependent name inside a template is
    /// looked up where the template is defined, not where it is instantiated.
    template <auto First, auto...>
    inline constexpr auto FirstOf = First;

    // Converts a container of T to a container of std::shared_ptr<T>.
    template <template <typename> class Allocator, template <typename, typename> class Container, typename Object>
    auto ToSharedPtrList(Container<Object, Allocator<Object>> container)
    {
        using SharedPtrRecord = std::shared_ptr<Object>;
        auto sharedPtrContainer = Container<SharedPtrRecord, Allocator<SharedPtrRecord>> {};
        for (auto& object: container)
            sharedPtrContainer.emplace_back(std::make_shared<Object>(std::move(object)));
        return sharedPtrContainer;
    }
} // namespace detail

/// @brief Main API for mapping records to and from the database using high level C++ syntax.
///
/// A DataMapper instances operates on a single SQL connection and provides methods to
/// create, read, update and delete records in the database.
///
/// @see Field, BelongsTo, HasMany, HasManyThrough, HasOneThrough
/// @ingroup DataMapper
///
/// @code
/// struct Person
/// {
///    Field<SqlGuid, PrimaryKey::AutoAssign> id;
///    Field<SqlAnsiString<30>> name;
///    Field<SqlAnsiString<40>> email;
/// };
///
/// auto dm = DataMapper {};
///
/// // Create a new person record
/// auto person = Person { .id = SqlGuid::Create(), .name = "John Doe", .email = "johnt@doe.com" };
///
/// // Create the record in the database and set the primary key on the record
/// auto const personId = dm.Create(person);
///
/// // Query the person record from the database
/// auto const queriedPerson = dm.Query<Person>(personId)
///                              .Where(FieldNameOf<&Person::id>, "=", personId)
///                              .First();
///
/// if (queriedPerson.has_value())
///     std::println("Queried Person: {}", DataMapper::Inspect(queriedPerson.value()));
///
/// // Update the person record in the database
/// person.email = "alt@doe.com";
/// dm.Update(person);
///
/// // Delete the person record from the database
/// dm.Delete(person);
/// @endcode
class DataMapper
{
  public:
    /// Constructs a new data mapper, using the default connection.
    /// @throws SqlException if connecting to the default connection fails, as the default @c SqlConnection
    ///         constructor does (in a build without ODBC also when no default connect info is set: SQLSTATE @c 08001).
    DataMapper():
        _connection {},
        _stmt { _connection }
    {
    }

    /// Constructs a new data mapper, using the given connection.
    explicit DataMapper(SqlConnection&& connection):
        _connection { std::move(connection) },
        _stmt { _connection }
    {
    }

    /// Constructs a new data mapper, connected from @p connectInfo (an ODBC connection string or data source, or a
    /// SQLite database for the native SQLite3 driver); std::nullopt leaves it unconnected.
    /// @param connectInfo What to connect from.
    explicit DataMapper(std::optional<SqlConnectInfo> connectInfo):
        _connection { std::move(connectInfo) },
        _stmt { _connection }
    {
    }

    DataMapper(DataMapper const&) = delete;
    DataMapper& operator=(DataMapper const&) = delete;

    /// Move constructor.
    DataMapper(DataMapper&& other) noexcept:
        _connection(TakeConnection(other)),
        _stmt(_connection),
        _relationLoadSource(std::move(other._relationLoadSource)),
        _timestampClock(std::move(other._timestampClock))
    {
    }

    /// Move assignment operator.
    DataMapper& operator=(DataMapper&& other) noexcept
    {
        if (this == &other)
            return *this;

        // Release our statement while the connection it belongs to is still ours to release it on.
        _stmt = SqlStatement(std::nullopt);
        _connection = TakeConnection(other);
        _stmt = SqlStatement(_connection);
        _relationLoadSource = std::move(other._relationLoadSource);
        _timestampClock = std::move(other._timestampClock);

        return *this;
    }

    ~DataMapper() = default;

    /// Returns the connection reference used by this data mapper.
    [[nodiscard]] SqlConnection const& Connection() const noexcept
    {
        return _connection;
    }

    /// Returns the mutable connection reference used by this data mapper.
    [[nodiscard]] SqlConnection& Connection() noexcept
    {
        return _connection;
    }

    /// A source of the current time, used to fill fields marked with a @ref FieldTimestamp.
    using TimestampClock = std::function<SqlDateTime()>;

    /// @brief Sets the clock that fills the auto-maintained timestamp fields (see @ref FieldTimestamp).
    ///
    /// The clock is the client's: the time is taken here, not by the database server. It is read once
    /// per write operation, so every timestamp written by one Create(), Update(), CreateAll(), ... carries
    /// the same value. Asynchronous methods read it on the worker thread that runs the operation.
    ///
    /// @param clock The clock to use. An empty function restores the default, the system clock in UTC.
    void SetTimestampClock(TimestampClock clock) noexcept
    {
        _timestampClock = std::move(clock);
    }

    /// @brief Reads the clock that fills the auto-maintained timestamp fields.
    ///
    /// @return The time from the clock set by SetTimestampClock(), or the current UTC system time if none is set.
    [[nodiscard]] SqlDateTime CurrentTimestamp() const
    {
        if (_timestampClock)
            return _timestampClock();
        // std::chrono::system_clock is Unix time, i.e. UTC (see SqlDateTime::NowUTC()).
        return SqlDateTime { std::chrono::system_clock::now() };
    }

#if defined(BUILD_TESTS)

    [[nodiscard]] SqlStatement& Statement(this auto&& self) noexcept
    {
        return self._stmt;
    }

#endif

    /// Constructs a human readable string representation of the given record.
    template <typename Record>
    static std::string Inspect(Record const& record);

    /// Constructs a string list of SQL queries to create the table for the given record type.
    template <typename Record>
    std::vector<std::string> CreateTableString(SqlServerType serverType);

    /// Constructs a string list of SQL queries to create the tables for the given record types.
    template <typename FirstRecord, typename... MoreRecords>
    std::vector<std::string> CreateTablesString(SqlServerType serverType);

    /// Creates the table for the given record type.
    template <typename Record>
    void CreateTable();

    /// Creates the tables for the given record types.
    template <typename FirstRecord, typename... MoreRecords>
    void CreateTables();

    /// @brief Creates a new record in the database.
    ///
    /// The record is inserted into the database and the primary key is set on this record.
    ///
    /// Every auto-maintained timestamp field (see @ref FieldTimestamp) that holds no value is set to the
    /// current time of the timestamp clock (see SetTimestampClock()) on this record and inserted with it; a
    /// timestamp the caller set is inserted as given.
    ///
    /// @tparam QueryOptions A specialization of DataMapperOptions that controls query behavior.
    /// @tparam Record       The record type to insert.
    /// @param record        The record to insert. The primary key field is updated in-place after the insert.
    /// @return The primary key of the newly created record.
    template <DataMapperOptions QueryOptions = {}, typename Record>
    RecordPrimaryKeyType<Record> Create(Record& record);

    /// @brief Creates a new record in the database.
    ///
    /// @note This is a variation of the Create() method and does not update the record's primary key.
    ///
    /// Auto-maintained timestamp fields (see @ref FieldTimestamp) that hold no value are inserted with the
    /// current time of the timestamp clock, as Create() does, but the record itself is left untouched.
    ///
    /// The record stands for the new row afterwards: a record that was loaded, given another key and inserted is no longer
    /// the one it was loaded from, and Update() and Delete() go to the new row. That does not hold for a key the database
    /// counts up, which the record does not learn.
    ///
    /// @tparam Record The record type to insert.
    /// @param record  The record to insert. Unlike Create(), the primary key field is NOT updated in-place.
    /// @return The primary key of the newly created record.
    template <typename Record>
    RecordPrimaryKeyType<Record> CreateExplicit(Record const& record);

    /// @brief Batch-inserts a span of records with a single prepared statement.
    ///
    /// The INSERT is prepared once and the whole batch is submitted via
    /// SqlStatement::ExecuteBatch(rows, accessors...), which uses native zero-copy row-wise array
    /// binding when every inserted column is row-bindable (primitives, date/time/datetime, numeric, or
    /// std::optional of a fixed non-numeric type) and the driver supports parameter arrays, otherwise a
    /// prepare-once + per-row execute. This is dramatically faster than calling CreateExplicit() in a
    /// loop (which re-prepares per row).
    ///
    /// @note Like CreateExplicit(), this does not write back primary keys, relations, or modified-state
    /// onto the records; callers should treat the inserted records as write-only inputs. Auto-increment
    /// primary keys are not retrieved.
    ///
    /// Auto-maintained timestamp fields (see @ref FieldTimestamp) that hold no value are inserted with the
    /// current time of the timestamp clock, read once for the whole batch. For such a record type the batch
    /// is copied to carry the timestamps, so the record type must then be copy-constructible.
    ///
    /// Accepts any contiguous, sized range of records (e.g. std::vector, std::array, std::span, or a C
    /// array), so `dm.CreateAll(records)` works without an explicit std::span wrapper. Non-contiguous
    /// ranges are rejected at compile time via static_assert (no implicit copy is made).
    ///
    /// @tparam Records A contiguous range whose element type is the record type to insert.
    /// @param records The records to insert. An empty range is a no-op.
    template <std::ranges::range Records>
    void CreateAll(Records const& records);

    /// @brief Creates a copy of an existing record in the database.
    ///
    /// This method is useful for duplicating a database record while assigning a new primary key.
    /// All fields except primary key(s) are copied from the original record.
    /// The primary key is automatically generated (auto-incremented or auto-assigned).
    /// Auto-maintained timestamp fields (see @ref FieldTimestamp) are not copied either: the copy is a new
    /// row, so they are inserted with the current time of the timestamp clock.
    ///
    /// @param originalRecord The record to copy.
    /// @return The primary key of the newly created record.
    template <DataMapperOptions QueryOptions = {}, typename Record>
    [[nodiscard]] RecordPrimaryKeyType<Record> CreateCopyOf(Record const& originalRecord);

    /// @brief Queries a single record (based on primary key) from the database.
    ///
    /// The primary key(s) are used to identify the record to load.
    /// If the record is not found, std::nullopt is returned.
    ///
    /// @tparam Record       The record type to query and materialize.
    /// @tparam QueryOptions A specialization of DataMapperOptions that controls query behavior,
    ///                      such as whether related records should be auto-loaded. For example,
    ///                      set the relation loading option to false to disable auto-loading of
    ///                      relations when reading a single record.
    /// @tparam PrimaryKeyTypes The type(s) of the primary key value(s) used to look up the record.
    /// @param primaryKeys   The primary key value(s) identifying the record to load.
    /// @return              An initialized Record if found; otherwise std::nullopt.
    ///
    /// @code
    /// // Example: disable auto-loading of relations when querying a single record
    /// auto result = dataMapper
    ///     .QuerySingle<MyRecord, DataMapperOptions{ .loadRelations = false }>(primaryKeyValue);
    /// if (result)
    /// {
    ///     // use *result; relations have not been auto-loaded
    /// }
    /// @endcode
    template <typename Record, DataMapperOptions QueryOptions = {}, typename... PrimaryKeyTypes>
    std::optional<Record> QuerySingle(PrimaryKeyTypes&&... primaryKeys);

    /// Queries multiple records from the database, based on the given query.
    ///
    /// @tparam Record          The record type to query and materialize.
    /// @tparam QueryOptions    A specialization of DataMapperOptions that controls query behavior.
    /// @tparam InputParameters The types of the input parameters to bind before executing the query.
    /// @param selectQuery      The composed SQL select query to execute.
    /// @param inputParameters  Zero or more values to bind as positional parameters in the query.
    /// @return A vector of records populated from the query results.
    template <typename Record, DataMapperOptions QueryOptions = {}, typename... InputParameters>
    std::vector<Record> Query(SqlSelectQueryBuilder::ComposedQuery const& selectQuery, InputParameters&&... inputParameters);

    /// Queries multiple records from the database, based on the given query.
    ///
    /// @param sqlQueryString The SQL query string to execute.
    /// @param inputParameters The input parameters for the query to be bound before executing.
    /// @return A vector of records of the given type that were found via the query.
    ///
    /// example:
    /// @code
    /// struct Person
    /// {
    ///     int id;
    ///     std::string name;
    ///     std::string email;
    ///     std::string phone;
    ///     std::string address;
    ///     std::string city;
    ///     std::string country;
    /// };
    ///
    /// void example(DataMapper& dm)
    /// {
    ///     auto const sqlQueryString = R"(SELECT * FROM "Person" WHERE "city" = ? AND "country" = ?)";
    ///     auto const records = dm.Query<Person>(sqlQueryString, "Berlin", "Germany");
    ///     for (auto const& record: records)
    ///     {
    ///         std::println("Person: {}", DataMapper::Inspect(record));
    ///     }
    /// }
    /// @endcode
    template <typename Record, DataMapperOptions QueryOptions = {}, typename... InputParameters>
    std::vector<Record> Query(std::string_view sqlQueryString, InputParameters&&... inputParameters);

    /// Queries records from the database, based on the given query and can be used to retrieve only part of the record
    /// by specifying the ElementMask.
    ///
    /// @tparam ElementMask     A SqlElements<Idx...> specialization specifying the zero-based field indices to populate.
    /// @tparam Record          The record type to query and materialize.
    /// @tparam QueryOptions    A specialization of DataMapperOptions that controls query behavior.
    /// @tparam InputParameters The types of the input parameters to bind before executing the query.
    /// @param selectQuery      The composed SQL select query to execute. Only the columns listed in the SELECT clause
    ///                         are bound; the remaining fields of Record are left at their default values.
    /// @param inputParameters  Zero or more values to bind as positional parameters in the query.
    /// @return A vector of partially populated records; only fields at the specified indices are filled in.
    ///
    /// @code
    ///
    /// struct Person
    /// {
    ///    Field<int> id;
    ///    Field<std::string> name;   // index 1
    ///    Field<std::string> email;
    ///    Field<std::string> phone;
    ///    Field<std::string> address;
    ///    Field<std::string> city;   // index 5
    ///    Field<std::string> country;
    /// };
    ///
    /// void example(DataMapper& dm)
    /// {
    ///     auto const query = dm.FromTable(RecordTableName<Person>)
    ///                          .Select()
    ///                          .Fields({ "name"sv, "city"sv })
    ///                          .All();
    ///     auto const infos = dm.Query<SqlElements<1, 5>, Person>(query);
    ///     for (auto const& info : infos)
    ///     {
    ///         // only info.name and info.city are populated
    ///     }
    /// }
    /// @endcode
    template <typename ElementMask, typename Record, DataMapperOptions QueryOptions = {}, typename... InputParameters>
    std::vector<Record> Query(SqlSelectQueryBuilder::ComposedQuery const& selectQuery, InputParameters&&... inputParameters);

    /// Queries records of different types from the database, based on the given query.
    /// User can constructed query that selects columns from the multiple tables
    /// this function is used to get result of the query
    ///
    /// @tparam First        The first record type to materialize from each result row.
    /// @tparam Second       The second record type to materialize from each result row.
    /// @tparam Rest         Zero or more additional record types to materialize from each result row.
    /// @tparam QueryOptions A specialization of DataMapperOptions that controls query behavior.
    /// @param selectQuery   The composed SQL select query whose column list covers all fields of First, Second, and Rest.
    /// @return A vector of tuples, each containing one instance of every requested record type per result row.
    ///
    /// @code
    ///
    /// struct JointA{};
    /// struct JointB{};
    /// struct JointC{};
    ///
    /// // the following query will construct statement to fetch all elements of JointA and JointC types
    /// auto dm = DataMapper {};
    /// auto const query = dm.FromTable(RecordTableName<JoinTestA>)
    ///                      .Select()
    ///                      .Fields<JointA, JointC>()
    ///                      .InnerJoin<&JointB::a_id, &JointA::id>()
    ///                      .InnerJoin<&JointC::id, &JointB::c_id>()
    ///                      .All();
    /// auto const records = dm.Query<JointA, JointC>(query);
    /// for(const auto [elementA, elementC] : records)
    /// {
    ///   // do something with elementA and elementC
    /// }
    /// @endcode
    template <typename First, typename Second, typename... Rest, DataMapperOptions QueryOptions = {}>
        requires DataMapperRecord<First> && DataMapperRecord<Second> && DataMapperRecords<Rest...>
    std::vector<std::tuple<First, Second, Rest...>> Query(SqlSelectQueryBuilder::ComposedQuery const& selectQuery);

    /// Queries records of given Record type.
    ///
    /// The query builder can be used to further refine the query.
    /// The query builder will execute the query when a method like All(), First(n), etc. is called.
    ///
    /// @tparam Record       The record type to query and materialize.
    /// @tparam QueryOptions A specialization of DataMapperOptions that controls query behavior.
    /// @return A query builder for the given Record type.
    ///
    /// @code
    /// auto const records = dm.Query<Person>()
    ///                        .Where(FieldNameOf<&Person::is_active>, "=", true)
    ///                        .All();
    /// @endcode
    template <typename Record, DataMapperOptions QueryOptions = {}>
    SqlAllFieldsQueryBuilder<Record, QueryOptions> Query()
    {
        return SqlAllFieldsQueryBuilder<Record, QueryOptions>(*this, BuildFullyQualifiedFieldList<Record>());
    }

    /// Asynchronous counterpart of @c Query — returns an async query builder for @p Record.
    ///
    /// The builder offers the exact same fluent DSL (`Where`, `OrderBy`, `GroupBy`, joins, …) as the
    /// synchronous one; its finisher methods (`All()`, `First()`, `First(n)`, `Range()`, `Count()`,
    /// `Exist()`, `Delete()`) return an @c Async::Task instead of the plain result, to be @c co_await -ed.
    /// The connection must have been put into async mode via @c SqlConnection::EnableAsync first.
    ///
    /// @note The returned builder is a temporary; keep the whole chain in the @c co_await full-expression
    ///       (e.g. `co_await dm.QueryAsync<Person>().Where(...).All();`) so it outlives the awaited task.
    ///
    /// @tparam Record       The record type to query and materialize.
    /// @tparam QueryOptions A specialization of DataMapperOptions that controls query behavior.
    /// @return An asynchronous query builder for the given Record type.
    ///
    /// @code
    /// auto const records = co_await dm.QueryAsync<Person>()
    ///                                 .Where(FieldNameOf<&Person::is_active>, "=", true)
    ///                                 .All();
    /// @endcode
    template <typename Record, DataMapperOptions QueryOptions = {}>
    SqlAllFieldsQueryBuilder<Record, QueryOptions, SqlQueryExecutionMode::Asynchronous> QueryAsync()
    {
        return SqlAllFieldsQueryBuilder<Record, QueryOptions, SqlQueryExecutionMode::Asynchronous>(
            *this, BuildFullyQualifiedFieldList<Record>());
    }

    /// Returns a SqlQueryBuilder using the default query formatter.
    ///
    /// This can be used to build custom queries separately from the DataMapper
    /// and execute them via the DataMapper's typed Query() overloads that accept a SqlSelectQueryBuilder.
    ///
    /// @return A SqlQueryBuilder bound to the connection's query formatter.
    SqlQueryBuilder Query()
    {
        return SqlQueryBuilder(_connection.QueryFormatter());
    }

    /// Updates the record in the database.
    ///
    /// Only fields that have been modified since the record was last loaded or saved are written.
    /// Fields that were not changed are excluded from the UPDATE statement. If no field is
    /// modified, the call is a no-op and no statement is executed.
    ///
    /// When at least one field other than an UpdatedAt timestamp (see @ref FieldTimestamp) is written, every
    /// UpdatedAt field is set to the current time of the timestamp clock on this record and written with it,
    /// unless the caller assigned it a value in this change. CreatedAt fields are never touched.
    ///
    /// The record type must have a primary key: the WHERE clause is built exclusively from the
    /// primary-key fields, so a record without one would produce an UPDATE with no WHERE clause
    /// and rewrite every row of the table. Use the query builder's Update() with an explicit
    /// WHERE clause when you need to update a table that has no primary key. UpdateAll() carries
    /// the same requirement.
    ///
    /// @tparam Record The record type to update. Must have a primary key.
    /// @param record  The record to update. Only its modified fields are written to the database.
    template <typename Record>
        requires HasPrimaryKey<Record>
    void Update(Record& record);

    /// @brief Batch-updates a span of records with a single prepared statement.
    ///
    /// One UPDATE is prepared that writes **all** storable non-primary-key columns of the record,
    /// matched on the primary key(s) (`UPDATE … SET <all non-PK columns> WHERE <pk> = ?`), and the whole
    /// batch is submitted via SqlStatement::ExecuteBatch(rows, accessors...) — natively row-wise when
    /// possible, otherwise prepare-once + per-row execute.
    ///
    /// @note Unlike Update(), which writes only the modified fields of a single record, this writes a
    /// uniform set of columns for every row, because a single prepared statement must bind the same
    /// columns for the whole batch. Per-row modified-state is therefore not consulted, and is not reset.
    ///
    /// @note The primary key itself is not written. A record whose key was assigned anew updates the row it was
    /// loaded from, which keeps its key; use Update() to change it.
    ///
    /// Every UpdatedAt timestamp field (see @ref FieldTimestamp) is written with the current time of the
    /// timestamp clock, read once for the whole batch; the records themselves are left untouched. For such a
    /// record type the batch is copied to carry the timestamps, so the record type must then be
    /// copy-constructible.
    ///
    /// Accepts any contiguous, sized range of records (see CreateAll), so `dm.UpdateAll(records)` works
    /// without an explicit std::span wrapper. Non-contiguous ranges are rejected at compile time.
    ///
    /// @tparam Records A contiguous range whose element type is the record type to update (with a primary key).
    /// @param records The records to update. An empty range is a no-op.
    template <std::ranges::range Records>
    void UpdateAll(Records const& records);

    /// Deletes the record from the database.
    ///
    /// The record is identified by its primary key(s). The row is removed from the backing table.
    ///
    /// @tparam Record The record type to delete. It must have a primary key: without one there is no
    ///                condition to delete by, and the statement would remove every row.
    /// @param record  The record to delete. Its primary key field(s) identify the row to remove.
    /// @return The number of rows deleted (typically 1 if the record was found, 0 otherwise).
    template <typename Record>
        requires HasPrimaryKey<Record>
    std::size_t Delete(Record const& record);

    /// Constructs an SQL query builder for the given table name.
    SqlQueryBuilder FromTable(std::string_view tableName)
    {
        return _connection.Query(tableName);
    }

    /// Checks if the record has any modified fields.
    ///
    /// @tparam Record The record type to inspect.
    /// @param record  The record to check.
    /// @return True if at least one field has been modified since the record was last loaded or saved.
    template <typename Record>
    bool IsModified(Record const& record) const noexcept;

    /// Enum to set the modified state of a record.
    enum class ModifiedState : uint8_t
    {
        Modified,
        NotModified
    };

    /// Sets the modified state of the record after receiving from the database.
    /// This marks all fields as not modified.
    ///
    /// @tparam state  The target modified state for all fields (Modified or NotModified).
    /// @tparam Record The record type whose fields are to be updated.
    /// @param record  The record whose field modification flags are set to @p state.
    template <ModifiedState state, typename Record>
    void SetModifiedState(Record& record) noexcept;

    /// Loads all direct relations to this record.
    ///
    /// @tparam Record The record type whose relation fields are to be populated.
    /// @param record  The record whose BelongsTo, HasMany, HasOneThrough, and HasManyThrough fields are loaded.
    template <typename Record>
    void LoadRelations(Record& record);

    /// Configures the auto loading of relations for the given record.
    ///
    /// This means, that no explicit loading of relations is required.
    /// The relations are automatically loaded when accessed.
    ///
    /// @tparam Record The record type to configure auto-loading for.
    /// @param record  The record whose relation fields are set up to load lazily on first access.
    template <typename Record>
    void ConfigureRelationAutoLoading(Record& record);

    /// Helper function that allow to execute query directly via data mapper
    /// and get scalar result without need to create SqlStatement manually
    ///
    /// @tparam T             The scalar type of the expected result value.
    /// @param sqlQueryString The SQL query string to execute.
    /// @return The first column of the first result row cast to T, or std::nullopt if the query returns no rows.
    template <typename T>
    [[nodiscard]] std::optional<T> Execute(std::string_view sqlQueryString);

    // --------------------------------------------------------------------------------------------
    // Asynchronous (C++23 coroutine) API.
    //
    // Each method offloads its synchronous counterpart to the connection's async backend — a
    // worker thread, serialized per connection — and resumes the awaiting coroutine on the app's
    // resume scheduler. Call SqlConnection::EnableAsync(...) on the underlying connection (or use a
    // pool that stamps it) before invoking any of these. Definitions live in
    // Async/DataMapperAsync.hpp (included at the end of this header).
    //
    // Methods taking a Record& / Record const& capture the record BY REFERENCE, and dereference it
    // on a worker thread when the returned Task is awaited. The caller must keep the record alive —
    // and must not mutate or move it — for the entire duration of the co_await (i.e. until the
    // awaiting coroutine resumes), not merely until the call returns. Destroying, moving, or mutating
    // it before the co_await resumes is a use-after-free / data race. The idiomatic, safe form keeps
    // the whole expression in the co_await: `co_await dm.UpdateAsync(record);`.

    /// Asynchronously inserts @p record, updating its primary key in place. @see Create.
    template <DataMapperOptions QueryOptions = {}, typename Record>
    [[nodiscard]] Async::Task<RecordPrimaryKeyType<Record>> CreateAsync(Record& record);

    /// Asynchronously queries a single record by its primary key(s). @see QuerySingle.
    ///
    /// This is the asynchronous shorthand for a primary-key lookup; for anything else use the fluent
    /// builder returned by QueryAsync<Record>() (whose finishers also return an Async::Task). Note there
    /// is deliberately no QueryAsync(string)/QueryAsync(ComposedQuery) — that is what the builder is for.
    template <typename Record, DataMapperOptions QueryOptions = {}, typename... PrimaryKeyTypes>
    [[nodiscard]] Async::Task<std::optional<Record>> QuerySingleAsync(PrimaryKeyTypes... primaryKeys);

    /// Asynchronously updates @p record's modified fields. @see Update.
    template <typename Record>
    [[nodiscard]] Async::Task<void> UpdateAsync(Record& record);

    /// Asynchronously deletes @p record. @see Delete.
    template <typename Record>
        requires HasPrimaryKey<Record>
    [[nodiscard]] Async::Task<std::size_t> DeleteAsync(Record const& record);

    /// Asynchronously loads @p record's relations. @see LoadRelations.
    template <typename Record>
    [[nodiscard]] Async::Task<void> LoadRelationsAsync(Record& record);

  private:
    // The fluent query builders drive the batched relation preloading (`With<>()`), which is an
    // internal entry point rather than part of the mapper's public surface.
    template <typename BuilderRecord, typename Derived, DataMapperOptions BuilderQueryOptions>
    friend class SqlCoreDataMapperQueryBuilder;

    friend void detail::AdoptRelationLoadSource(DataMapper& dataMapper,
                                                std::shared_ptr<detail::RelationLoadSource> source) noexcept;

    /// The source this mapper's relation auto-loaders borrow from (see @ref detail::RelationLoadSource).
    ///
    /// Chosen on first use unless adopted from a pool: the process-wide pool when this mapper is
    /// connected from the current default connect info, otherwise a source that reconnects from
    /// this mapper's own connect info, so that relations load from the database the record was
    /// read from. A mapper on a private in-memory SQLite database, which no other connection reaches,
    /// gets a source that refuses every load.
    ///
    /// @return The source; never null.
    [[nodiscard]] LIGHTWEIGHT_API std::shared_ptr<detail::RelationLoadSource> const& RelationLoadSourceForLoaders();

    /// Runs @p query and hands each row to @p each as an auto-loading @p Record, reusing one instance.
    ///
    /// Backs the streaming @c Each() of the relation loaders. Runs on this mapper's own statement,
    /// which is safe because the loaders only ever call it on a mapper borrowed for that one load.
    ///
    /// @param query The query to run.
    /// @param each Called once per row.
    /// @param inputParameters Bound to the query's parameters.
    template <typename Record, typename QueryText, typename Callable, typename... InputParameters>
    void StreamRecords(QueryText const& query, Callable const& each, InputParameters const&... inputParameters);

    /// Runs one relation load on a mapper borrowed from @p source, reporting every failure as a
    /// @ref RelationError rather than an exception: an unusable source as whatever @c Borrow() reports,
    /// a failing query as @ref RelationError::QueryFailed (its diagnostic goes to @c SqlLogger).
    ///
    /// @param source Where the load borrows its mapper from.
    /// @param load Runs the query on the borrowed mapper and returns its result.
    /// @return What @p load returned, or why the load did not happen.
    template <typename Load>
    static auto RunRelationLoad(detail::RelationLoadSource& source, Load const& load)
        -> RelationResult<std::invoke_result_t<Load const&, DataMapper&>>;

    /// @ref RunRelationLoad for the streaming @c Each() loaders. An exception thrown by the caller's
    /// @p each callback is not a failed load: it propagates unchanged instead of being reported.
    ///
    /// @param source Where the load borrows its mapper from.
    /// @param each The caller's per-record callback.
    /// @param stream Runs the query on the borrowed mapper, calling the callback it is given per row.
    /// @return Nothing, or why the load did not happen.
    template <typename Each, typename Stream>
    static RelationResult<void> RunRelationStream(detail::RelationLoadSource& source,
                                                  Each const& each,
                                                  Stream const& stream);

    /// @return @p record, or @ref RelationError::NotFound for a null one.
    template <typename Record>
    static RelationResult<std::shared_ptr<Record>> NotFoundIfNull(std::shared_ptr<Record> record)
    {
        if (!record)
            return std::unexpected { RelationError::NotFound };
        return record;
    }

    /// Builds the comma-separated, fully-qualified (`"Table"."Column"`) field list for @p Record.
    ///
    /// Shared by @c Query and @c QueryAsync so the SELECT projection is produced in exactly one place.
    ///
    /// @tparam Record The record type whose members are enumerated.
    /// @return The field list usable as the projection of a SELECT statement.
    template <typename Record>
    [[nodiscard]] static std::string BuildFullyQualifiedFieldList()
    {
        std::string fields;
        EnumerateRecordMembers<Record>([&fields]<size_t I, typename FieldType>() {
            // Relations (HasMany, HasManyThrough, HasOneThrough, ...) have no column of their own.
            if constexpr (RecordColumnMember<FieldType>)
            {
                if (!fields.empty())
                    fields += ", ";
                fields += SqlQueryFormatter::QuoteColumnOfTable(RecordTableName<Record>, FieldNameAt<I, Record>);
            }
        });
        return fields;
    }

    /// @brief Queries a single record from the database based on the given query.
    ///
    /// @param selectQuery The SQL select query to execute.
    /// @param args The input parameters for the query.
    ///
    /// @return The record if found, otherwise std::nullopt.
    template <typename Record, typename... Args>
    std::optional<Record> QuerySingle(SqlSelectQueryBuilder selectQuery, Args&&... args);

    template <typename Record, typename ValueType>
    void SetId(Record& record, ValueType&& id);

    template <typename Record, size_t InitialOffset = 1>
    Record& BindOutputColumns(Record& record, SqlResultCursor& cursor);

    template <typename ElementMask, typename Record, size_t InitialOffset = 1>
    Record& BindOutputColumns(Record& record, SqlResultCursor& cursor);

    template <typename FieldType>
    std::optional<typename FieldType::ReferencedRecord> LoadBelongsTo(FieldType::ValueType value);

    /// Loads the record of a BelongsTo again. The field is unloaded afterwards when there is no record any more.
    template <typename FieldType>
    void ReloadBelongsTo(FieldType& field);

    /// Queries the record referenced by a composite foreign key, without touching the relation itself.
    ///
    /// Shared by the eager path (`LoadCompositeForeignKey`) and the lazy loader installed by
    /// `ConfigureRelationAutoLoading`, so both resolve a missing target row and wrap a found one the
    /// same way instead of maintaining two copies of that logic.
    ///
    /// Takes the already-permuted key values rather than the owning record itself: the lazy loader
    /// must evaluate `FieldType::OrderedValuesOf()` while the record is known to be live (at
    /// `ConfigureRelationAutoLoading` time) and capture the resulting values by value, not a pointer to
    /// the record - a `std::optional<Record>` returned by value from a query method is not guaranteed to
    /// stay at the same address (NRVO is not mandated by the standard, and does not reliably apply to
    /// every such function in practice), so a captured pointer can dangle by the time the loader runs.
    ///
    /// @param keys The foreign key values, in the referenced record's member order.
    /// @return The referenced record, or `nullptr` if no matching row exists.
    template <typename FieldType>
    std::shared_ptr<typename FieldType::ReferencedRecord> LoadCompositeForeignKeyRecord(
        FieldType::OrderedValueType const& keys);

    /// Eagerly loads the record referenced by a composite foreign key.
    ///
    /// @param record The record holding the foreign key.
    /// @param field The relation to fill.
    template <typename Record, typename FieldType>
    void LoadCompositeForeignKey(Record const& record, FieldType& field);

    template <typename Record, typename OtherRecord, auto InverseSelector>
    void LoadHasMany(Record& record, HasMany<OtherRecord, InverseSelector>& field);

    /// @brief Eagerly resolves one relation for a whole batch of records, in a bounded number of queries.
    ///
    /// This is the engine behind `Query<Record>().With<&Record::relation>()`. Where the lazy loaders
    /// installed by `ConfigureRelationAutoLoading()` issue one query per record touched - the N+1 - this
    /// issues one query per chunk of the batch (see `SqlQueryFormatter::MaxInPredicateValues()`) and
    /// distributes the resulting rows into the records in memory.
    ///
    /// The batch is addressed by pointer rather than as a contiguous range: past the first level of
    /// a relation path the targets are not contiguous - every owner holds its own copy of a
    /// `BelongsTo` target, and a `HasMany` list holds `shared_ptr`s - so only their addresses can be
    /// gathered. `SqlCoreDataMapperQueryBuilder::RunRelationPreloaders()` adapts a freshly
    /// materialized result set onto this.
    ///
    /// @tparam Record     The record type owning the relation.
    /// @tparam FieldIndex Member index, within @p Record, of the relation to load.
    /// @param records     The batch to resolve the relation for.
    template <typename Record, size_t FieldIndex>
    void PreloadRelation(std::span<Record* const> records);

    /// Batch counterpart of `LoadBelongsTo`: one query per chunk of distinct foreign keys.
    /// @see PreloadRelation
    template <typename Record, size_t FieldIndex>
    void PreloadBelongsTo(std::span<Record* const> records);

    /// Batch counterpart of `LoadHasMany`: one query per chunk of owner primary keys, then the rows
    /// are grouped by the inverse foreign key and handed to each owner.
    /// @see PreloadRelation
    template <typename Record, size_t FieldIndex>
    void PreloadHasMany(std::span<Record* const> records);

    /// @brief Eagerly resolves a *path* of relations, one bounded set of queries per level.
    ///
    /// Backs `Query<Record>().With<&Track::album, &Album::artist>()`: the first relation is resolved
    /// for the whole batch, the loaded targets are then gathered and the next relation resolved for
    /// all of them at once, and so on. Every level costs a constant number of queries, so a two-level
    /// path over any number of records is three queries in total.
    ///
    /// @tparam Record       The record type owning the first relation of the path.
    /// @tparam FieldIndex   Member index, within @p Record, of the first relation.
    /// @tparam RestOfPath   The remaining relations, each a member of the preceding target type.
    /// @param records       The batch to resolve the path for.
    template <typename Record, size_t FieldIndex, auto... RestOfPath>
    void PreloadRelationPath(std::span<Record* const> records);

    /// @brief Eagerly resolves *every* supported relation reachable within @p Depth levels.
    ///
    /// Backs `DataMapperOptions { .eagerLoadDepth = N }`. Each level costs a bounded number of
    /// queries per relation, never one per record. `HasOneThrough`, `HasManyThrough` and
    /// `CompositeForeignKey` are skipped and keep loading on demand.
    ///
    /// @tparam Record The record type whose relations are resolved.
    /// @tparam Depth  Remaining levels to descend; `0` stops the recursion, which is what keeps a
    ///                cyclic relation graph (a self-referencing record, or A -> B -> A) from
    ///                instantiating forever.
    /// @param records The batch to resolve the relations for.
    template <typename Record, size_t Depth>
    void PreloadAllRelations(std::span<Record* const> records);

    /// Appends the addresses of the records loaded into relation @p FieldIndex of every record in
    /// @p records, so the next level of a path can be resolved for all of them at once.
    ///
    /// @tparam Record     The record type owning the relation.
    /// @tparam FieldIndex Member index, within @p Record, of the relation to walk into.
    /// @param records     The batch to collect from.
    /// @return The loaded targets; records whose relation is unloaded or NULL contribute nothing.
    template <typename Record, size_t FieldIndex>
    [[nodiscard]] static auto CollectRelationTargets(std::span<Record* const> records);

    template <typename ReferencedRecord, typename ThroughSpec, typename Record, auto OwnerSelector, auto ThroughSelector>
    void LoadHasOneThrough(Record& record,
                           HasOneThrough<ReferencedRecord, ThroughSpec, OwnerSelector, ThroughSelector>& field);

    template <typename ReferencedRecord, typename ThroughSpec, typename Record, auto OwnerSelector, auto ReferencedSelector>
    void LoadHasManyThrough(Record& record,
                            HasManyThrough<ReferencedRecord, ThroughSpec, OwnerSelector, ReferencedSelector>& field);

    template <typename Record, typename OtherRecord, auto InverseSelector, typename Callable>
    void CallOnHasMany(Record& record, Callable const& callback);

    template <typename OwnerRecord, typename OtherRecord, auto InverseSelector>
    SqlSelectQueryBuilder BuildHasManySelectQuery();

    /// @brief Builds a `SELECT <all storage columns> FROM <table of @p Record>`, without any predicate.
    ///
    /// The starting point for the batched relation queries, which add their own `WHERE ... IN (...)`.
    ///
    /// @tparam Record The record type whose table and columns are selected.
    /// @return The select query builder, ready for further clauses.
    template <typename Record>
    SqlSelectQueryBuilder BuildRecordSelectQuery();

    template <typename ReferencedRecord, typename ThroughRecord, typename Record, auto OwnerSelector, auto ThroughSelector>
    SqlSelectQueryBuilder BuildHasOneThroughSelectQuery();

    template <typename ReferencedRecord,
              typename ThroughRecord,
              typename Record,
              auto OwnerSelector,
              auto ReferencedSelector>
    SqlSelectQueryBuilder BuildHasManyThroughSelectQuery();

    template <typename ReferencedRecord,
              typename ThroughRecord,
              typename Record,
              auto OwnerSelector,
              auto ReferencedSelector,
              typename Callable>
    void CallOnHasManyThrough(Record& record, Callable const& callback);

    template <typename ReferencedRecord,
              typename ThroughRecord,
              typename Record,
              auto OwnerSelector,
              auto ReferencedSelector,
              typename PKValue,
              typename Callable>
    void CallOnHasManyThroughByPK(PKValue const& pkValue, Callable const& callback);

    template <typename ReferencedRecord,
              typename ThroughRecord,
              typename Record,
              auto OwnerSelector,
              auto ThroughSelector,
              typename PKValue>
    std::shared_ptr<ReferencedRecord> LoadHasOneThroughByPK(PKValue const& pkValue);

    enum class PrimaryKeySource : std::uint8_t
    {
        Record,
        Override,
    };

    /// When a new value is generated for an AutoAssign primary key member.
    enum class KeyGeneration : std::uint8_t
    {
        /// Only when the record holds no key yet.
        WhenUnset,
        /// Always, e.g. for a copy, which must not take over the key of its original.
        Always,
    };

    /// Which auto-maintained timestamp fields (see @ref FieldTimestamp) a write sets to the current time.
    enum class TimestampFill : std::uint8_t
    {
        /// No field: the record's own values are written (e.g. Create() already stamped the record).
        None,
        /// Every timestamp field that holds no value (inserts).
        Unset,
        /// Every timestamp field, whatever it holds (CreateCopyOf(): the copy is a new row).
        All,
        /// Every UpdatedAt field, whatever it holds (UpdateAll()).
        UpdatedAt,
    };

    /// Whether a write that fills timestamps as @p Fill says writes the current time into @p field.
    template <TimestampFill Fill, typename FieldType>
    [[nodiscard]] static constexpr bool FillsTimestamp(FieldType const& field) noexcept;

    /// Sets the timestamp fields of @p record that @p Fill selects to @p now.
    template <TimestampFill Fill, typename Record>
    static void StampTimestamps(Record& record, SqlDateTime const& now);

    /// Sets the UpdatedAt fields of @p record to the current time, for an update, if the update writes anything else.
    template <typename Record>
    void StampTimestampsForUpdate(Record& record) const;

    /// Returns a copy of @p records whose timestamp fields selected by @p Fill hold the current time.
    template <TimestampFill Fill, typename Record>
    [[nodiscard]] std::vector<Record> CopyWithTimestamps(std::span<Record const> records) const;

    /// Batch-inserts @p records as given (the body of CreateAll()).
    template <typename Record>
    void InsertBatch(std::span<Record const> records);

    /// Batch-updates @p records as given (the body of UpdateAll()).
    template <typename Record>
    void UpdateBatch(std::span<Record const> records);

    /// Writes the modified fields of @p record, or nothing if none is.
    template <typename Record>
    void UpdateModifiedFields(Record const& record);

    template <typename Record>
    std::optional<RecordPrimaryKeyType<Record>> GenerateAutoAssignPrimaryKey(
        Record const& record, KeyGeneration generation = KeyGeneration::WhenUnset);

    /// Prepares @p insertSql, together with reading the generated key where the dialect can do that in one statement.
    /// @return Whether the statement returns the key.
    template <typename Record>
    bool PrepareInsert(std::string const& insertSql);

    template <PrimaryKeySource UsePkOverride, TimestampFill Fill, typename Record>
    RecordPrimaryKeyType<Record> CreateInternal(
        Record const& record,
        std::optional<std::conditional_t<std::is_void_v<RecordPrimaryKeyType<Record>>, int, RecordPrimaryKeyType<Record>>>
            pkOverride = std::nullopt);

    /// Moves @p other's connection out, after releasing @p other's statement: its handle lives on that
    /// connection, and once the connection has moved, the moved-from statement can no longer free it.
    static SqlConnection TakeConnection(DataMapper& other) noexcept
    {
        other._stmt = SqlStatement(std::nullopt);
        return std::move(other._connection);
    }

    SqlConnection _connection;
    SqlStatement _stmt;
    std::shared_ptr<detail::RelationLoadSource> _relationLoadSource;
    TimestampClock _timestampClock;
};

inline void detail::AdoptRelationLoadSource(DataMapper& dataMapper, std::shared_ptr<RelationLoadSource> source) noexcept
{
    dataMapper._relationLoadSource = std::move(source);
}

// ------------------------------------------------------------------------------------------------

namespace detail
{
    /// Whether @p T is a column type whose buffer may have to grow while fetching (e.g. a string long
    /// enough to be truncated into the initially bound buffer): every string and binary type whose
    /// binder binds a growable buffer, and a @c std::optional of one.
    ///
    /// @tparam T The *value* type of the column, i.e. `Field<...>::ValueType`, never the `Field<...>`
    ///           wrapper itself.
    template <typename T>
    inline constexpr bool IsGrowableColumnType =
        detail::OneOf<T, std::string, std::wstring, std::u8string, std::u16string, std::u32string, SqlText, SqlBinary>
        || IsSqlDynamicString<T> || IsSqlDynamicBinary<T>;

    template <typename T>
    inline constexpr bool IsGrowableColumnType<std::optional<T>> = IsGrowableColumnType<T>;

    /// Whether a single output column of value type @p T can safely be bound up front.
    ///
    /// Takes the column's *value* type, not a `Field<...>` wrapper: the sole caller projects a single
    /// field and only has `ReferencedFieldTypeOf<Field>` (the ValueType) to hand. This previously
    /// took the wrapper and gated its whole body on `if constexpr (IsField<FieldType>)`, which a
    /// ValueType never satisfies - so it silently answered "safe to bind" for every type, including
    /// the growable ones it exists to exclude.
    ///
    /// @tparam T The column's value type.
    /// @param readsBoundColumnsAgain The connection's SqlConnection::ReadsBoundColumnsAgain().
    /// @return `true` if the column may be bound with `BindOutputColumn`, `false` if it has to be read
    ///         per row with `GetColumn` instead.
    template <typename T>
    constexpr bool CanSafelyBindOutputColumn(bool readsBoundColumnsAgain) noexcept
    {
        // A growable column's value can be longer than its bound buffer, and the binder then reads it again
        // with SQLGetData. A driver without SQL_GD_BOUND (MS SQL Server) refuses that, so such a value would
        // fail the fetch, and a buffer of the column's declared length would be kept per record: read these
        // columns per row instead, which sizes each value to itself.
        return readsBoundColumnsAgain || !IsGrowableColumnType<T>;
    }

    /// Whether every output column of @p Record can safely be bound up front.
    ///
    /// The record-wide counterpart of @ref CanSafelyBindOutputColumn: one growable member is enough to
    /// force the whole record onto the per-row `GetColumn` path.
    ///
    /// @tparam Record The record being fetched.
    /// @param readsBoundColumnsAgain The connection's SqlConnection::ReadsBoundColumnsAgain().
    /// @return `true` if the columns may be bound with `BindOutputColumns`.
    template <DataMapperRecord Record>
    constexpr bool CanSafelyBindOutputColumns(bool readsBoundColumnsAgain) noexcept
    {
        if (readsBoundColumnsAgain)
            return true;

        bool result = true;
        EnumerateRecordMembers<Record>([&result]<size_t I, typename Field>() {
            // Known types that MAY require growing due to truncation. Every member that
            // BindAllOutputColumnsWithOffset() binds counts, not only a Field.
            if constexpr (IsField<Field> || IsBelongsTo<Field>)
                result = result && !IsGrowableColumnType<typename Field::ValueType>;
            else if constexpr (SqlOutputColumnBinder<Field>)
                result = result && !IsGrowableColumnType<Field>;
        });
        return result;
    }

    template <typename Record>
    void BindAllOutputColumnsWithOffset(SqlResultCursor& reader, Record& record, SqlColumnIndex startOffset)
    {
        EnumerateRecordMembers(record, [reader = &reader, i = startOffset]<size_t I, typename Field>(Field& field) mutable {
            if constexpr (IsField<Field>)
            {
                reader->BindOutputColumn(i++, &field.MutableValue());
            }
            else if constexpr (IsBelongsTo<Field>)
            {
                reader->BindOutputColumn(i++, &field.MutableValue());
            }
            else if constexpr (SqlOutputColumnBinder<Field>)
            {
                reader->BindOutputColumn(i++, &field);
            }
        });
    }

    template <typename Record>
    void BindAllOutputColumns(SqlResultCursor& reader, Record& record)
    {
        BindAllOutputColumnsWithOffset(reader, record, 1);
    }

    /// @brief Requested rows per SQLFetchScroll round-trip for the native row-wise fetch fast path. The
    /// statement clamps this to a memory budget, so it is an upper bound, not a guarantee.
    inline constexpr std::size_t kDefaultRowArrayFetchDepth = 1024;

    /// @brief Mutable-reference output accessor for member @p I that is a Field/BelongsTo: yields the
    /// field's mutable value so the row-wise fetch path binds the result column in place. The read-side
    /// counterpart of @ref FieldValueAccessor.
    template <std::size_t I>
    struct MutableFieldValueAccessor
    {
        template <typename Record>
        decltype(auto) operator()(Record& record) const
        {
            return GetRecordMemberAt<I>(record).MutableValue();
        }
    };

    /// @brief The mutable value type bound for member @p FieldType on the row-wise fetch path (the type
    /// the result column materializes into).
    template <typename FieldType>
    using RowWiseColumnValueType = std::remove_cvref_t<decltype(std::declval<FieldType&>().MutableValue())>;

    /// @return Whether @p FieldType maps to a result column on the bound-output path (Field, BelongsTo, or
    /// a directly-bindable member) — mirrors the classification in @ref BindAllOutputColumnsWithOffset.
    template <typename FieldType>
    constexpr bool RowWiseIsColumn()
    {
        return IsField<FieldType> || IsBelongsTo<FieldType> || SqlOutputColumnBinder<FieldType>;
    }

    /// @return Whether @p FieldType is acceptable on the row-wise fetch path: either it is not a result
    /// column (a relation member, which is not bound) or it is a column whose value type is
    /// @ref SqlRowWiseFetchableColumn. Directly-bindable non-Field members are conservatively rejected
    /// (their value would need a separate accessor shape) so such records fall back to the per-row path.
    template <typename FieldType>
    constexpr bool RowWiseColumnAcceptable()
    {
        if constexpr (IsField<FieldType> || IsBelongsTo<FieldType>)
            return SqlRowWiseFetchableColumn<RowWiseColumnValueType<FieldType>>;
        else if constexpr (SqlOutputColumnBinder<FieldType>)
            return false;
        else
            return true; // relation / non-column member: not bound, imposes no constraint
    }

    template <typename Record, std::size_t... Is>
    constexpr bool CanRowWiseFetchRecordImpl(std::index_sequence<Is...> /*indices*/)
    {
        // The row-strided indicator slots are addressed at i * sizeof(Record); they must stay SqlIndicator
        // aligned, so sizeof(Record) must be a multiple of alignof(SqlIndicator) (mirrors the write-side
        // indicatorAlignmentSatisfied precondition).
        return (sizeof(Record) % alignof(SqlIndicator) == 0)
               && (RowWiseColumnAcceptable<RecordMemberTypeOf<Is, Record>>() && ...)
               && (RowWiseIsColumn<RecordMemberTypeOf<Is, Record>>() || ...);
    }

    /// @brief Whether @p Record can be materialized via the native row-wise array-fetch fast path: every
    /// result column is a Field/BelongsTo of a @ref SqlRowWiseFetchableColumn type, there is at least one
    /// column, and the record size keeps the row-strided indicators aligned. Records that fail this fall
    /// back to the per-row @c SQLFetch path, with identical results.
    template <typename Record>
    constexpr bool CanRowWiseFetchRecord()
    {
        return CanRowWiseFetchRecordImpl<Record>(std::make_index_sequence<RecordMemberCount<Record>> {});
    }

    /// Returns a one-element accessor tuple for member @p I when it is a bound result column, else an empty
    /// tuple — flattened via tuple_cat so the accessor pack matches the bound column set and order exactly.
    template <std::size_t I, typename Record>
    auto MakeOutputColumnAccessor()
    {
        using FieldType = RecordMemberTypeOf<I, Record>;
        if constexpr (IsField<FieldType> || IsBelongsTo<FieldType>)
            return std::tuple<MutableFieldValueAccessor<I>> {};
        else
            return std::tuple<> {};
    }

    /// @brief Materializes the whole result set into @p records via @ref SqlStatement::FetchAllRowWise,
    /// building one mutable value accessor per bound result column (same set and order as
    /// @ref BindAllOutputColumnsWithOffset). Precondition: @ref CanRowWiseFetchRecord<Record>().
    template <typename Record>
    void ReadAllRowWise(SqlResultCursor& reader, std::vector<Record>* records)
    {
        [&]<std::size_t... Is>(std::index_sequence<Is...>) {
            std::apply(
                [&](auto const&... accessors) {
                    reader.FetchAllRowWise(*records, kDefaultRowArrayFetchDepth, accessors...);
                },
                std::tuple_cat(MakeOutputColumnAccessor<Is, Record>()...));
        }(std::make_index_sequence<RecordMemberCount<Record>> {});
    }

    /// @return Whether @p FieldType is a result column whose value is a char fixed-capacity string (or a
    /// @c std::optional of one). Such columns are array-bound narrow (SQL_C_CHAR), which only round-trips
    /// byte-exact where @ref SqlConnection::RoundTripsNarrowTextByteExact holds.
    template <typename FieldType>
    constexpr bool ColumnIsNarrowFixedString()
    {
        if constexpr (IsField<FieldType> || IsBelongsTo<FieldType>)
        {
            using V = RowWiseColumnValueType<FieldType>;
            if constexpr (SqlIsStdOptional<V>)
                return IsSqlFixedString<typename V::value_type>;
            else
                return IsSqlFixedString<V>;
        }
        else
            return false;
    }

    template <typename Record, std::size_t... Is>
    constexpr bool RecordHasNarrowFixedStringColumnImpl(std::index_sequence<Is...> /*indices*/)
    {
        return (ColumnIsNarrowFixedString<RecordMemberTypeOf<Is, Record>>() || ...);
    }

    /// @brief Whether @p Record has any char fixed-capacity-string result column. Such records take the
    /// row-wise fetch fast path only on backends that round-trip narrow text byte-exact; elsewhere they
    /// fall back to the per-row (wide) path. See @ref SqlConnection::RoundTripsNarrowTextByteExact.
    template <typename Record>
    constexpr bool RecordHasNarrowFixedStringColumn()
    {
        return RecordHasNarrowFixedStringColumnImpl<Record>(std::make_index_sequence<RecordMemberCount<Record>> {});
    }

    /// @brief Whether narrow text array-bound as @c SQL_C_CHAR round-trips byte-exact on @p serverType with
    /// @p narrowTextBinding (see @ref SqlConnection::RoundTripsNarrowTextByteExact).
    inline bool NarrowTextBindsInPlace(SqlServerType serverType, NarrowTextBinding narrowTextBinding) noexcept
    {
        return SqlConnection::RoundTripsNarrowTextByteExact(serverType) && narrowTextBinding == NarrowTextBinding::Narrow;
    }

    /// @return Whether @p FieldType is a result column whose binder stages its value on a driver that does
    /// not convert its C type over the full range (see @ref SqlColumnMayStage).
    template <typename FieldType>
    constexpr bool ColumnMayStage()
    {
        if constexpr (IsField<FieldType> || IsBelongsTo<FieldType>)
            return SqlColumnMayStage<RowWiseColumnValueType<FieldType>>();
        else
            return false;
    }

    /// @brief Whether any of @p Record's members @p Is is a column whose binder may stage (see ColumnMayStage()).
    template <typename Record, std::size_t... Is>
    constexpr bool RecordHasStagedColumnImpl(std::index_sequence<Is...> /*indices*/)
    {
        return (ColumnMayStage<RecordMemberTypeOf<Is, Record>>() || ...);
    }

    /// @brief Whether @p Record has a result column whose binder stages its value on some drivers. The
    /// row-wise fetch binds such a column in place, so on such a driver the record is read per row.
    template <typename Record>
    constexpr bool RecordHasStagedColumn()
    {
        return RecordHasStagedColumnImpl<Record>(std::make_index_sequence<RecordMemberCount<Record>> {});
    }

    /// @brief Whether @p Record may use the row-wise fetch fast path on @p driver and @p serverType: it is row-wise
    /// fetchable, the driver supports row-array fetch (the native SQLite3 driver has none), and any narrow fixed-string
    /// column round-trips byte-exact there. Single runtime gate composed from connection capabilities + the compile-time
    /// record shape, so business logic never branches on the server type directly.
    template <typename Record>
    bool CanRowWiseFetchOn(SqlDriverId driver, SqlServerType serverType, NarrowTextBinding narrowTextBinding)
    {
        if constexpr (!CanRowWiseFetchRecord<Record>())
            return false;
        else
            return SqlConnection::SupportsNativeRowArrayFetch(driver, serverType)
                   && (!RecordHasNarrowFixedStringColumn<Record>() || NarrowTextBindsInPlace(serverType, narrowTextBinding))
                   && (!RecordHasStagedColumn<Record>() || ConvertsNarrowIntegerCTypes(serverType));
    }

    // --- Two-record tuple (JOIN) fast path ----------------------------------------------------------

    /// @brief Mutable-reference output accessor for member @p I of the @p TupleIndex-th sub-record of a
    /// @c std::tuple result row; yields that field's mutable value so a JOIN result binds in place.
    template <std::size_t TupleIndex, std::size_t I>
    struct MutableTupleFieldAccessor
    {
        template <typename TupleType>
        decltype(auto) operator()(TupleType& row) const
        {
            return GetRecordMemberAt<I>(std::get<TupleIndex>(row)).MutableValue();
        }
    };

    template <typename First, typename Second, std::size_t... Fs, std::size_t... Ss>
    constexpr bool CanRowWiseFetchTupleImpl(std::index_sequence<Fs...> /*firstIndices*/,
                                            std::index_sequence<Ss...> /*secondIndices*/)
    {
        return (sizeof(std::tuple<First, Second>) % alignof(SqlIndicator) == 0)
               && (RowWiseColumnAcceptable<RecordMemberTypeOf<Fs, First>>() && ...)
               && (RowWiseColumnAcceptable<RecordMemberTypeOf<Ss, Second>>() && ...)
               && ((RowWiseIsColumn<RecordMemberTypeOf<Fs, First>>() || ...)
                   || (RowWiseIsColumn<RecordMemberTypeOf<Ss, Second>>() || ...));
    }

    /// @brief Whether a @c std::tuple<First,Second> JOIN row can be materialized via the row-wise fetch
    /// fast path: both sub-records' columns are row-bindable and the combined row size keeps the
    /// row-strided indicators aligned.
    template <typename First, typename Second>
    constexpr bool CanRowWiseFetchTuple()
    {
        return CanRowWiseFetchTupleImpl<First, Second>(std::make_index_sequence<RecordMemberCount<First>> {},
                                                       std::make_index_sequence<RecordMemberCount<Second>> {});
    }

    /// @brief Whether a @c std::tuple<First,Second> JOIN row may use the row-wise fetch fast path on
    /// @p serverType (row-wise fetchable + driver supports row-array fetch + any narrow fixed-string
    /// column round-trips byte-exact there). The tuple counterpart of @ref CanRowWiseFetchOn.
    template <typename First, typename Second>
    bool CanRowWiseFetchTupleOn(SqlDriverId driver, SqlServerType serverType, NarrowTextBinding narrowTextBinding)
    {
        if constexpr (!CanRowWiseFetchTuple<First, Second>())
            return false;
        else
            return SqlConnection::SupportsNativeRowArrayFetch(driver, serverType)
                   && ((!RecordHasNarrowFixedStringColumn<First>() && !RecordHasNarrowFixedStringColumn<Second>())
                       || NarrowTextBindsInPlace(serverType, narrowTextBinding))
                   && ((!RecordHasStagedColumn<First>() && !RecordHasStagedColumn<Second>())
                       || ConvertsNarrowIntegerCTypes(serverType));
    }

    /// Accessor tuple for member @p I of the @p TupleIndex-th sub-record, or empty for non-columns.
    template <std::size_t TupleIndex, std::size_t I, typename SubRecord>
    auto MakeTupleColumnAccessor()
    {
        using FieldType = RecordMemberTypeOf<I, SubRecord>;
        if constexpr (IsField<FieldType> || IsBelongsTo<FieldType>)
            return std::tuple<MutableTupleFieldAccessor<TupleIndex, I>> {};
        else
            return std::tuple<> {};
    }

    /// @brief Materializes a two-record JOIN result set into @p records via row-wise array fetch. The
    /// accessor pack is First's columns followed by Second's, matching the column order of
    /// @ref BindAllOutputColumnsWithOffset's offset scheme. Precondition: @ref CanRowWiseFetchTuple.
    template <typename First, typename Second>
    void ReadAllRowWiseTuple(SqlResultCursor& reader, std::vector<std::tuple<First, Second>>* records)
    {
        [&]<std::size_t... Fs, std::size_t... Ss>(std::index_sequence<Fs...>, std::index_sequence<Ss...>) {
            std::apply(
                [&](auto const&... accessors) {
                    reader.FetchAllRowWise(*records, kDefaultRowArrayFetchDepth, accessors...);
                },
                std::tuple_cat(MakeTupleColumnAccessor<0, Fs, First>()..., MakeTupleColumnAccessor<1, Ss, Second>()...));
        }(std::make_index_sequence<RecordMemberCount<First>> {}, std::make_index_sequence<RecordMemberCount<Second>> {});
    }

    // when we iterate over all columns using element mask
    // indexes of the mask corresponds to the indexe of the field
    // inside the structure, not inside the SQL result set
    template <typename ElementMask, typename Record>
    void GetAllColumns(SqlResultCursor& reader, Record& record, SqlColumnIndex indexFromQuery = 0)
    {
        EnumerateRecordMembers<ElementMask>(
            record, [reader = &reader, &indexFromQuery]<size_t I, typename Field>(Field& field) mutable {
                // Only members that map onto a column consume a result set index — relations
                // (HasMany, HasManyThrough, HasOneThrough, ...) are not part of the projection.
                //
                // The projection side (RecordColumnMember, see SqlSelectQueryBuilder::Fields and
                // DataMapper::BuildFullyQualifiedFieldList) and this read side must classify every
                // member identically; a member that only one of them counts silently shifts the index
                // of every column following it. Both predicates ultimately ask whether SqlDataBinder<T>
                // is usable as a column, so pin them together here rather than letting them drift.
                static_assert(RecordColumnMember<Field> == (IsField<Field> || SqlGetColumnNativeType<Field>),
                              "Record member is projected but not readable (or readable but not projected). "
                              "A SqlDataBinder<T> used as a record member must provide both OutputColumn() "
                              "and GetColumn().");
                if constexpr (IsField<Field>)
                {
                    ++indexFromQuery;
                    if constexpr (Field::IsOptional)
                        field.MutableValue() =
                            reader->GetNullableColumn<typename Field::ValueType::value_type>(indexFromQuery);
                    else
                        field.MutableValue() = reader->GetColumn<typename Field::ValueType>(indexFromQuery);
                }
                else if constexpr (SqlGetColumnNativeType<Field>)
                {
                    ++indexFromQuery;
                    if constexpr (IsOptionalBelongsTo<Field>)
                        field = reader->GetNullableColumn<typename Field::BaseType>(indexFromQuery);
                    else
                        field = reader->GetColumn<Field>(indexFromQuery);
                }
            });
    }

    template <typename Record>
    void GetAllColumns(SqlResultCursor& reader, Record& record, SqlColumnIndex indexFromQuery = 0)
    {
        return GetAllColumns<std::make_integer_sequence<size_t, RecordMemberCount<Record>>, Record>(
            reader, record, indexFromQuery);
    }

    template <typename FirstRecord, typename SecondRecord>
    // TODO we need to remove this at some points and provide generic bindings for tuples
    void GetAllColumns(SqlResultCursor& reader, std::tuple<FirstRecord, SecondRecord>& record)
    {
        auto& [firstRecord, secondRecord] = record;

        // Both sub-records are read through the single-record overload, so relation members are skipped
        // (rather than indexed by member position) on both sides. The second sub-record starts after the
        // *columns* the first one projects, which is RecordColumnCount, not RecordMemberCount.
        GetAllColumns(reader, firstRecord, 0);
        GetAllColumns(reader, secondRecord, static_cast<SqlColumnIndex>(RecordColumnCount<FirstRecord>));
    }

    template <typename Record>
    bool ReadSingleResult(SqlConnection const& connection, SqlResultCursor& reader, Record& record)
    {
        auto const outputColumnsBound = CanSafelyBindOutputColumns<Record>(connection.ReadsBoundColumnsAgain());

        if (outputColumnsBound)
            BindAllOutputColumns(reader, record);

        if (!reader.FetchRow())
            return false;

        if (!outputColumnsBound)
            GetAllColumns(reader, record);

        return true;
    }
} // namespace detail

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
template <typename Finisher>
auto SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::RunFinisher(Finisher finisher)
{
    if constexpr (Derived::QueryExecution == SqlQueryExecutionMode::Asynchronous)
        return Async::RunAsync(_dm.Connection().AsyncBackend(), std::move(finisher));
    else
        return finisher();
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
inline SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::SqlCoreDataMapperQueryBuilder(
    DataMapper& dm, std::string fields) noexcept:
    _dm { dm },
    _formatter { dm.Connection().QueryFormatter() },
    _fields { std::move(fields) }
{
    this->_query.searchCondition.inputBindings = &_boundInputs;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
inline SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::SqlCoreDataMapperQueryBuilder(
    SqlCoreDataMapperQueryBuilder const& other):
    SqlBasicSelectQueryBuilder<Derived> { other },
    _dm { other._dm },
    _formatter { other._formatter },
    _fields { other._fields },
    _boundInputs { other._boundInputs },
    _relationPreloaders { other._relationPreloaders }
{
    this->_query.searchCondition.inputBindings = &_boundInputs;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
inline SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::SqlCoreDataMapperQueryBuilder(
    SqlCoreDataMapperQueryBuilder&& other) noexcept:
    // Moves only the base subobject; the members below are still intact in `other`.
    SqlBasicSelectQueryBuilder<Derived> { std::move(static_cast<SqlBasicSelectQueryBuilder<Derived>&>(other)) },
    _dm { other._dm },
    _formatter { other._formatter },
    _fields { std::move(other._fields) },
    _boundInputs { std::move(other._boundInputs) },
    _relationPreloaders { std::move(other._relationPreloaders) }
{
    this->_query.searchCondition.inputBindings = &_boundInputs;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
size_t SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::CountImpl()
{
    auto stmt = SqlStatement { _dm.Connection() };
    // Like detail::ComposedQuery::ToSql(): DISTINCT has no effect on the one row of COUNT(*).
    if (this->_query.distinct && this->_query.groupBy.empty())
        stmt.Prepare(_formatter.SelectCountDistinct(_fields,
                                                    RecordTableName<Record>,
                                                    this->_query.searchCondition.tableAlias,
                                                    this->_query.searchCondition.tableJoins,
                                                    this->_query.searchCondition.condition));
    else
        stmt.Prepare(_formatter.SelectCount(this->_query.distinct,
                                            RecordTableName<Record>,
                                            this->_query.searchCondition.tableAlias,
                                            this->_query.searchCondition.tableJoins,
                                            this->_query.searchCondition.condition,
                                            this->_query.groupBy));
    auto reader = stmt.ExecuteWithVariants(_boundInputs);
    if (reader.FetchRow())
        return reader.template GetColumn<size_t>(1);
    return 0;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
template <auto... RelationPath>
    requires DataMapperRecord<Record> && (sizeof...(RelationPath) >= 1)
Derived& SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::With()
{
    constexpr auto FirstField = detail::FirstOf<RelationPath...>;

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    static_assert(std::same_as<typename[:std::meta::parent_of(FirstField):], Record>,
                  "The first relation named by With<>() must be a member of the record being queried");
#else
    // remove_cv_t: FirstField is a constexpr variable, so decltype() yields a *const* member pointer
    // type, which MemberClassType is not specialized for.
    static_assert(std::same_as<MemberClassType<std::remove_cv_t<decltype(FirstField)>>, Record>,
                  "The first relation named by With<>() must be a member of the record being queried");
#endif

    // A capture-less lambda, so this decays to a plain function pointer: the whole path is known at
    // compile time, so nothing has to be carried at run time beyond which instantiation to call.
    _relationPreloaders.emplace_back(+[](DataMapper& dm, std::span<Record* const> records) {
        [&]<auto Head, auto... Tail>() {
            dm.template PreloadRelationPath<Record, MemberIndexOf<Head>, Tail...>(records);
        }.template operator()<RelationPath...>();
    });

    return static_cast<Derived&>(*this);
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
void SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::RunRelationPreloaders(std::span<Record> records)
{
    if constexpr (QueryOptions.eagerLoadDepth == 0)
        if (_relationPreloaders.empty())
            return;

    if (records.empty())
        return;

    auto pointers = std::vector<Record*> {};
    pointers.reserve(records.size());
    for (auto& record: records)
        pointers.emplace_back(&record);
    auto const batch = std::span<Record* const> { pointers };

    // The named paths run first: the batched loaders skip a relation that is already loaded, so a
    // relation this query asked for by name is not fetched a second time by the depth walk below.
    for (auto const preloader: _relationPreloaders)
        preloader(_dm, batch);

    if constexpr (QueryOptions.eagerLoadDepth > 0)
        _dm.template PreloadAllRelations<Record, QueryOptions.eagerLoadDepth>(batch);
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
void SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::FinishLoadedRecord(Record& record)
{
    if constexpr (DataMapperRecord<Record>)
    {
        _dm.template SetModifiedState<DataMapper::ModifiedState::NotModified>(record);
        if constexpr (QueryOptions.loadRelations)
            _dm.ConfigureRelationAutoLoading(record);
    }
    else
        // A tuple of records, as a join returns it. Loading the relations of its records on demand is not
        // supported, see SqlAllFieldsQueryBuilder<std::tuple<...>>.
        std::apply(
            [this](auto&... records) {
                (_dm.template SetModifiedState<DataMapper::ModifiedState::NotModified>(records), ...);
            },
            record);
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
template <auto... SelectedFields>
std::string SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::OrderForRange() const
{
    if (!this->_query.orderBy.empty())
        return this->_query.orderBy;

    // SQL Server and PostgreSQL only order by what is selected (DISTINCT) or grouped (GROUP BY).
    if constexpr (sizeof...(SelectedFields) > 0)
        if (this->_query.distinct || !this->_query.groupBy.empty())
            return std::format(" ORDER BY {}", detail::FullyQualifiedNamesOf<SelectedFields...>);

    // All key columns: rows that share the value of one of them would have no defined order. Qualified, as
    // a joined table may have a column of the same name.
    static_assert(HasPrimaryKey<Record>, "Range() needs a primary key to order by");
    auto order = std::string {};
    EnumerateRecordMembers<Record>([&order]<size_t I, typename FieldType>() {
        if constexpr (IsPrimaryKey<FieldType>)
        {
            order += order.empty() ? " ORDER BY " : ", ";
            order += SqlQueryFormatter::QuoteColumnOfTable(RecordTableName<Record>, FieldNameAt<I, Record>);
            order += " ASC";
        }
    });
    return order;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
void SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::RequireNoGroupByForWholeRecord(
    std::string_view finisher) const
{
    if (!this->_query.groupBy.empty())
        throw std::logic_error { std::format(
            "{}() cannot select whole records from a query with GroupBy(): their columns are not grouped, which SQL "
            "Server and PostgreSQL reject. Select the grouped fields with {}<&Record::field...>(), or use Count() or "
            "Exist().",
            finisher,
            finisher) };
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
bool SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::ExistImpl()
{
    auto stmt = SqlStatement { _dm.Connection() };

    // A constant rather than the record's columns, and no ORDER BY: neither matters for whether a row
    // exists, and with a GroupBy both would name columns that are not grouped, which SQL Server and
    // PostgreSQL reject (#707). DISTINCT is dropped too, as a distinct row exists whenever any row does.
    auto const query = _formatter.SelectFirst(false,
                                              "1",
                                              RecordTableName<Record>,
                                              this->_query.searchCondition.tableAlias,
                                              this->_query.searchCondition.tableJoins,
                                              this->_query.searchCondition.condition,
                                              {},
                                              this->_query.groupBy,
                                              1);

    stmt.Prepare(query);
    if (auto reader = stmt.ExecuteWithVariants(_boundInputs); reader.FetchRow())
        return true;
    return false;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
void SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::DeleteImpl()
{
    // DELETE has no HAVING clause. Dropping the filter would delete more rows than the caller asked for.
    if (this->HasHavingClause())
        throw std::logic_error { "Delete() cannot honor Having(): a DELETE statement has no HAVING clause." };

    auto stmt = SqlStatement { _dm.Connection() };

    auto const query = _formatter.Delete(RecordTableName<Record>,
                                         this->_query.searchCondition.tableAlias,
                                         this->_query.searchCondition.tableJoins,
                                         this->_query.searchCondition.condition);

    stmt.Prepare(query);
    [[maybe_unused]] auto cursor = stmt.ExecuteWithVariants(_boundInputs);
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
std::vector<Record> SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::AllImpl()
{
    RequireNoGroupByForWholeRecord("All");

    auto records = std::vector<Record> {};
    auto stmt = SqlStatement { _dm.Connection() };
    stmt.Prepare(_formatter.SelectAll(this->_query.distinct,
                                      _fields,
                                      RecordTableName<Record>,
                                      this->_query.searchCondition.tableAlias,
                                      this->_query.searchCondition.tableJoins,
                                      this->_query.searchCondition.condition,
                                      this->_query.orderBy,
                                      this->_query.groupBy));
    Derived::ReadResults(stmt.Connection(), stmt.ExecuteWithVariants(_boundInputs), &records);
    for (auto& record: records)
        FinishLoadedRecord(record);
    // This can be called when record type is not plain aggregate type
    // but more complex tuple, like std::tuple<A, B>
    if constexpr (DataMapperRecord<Record>)
        RunRelationPreloaders(records);
    return records;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
template <auto Field>
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    requires(is_aggregate_type(parent_of(Field)))
#else
    requires std::is_member_object_pointer_v<decltype(Field)>
#endif
auto SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::AllImpl() -> std::vector<ReferencedFieldTypeOf<Field>>
{
    using value_type = ReferencedFieldTypeOf<Field>;
    auto result = std::vector<value_type> {};

    auto stmt = SqlStatement { _dm.Connection() };
    stmt.Prepare(_formatter.SelectAll(this->_query.distinct,
                                      detail::FullyQualifiedNamesOf<Field>,
                                      RecordTableName<Record>,
                                      this->_query.searchCondition.tableAlias,
                                      this->_query.searchCondition.tableJoins,
                                      this->_query.searchCondition.condition,
                                      this->_query.orderBy,
                                      this->_query.groupBy));
    auto reader = stmt.ExecuteWithVariants(_boundInputs);
    auto const outputColumnsBound =
        detail::CanSafelyBindOutputColumn<value_type>(stmt.Connection().ReadsBoundColumnsAgain());
    while (true)
    {
        auto& value = result.emplace_back();
        if (outputColumnsBound)
            reader.BindOutputColumn(1, &value);

        if (!reader.FetchRow())
        {
            result.pop_back();
            break;
        }

        if (!outputColumnsBound)
            value = reader.template GetColumn<value_type>(1);
    }

    return result;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
template <auto... ReferencedFields>
    requires(sizeof...(ReferencedFields) >= 2)
auto SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::AllImpl() -> std::vector<Record>
{
    auto records = std::vector<Record> {};
    auto stmt = SqlStatement { _dm.Connection() };

    stmt.Prepare(_formatter.SelectAll(this->_query.distinct,
                                      detail::FullyQualifiedNamesOf<ReferencedFields...>,
                                      RecordTableName<Record>,
                                      this->_query.searchCondition.tableAlias,
                                      this->_query.searchCondition.tableJoins,
                                      this->_query.searchCondition.condition,
                                      this->_query.orderBy,
                                      this->_query.groupBy));

    auto reader = stmt.ExecuteWithVariants(_boundInputs);
    auto const outputColumnsBound = detail::CanSafelyBindOutputColumns<Record>(stmt.Connection().ReadsBoundColumnsAgain());
    while (true)
    {
        auto& record = detail::EmplaceBackUninitialized(records);
        if (outputColumnsBound)
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
            reader.BindOutputColumns(&(record.[:ReferencedFields:])...);
#else
            reader.BindOutputColumns(&(record.*ReferencedFields)...);
#endif
        if (!reader.FetchRow())
        {
            records.pop_back();
            break;
        }
        if (!outputColumnsBound)
        {
            using ElementMask = std::integer_sequence<size_t, MemberIndexOf<ReferencedFields>...>;
            detail::GetAllColumns<ElementMask>(reader, record);
        }
    }

    for (auto& record: records)
        FinishLoadedRecord(record);

    return records;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
std::optional<Record> SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::FirstImpl()
{
    RequireNoGroupByForWholeRecord("First");
    std::optional<Record> record {};
    auto stmt = SqlStatement { _dm.Connection() };
    stmt.Prepare(_formatter.SelectFirst(this->_query.distinct,
                                        _fields,
                                        RecordTableName<Record>,
                                        this->_query.searchCondition.tableAlias,
                                        this->_query.searchCondition.tableJoins,
                                        this->_query.searchCondition.condition,
                                        this->_query.orderBy,
                                        this->_query.groupBy,
                                        1));
    Derived::ReadResult(stmt.Connection(), stmt.ExecuteWithVariants(_boundInputs), &record);
    if (record)
        FinishLoadedRecord(record.value());
    if constexpr (DataMapperRecord<Record>)
        if (record)
            RunRelationPreloaders(std::span<Record> { &record.value(), 1 });
    return record;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
template <auto Field>
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    requires(is_aggregate_type(parent_of(Field)))
#else
    requires std::is_member_object_pointer_v<decltype(Field)>
#endif
auto SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::FirstImpl() -> std::optional<ReferencedFieldTypeOf<Field>>
{
    auto constexpr count = 1;
    auto stmt = SqlStatement { _dm.Connection() };
    stmt.Prepare(_formatter.SelectFirst(this->_query.distinct,
                                        detail::FullyQualifiedNamesOf<Field>,
                                        RecordTableName<Record>,
                                        this->_query.searchCondition.tableAlias,
                                        this->_query.searchCondition.tableJoins,
                                        this->_query.searchCondition.condition,
                                        this->_query.orderBy,
                                        this->_query.groupBy,
                                        count));
    if (auto reader = stmt.ExecuteWithVariants(_boundInputs); reader.FetchRow())
        return reader.template GetColumn<ReferencedFieldTypeOf<Field>>(1);
    return std::nullopt;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
template <auto... ReferencedFields>
    requires(sizeof...(ReferencedFields) >= 2)
auto SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::FirstImpl() -> std::optional<Record>
{
    auto optionalRecord = std::optional<Record> {};

    auto stmt = SqlStatement { _dm.Connection() };
    stmt.Prepare(_formatter.SelectFirst(this->_query.distinct,
                                        detail::FullyQualifiedNamesOf<ReferencedFields...>,
                                        RecordTableName<Record>,
                                        this->_query.searchCondition.tableAlias,
                                        this->_query.searchCondition.tableJoins,
                                        this->_query.searchCondition.condition,
                                        this->_query.orderBy,
                                        this->_query.groupBy,
                                        1));

    auto& record = detail::EmplaceUninitialized(optionalRecord);
    auto reader = stmt.ExecuteWithVariants(_boundInputs);
    auto const outputColumnsBound = detail::CanSafelyBindOutputColumns<Record>(stmt.Connection().ReadsBoundColumnsAgain());
    if (outputColumnsBound)
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
        reader.BindOutputColumns(&(record.[:ReferencedFields:])...);
#else
        reader.BindOutputColumns(&(record.*ReferencedFields)...);
#endif

    // A single return statement at the end is deliberate, not stylistic: a composite foreign key
    // configured below (ConfigureRelationAutoLoading) captures a pointer to *optionalRecord. An earlier
    // `return std::nullopt;` here defeats NRVO in both GCC and Clang (verified: it forces a
    // move-construct into the caller's storage at a new address), which would leave that captured
    // pointer dangling.
    if (reader.FetchRow())
    {
        if (!outputColumnsBound)
        {
            using ElementMask = std::integer_sequence<size_t, MemberIndexOf<ReferencedFields>...>;
            detail::GetAllColumns<ElementMask>(reader, record);
        }

        FinishLoadedRecord(record);
    }
    else
    {
        optionalRecord.reset();
    }

    return optionalRecord;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
std::vector<Record> SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::FirstImpl(size_t n)
{
    RequireNoGroupByForWholeRecord("First");
    auto records = std::vector<Record> {};
    auto stmt = SqlStatement { _dm.Connection() };
    records.reserve((std::min) (n, MaxReservedRecords));
    stmt.Prepare(_formatter.SelectFirst(this->_query.distinct,
                                        _fields,
                                        RecordTableName<Record>,
                                        this->_query.searchCondition.tableAlias,
                                        this->_query.searchCondition.tableJoins,
                                        this->_query.searchCondition.condition,
                                        this->_query.orderBy,
                                        this->_query.groupBy,
                                        n));
    Derived::ReadResults(stmt.Connection(), stmt.ExecuteWithVariants(_boundInputs), &records);

    for (auto& record: records)
        FinishLoadedRecord(record);
    if constexpr (DataMapperRecord<Record>)
        RunRelationPreloaders(records);
    return records;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
std::vector<Record> SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::RangeImpl(size_t offset, size_t limit)
{
    RequireNoGroupByForWholeRecord("Range");
    auto records = std::vector<Record> {};
    auto stmt = SqlStatement { _dm.Connection() };
    records.reserve((std::min) (limit, MaxReservedRecords));
    stmt.Prepare(_formatter.SelectRange(this->_query.distinct,
                                        _fields,
                                        RecordTableName<Record>,
                                        this->_query.searchCondition.tableAlias,
                                        this->_query.searchCondition.tableJoins,
                                        this->_query.searchCondition.condition,
                                        OrderForRange(),
                                        this->_query.groupBy,
                                        offset,
                                        limit));
    Derived::ReadResults(stmt.Connection(), stmt.ExecuteWithVariants(_boundInputs), &records);
    for (auto& record: records)
        FinishLoadedRecord(record);
    if constexpr (DataMapperRecord<Record>)
        RunRelationPreloaders(records);
    return records;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
template <auto... ReferencedFields>
std::vector<Record> SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::RangeImpl(size_t offset, size_t limit)
{
    auto records = std::vector<Record> {};
    auto stmt = SqlStatement { _dm.Connection() };
    records.reserve((std::min) (limit, MaxReservedRecords));
    stmt.Prepare(_formatter.SelectRange(this->_query.distinct,
                                        detail::FullyQualifiedNamesOf<ReferencedFields...>,
                                        RecordTableName<Record>,
                                        this->_query.searchCondition.tableAlias,
                                        this->_query.searchCondition.tableJoins,
                                        this->_query.searchCondition.condition,
                                        this->template OrderForRange<ReferencedFields...>(),
                                        this->_query.groupBy,
                                        offset,
                                        limit));

    auto reader = stmt.ExecuteWithVariants(_boundInputs);
    auto const outputColumnsBound = detail::CanSafelyBindOutputColumns<Record>(stmt.Connection().ReadsBoundColumnsAgain());
    while (true)
    {
        auto& record = detail::EmplaceBackUninitialized(records);
        if (outputColumnsBound)
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
            reader.BindOutputColumns(&(record.[:ReferencedFields:])...);
#else
            reader.BindOutputColumns(&(record.*ReferencedFields)...);
#endif
        if (!reader.FetchRow())
        {
            records.pop_back();
            break;
        }
        if (!outputColumnsBound)
        {
            using ElementMask = std::integer_sequence<size_t, MemberIndexOf<ReferencedFields>...>;
            detail::GetAllColumns<ElementMask>(reader, record);
        }
    }

    for (auto& record: records)
        FinishLoadedRecord(record);

    return records;
}

template <typename Record, typename Derived, DataMapperOptions QueryOptions>
template <auto... ReferencedFields>
[[nodiscard]] std::vector<Record> SqlCoreDataMapperQueryBuilder<Record, Derived, QueryOptions>::FirstImpl(size_t n)
{
    auto records = std::vector<Record> {};
    auto stmt = SqlStatement { _dm.Connection() };
    records.reserve((std::min) (n, MaxReservedRecords));
    stmt.Prepare(_formatter.SelectFirst(this->_query.distinct,
                                        detail::FullyQualifiedNamesOf<ReferencedFields...>,
                                        RecordTableName<Record>,
                                        this->_query.searchCondition.tableAlias,
                                        this->_query.searchCondition.tableJoins,
                                        this->_query.searchCondition.condition,
                                        this->_query.orderBy,
                                        this->_query.groupBy,
                                        n));

    auto reader = stmt.ExecuteWithVariants(_boundInputs);
    auto const outputColumnsBound = detail::CanSafelyBindOutputColumns<Record>(stmt.Connection().ReadsBoundColumnsAgain());
    while (true)
    {
        auto& record = detail::EmplaceBackUninitialized(records);
        if (outputColumnsBound)
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
            reader.BindOutputColumns(&(record.[:ReferencedFields:])...);
#else
            reader.BindOutputColumns(&(record.*ReferencedFields)...);
#endif
        if (!reader.FetchRow())
        {
            records.pop_back();
            break;
        }
        if (!outputColumnsBound)
        {
            using ElementMask = std::integer_sequence<size_t, MemberIndexOf<ReferencedFields>...>;
            detail::GetAllColumns<ElementMask>(reader, record);
        }
    }

    for (auto& record: records)
        FinishLoadedRecord(record);

    return records;
}

template <typename Record, DataMapperOptions QueryOptions, SqlQueryExecutionMode Execution>
void SqlAllFieldsQueryBuilder<Record, QueryOptions, Execution>::ReadResults(SqlConnection const& connection,
                                                                            SqlResultCursor reader,
                                                                            std::vector<Record>* records)
{
    // Fast path: when every result column is a fixed-width row-bindable field and the driver honours
    // native row-array fetching, materialize the whole result set in row blocks (one SQLFetchScroll per
    // block) directly into records, instead of one SQLFetch round-trip per row. Results are identical to
    // the per-row path below; this only collapses ODBC round-trips (the win on high-latency links).
    if constexpr (detail::CanRowWiseFetchRecord<Record>())
    {
        if (detail::CanRowWiseFetchOn<Record>(
                connection.DriverId(), connection.ServerType(), reader.NarrowTextBindingMode()))
        {
            detail::ReadAllRowWise(reader, records);
            return;
        }
    }

    while (true)
    {
        Record& record = detail::EmplaceBackUninitialized(*records);
        if (!detail::ReadSingleResult(connection, reader, record))
        {
            records->pop_back();
            break;
        }
    }
}

template <typename Record, DataMapperOptions QueryOptions, SqlQueryExecutionMode Execution>
void SqlAllFieldsQueryBuilder<Record, QueryOptions, Execution>::ReadResult(SqlConnection const& connection,
                                                                           SqlResultCursor reader,
                                                                           std::optional<Record>* optionalRecord)
{
    Record& record = detail::EmplaceUninitialized(*optionalRecord);
    if (!detail::ReadSingleResult(connection, reader, record))
        optionalRecord->reset();
}

template <typename FirstRecord, typename SecondRecord, DataMapperOptions QueryOptions, SqlQueryExecutionMode Execution>
void SqlAllFieldsQueryBuilder<std::tuple<FirstRecord, SecondRecord>, QueryOptions, Execution>::ReadResults(
    SqlConnection const& connection, SqlResultCursor reader, std::vector<RecordType>* records)
{
    // Fast path: a JOIN row of two row-bindable records is bound row-wise over the tuple and fetched in
    // blocks (one SQLFetchScroll per block) instead of one SQLFetch per row. Identical results.
    if constexpr (detail::CanRowWiseFetchTuple<FirstRecord, SecondRecord>())
    {
        if (detail::CanRowWiseFetchTupleOn<FirstRecord, SecondRecord>(
                connection.DriverId(), connection.ServerType(), reader.NarrowTextBindingMode()))
        {
            detail::ReadAllRowWiseTuple<FirstRecord, SecondRecord>(reader, records);
            return;
        }
    }

    while (true)
    {
        auto& record = detail::EmplaceBackUninitialized(*records);
        auto& [firstRecord, secondRecord] = record;

        using FirstRecordType = std::remove_cvref_t<decltype(firstRecord)>;
        using SecondRecordType = std::remove_cvref_t<decltype(secondRecord)>;

        auto const outputColumnsBoundFirst =
            detail::CanSafelyBindOutputColumns<FirstRecordType>(connection.ReadsBoundColumnsAgain());
        auto const outputColumnsBoundSecond =
            detail::CanSafelyBindOutputColumns<SecondRecordType>(connection.ReadsBoundColumnsAgain());
        auto const canSafelyBindAll = outputColumnsBoundFirst && outputColumnsBoundSecond;

        if (canSafelyBindAll)
        {
            detail::BindAllOutputColumnsWithOffset(reader, firstRecord, 1);
            // The second sub-record starts after the *columns* projected for the first one; relation
            // members are not projected, so RecordMemberCount would over-count here.
            detail::BindAllOutputColumnsWithOffset(
                reader, secondRecord, static_cast<SqlColumnIndex>(1 + RecordColumnCount<FirstRecord>));
        }

        if (!reader.FetchRow())
        {
            records->pop_back();
            break;
        }

        if (!canSafelyBindAll)
            detail::GetAllColumns(reader, record);
    }
}

template <typename Record>
std::string DataMapper::Inspect(Record const& record)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    std::string str;
    CallOnRecordMembers(record, [&str]<typename Name, typename Value>(Name const& name, Value const& value) {
        if (!str.empty())
            str += '\n';

        if constexpr (FieldWithStorage<Value>)
        {
            // A relation to a record whose key may be NULL holds an optional key as well.
            if constexpr (IsSpecializationOf<std::optional, std::remove_cvref_t<decltype(value.Value())>>)
            {
                if (!value.Value().has_value())
                {
                    str += std::format("{} {} := <nullopt>", Reflection::TypeNameOf<Value>, name);
                }
                else
                {
                    str += std::format("{} {} := {}", Reflection::TypeNameOf<Value>, name, value.Value().value());
                }
            }
            else if constexpr (IsBelongsTo<Value>)
            {
                str += std::format("{} {} := {}", Reflection::TypeNameOf<Value>, name, value.Value());
            }
            else if constexpr (std::same_as<typename Value::ValueType, char>)
            {
            }
            else
            {
                str += std::format("{} {} := {}", Reflection::TypeNameOf<Value>, name, value.InspectValue());
            }
        }
        else if constexpr (!IsHasMany<Value> && !IsHasManyThrough<Value> && !IsHasOneThrough<Value> && !IsBelongsTo<Value>
                           && !IsCompositeForeignKey<Value>)
            str += std::format("{} {} := {}", Reflection::TypeNameOf<Value>, name, value);
    });
    return "{\n" + std::move(str) + "\n}";
}

template <typename Record>
std::vector<std::string> DataMapper::CreateTableString(SqlServerType serverType)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    auto migration = SqlQueryBuilder(*SqlQueryFormatter::Get(serverType)).Migration();
    auto createTable = migration.CreateTable(RecordTableName<Record>);
    detail::PopulateCreateTableBuilder<Record>(createTable);
    return migration.GetPlan().ToSql();
}

template <typename FirstRecord, typename... MoreRecords>
std::vector<std::string> DataMapper::CreateTablesString(SqlServerType serverType)
{
    std::vector<std::string> output;
    auto const append = [&output](auto const& sql) {
        output.insert(output.end(), sql.begin(), sql.end());
    };
    append(CreateTableString<FirstRecord>(serverType));
    (append(CreateTableString<MoreRecords>(serverType)), ...);
    return output;
}

template <typename Record>
void DataMapper::CreateTable()
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::CreateTable");
    ZoneTextObject(RecordTableName<Record>);

    auto const sqlQueryStrings = CreateTableString<Record>(_connection.ServerType());
    for (auto const& sqlQueryString: sqlQueryStrings) [[maybe_unused]]
        auto cursor = _stmt.ExecuteDirect(sqlQueryString);
}

template <typename FirstRecord, typename... MoreRecords>
void DataMapper::CreateTables()
{
    CreateTable<FirstRecord>();
    (CreateTable<MoreRecords>(), ...);
}

namespace detail
{
    /// Whether @p Record has at least one auto-maintained timestamp field (see @ref FieldTimestamp).
    template <typename Record>
    inline constexpr bool HasAutoTimestampFields =
        CheckFieldProperty<[]<typename FieldType>() { return IsAutoTimestampField<FieldType>; }, Record>;

    /// Whether @p Record has at least one UpdatedAt timestamp field (see @ref FieldTimestamp).
    template <typename Record>
    inline constexpr bool HasUpdatedAtTimestampFields =
        CheckFieldProperty<[]<typename FieldType>() { return FieldTimestampOf<FieldType> == FieldTimestamp::UpdatedAt; },
                           Record>;
} // namespace detail

template <DataMapper::TimestampFill Fill, typename FieldType>
constexpr bool DataMapper::FillsTimestamp(FieldType const& field) noexcept
{
    if constexpr (!IsAutoTimestampField<FieldType>)
        return false;
    else if constexpr (Fill == TimestampFill::Unset)
        return detail::IsUnsetTimestamp(field.Value());
    else if constexpr (Fill == TimestampFill::All)
        return true;
    else if constexpr (Fill == TimestampFill::UpdatedAt)
        return FieldTimestampOf<FieldType> == FieldTimestamp::UpdatedAt;
    else
        return false;
}

template <DataMapper::TimestampFill Fill, typename Record>
void DataMapper::StampTimestamps(Record& record, SqlDateTime const& now)
{
    EnumerateRecordMembers(record, [&now]<size_t I>(auto& field) {
        using MemberType = RecordMemberTypeOf<I, Record>;
        if constexpr (IsAutoTimestampField<MemberType>)
        {
            if (FillsTimestamp<Fill>(field))
                field = now;
        }
    });
}

template <typename Record>
void DataMapper::StampTimestampsForUpdate(Record& record) const
{
    if constexpr (detail::HasUpdatedAtTimestampFields<Record>)
    {
        // An UpdatedAt field records a change to the row, so it only moves when something else is written.
        bool writesOtherColumn = false;
        EnumerateRecordMembers(record, [&writesOtherColumn]<size_t I>(auto const& field) {
            using MemberType = RecordMemberTypeOf<I, Record>;
            if constexpr (FieldWithStorage<MemberType> && FieldTimestampOf<MemberType> != FieldTimestamp::UpdatedAt)
                writesOtherColumn = writesOtherColumn || field.IsModified();
        });

        auto const now = writesOtherColumn ? std::optional { CurrentTimestamp() } : std::nullopt;
        EnumerateRecordMembers(record, [&now]<size_t I>(auto& field) {
            using MemberType = RecordMemberTypeOf<I, Record>;
            if constexpr (FieldTimestampOf<MemberType> == FieldTimestamp::UpdatedAt)
            {
                // A value the caller assigned in this change is theirs to keep.
                if (field.IsModified() && !detail::IsUnsetTimestamp(field.Value()))
                    return;
                if (now.has_value())
                    field = *now;
                else
                    field.SetModified(false); // Never write an unset timestamp, and keep a no-op update a no-op.
            }
        });
    }
}

template <DataMapper::TimestampFill Fill, typename Record>
std::vector<Record> DataMapper::CopyWithTimestamps(std::span<Record const> records) const
{
    static_assert(std::copy_constructible<Record>,
                  "Batch writes of a record with FieldTimestamp fields copy the batch to carry the generated "
                  "timestamps, so the record type must be copy-constructible.");

    auto copies = std::vector<Record>(records.begin(), records.end());
    auto const now = CurrentTimestamp();
    for (auto& copy: copies)
        StampTimestamps<Fill>(copy, now);
    return copies;
}

template <typename Record>
std::optional<RecordPrimaryKeyType<Record>> DataMapper::GenerateAutoAssignPrimaryKey(Record const& record,
                                                                                     KeyGeneration generation)
{
    // Auto-assignment produces exactly one value, and SetId() writes it into every generated primary
    // key member - so a record with several auto-assigned key members would silently receive the same
    // value in all of them. A composite key is declared PrimaryKey::Manual instead; see that enumerator.
    static_assert(detail::AutoAssignPrimaryKeyFieldCount<Record> <= 1,
                  "A record may declare at most one auto-assigned primary key member. Auto-assignment yields a "
                  "single value that would be written into every generated key member, so a composite key cannot "
                  "be generated - declare its members PrimaryKey::Manual and set their values yourself before "
                  "calling Create().");

    std::optional<RecordPrimaryKeyType<Record>> result;
    EnumerateRecordMembers(
        record,
        [this, generation, &result]<size_t PrimaryKeyIndex, typename PrimaryKeyType>(PrimaryKeyType const& primaryKeyField) {
            if constexpr (IsField<PrimaryKeyType> && IsPrimaryKey<PrimaryKeyType>
                          && detail::IsAutoAssignPrimaryKeyField<PrimaryKeyType>::value)
            {
                using ValueType = PrimaryKeyType::ValueType;
                if constexpr (std::same_as<ValueType, SqlGuid>)
                {
                    if (generation == KeyGeneration::Always || !primaryKeyField.Value())
                        [&](auto& res) {
                            res.emplace(SqlGuid::Create());
                        }(result);
                }
                else if constexpr (requires { ValueType {} + 1; })
                {
                    if (generation == KeyGeneration::Always || primaryKeyField.Value() == ValueType {})
                    {
                        auto maxId = SqlStatement { _connection }.ExecuteDirectScalar<ValueType>(
                            std::format("SELECT MAX({}) FROM {}",
                                        SqlQueryFormatter::QuoteIdentifier(FieldNameAt<PrimaryKeyIndex, Record>),
                                        _connection.QueryFormatter().QuoteTableReference(RecordTableName<Record>)));
                        result = maxId.value_or(ValueType {}) + 1;
                    }
                }
            }
        });
    return result;
}

template <typename Record>
bool DataMapper::PrepareInsert(std::string const& insertSql)
{
    auto insertReturningKey = std::string {};
    if constexpr (HasAutoIncrementPrimaryKey<Record>)
        insertReturningKey =
            _connection.QueryFormatter().InsertReturningKey(insertSql, FieldNameAt<RecordPrimaryKeyIndex<Record>, Record>);

    _stmt.Prepare(insertReturningKey.empty() ? insertSql : insertReturningKey);
    return !insertReturningKey.empty();
}

template <DataMapper::PrimaryKeySource UsePkOverride, DataMapper::TimestampFill Fill, typename Record>
RecordPrimaryKeyType<Record> DataMapper::CreateInternal(
    Record const& record,
    std::optional<std::conditional_t<std::is_void_v<RecordPrimaryKeyType<Record>>, int, RecordPrimaryKeyType<Record>>>
        pkOverride)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    auto query = _connection.Query(RecordTableName<Record>).Insert(nullptr);

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    constexpr auto ctx = std::meta::access_context::current();
    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        using FieldType = typename[:std::meta::type_of(el):];
        if constexpr (SqlInputParameterBinder<FieldType> && !IsAutoIncrementPrimaryKey<FieldType>)
            query.Set(FieldNameOf<el>, SqlWildcard);
    }
#else
    EnumerateRecordMembers(record, [&query]<auto I, typename FieldType>(FieldType const& /*field*/) {
        if constexpr (SqlInputParameterBinder<FieldType> && !IsAutoIncrementPrimaryKey<FieldType>)
            query.Set(FieldNameAt<I, Record>, SqlWildcard);
    });
#endif

    // Where the statement itself can return the key that the database generated, it does. Asking afterwards
    // is wrong when a trigger inserted into another table with generated keys in the meantime.
    [[maybe_unused]] auto const returnsKey = PrepareInsert<Record>(query.ToSql());

    // The time generated timestamps are inserted with: read once, and alive until the statement has run,
    // as the driver reads the bound parameter on execution.
    auto const now =
        Fill != TimestampFill::None && detail::HasAutoTimestampFields<Record> ? CurrentTimestamp() : SqlDateTime {};

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    int i = 1;
    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        using FieldType = typename[:std::meta::type_of(el):];
        if constexpr (SqlInputParameterBinder<FieldType> && !IsAutoIncrementPrimaryKey<FieldType>)
        {
            // The override replaces the generated member only; a PrimaryKey::Manual member is the caller's.
            if constexpr (detail::IsAutoAssignPrimaryKeyField<FieldType>::value
                          && UsePkOverride == PrimaryKeySource::Override)
                _stmt.BindInputParameter(i++, *pkOverride, std::meta::identifier_of(el));
            else if (FillsTimestamp<Fill>(record.[:el:]))
                _stmt.BindInputParameter(i++, now, std::meta::identifier_of(el));
            else
                _stmt.BindInputParameter(i++, record.[:el:], std::meta::identifier_of(el));
        }
    }
#else
    CallOnRecordMembers(record,
                        [this, &pkOverride, &now, i = std::int16_t { 1 }]<typename Name, typename FieldType>(
                            Name const& name, FieldType const& field) mutable {
                            if constexpr (SqlInputParameterBinder<FieldType> && !IsAutoIncrementPrimaryKey<FieldType>)
                            {
                                // The override replaces the generated member only; a Manual member is the caller's.
                                if constexpr (detail::IsAutoAssignPrimaryKeyField<FieldType>::value
                                              && UsePkOverride == PrimaryKeySource::Override)
                                    _stmt.BindInputParameter(i++, *pkOverride, name);
                                else if (FillsTimestamp<Fill>(field))
                                    _stmt.BindInputParameter(i++, now, name);
                                else
                                    _stmt.BindInputParameter(i++, field, name);
                            }
                        });
#endif
    [[maybe_unused]] auto cursor = _stmt.Execute();

    if constexpr (HasAutoIncrementPrimaryKey<Record>)
    {
        // LastInsertId() returns size_t; a record whose auto-increment primary key is declared
        // narrower (e.g. int32_t, the common SQL Server `int IDENTITY` mapping) would otherwise hit
        // a narrowing conversion in brace-init, which is ill-formed and fails under warnings-as-errors
        // (MSVC C2397). The narrowing is deliberate here: the caller already chose that column's
        // width when declaring the record.
        if (!returnsKey)
            return static_cast<RecordPrimaryKeyType<Record>>(_stmt.LastInsertId(RecordTableName<Record>));
        if (!cursor.FetchRow())
            throw std::runtime_error { std::format("Inserting into {} returned no key", RecordTableName<Record>) };
        return static_cast<RecordPrimaryKeyType<Record>>(cursor.template GetColumn<int64_t>(1));
    }
    else if constexpr (HasPrimaryKey<Record>)
    {
        if constexpr (UsePkOverride == PrimaryKeySource::Override)
            return *pkOverride; // NOLINT(bugprone-unchecked-optional-access)
        else
            return RecordPrimaryKeyOf(record).Value();
    }
    else
        return {};
}

namespace detail
{
    /// @brief Makes an inserted record stand for its new row (see Field::AdoptKeyAsStored()).
    ///
    /// A record whose key the database counts up keeps its stored key: it does not hold the key of the new row.
    /// @param record The record.
    template <typename Record>
    void AdoptKeysAsStored(Record const& record)
    {
        if constexpr (!HasAutoIncrementPrimaryKey<Record>)
            EnumerateRecordMembers(record, []<std::size_t I, typename FieldType>(FieldType const& field) {
                if constexpr (IsPrimaryKey<RecordMemberTypeOf<I, Record>>)
                    field.AdoptKeyAsStored();
            });
    }
} // namespace detail

template <typename Record>
RecordPrimaryKeyType<Record> DataMapper::CreateExplicit(Record const& record)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    auto key = CreateInternal<PrimaryKeySource::Record, TimestampFill::Unset>(record);
    detail::AdoptKeysAsStored(record);
    return key;
}

namespace detail
{
    /// @brief Whether member field type @p FieldType is an insertable column for a batched CREATE
    /// (bindable and not an auto-increment primary key). Single source of truth shared by the INSERT
    /// column-list builder and the value-accessor builder, so the bound `?` count and the accessor count
    /// cannot drift apart.
    template <typename FieldType>
    constexpr bool IsBatchInsertColumn = SqlInputParameterBinder<FieldType> && !IsAutoIncrementPrimaryKey<FieldType>;

    /// @brief Whether @p FieldType is a SET column for a batched UPDATE (storable, non-primary-key).
    template <typename FieldType>
    constexpr bool IsBatchUpdateSetColumn = FieldWithStorage<FieldType> && !IsPrimaryKey<FieldType>;

    /// @brief Whether @p FieldType is a WHERE (key) column for a batched UPDATE (a primary key).
    template <typename FieldType>
    constexpr bool IsBatchUpdateWhereColumn = IsPrimaryKey<FieldType>;

    /// @brief Column accessor for batched DataMapper operations: maps a record to the value of its
    /// I-th member field, returning a reference so the native row-wise batch path binds it in place.
    template <std::size_t I>
    struct FieldValueAccessor
    {
        template <typename Record>
        decltype(auto) operator()(Record const& record) const
        {
            return GetRecordMemberAt<I>(record).Value();
        }
    };

    /// Returns a one-element accessor tuple for member I when it is an insertable column (bindable and
    /// not an auto-increment primary key), or an empty tuple otherwise — to be flattened via tuple_cat.
    template <std::size_t I, typename Record>
    auto MakeCreateColumnAccessor()
    {
        using FieldType = RecordMemberTypeOf<I, Record>;
        if constexpr (IsBatchInsertColumn<FieldType>)
            return std::tuple<FieldValueAccessor<I>> {};
        else
            return std::tuple<> {};
    }

    /// Accessor tuple for the SET clause of a batched UPDATE: storable, non-primary-key columns.
    template <std::size_t I, typename Record>
    auto MakeUpdateSetAccessor()
    {
        using FieldType = RecordMemberTypeOf<I, Record>;
        if constexpr (IsBatchUpdateSetColumn<FieldType>)
            return std::tuple<FieldValueAccessor<I>> {};
        else
            return std::tuple<> {};
    }

    /// @brief Column accessor for the primary key the row of a record has (see Field::StoredKey()).
    ///
    /// Returns a copy: the key lies in another place of a record whose key was changed, so that a batch cannot bind the
    /// column in place.
    template <std::size_t I>
    struct FieldStoredKeyAccessor
    {
        template <typename Record>
        auto operator()(Record const& record) const
        {
            return GetRecordMemberAt<I>(record).StoredKey();
        }
    };

    /// Accessor tuple for the WHERE clause of a batched UPDATE: primary-key columns.
    /// @tparam Accessor How to read the key: @ref FieldValueAccessor or @ref FieldStoredKeyAccessor.
    template <template <std::size_t> typename Accessor, std::size_t I, typename Record>
    auto MakeUpdateWhereAccessor()
    {
        using FieldType = RecordMemberTypeOf<I, Record>;
        if constexpr (IsBatchUpdateWhereColumn<FieldType>)
            return std::tuple<Accessor<I>> {};
        else
            return std::tuple<> {};
    }

    /// Tells whether a primary key field of a record was assigned anew since the record was loaded.
    /// @param record The record.
    /// @return Whether one was.
    template <typename Record>
    [[nodiscard]] bool HasChangedKey(Record const& record)
    {
        return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
            auto const isChanged = [&]<std::size_t I>() {
                if constexpr (IsPrimaryKey<RecordMemberTypeOf<I, Record>>)
                {
                    auto const& field = GetRecordMemberAt<I>(record);
                    return std::addressof(field.StoredKey()) != std::addressof(field.Value());
                }
                else
                    return false;
            };
            return (isChanged.template operator()<Is>() || ...);
        }(std::make_index_sequence<RecordMemberCount<Record>> {});
    }
} // namespace detail

template <std::ranges::range Records>
void DataMapper::CreateAll(Records const& records)
{
    static_assert(std::ranges::contiguous_range<Records> && std::ranges::sized_range<Records>,
                  "CreateAll requires a contiguous, sized range of records (e.g. std::vector, std::array, "
                  "std::span, or a C array); native row-wise array binding needs the records laid out contiguously.");
    using Record = std::remove_cvref_t<std::ranges::range_value_t<Records>>;
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::CreateAll");
    ZoneTextObject(RecordTableName<Record>);

    if (std::ranges::empty(records))
        return;

    auto const rows = std::span<Record const> { std::ranges::data(records), std::ranges::size(records) };
    if constexpr (detail::HasAutoTimestampFields<Record>)
        InsertBatch(std::span<Record const> { CopyWithTimestamps<TimestampFill::Unset>(rows) });
    else
        InsertBatch(rows);
    for (auto const& record: rows)
        detail::AdoptKeysAsStored(record);
}

template <typename Record>
void DataMapper::InsertBatch(std::span<Record const> records)
{
    // Build the INSERT once, with the same column set and order as CreateInternal().
    auto query = _connection.Query(RecordTableName<Record>).Insert(nullptr);
    EnumerateRecordMembers<Record>([&query]<auto I, typename FieldType>() {
        if constexpr (detail::IsBatchInsertColumn<FieldType>)
            query.Set(FieldNameAt<I, Record>, SqlWildcard);
    });
    _stmt.Prepare(query);

    // Build one value accessor per bound column (same filter/order) and submit the whole batch.
    [&]<std::size_t... Is>(std::index_sequence<Is...>) {
        std::apply([&](auto const&... accessors) { std::ignore = _stmt.ExecuteBatch(records, accessors...); },
                   std::tuple_cat(detail::MakeCreateColumnAccessor<Is, Record>()...));
    }(std::make_index_sequence<RecordMemberCount<Record>> {});
}

template <DataMapperOptions QueryOptions, typename Record>
RecordPrimaryKeyType<Record> DataMapper::CreateCopyOf(Record const& originalRecord)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    static_assert(HasPrimaryKey<Record>, "CreateCopyOf requires a record type with a primary key");
    static_assert(
        HasAutoIncrementPrimaryKey<Record>
            || detail::CheckFieldProperty<[]<typename Field>() { return detail::IsAutoAssignPrimaryKeyField<Field>::value; },
                                          Record>,
        "CreateCopyOf() needs a primary key the mapper generates (AutoAssign or ServerSideAutoIncrement). A "
        "record keyed by PrimaryKey::Manual members only has no key to give the copy - set one on a copy "
        "of your own and call Create() instead.");

    auto generatedKey = GenerateAutoAssignPrimaryKey(originalRecord, KeyGeneration::Always);
    if (generatedKey)
        return CreateInternal<PrimaryKeySource::Override, TimestampFill::All>(originalRecord, generatedKey);

    if constexpr (HasAutoIncrementPrimaryKey<Record>)
        return CreateInternal<PrimaryKeySource::Record, TimestampFill::All>(originalRecord);

    throw std::logic_error { std::format(
        "CreateCopyOf() cannot generate a key for {}: only SqlGuid and number keys can be generated.",
        RecordTableName<Record>) };
}

namespace detail
{
    /// The values of those fields of a record that DataMapper::Create() and DataMapper::Update() generate:
    /// the assigned key and the timestamps. They go into the record before the statement runs, so a failed
    /// statement has to take them out again; a second attempt would otherwise write the old ones.
    template <typename Record, typename Members = std::make_index_sequence<RecordMemberCount<Record>>>
    class GeneratedFieldsBackup;

    /// @copydoc GeneratedFieldsBackup
    template <typename Record, std::size_t... Is>
    class GeneratedFieldsBackup<Record, std::index_sequence<Is...>>
    {
        template <std::size_t I>
        static constexpr bool IsGenerated = IsAutoAssignPrimaryKeyField<RecordMemberTypeOf<I, Record>>::value
                                            || IsAutoTimestampField<RecordMemberTypeOf<I, Record>>;

        template <std::size_t I>
        static auto Save([[maybe_unused]] Record const& record)
        {
            if constexpr (IsGenerated<I>)
                return GetRecordMemberAt<I>(record);
            else
                return std::monostate {};
        }

        std::tuple<decltype(Save<Is>(std::declval<Record const&>()))...> _saved;

      public:
        /// @param record The record to keep the values of.
        explicit GeneratedFieldsBackup(Record const& record):
            _saved { Save<Is>(record)... }
        {
        }

        /// Writes the kept values, and whether they were modified, back.
        /// @param record The record given to the constructor.
        void Restore(Record& record) const
        {
            (
                [&] {
                    if constexpr (IsGenerated<Is>)
                        GetRecordMemberAt<Is>(record) = std::get<Is>(_saved);
                }(),
                ...);
        }
    };
} // namespace detail

template <DataMapperOptions QueryOptions, typename Record>
RecordPrimaryKeyType<Record> DataMapper::Create(Record& record)
{
    static_assert(!std::is_const_v<Record>);
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::Create");
    ZoneTextObject(RecordTableName<Record>);

    auto generatedKey = GenerateAutoAssignPrimaryKey(record);

    auto pk = [&] {
        auto const backup = detail::GeneratedFieldsBackup<Record> { record };
        try
        {
            if (generatedKey)
                SetId(record, *generatedKey);

            // Stamp the record itself, so the caller sees the timestamps that were inserted.
            if constexpr (detail::HasAutoTimestampFields<Record>)
                StampTimestamps<TimestampFill::Unset>(record, CurrentTimestamp());

            return CreateInternal<PrimaryKeySource::Record, TimestampFill::None>(record);
        }
        catch (...)
        {
            backup.Restore(record);
            throw;
        }
    }();

    if constexpr (HasAutoIncrementPrimaryKey<Record>)
        SetId(record, pk);

    SetModifiedState<ModifiedState::NotModified>(record);

    if constexpr (QueryOptions.loadRelations)
        ConfigureRelationAutoLoading(record);

    if constexpr (HasPrimaryKey<Record>)
        return GetPrimaryKeyField(record);
}

template <typename Record>
bool DataMapper::IsModified(Record const& record) const noexcept
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    bool modified = false;

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    auto constexpr ctx = std::meta::access_context::current();
    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        if constexpr (requires { record.[:el:].IsModified(); })
        {
            modified = modified || record.[:el:].IsModified();
        }
    }
#else
    EnumerateRecordMembers(record, [&modified]<size_t I>(auto const& field) {
        if constexpr (requires { field.IsModified(); })
        {
            modified = modified || field.IsModified();
        }
    });
#endif

    return modified;
}

template <typename Record>
    requires HasPrimaryKey<Record>
void DataMapper::Update(Record& record)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::Update");
    ZoneTextObject(RecordTableName<Record>);

    auto const backup = detail::GeneratedFieldsBackup<Record> { record };
    try
    {
        // Mark the UpdatedAt fields modified with the current time, so that UpdateModifiedFields() writes them.
        StampTimestampsForUpdate(record);
        UpdateModifiedFields(record);
    }
    catch (...)
    {
        backup.Restore(record);
        throw;
    }

    SetModifiedState<ModifiedState::NotModified>(record);
}

template <typename Record>
void DataMapper::UpdateModifiedFields(Record const& record)
{

    auto query = _connection.Query(RecordTableName<Record>).Update();

    // Tracks whether the fold below contributed at least one assignment to the SET clause.
    // With no assignments the formatter would emit `UPDATE "T" SET  WHERE ...`, which every
    // driver rejects as a syntax error, so we skip the statement entirely instead.
    bool anyFieldModified = false;

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    auto constexpr ctx = std::meta::access_context::current();
    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        using FieldType = typename[:std::meta::type_of(el):];
        if constexpr (FieldWithStorage<FieldType>)
        {
            if (record.[:el:].IsModified())
            {
                query.Set(FieldNameOf<el>, SqlWildcard);
                anyFieldModified = true;
            }
            if constexpr (IsPrimaryKey<FieldType>)
                std::ignore = query.Where(FieldNameOf<el>, SqlWildcard);
        }
    }
#else
    EnumerateRecordMembers(record, [&query, &anyFieldModified]<size_t I, typename FieldType>(FieldType const& field) {
        // for some reason compiler do not want to properly deduce FieldType, so here we
        // directly infer the type from the Record type and index
        using MemberType = RecordMemberTypeOf<I, Record>;
        // Relations (HasMany, HasManyThrough, HasOneThrough, ...) have no column of their own.
        if constexpr (FieldWithStorage<MemberType>)
        {
            if (field.IsModified())
            {
                query.Set(FieldNameAt<I, Record>, SqlWildcard);
                anyFieldModified = true;
            }
            if constexpr (IsPrimaryKey<MemberType>)
                std::ignore = query.Where(FieldNameAt<I, Record>, SqlWildcard);
        }
    });
#endif

    // Nothing to write: an UPDATE with an empty SET clause is a no-op by definition.
    if (!anyFieldModified)
        return;

    _stmt.Prepare(query);

    std::int16_t i = 1;

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        using FieldType = typename[:std::meta::type_of(el):];
        // Relations (HasMany, HasManyThrough, HasOneThrough, ...) have no column of their own.
        if constexpr (FieldWithStorage<FieldType>)
        {
            if (record.[:el:].IsModified())
            {
                _stmt.BindInputParameter(i++, record.[:el:].Value(), FieldNameOf<el>);
            }
        }
    }

    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        using FieldType = typename[:std::meta::type_of(el):];
        if constexpr (FieldWithStorage<FieldType>)
        {
            if constexpr (FieldType::IsPrimaryKey)
            {
                _stmt.BindInputParameter(i++, record.[:el:].StoredKey(), FieldNameOf<el>);
            }
        }
    }
#else
    // Bind the SET clause
    EnumerateRecordMembers(record, [this, &i]<size_t I, typename FieldType>(FieldType const& field) {
        // Relations (HasMany, HasManyThrough, HasOneThrough, ...) have no column of their own.
        if constexpr (FieldWithStorage<RecordMemberTypeOf<I, Record>>)
        {
            if (field.IsModified())
                _stmt.BindInputParameter(i++, field.Value(), FieldNameAt<I, Record>);
        }
    });

    // Bind the WHERE clause: the key the row has, which differs from the field's value when that was changed.
    EnumerateRecordMembers(record, [this, &i]<size_t I, typename FieldType>(FieldType const& field) {
        if constexpr (IsPrimaryKey<RecordMemberTypeOf<I, Record>>)
            _stmt.BindInputParameter(i++, field.StoredKey(), FieldNameAt<I, Record>);
    });
#endif

    auto const cursor = _stmt.Execute();
    if (cursor.NumRowsAffected() == 0)
        SqlLogger::GetLogger().OnWarning(std::format(
            "The update of a record of table {} matched no row: no row has its primary key.", RecordTableName<Record>));
}

template <std::ranges::range Records>
void DataMapper::UpdateAll(Records const& records)
{
    static_assert(std::ranges::contiguous_range<Records> && std::ranges::sized_range<Records>,
                  "UpdateAll requires a contiguous, sized range of records (e.g. std::vector, std::array, "
                  "std::span, or a C array); native row-wise array binding needs the records laid out contiguously.");
    using Record = std::remove_cvref_t<std::ranges::range_value_t<Records>>;
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    static_assert(HasPrimaryKey<Record>, "UpdateAll requires a record type with a primary key");

    ZoneScopedN("DataMapper::UpdateAll");
    ZoneTextObject(RecordTableName<Record>);

    if (std::ranges::empty(records))
        return;

    auto const rows = std::span<Record const> { std::ranges::data(records), std::ranges::size(records) };
    if constexpr (detail::HasUpdatedAtTimestampFields<Record>)
        UpdateBatch(std::span<Record const> { CopyWithTimestamps<TimestampFill::UpdatedAt>(rows) });
    else
        UpdateBatch(rows);
}

template <typename Record>
void DataMapper::UpdateBatch(std::span<Record const> records)
{
    // Build one UPDATE that writes all storable non-primary-key columns, matched on the primary key(s).
    auto query = _connection.Query(RecordTableName<Record>).Update();
    EnumerateRecordMembers<Record>([&query]<auto I, typename FieldType>() {
        if constexpr (detail::IsBatchUpdateSetColumn<FieldType>)
            query.Set(FieldNameAt<I, Record>, SqlWildcard);
    });
    EnumerateRecordMembers<Record>([&query]<auto I, typename FieldType>() {
        if constexpr (detail::IsBatchUpdateWhereColumn<FieldType>)
            std::ignore = query.Where(FieldNameAt<I, Record>, SqlWildcard);
    });
    _stmt.Prepare(query);

    // Accessor order must match the SQL parameter order: SET columns first, then the WHERE key(s).
    auto const execute = [&]<template <std::size_t> typename KeyAccessor, std::size_t... Is>(std::index_sequence<Is...>) {
        std::apply([&](auto const&... accessors) { std::ignore = _stmt.ExecuteBatch(records, accessors...); },
                   std::tuple_cat(detail::MakeUpdateSetAccessor<Is, Record>()...,
                                  detail::MakeUpdateWhereAccessor<KeyAccessor, Is, Record>()...));
    };
    constexpr auto Members = std::make_index_sequence<RecordMemberCount<Record>> {};
    if (std::ranges::any_of(records, [](Record const& record) { return detail::HasChangedKey(record); }))
        execute.template operator()<detail::FieldStoredKeyAccessor>(Members);
    else
        execute.template operator()<detail::FieldValueAccessor>(Members);
}

template <typename Record>
    requires HasPrimaryKey<Record>
std::size_t DataMapper::Delete(Record const& record)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::Delete");
    ZoneTextObject(RecordTableName<Record>);

    auto query = _connection.Query(RecordTableName<Record>).Delete();

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    auto constexpr ctx = std::meta::access_context::current();
    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        using FieldType = typename[:std::meta::type_of(el):];
        // Relations (HasMany, HasManyThrough, HasOneThrough, ...) have no column of their own.
        if constexpr (FieldWithStorage<FieldType>)
            if constexpr (FieldType::IsPrimaryKey)
                std::ignore = query.Where(FieldNameOf<el>, SqlWildcard);
    }
#else
    EnumerateRecordMembers(record, [&query]<size_t I, typename FieldType>(FieldType const& /*field*/) {
        if constexpr (IsPrimaryKey<RecordMemberTypeOf<I, Record>>)
            std::ignore = query.Where(FieldNameAt<I, Record>, SqlWildcard);
    });
#endif

    _stmt.Prepare(query);

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    std::int16_t i = 1;
    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        using FieldType = typename[:std::meta::type_of(el):];
        if constexpr (FieldWithStorage<FieldType>)
        {
            if constexpr (FieldType::IsPrimaryKey)
            {
                _stmt.BindInputParameter(i++, record.[:el:].StoredKey(), FieldNameOf<el>);
            }
        }
    }
#else
    // Bind the WHERE clause: the key the row has, as in UpdateModifiedFields().
    EnumerateRecordMembers(record,
                           [this, i = std::int16_t { 1 }]<size_t I, typename FieldType>(FieldType const& field) mutable {
                               if constexpr (IsPrimaryKey<RecordMemberTypeOf<I, Record>>)
                                   _stmt.BindInputParameter(i++, field.StoredKey(), FieldNameAt<I, Record>);
                           });
#endif

    auto cursor = _stmt.Execute();

    return cursor.NumRowsAffected();
}

template <typename Record, DataMapperOptions QueryOptions, typename... PrimaryKeyTypes>
std::optional<Record> DataMapper::QuerySingle(PrimaryKeyTypes&&... primaryKeys)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::QuerySingle(PK)");
    ZoneTextObject(RecordTableName<Record>);

    // Starter doesn't expose finalizers / Where until at least one column is
    // projected. The reflection enumeration below is constexpr-conditional, so
    // which iteration adds the first column isn't known up front — promote on the
    // first storage field via the returned Builder&, then reuse that pointer.
    auto selectStarter = _connection.Query(RecordTableName<Record>).Select();
    SqlSelectQueryBuilder* queryBuilder = nullptr;
    // Project exactly the members the read side (detail::ReadSingleResult) consumes as columns —
    // FieldWithStorage alone would drop plain bindable members such as `std::string note;`.
    EnumerateRecordMembers<Record>([&]<size_t I, typename FieldType>() {
        if constexpr (RecordColumnMember<FieldType>)
        {
            if (queryBuilder == nullptr)
                queryBuilder = &selectStarter.Field(FieldNameAt<I, Record>);
            else
                queryBuilder->Field(FieldNameAt<I, Record>);

            if constexpr (FieldWithStorage<FieldType>)
            {
                if constexpr (FieldType::IsPrimaryKey)
                    std::ignore = queryBuilder->Where(FieldNameAt<I, Record>, SqlWildcard);
            }
        }
    });

    _stmt.Prepare(queryBuilder->First());
    auto reader = _stmt.Execute(std::forward<PrimaryKeyTypes>(primaryKeys)...);

    // A single return statement at the end is deliberate, not stylistic: a composite foreign key
    // configured below (ConfigureRelationAutoLoading) captures a pointer to *resultRecord. An earlier
    // `return std::nullopt;` here defeats NRVO in both GCC and Clang (verified: it forces a move-construct
    // into the caller's storage at a new address), which would leave that captured pointer dangling.
    auto resultRecord = std::optional<Record> { detail::MakeUninitialized<Record>() };
    if (detail::ReadSingleResult(_stmt.Connection(), reader, *resultRecord))
    {
        SetModifiedState<ModifiedState::NotModified>(resultRecord.value());

        if constexpr (QueryOptions.loadRelations)
            ConfigureRelationAutoLoading(*resultRecord);
    }
    else
    {
        resultRecord.reset();
    }

    return resultRecord;
}

template <typename Record, typename... Args>
std::optional<Record> DataMapper::QuerySingle(SqlSelectQueryBuilder selectQuery, Args&&... args)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::QuerySingle(Builder)");
    ZoneTextObject(RecordTableName<Record>);

    // Same projection predicate as the read side; see the note in QuerySingle(PrimaryKeyTypes...).
    EnumerateRecordMembers<Record>([&]<size_t I, typename FieldType>() {
        if constexpr (RecordColumnMember<FieldType>)
            selectQuery.Field(SqlQualifiedTableColumnName { RecordTableName<Record>, FieldNameAt<I, Record> });
    });
    auto const composedSql = selectQuery.First().ToSql();
    ZoneTextObject(composedSql);
    _stmt.Prepare(composedSql);
    auto reader = _stmt.Execute(std::forward<Args>(args)...);

    // Built in place and returned by one statement: the relation loaders keep the address of the record. See
    // QuerySingle(PrimaryKeyTypes...).
    auto resultRecord = std::optional<Record> { detail::MakeUninitialized<Record>() };
    if (detail::ReadSingleResult(_stmt.Connection(), reader, *resultRecord))
    {
        SetModifiedState<ModifiedState::NotModified>(resultRecord.value());
        ConfigureRelationAutoLoading(*resultRecord);
    }
    else
        resultRecord.reset();

    return resultRecord;
}

// TODO: Provide Query(QueryBuilder, ...) method variant

/// Queries multiple records from the database using a composed query and optional input parameters.
template <typename Record, DataMapperOptions QueryOptions, typename... InputParameters>
inline LIGHTWEIGHT_FORCE_INLINE std::vector<Record> DataMapper::Query(
    SqlSelectQueryBuilder::ComposedQuery const& selectQuery, InputParameters&&... inputParameters)
{
    static_assert(DataMapperRecord<Record> || std::same_as<Record, SqlVariantRow>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::Query(ComposedQuery)");
    return Query<Record, QueryOptions>(selectQuery.ToSql(), std::forward<InputParameters>(inputParameters)...);
}

template <typename Record, DataMapperOptions QueryOptions, typename... InputParameters>
std::vector<Record> DataMapper::Query(std::string_view sqlQueryString, InputParameters&&... inputParameters)
{
    ZoneScopedN("DataMapper::Query(string)");
    ZoneTextObject(sqlQueryString);

    auto result = std::vector<Record> {};
    if constexpr (std::same_as<Record, SqlVariantRow>)
    {
        _stmt.Prepare(sqlQueryString);
        // Through the variant row cursor, which keeps the result set on the per-row path where a typed read
        // reports a cell not of its column's type as NULL (SQLite): the cell's text comes back, not NULL.
        for (auto& row: SqlVariantRowCursor { _stmt.Execute(std::forward<InputParameters>(inputParameters)...) })
            result.emplace_back(std::move(row));
    }
    else
    {
        static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

        bool const canSafelyBindOutputColumns =
            detail::CanSafelyBindOutputColumns<Record>(_stmt.Connection().ReadsBoundColumnsAgain());

        _stmt.Prepare(sqlQueryString);
        auto reader = _stmt.Execute(std::forward<InputParameters>(inputParameters)...);

        for (;;)
        {
            auto& record = detail::EmplaceBackUninitialized(result);

            if (canSafelyBindOutputColumns)
                BindOutputColumns(record, reader);

            if (!reader.FetchRow())
                break;

            if (!canSafelyBindOutputColumns)
                detail::GetAllColumns(reader, record);
        }

        // Drop the last record, which we failed to fetch (End of result set).
        result.pop_back();

        for (auto& record: result)
        {
            SetModifiedState<ModifiedState::NotModified>(record);
            if constexpr (QueryOptions.loadRelations)
                ConfigureRelationAutoLoading(record);
        }
    }

    return result;
}

template <typename First, typename Second, typename... Rest, DataMapperOptions QueryOptions>
    requires DataMapperRecord<First> && DataMapperRecord<Second> && DataMapperRecords<Rest...>
std::vector<std::tuple<First, Second, Rest...>> DataMapper::Query(SqlSelectQueryBuilder::ComposedQuery const& selectQuery)
{
    using value_type = std::tuple<First, Second, Rest...>;
    auto result = std::vector<value_type> {};

    ZoneScopedN("DataMapper::Query(ComposedQuery -> tuple)");
    auto const tupleSql = selectQuery.ToSql();
    ZoneTextObject(tupleSql);
    _stmt.Prepare(tupleSql);
    auto reader = _stmt.Execute();

    // The 1-based result set index of the first column belonging to the I-th sub-record. The projection
    // (SqlSelectQueryBuilder::Fields<Records...>) emits one entry per RecordColumnMember, so relation
    // members contribute no column and RecordMemberCount would over-count the preceding sub-records.
    constexpr auto calculateOffset = []<size_t I, typename Tuple>() {
        size_t offset = 1;

        if constexpr (I > 0)
        {
            [&]<size_t... Indices>(std::index_sequence<Indices...>) {
                ((Indices < I ? (offset += RecordColumnCount<std::tuple_element_t<Indices, Tuple>>) : 0), ...);
            }(std::make_index_sequence<I> {});
        }
        return offset;
    };

    auto const BindElements = [&](auto& record) {
        Reflection::template_for<0, std::tuple_size_v<value_type>>([&]<auto I>() {
            using TupleElement = std::decay_t<std::tuple_element_t<I, value_type>>;
            auto& element = std::get<I>(record);
            constexpr size_t offset = calculateOffset.template operator()<I, value_type>();
            this->BindOutputColumns<TupleElement, offset>(element, reader);
        });
    };

    auto const GetElements = [&](auto& record) {
        Reflection::template_for<0, std::tuple_size_v<value_type>>([&]<auto I>() {
            auto& element = std::get<I>(record);
            constexpr size_t offset = calculateOffset.template operator()<I, value_type>();
            detail::GetAllColumns(reader, element, offset - 1);
        });
    };

    bool const canSafelyBindOutputColumns = [&]() {
        bool result = true;
        Reflection::template_for<0, std::tuple_size_v<value_type>>([&]<auto I>() {
            using TupleElement = std::decay_t<std::tuple_element_t<I, value_type>>;
            result &= detail::CanSafelyBindOutputColumns<TupleElement>(_stmt.Connection().ReadsBoundColumnsAgain());
        });
        return result;
    }();

    for (;;)
    {
        auto& record = detail::EmplaceBackUninitialized(result);

        if (canSafelyBindOutputColumns)
            BindElements(record);

        if (!reader.FetchRow())
            break;

        if (!canSafelyBindOutputColumns)
            GetElements(record);
    }

    // Drop the last record, which we failed to fetch (End of result set).
    result.pop_back();

    for (auto& record: result)
    {
        Reflection::template_for<0, std::tuple_size_v<value_type>>([&]<auto I>() {
            auto& element = std::get<I>(record);
            SetModifiedState<ModifiedState::NotModified>(element);
            if constexpr (QueryOptions.loadRelations)
            {
                ConfigureRelationAutoLoading(element);
            }
        });
    }

    return result;
}

template <typename ElementMask, typename Record, DataMapperOptions QueryOptions, typename... InputParameters>
std::vector<Record> DataMapper::Query(SqlSelectQueryBuilder::ComposedQuery const& selectQuery,
                                      InputParameters&&... inputParameters)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::Query(ComposedQuery, ElementMask)");
    auto const maskedSql = selectQuery.ToSql();
    ZoneTextObject(maskedSql);
    _stmt.Prepare(maskedSql);

    auto records = std::vector<Record> {};

    // TODO: We could optimize this further by only considering ElementMask fields in Record.
    bool const canSafelyBindOutputColumns =
        detail::CanSafelyBindOutputColumns<Record>(_stmt.Connection().ReadsBoundColumnsAgain());

    auto reader = _stmt.Execute(std::forward<InputParameters>(inputParameters)...);

    for (;;)
    {
        auto& record = detail::EmplaceBackUninitialized(records);

        if (canSafelyBindOutputColumns)
            BindOutputColumns<ElementMask>(record, reader);

        if (!reader.FetchRow())
            break;

        if (!canSafelyBindOutputColumns)
            detail::GetAllColumns<ElementMask>(reader, record);
    }

    // Drop the last record, which we failed to fetch (End of result set).
    records.pop_back();

    for (auto& record: records)
    {
        SetModifiedState<ModifiedState::NotModified>(record);
        if constexpr (QueryOptions.loadRelations)
            ConfigureRelationAutoLoading(record);
    }

    return records;
}

template <DataMapper::ModifiedState state, typename Record>
void DataMapper::SetModifiedState(Record& record) noexcept
{
    static_assert(!std::is_const_v<Record>);
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    EnumerateRecordMembers(record, []<size_t I, typename FieldType>(FieldType& field) {
        if constexpr (requires { field.SetModified(false); })
        {
            if constexpr (state == ModifiedState::Modified)
                field.SetModified(true);
            else
                field.SetModified(false);
        }
    });
}

namespace detail
{
    /// @brief The member of a referenced record that the foreign key @p BelongsToType holds the value of.
    ///
    /// Not simply @ref RecordPrimaryKeyIndex: a record may have several key members, and the foreign key
    /// names the one it refers to.
    template <typename BelongsToType>
    inline constexpr size_t ReferencedKeyIndexOf = MemberIndexOf<BelongsToType::ReferencedField>;

    /// @brief The value by which the records of @p ChildRecord refer to @p owner.
    ///
    /// @tparam ChildRecord The record holding the foreign key.
    /// @tparam ForeignKeyIndex Member index of the BelongsTo in @p ChildRecord that references @p OwnerRecord.
    /// @param owner The record on the "one" side.
    /// @return A copy of the key value, so that it stays valid when the record is moved.
    template <typename ChildRecord, size_t ForeignKeyIndex, typename OwnerRecord>
    [[nodiscard]] auto ReferencedKeyValueOf(OwnerRecord const& owner)
    {
        return GetRecordMemberAt<ReferencedKeyIndexOf<RecordMemberTypeOf<ForeignKeyIndex, ChildRecord>>>(owner).Value();
    }
} // namespace detail

/// Calls @p callable with the primary key member of @p record that identifies it for its relations: the
/// one at @ref RecordPrimaryKeyIndex, exactly once, also when the record has several key members.
template <typename Record, typename Callable>
inline LIGHTWEIGHT_FORCE_INLINE void CallOnPrimaryKey(Record& record, Callable const& callable)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    EnumerateRecordMembers(record, [&]<size_t I, typename FieldType>(FieldType& field) {
        if constexpr (IsField<FieldType>)
        {
            if constexpr (I == RecordPrimaryKeyIndex<std::remove_const_t<Record>>)
            {
                return callable.template operator()<I, FieldType>(field);
            }
        }
    });
}

template <typename Record, typename Callable>
inline LIGHTWEIGHT_FORCE_INLINE void CallOnPrimaryKey(Callable const& callable)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    EnumerateRecordMembers<Record>([&]<size_t I, typename FieldType>() {
        if constexpr (IsField<FieldType>)
        {
            if constexpr (I == RecordPrimaryKeyIndex<Record>)
            {
                return callable.template operator()<I, FieldType>();
            }
        }
    });
}

template <typename Record, typename Callable>
inline LIGHTWEIGHT_FORCE_INLINE void CallOnBelongsTo(Callable const& callable)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    EnumerateRecordMembers<Record>([&]<size_t I, typename FieldType>() {
        if constexpr (IsBelongsTo<FieldType>)
        {
            return callable.template operator()<I, FieldType>();
        }
    });
}

template <typename FieldType>
std::shared_ptr<typename FieldType::ReferencedRecord> DataMapper::LoadCompositeForeignKeyRecord(
    FieldType::OrderedValueType const& keys)
{
    using ReferencedRecord = FieldType::ReferencedRecord;

    auto loaded =
        std::apply([this](auto const&... key) { return this->template QuerySingle<ReferencedRecord>(key...); }, keys);
    if (!loaded)
        return {};
    return std::make_shared<ReferencedRecord>(std::move(*loaded));
}

template <typename Record, typename FieldType>
void DataMapper::LoadCompositeForeignKey(Record const& record, FieldType& field)
{
    using ReferencedRecord = FieldType::ReferencedRecord;

    ZoneScopedN("DataMapper::LoadCompositeForeignKey");
    ZoneTextObject(RecordTableName<ReferencedRecord>);

    // OrderedValuesOf() rather than ValuesOf(): QuerySingle emits one WHERE predicate per primary key
    // member of the referenced record, in that record's member declaration order, and binds its
    // arguments positionally - so the values have to be permuted into that order first. See
    // CompositeKeyOrderingTests.cpp.
    auto loaded = LoadCompositeForeignKeyRecord<FieldType>(FieldType::OrderedValuesOf(record));

    // A missing target row leaves the relation unloaded rather than throwing here: eagerly loading a
    // dangling foreign key is a data-integrity problem to surface at the accessor, which is where the
    // lazy path reports it too. A record loaded before is outdated, though, and goes.
    if (!loaded)
    {
        field.Unload();
        SqlLogger::GetLogger().OnWarning(
            std::format("Loading composite foreign key failed for {}", RecordTableName<ReferencedRecord>));
        return;
    }

    field.EmplaceRecord(std::move(loaded));
}

template <typename FieldType>
std::optional<typename FieldType::ReferencedRecord> DataMapper::LoadBelongsTo(FieldType::ValueType value)
{
    using ReferencedRecord = FieldType::ReferencedRecord;

    ZoneScopedN("DataMapper::LoadBelongsTo");
    ZoneTextObject(RecordTableName<ReferencedRecord>);

    std::optional<ReferencedRecord> record { std::nullopt };

    // A NULL foreign key references nothing - that is the relation being empty, not a failed load.
    if constexpr (FieldType::IsOptional)
        if (!value.has_value())
            return record;

    if constexpr (RecordPrimaryKeyCount<ReferencedRecord> == 1)
        record = QuerySingle<ReferencedRecord>(value);
    else
    {
        // The foreign key names one of several key members, so it may match more than one row. None of them
        // is then known to be the right one.
        auto selectQuery = BuildRecordSelectQuery<ReferencedRecord>().Where(
            FieldNameAt<detail::ReferencedKeyIndexOf<FieldType>, ReferencedRecord>, SqlWildcard);
        if (auto rows = Query<ReferencedRecord>(selectQuery.First(2), value); rows.size() == 1)
            record = std::move(rows.front());
    }

    if (!record)
        SqlLogger::GetLogger().OnWarning(std::format("Loading BelongsTo failed for {}", RecordTableName<ReferencedRecord>));
    return record;
}

template <typename Record, typename OtherRecord, auto InverseSelector, typename Callable>
void DataMapper::CallOnHasMany(Record& record, Callable const& callback)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    static_assert(DataMapperRecord<OtherRecord>, "OtherRecord must satisfy DataMapperRecord");

    using FieldType = HasMany<OtherRecord, InverseSelector>;
    using ReferencedRecord = FieldType::ReferencedRecord;

    auto query = BuildHasManySelectQuery<Record, ReferencedRecord, InverseSelector>();
    callback(
        query,
        detail::ReferencedKeyValueOf<ReferencedRecord, InverseBelongsToIndexOf<Record, ReferencedRecord, InverseSelector>>(
            record));
}

template <typename OwnerRecord, typename OtherRecord, auto InverseSelector>
SqlSelectQueryBuilder DataMapper::BuildHasManySelectQuery()
{
    return BuildRecordSelectQuery<OtherRecord>()
        .Where(InverseBelongsToFieldNameOf<OwnerRecord, OtherRecord, InverseSelector>, SqlWildcard)
        .OrderBy(FieldNameAt<RecordPrimaryKeyIndex<OtherRecord>, OtherRecord>);
}

template <typename Record, typename OtherRecord, auto InverseSelector>
void DataMapper::LoadHasMany(Record& record, HasMany<OtherRecord, InverseSelector>& field)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    static_assert(DataMapperRecord<OtherRecord>, "OtherRecord must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::LoadHasMany");
    ZoneTextObject(RecordTableName<OtherRecord>);

    CallOnHasMany<Record, OtherRecord, InverseSelector>(
        record, [&](SqlSelectQueryBuilder selectQuery, auto const& ownerKey) {
            field.Emplace(detail::ToSharedPtrList(Query<OtherRecord>(selectQuery.All(), ownerKey)));
        });
}

namespace detail
{
    /// @brief Invokes @p callable once per chunk of at most @p chunkSize consecutive elements of @p values.
    ///
    /// Used to keep a generated `WHERE ... IN (...)` predicate inside what the dialect accepts (see
    /// @ref SqlQueryFormatter::MaxInPredicateValues) while still resolving a whole batch in a number of
    /// queries that depends on the chunk size, not on the number of records.
    ///
    /// @param values The values to split.
    /// @param chunkSize Maximum number of values per chunk; zero is treated as "all in one chunk".
    /// @param callable Invoked with a `std::span` over each chunk, in order.
    template <typename T, typename Callable>
    void ForEachChunk(std::span<T const> values, size_t chunkSize, Callable const& callable)
    {
        auto const stride = chunkSize == 0 ? values.size() : chunkSize;
        for (size_t offset = 0; offset < values.size(); offset += stride)
            callable(values.subspan(offset, (std::min) (stride, values.size() - offset)));
    }
} // namespace detail

template <typename Record>
SqlSelectQueryBuilder DataMapper::BuildRecordSelectQuery()
{
    return _connection.Query(RecordTableName<Record>).Select().Build([](auto& query) {
        EnumerateRecordMembers<Record>([&query]<size_t I, typename FieldType>() {
            // Exactly the members that the read side takes a column for, see detail::GetAllColumns().
            if constexpr (RecordColumnMember<FieldType>)
                query.Field(FieldNameAt<I, Record>);
        });
    });
}

template <typename Record, size_t FieldIndex>
void DataMapper::PreloadRelation(std::span<Record* const> records)
{
    using FieldType = RecordMemberTypeOf<FieldIndex, Record>;

    static_assert(IsBelongsTo<FieldType> || IsHasMany<FieldType>,
                  "Eager loading via With<>() is supported for BelongsTo and HasMany relations. "
                  "HasOneThrough, HasManyThrough and CompositeForeignKey still load on demand.");

    // Defensive rather than reachable: every caller already returns on an empty batch
    // (RunRelationPreloaders, PreloadAllRelations, and the `targets.empty()` guards in
    // PreloadRelationPath / PreloadAllRelations). Kept so a future caller cannot trip over it, which
    // is also why coverage reports never mark this line.
    if (records.empty())
        return;

    if constexpr (IsBelongsTo<FieldType>)
        PreloadBelongsTo<Record, FieldIndex>(records);
    else if constexpr (IsHasMany<FieldType>)
        PreloadHasMany<Record, FieldIndex>(records);
}

template <typename Record, size_t FieldIndex>
auto DataMapper::CollectRelationTargets(std::span<Record* const> records)
{
    using FieldType = RecordMemberTypeOf<FieldIndex, Record>;
    using TargetRecord = FieldType::ReferencedRecord;

    auto targets = std::vector<TargetRecord*> {};
    targets.reserve(records.size());

    for (auto* record: records)
    {
        auto& field = GetRecordMemberAt<FieldIndex>(*record);
        if constexpr (IsBelongsTo<FieldType>)
        {
            // LoadedRecord(), not Record(): asking through the accessor would run the on-demand
            // loader for exactly the rows the batch failed to resolve, one query at a time.
            if (auto* target = field.LoadedRecord(); target != nullptr)
                targets.emplace_back(target);
        }
        else if constexpr (IsHasMany<FieldType>)
        {
            if (auto* loaded = field.LoadedRecords(); loaded != nullptr)
                for (auto& element: *loaded)
                    targets.emplace_back(element.get());
        }
    }

    return targets;
}

template <typename Record, size_t FieldIndex, auto... RestOfPath>
void DataMapper::PreloadRelationPath(std::span<Record* const> records)
{
    PreloadRelation<Record, FieldIndex>(records);

    if constexpr (sizeof...(RestOfPath) > 0)
    {
        using FieldType = RecordMemberTypeOf<FieldIndex, Record>;
        using TargetRecord = FieldType::ReferencedRecord;

        auto targets = CollectRelationTargets<Record, FieldIndex>(records);
        if (targets.empty())
            return;

        // Every owner holds its own copy of a BelongsTo target, so the same underlying row can
        // appear many times here. That is not wasted work: the level below deduplicates the keys
        // before querying, so the row is still fetched once and then handed to each copy.
        // The static_assert below is what keeps the path honest: without it, a path element naming a
        // member of some *other* record still compiles, because MemberIndexOf<> yields that member's
        // index within its own class, which is then read as an index into TargetRecord - silently
        // eager-loading whatever relation happens to sit at the same position (say
        // `With<&Track::album, &Track::genre>()` resolving Album's member 2).
        [&]<auto NextField, auto... Rest>() {
#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
            static_assert(std::same_as<typename[:std::meta::parent_of(NextField):], TargetRecord>,
                          "Each relation named after the first in With<>() must be a member of the "
                          "preceding relation's referenced record");
#else
            static_assert(std::same_as<MemberClassType<std::remove_cv_t<decltype(NextField)>>, TargetRecord>,
                          "Each relation named after the first in With<>() must be a member of the "
                          "preceding relation's referenced record");
#endif
            PreloadRelationPath<TargetRecord, MemberIndexOf<NextField>, Rest...>(std::span<TargetRecord* const> { targets });
        }.template operator()<RestOfPath...>();
    }
}

template <typename Record, size_t Depth>
void DataMapper::PreloadAllRelations(std::span<Record* const> records)
{
    if constexpr (Depth == 0)
        return;
    else
    {
        // As in PreloadRelation: both callers (RunRelationPreloaders and the recursive descent below)
        // already guard against an empty batch, so this is belt-and-braces and stays uncovered.
        if (records.empty())
            return;

        Reflection::template_for<0, RecordMemberCount<Record>>([&]<auto I>() {
            using FieldType = RecordMemberTypeOf<I, Record>;
            // Relations the batched loaders do not cover are left to their on-demand loaders rather
            // than failing the whole query: this option means "load what can be loaded in bulk".
            if constexpr (IsBelongsTo<FieldType> || IsHasMany<FieldType>)
            {
                PreloadRelation<Record, I>(records);

                if constexpr (Depth > 1)
                {
                    using TargetRecord = FieldType::ReferencedRecord;
                    auto targets = CollectRelationTargets<Record, I>(records);
                    if (!targets.empty())
                        PreloadAllRelations<TargetRecord, Depth - 1>(std::span<TargetRecord* const> { targets });
                }
            }
        });
    }
}

template <typename Record, size_t FieldIndex>
void DataMapper::PreloadBelongsTo(std::span<Record* const> records)
{
    using FieldType = RecordMemberTypeOf<FieldIndex, Record>;
    using ReferencedRecord = FieldType::ReferencedRecord;
    using KeyType = FieldType::BaseType;
    constexpr size_t KeyIndex = detail::ReferencedKeyIndexOf<FieldType>;

    ZoneScopedN("DataMapper::PreloadBelongsTo");
    ZoneTextObject(RecordTableName<ReferencedRecord>);

    auto const referencedKeyOf = [](ReferencedRecord const& record) -> KeyType const& {
        return GetRecordMemberAt<KeyIndex>(record).Value();
    };

    // The distinct, non-NULL foreign keys of the batch. Sorted and deduplicated rather than hashed:
    // ordering is all a key column type has to provide, while std::hash is not specialized for every
    // one of them. The deduplication is what makes this cheaper than the row count - many rows
    // commonly point at the same parent, which is then fetched once instead of once per row.
    auto keys = std::vector<KeyType> {};
    keys.reserve(records.size());
    for (auto const* record: records)
    {
        auto const& field = GetRecordMemberAt<FieldIndex>(*record);
        // Already resolved - by a named With<>() path, or by an outer level of the depth walk. Asking
        // again would be a second query for a row that is already in memory.
        if (field.LoadedRecord() != nullptr)
            continue;

        auto const& value = field.Value();
        if constexpr (FieldType::IsOptional)
        {
            if (value.has_value())
                keys.emplace_back(*value);
        }
        else
            keys.emplace_back(value);
    }
    std::ranges::sort(keys);
    keys.erase(std::ranges::unique(keys).begin(), keys.end());
    if (keys.empty())
        return;

    auto loaded = std::vector<ReferencedRecord> {};
    loaded.reserve(keys.size());
    detail::ForEachChunk(
        std::span<KeyType const> { keys },
        _connection.QueryFormatter().MaxInPredicateValues(),
        [&](std::span<KeyType const> chunk) {
            auto selectQuery =
                BuildRecordSelectQuery<ReferencedRecord>().WhereIn(FieldNameAt<KeyIndex, ReferencedRecord>, chunk);
            auto rows = Query<ReferencedRecord>(selectQuery.All());
            loaded.insert(loaded.end(), std::make_move_iterator(rows.begin()), std::make_move_iterator(rows.end()));
        });

    std::ranges::sort(loaded, {}, referencedKeyOf);

    for (auto* record: records)
    {
        auto& field = GetRecordMemberAt<FieldIndex>(*record);
        // Only reachable from a batch mixing already-loaded and unloaded records: the key-collection
        // loop above skips the loaded ones, and a batch in which *every* record is loaded has already
        // returned at the `keys.empty()` check. No current call path builds such a mix, so this arm is
        // not covered by the suite.
        if (field.LoadedRecord() != nullptr)
            continue;

        auto const& value = field.Value();
        if constexpr (FieldType::IsOptional)
            if (!value.has_value())
                continue;

        auto const key = [&] {
            if constexpr (FieldType::IsOptional)
                return *value;
            else
                return value;
        }();

        auto const matches = std::ranges::equal_range(loaded, key, {}, referencedKeyOf);
        // A foreign key pointing at a row that is not there is left unloaded rather than adopted as
        // empty: a missing target row is a data-integrity problem for the accessor to surface, which
        // is also what the on-demand path does. So is a key that several rows share, which a record with
        // several key members allows: none of them is known to be the right one.
        if (std::ranges::size(matches) == 1)
            field.AdoptFetchedRecord(matches.front());
    }
}

template <typename Record, size_t FieldIndex>
void DataMapper::PreloadHasMany(std::span<Record* const> records)
{
    using FieldType = RecordMemberTypeOf<FieldIndex, Record>;
    using ReferencedRecord = FieldType::ReferencedRecord;
    using ReferencedRecordList = FieldType::ReferencedRecordList;

    static_assert(HasPrimaryKey<Record>, "Eager loading a HasMany requires the owning record to have a primary key");

    ZoneScopedN("DataMapper::PreloadHasMany");
    ZoneTextObject(RecordTableName<ReferencedRecord>);

    // Every fetched child carries its owner's key in the BelongsTo that backs this relation; that is
    // what assigns the row to an owner below, without a second query to find out.
    constexpr size_t InverseIndex = InverseBelongsToIndexOf<Record, ReferencedRecord, FieldType::InverseSelector>;
    using KeyType = RecordMemberTypeOf<InverseIndex, ReferencedRecord>::BaseType;
    auto const ownerKeyOf = [](Record const& record) {
        return detail::ReferencedKeyValueOf<ReferencedRecord, InverseIndex>(record);
    };

    auto keys = std::vector<KeyType> {};
    keys.reserve(records.size());
    for (auto* record: records)
        // See PreloadBelongsTo: a list already in memory is not fetched again.
        if (GetRecordMemberAt<FieldIndex>(*record).LoadedRecords() == nullptr)
            keys.emplace_back(ownerKeyOf(*record));
    std::ranges::sort(keys);
    keys.erase(std::ranges::unique(keys).begin(), keys.end());
    if (keys.empty())
        return;

    // One bucket per distinct owner key, in the same sorted order, so a child row finds its owner by
    // binary search rather than by scanning the batch (which would be quadratic in the row count).
    auto buckets = std::vector<ReferencedRecordList> {};
    buckets.resize(keys.size());

    // Whether a row came back that no owner of the batch has the exact key of. The database found it, so
    // its owner is here: the two keys are equal for the column's collation, and only for that.
    bool foundUnassignedChild = false;

    detail::ForEachChunk(
        std::span<KeyType const> { keys },
        _connection.QueryFormatter().MaxInPredicateValues(),
        [&](std::span<KeyType const> chunk) {
            auto selectQuery =
                BuildRecordSelectQuery<ReferencedRecord>()
                    .WhereIn(InverseBelongsToFieldNameOf<Record, ReferencedRecord, FieldType::InverseSelector>, chunk)
                    .OrderBy(FieldNameAt<RecordPrimaryKeyIndex<ReferencedRecord>, ReferencedRecord>);
            for (auto& child: Query<ReferencedRecord>(selectQuery.All()))
            {
                // The inverse BelongsTo holds the owner's key, or an optional of it when the foreign
                // key is nullable; a NULL there is a child no owner in the batch can claim.
                std::optional<KeyType> const ownerKey = GetRecordMemberAt<InverseIndex>(child).Value();
                if (!ownerKey.has_value())
                    continue;

                auto const it = std::ranges::lower_bound(keys, *ownerKey);
                if (it != keys.end() && *it == *ownerKey)
                    buckets[static_cast<size_t>(std::distance(keys.begin(), it))].emplace_back(
                        std::make_shared<ReferencedRecord>(std::move(child)));
                else
                    foundUnassignedChild = true;
            }
        });

    // Which list is incomplete is unknown then, so none is stored as loaded. Each is read on first access,
    // where the database compares the keys.
    if (foundUnassignedChild)
    {
        SqlLogger::GetLogger().OnWarning(
            std::format("Eager loading of {} found rows whose key matches no owner exactly; loading them on demand",
                        RecordTableName<ReferencedRecord>));
        return;
    }

    for (auto* record: records)
    {
        auto& field = GetRecordMemberAt<FieldIndex>(*record);
        // See PreloadBelongsTo: reachable only from a batch mixing loaded and unloaded records, which
        // no current call path produces - a wholly-loaded batch returns at the `keys.empty()` check.
        if (field.LoadedRecords() != nullptr)
            continue;

        // Likewise unreachable today: every record that got past the check above contributed its key
        // to `keys` in the collection loop, so the lookup cannot miss. Kept as a guard for a future
        // caller that hands in a batch whose keys were filtered elsewhere.
        auto const ownerKey = ownerKeyOf(*record);
        auto const it = std::ranges::lower_bound(keys, ownerKey);
        if (it == keys.end() || !(*it == ownerKey))
            continue;

        // Owners with no children are emplaced empty on purpose: leaving the relation unloaded would
        // send the very first access back to the database for a result already known to be empty.
        auto& bucket = buckets[static_cast<size_t>(std::distance(keys.begin(), it))];
        field.Emplace(ReferencedRecordList { bucket });
    }
}

template <typename ReferencedRecord, typename ThroughRecord, typename Record, auto OwnerSelector, auto ThroughSelector>
SqlSelectQueryBuilder DataMapper::BuildHasOneThroughSelectQuery()
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    static_assert(DataMapperRecord<ThroughRecord>, "ThroughRecord must satisfy DataMapperRecord");

    // The foreign key of ThroughRecord pointing at the record owning this relationship.
    constexpr size_t ThroughToOwnerIndex = InverseBelongsToIndexOf<Record, ThroughRecord, OwnerSelector>;

    // The foreign key of ReferencedRecord pointing at ThroughRecord.
    constexpr size_t ReferencedToThroughIndex = InverseBelongsToIndexOf<ThroughRecord, ReferencedRecord, ThroughSelector>;

    // Filtering on the join record's foreign key is equivalent to joining the owning table back in and
    // filtering on its primary key - the caller already holds that primary key - and it keeps the owning
    // table out of the query, which matters when it is the same table as one already joined.
    return _connection.Query(RecordTableName<ReferencedRecord>)
        .Select()
        .Build([&](auto& query) {
            EnumerateRecordMembers<ReferencedRecord>([&]<size_t ReferencedFieldIndex, typename ReferencedFieldType>() {
                if constexpr (RecordColumnMember<ReferencedFieldType>)
                {
                    query.Field(SqlQualifiedTableColumnName { RecordTableName<ReferencedRecord>,
                                                              FieldNameAt<ReferencedFieldIndex, ReferencedRecord> });
                }
            });
        })
        .InnerJoin(RecordTableName<ThroughRecord>,
                   FieldNameAt<detail::ReferencedKeyIndexOf<RecordMemberTypeOf<ReferencedToThroughIndex, ReferencedRecord>>,
                               ThroughRecord>,
                   FieldNameAt<ReferencedToThroughIndex, ReferencedRecord>)
        .Where(
            SqlQualifiedTableColumnName {
                RecordTableName<ThroughRecord>,
                FieldNameAt<ThroughToOwnerIndex, ThroughRecord>,
            },
            SqlWildcard);
}

template <typename ReferencedRecord, typename ThroughSpec, typename Record, auto OwnerSelector, auto ThroughSelector>
void DataMapper::LoadHasOneThrough(Record& record,
                                   HasOneThrough<ReferencedRecord, ThroughSpec, OwnerSelector, ThroughSelector>& field)
{
    using ThroughRecord = ThroughRecordOf<ThroughSpec>;

    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    static_assert(DataMapperRecord<ThroughRecord>, "ThroughRecord must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::LoadHasOneThrough");
    ZoneTextObject(RecordTableName<ReferencedRecord>);

    auto loaded = LoadHasOneThroughByPK<ReferencedRecord, ThroughRecord, Record, OwnerSelector, ThroughSelector>(
        detail::ReferencedKeyValueOf<ThroughRecord, InverseBelongsToIndexOf<Record, ThroughRecord, OwnerSelector>>(record));

    // Whatever was loaded before is outdated now, also when there is no record any more.
    field.Unload();
    if (loaded)
        field.EmplaceRecord(std::move(loaded));
}

template <typename ReferencedRecord,
          typename ThroughRecord,
          typename Record,
          auto OwnerSelector,
          auto ThroughSelector,
          typename PKValue>
std::shared_ptr<ReferencedRecord> DataMapper::LoadHasOneThroughByPK(PKValue const& pkValue)
{
    static_assert(DataMapperRecord<ThroughRecord>, "ThroughRecord must satisfy DataMapperRecord");

    auto query = BuildHasOneThroughSelectQuery<ReferencedRecord, ThroughRecord, Record, OwnerSelector, ThroughSelector>();

    auto link = QuerySingle<ReferencedRecord>(std::move(query), pkValue);
    if (!link)
        return {};

    // Configured where the record stays: its loaders are installed on the object the caller gets.
    auto loaded = std::make_shared<ReferencedRecord>(std::move(*link));
    ConfigureRelationAutoLoading(*loaded);
    return loaded;
}

template <typename ReferencedRecord, typename ThroughRecord, typename Record, auto OwnerSelector, auto ReferencedSelector>
SqlSelectQueryBuilder DataMapper::BuildHasManyThroughSelectQuery()
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    static_assert(DataMapperRecord<ThroughRecord>, "ThroughRecord must satisfy DataMapperRecord");

    // The join record's foreign key pointing at the record owning this relationship.
    constexpr size_t ThroughToOwnerIndex = InverseBelongsToIndexOf<Record, ThroughRecord, OwnerSelector>;

    // The join record's foreign key pointing at the referenced record.
    constexpr size_t ThroughToReferencedIndex = InverseBelongsToIndexOf<ReferencedRecord, ThroughRecord, ReferencedSelector>;

    return _connection.Query(RecordTableName<ReferencedRecord>)
        .Select()
        .Build([&](auto& query) {
            EnumerateRecordMembers<ReferencedRecord>([&]<size_t ReferencedFieldIndex, typename ReferencedFieldType>() {
                if constexpr (RecordColumnMember<ReferencedFieldType>)
                {
                    query.Field(SqlQualifiedTableColumnName { RecordTableName<ReferencedRecord>,
                                                              FieldNameAt<ReferencedFieldIndex, ReferencedRecord> });
                }
            });
        })
        .InnerJoin(RecordTableName<ThroughRecord>,
                   FieldNameAt<ThroughToReferencedIndex, ThroughRecord>,
                   SqlQualifiedTableColumnName {
                       RecordTableName<ReferencedRecord>,
                       FieldNameAt<detail::ReferencedKeyIndexOf<RecordMemberTypeOf<ThroughToReferencedIndex, ThroughRecord>>,
                                   ReferencedRecord> })
        .Where(
            SqlQualifiedTableColumnName {
                RecordTableName<ThroughRecord>,
                FieldNameAt<ThroughToOwnerIndex, ThroughRecord>,
            },
            SqlWildcard);
}

template <typename ReferencedRecord,
          typename ThroughRecord,
          typename Record,
          auto OwnerSelector,
          auto ReferencedSelector,
          typename Callable>
void DataMapper::CallOnHasManyThrough(Record& record, Callable const& callback)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    CallOnHasManyThroughByPK<ReferencedRecord, ThroughRecord, Record, OwnerSelector, ReferencedSelector>(
        detail::ReferencedKeyValueOf<ThroughRecord, InverseBelongsToIndexOf<Record, ThroughRecord, OwnerSelector>>(record),
        callback);
}

template <typename ReferencedRecord,
          typename ThroughRecord,
          typename Record,
          auto OwnerSelector,
          auto ReferencedSelector,
          typename PKValue,
          typename Callable>
void DataMapper::CallOnHasManyThroughByPK(PKValue const& pkValue, Callable const& callback)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    auto query =
        BuildHasManyThroughSelectQuery<ReferencedRecord, ThroughRecord, Record, OwnerSelector, ReferencedSelector>();
    callback(query, pkValue);
}

template <typename ReferencedRecord, typename ThroughSpec, typename Record, auto OwnerSelector, auto ReferencedSelector>
void DataMapper::LoadHasManyThrough(Record& record,
                                    HasManyThrough<ReferencedRecord, ThroughSpec, OwnerSelector, ReferencedSelector>& field)
{
    using ThroughRecord = ThroughRecordOf<ThroughSpec>;

    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::LoadHasManyThrough");
    ZoneTextObject(RecordTableName<ReferencedRecord>);

    CallOnHasManyThrough<ReferencedRecord, ThroughRecord, Record, OwnerSelector, ReferencedSelector>(
        record, [&](SqlSelectQueryBuilder& selectQuery, auto const& ownerKey) {
            field.Emplace(detail::ToSharedPtrList(Query<ReferencedRecord>(selectQuery.All(), ownerKey)));
        });
}

template <typename FieldType>
void DataMapper::ReloadBelongsTo(FieldType& field)
{
    auto loaded = LoadBelongsTo<FieldType>(field.Value());
    field.Unload();
    field.AdoptFetchedRecord(std::move(loaded));
}

template <typename Record>
void DataMapper::LoadRelations(Record& record)
{
    static_assert(!std::is_const_v<Record>);
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    ZoneScopedN("DataMapper::LoadRelations");
    ZoneTextObject(RecordTableName<Record>);

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    constexpr auto ctx = std::meta::access_context::current();
    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        using FieldType = typename[:std::meta::type_of(el):];
        if constexpr (IsBelongsTo<FieldType>)
        {
            ReloadBelongsTo(record.[:el:]);
        }
        else if constexpr (IsCompositeForeignKey<FieldType>)
        {
            LoadCompositeForeignKey(record, record.[:el:]);
        }
        else if constexpr (IsHasMany<FieldType>)
        {
            LoadHasMany(record, record.[:el:]);
        }
        else if constexpr (IsHasOneThrough<FieldType>)
        {
            LoadHasOneThrough(record, record.[:el:]);
        }
        else if constexpr (IsHasManyThrough<FieldType>)
        {
            LoadHasManyThrough(record, record.[:el:]);
        }
    }
#else
    EnumerateRecordMembers(record, [&]<size_t FieldIndex, typename FieldType>(FieldType& field) {
        if constexpr (IsBelongsTo<FieldType>)
        {
            ReloadBelongsTo(field);
        }
        else if constexpr (IsCompositeForeignKey<FieldType>)
        {
            LoadCompositeForeignKey(record, field);
        }
        else if constexpr (IsHasMany<FieldType>)
        {
            LoadHasMany(record, field);
        }
        else if constexpr (IsHasOneThrough<FieldType>)
        {
            LoadHasOneThrough(record, field);
        }
        else if constexpr (IsHasManyThrough<FieldType>)
        {
            LoadHasManyThrough(record, field);
        }
    });
#endif
}

/// Sets the primary key field(s) of the given record to the specified id value.
template <typename Record, typename ValueType>
inline LIGHTWEIGHT_FORCE_INLINE void DataMapper::SetId(Record& record, ValueType&& id)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    // static_assert(HasPrimaryKey<Record>);

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)

    auto constexpr ctx = std::meta::access_context::current();
    template for (constexpr auto el: define_static_array(nonstatic_data_members_of(^^Record, ctx)))
    {
        using FieldType = typename[:std::meta::type_of(el):];
        if constexpr (IsField<FieldType>)
        {
            // Only a generated key member receives the value; a PrimaryKey::Manual member is the caller's.
            if constexpr (FieldType::IsAutoAssignPrimaryKey || FieldType::IsAutoIncrementPrimaryKey)
            {
                record.[:el:] = std::forward<ValueType>(id);
            }
        }
    }
#else
    EnumerateRecordMembers(record, [&]<size_t I, typename FieldType>(FieldType& field) {
        if constexpr (IsField<FieldType>)
        {
            // Only a generated key member receives the value; a PrimaryKey::Manual member is the caller's.
            if constexpr (FieldType::IsAutoAssignPrimaryKey || FieldType::IsAutoIncrementPrimaryKey)
            {
                field = std::forward<FieldType>(id);
            }
        }
    });
#endif
}

/// Binds all output columns of the record via the given cursor.
template <typename Record, size_t InitialOffset>
inline LIGHTWEIGHT_FORCE_INLINE Record& DataMapper::BindOutputColumns(Record& record, SqlResultCursor& cursor)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    return BindOutputColumns<std::make_integer_sequence<size_t, RecordMemberCount<Record>>, Record, InitialOffset>(record,
                                                                                                                   cursor);
}

template <typename ElementMask, typename Record, size_t InitialOffset>
Record& DataMapper::BindOutputColumns(Record& record, SqlResultCursor& cursor)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");
    static_assert(!std::is_const_v<Record>);

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    auto constexpr ctx = std::meta::access_context::current();
    std::int16_t i = std::int16_t { InitialOffset };
    template for (constexpr auto index: define_static_array(template_arguments_of(^^ElementMask)) | std::views::drop(1))
    {
        constexpr auto el = nonstatic_data_members_of(^^Record, ctx)[[:index:]];
        using FieldType = typename[:std::meta::type_of(el):];
        if constexpr (IsField<FieldType>)
        {
            cursor.BindOutputColumn(i++, &record.[:el:].MutableValue());
        }
        else if constexpr (SqlOutputColumnBinder<FieldType>)
        {
            cursor.BindOutputColumn(i++, &record.[:el:]);
        }
    }
#else
    EnumerateRecordMembers<ElementMask>(
        record, [&cursor, i = SqlColumnIndex { InitialOffset }]<size_t I, typename Field>(Field& field) mutable {
            if constexpr (IsField<Field>)
            {
                cursor.BindOutputColumn(i++, &field.MutableValue());
            }
            else if constexpr (SqlOutputColumnBinder<Field>)
            {
                cursor.BindOutputColumn(i++, &field);
            }
        });
#endif

    return record;
}
template <typename Load>
auto DataMapper::RunRelationLoad(detail::RelationLoadSource& source, Load const& load)
    -> RelationResult<std::invoke_result_t<Load const&, DataMapper&>>
{
    using Result = std::invoke_result_t<Load const&, DataMapper&>;
    return source.Borrow().and_then([&load](std::shared_ptr<DataMapper> const& borrowed) -> RelationResult<Result> {
        try
        {
            if constexpr (std::is_void_v<Result>)
            {
                load(*borrowed);
                return {};
            }
            else
                return load(*borrowed);
        }
        catch (std::exception const& error)
        {
            SqlLogger::GetLogger().OnWarning(std::format("Loading a relation failed: {}", error.what()));
            return std::unexpected { RelationError::QueryFailed };
        }
    });
}

template <typename Each, typename Stream>
RelationResult<void> DataMapper::RunRelationStream(detail::RelationLoadSource& source,
                                                   Each const& each,
                                                   Stream const& stream)
{
    auto callbackError = std::exception_ptr {};
    auto const guarded = [&each, &callbackError](auto const& row) {
        try
        {
            each(row);
        }
        catch (...)
        {
            callbackError = std::current_exception();
            throw;
        }
    };
    auto result = RunRelationLoad(source, [&](DataMapper& dm) { stream(dm, guarded); });
    if (callbackError)
        std::rethrow_exception(callbackError);
    return result;
}

template <typename Record, typename QueryText, typename Callable, typename... InputParameters>
void DataMapper::StreamRecords(QueryText const& query, Callable const& each, InputParameters const&... inputParameters)
{
    // Where an open cursor keeps other connections from writing, a callback that updates a record it is given would
    // wait for this very cursor. There every row is read before the first callback runs.
    if (_connection.QueryFormatter().OpenCursorsBlockWriters())
    {
        for (auto& record: Query<Record>(query, inputParameters...))
            each(record);
        return;
    }

    _stmt.Prepare(query);
    auto cursor = _stmt.Execute(inputParameters...);

    // As for the other readers: a driver that cannot read a bound column again would fail on a value that is
    // longer than its buffer, so growable columns are read one by one there.
    bool const outputColumnsBound = detail::CanSafelyBindOutputColumns<Record>(_stmt.Connection().ReadsBoundColumnsAgain());

    for (;;)
    {
        // A fresh record for every row. A fetch does not necessarily overwrite the whole of a
        // variable-width buffer: a shorter value leaves the tail of the previous one in place, so a string
        // column of a reused record can come back as a blend of two rows.
        auto record = detail::MakeUninitialized<Record>();
        if (outputColumnsBound)
            BindOutputColumns(record, cursor);

        if (!cursor.FetchRow())
            break;

        if (!outputColumnsBound)
            detail::GetAllColumns(cursor, record);

        SetModifiedState<ModifiedState::NotModified>(record);
        // Installed only now that the row is fetched: the loaders capture the record's key values when
        // installed, and before the fetch those are still default-constructed.
        ConfigureRelationAutoLoading(record);
        each(record);
    }
}

template <typename Record>
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void DataMapper::ConfigureRelationAutoLoading(Record& record)
{
    static_assert(DataMapperRecord<Record>, "Record must satisfy DataMapperRecord");

    // Every loader below borrows a mapper of its own from this source for the duration of one load,
    // rather than running on this mapper (which a record may outlive) or on a shared thread-local one:
    // no two loads - nor a load nested inside a streaming Each() - share a statement or connection.
    auto const& source = RelationLoadSourceForLoaders();

    auto const callback = [&]<size_t FieldIndex, typename FieldType>(FieldType& field) {
        if constexpr (IsBelongsTo<FieldType>)
        {
            using ReferencedRecord = FieldType::ReferencedRecord;
            field.SetAutoLoader(typename FieldType::Loader {
                .loadReference = [source](FieldType::ValueType const& value) -> RelationResult<ReferencedRecord> {
                    return RunRelationLoad(*source, [&](DataMapper& dm) { return dm.LoadBelongsTo<FieldType>(value); })
                        .and_then([](std::optional<ReferencedRecord> loaded) -> RelationResult<ReferencedRecord> {
                            if (!loaded)
                                return std::unexpected { RelationError::NotFound };
                            return std::move(*loaded);
                        });
                },
            });
        }
        if constexpr (IsCompositeForeignKey<FieldType>)
        {
            using ReferencedRecord = FieldType::ReferencedRecord;

            // Captured by value, evaluated now while `record` is known to be live - not a pointer to
            // `record` read later from inside the closure. A `std::optional<Record>` returned by value
            // from a query method (QuerySingle, First, ...) is not guaranteed to keep its address: NRVO
            // is not mandated by the standard, and - verified - does not reliably apply to the fuller
            // body of those functions in at least one real build configuration, so a captured pointer
            // can end up pointing at stack memory already reused for something else by the time the
            // loader runs. The trade-off is the same one HasMany/BelongsTo already make: repointing the
            // foreign key after this point does not change what the relation resolves to.
            //
            // OrderedValuesOf() - not ValuesOf() - because QuerySingle emits one WHERE predicate per
            // primary key member in the *referenced record's* member declaration order and binds its
            // arguments positionally. Passing them in connection-declaration order would bind each
            // value to the wrong predicate whenever the two orders differ, which with same-typed key
            // columns fetches a wrong row rather than failing. See CompositeKeyOrderingTests.cpp.
            field.SetAutoLoader(typename FieldType::Loader {
                .loadReference = [source, keys = FieldType::OrderedValuesOf(record)]()
                    -> RelationResult<std::shared_ptr<ReferencedRecord>> {
                    return RunRelationLoad(*source,
                                           [&](DataMapper& dm) { return dm.LoadCompositeForeignKeyRecord<FieldType>(keys); })
                        .and_then(NotFoundIfNull<ReferencedRecord>);
                },
            });
        }
        if constexpr (IsHasMany<FieldType>)
        {
            if constexpr (HasPrimaryKey<Record>)
            {
                using ReferencedRecord = FieldType::ReferencedRecord;
                HasMany<ReferencedRecord, FieldType::InverseSelector>& hasMany = field;
                // Capture the key value by value to avoid dangling references if the record is moved.
                auto pkValue = detail::ReferencedKeyValueOf<
                    ReferencedRecord,
                    InverseBelongsToIndexOf<Record, ReferencedRecord, FieldType::InverseSelector>>(record);
                hasMany.SetAutoLoader(typename FieldType::Loader {
                    .count = [source, pkValue]() -> RelationResult<size_t> {
                        return RunRelationLoad(*source, [&](DataMapper& dm) {
                            auto selectQuery =
                                dm.BuildHasManySelectQuery<Record, ReferencedRecord, FieldType::InverseSelector>();
                            dm._stmt.Prepare(selectQuery.Count());
                            SqlResultCursor cursor = dm._stmt.Execute(pkValue);
                            size_t count = 0;
                            if (cursor.FetchRow())
                                count = cursor.GetColumn<size_t>(1);
                            return count;
                        });
                    },
                    .all = [source, pkValue]() -> RelationResult<typename FieldType::ReferencedRecordList> {
                        return RunRelationLoad(*source, [&](DataMapper& dm) {
                            auto selectQuery =
                                dm.BuildHasManySelectQuery<Record, ReferencedRecord, FieldType::InverseSelector>();
                            return detail::ToSharedPtrList(dm.Query<ReferencedRecord>(selectQuery.All(), pkValue));
                        });
                    },
                    .each = [source, pkValue](auto const& each) -> RelationResult<void> {
                        return RunRelationStream(*source, each, [&](DataMapper& dm, auto const& guarded) {
                            auto selectQuery =
                                dm.BuildHasManySelectQuery<Record, ReferencedRecord, FieldType::InverseSelector>();
                            dm.StreamRecords<ReferencedRecord>(selectQuery.All(), guarded, pkValue);
                        });
                    },
                });
            }
        }
        if constexpr (IsHasOneThrough<FieldType> && HasPrimaryKey<Record>)
        {
            using ReferencedRecord = FieldType::ReferencedRecord;
            using ThroughRecord = FieldType::ThroughRecord;
            // Capture the key value by value to avoid dangling references if the record is moved.
            auto pkValue =
                detail::ReferencedKeyValueOf<ThroughRecord,
                                             InverseBelongsToIndexOf<Record, ThroughRecord, FieldType::OwnerSelector>>(
                    record);
            field.SetAutoLoader(typename FieldType::Loader {
                .loadReference = [source, pkValue]() -> RelationResult<std::shared_ptr<ReferencedRecord>> {
                    return RunRelationLoad(*source,
                                           [&](DataMapper& dm) {
                                               return dm.LoadHasOneThroughByPK<ReferencedRecord,
                                                                               ThroughRecord,
                                                                               Record,
                                                                               FieldType::OwnerSelector,
                                                                               FieldType::ThroughSelector>(pkValue);
                                           })
                        .and_then(NotFoundIfNull<ReferencedRecord>);
                },
            });
        }
        if constexpr (IsHasManyThrough<FieldType> && HasPrimaryKey<Record>)
        {
            using ReferencedRecord = FieldType::ReferencedRecord;
            using ThroughRecord = FieldType::ThroughRecord;
            // Capture the key value by value to avoid dangling references if the record is moved.
            auto pkValue =
                detail::ReferencedKeyValueOf<ThroughRecord,
                                             InverseBelongsToIndexOf<Record, ThroughRecord, FieldType::OwnerSelector>>(
                    record);
            field.SetAutoLoader(typename FieldType::Loader {
                .count = [source, pkValue]() -> RelationResult<size_t> {
                    return RunRelationLoad(*source, [&](DataMapper& dm) {
                        size_t count = 0;
                        dm.CallOnHasManyThroughByPK<ReferencedRecord,
                                                    ThroughRecord,
                                                    Record,
                                                    FieldType::OwnerSelector,
                                                    FieldType::ReferencedSelector>(
                            pkValue, [&](SqlSelectQueryBuilder& selectQuery, auto const& pk) {
                                dm._stmt.Prepare(selectQuery.Count());
                                SqlResultCursor cursor = dm._stmt.Execute(pk);
                                if (cursor.FetchRow())
                                    count = cursor.GetColumn<size_t>(1);
                            });
                        return count;
                    });
                },
                .all = [source, pkValue]() -> RelationResult<typename FieldType::ReferencedRecordList> {
                    return RunRelationLoad(*source, [&](DataMapper& dm) {
                        typename FieldType::ReferencedRecordList result;
                        dm.CallOnHasManyThroughByPK<ReferencedRecord,
                                                    ThroughRecord,
                                                    Record,
                                                    FieldType::OwnerSelector,
                                                    FieldType::ReferencedSelector>(
                            pkValue, [&](SqlSelectQueryBuilder& selectQuery, auto const& pk) {
                                result = detail::ToSharedPtrList(dm.Query<ReferencedRecord>(selectQuery.All(), pk));
                            });
                        return result;
                    });
                },
                .each = [source, pkValue](auto const& each) -> RelationResult<void> {
                    return RunRelationStream(*source, each, [&](DataMapper& dm, auto const& guarded) {
                        dm.CallOnHasManyThroughByPK<ReferencedRecord,
                                                    ThroughRecord,
                                                    Record,
                                                    FieldType::OwnerSelector,
                                                    FieldType::ReferencedSelector>(
                            pkValue, [&](SqlSelectQueryBuilder& selectQuery, auto const& pk) {
                                dm.StreamRecords<ReferencedRecord>(selectQuery.All(), guarded, pk);
                            });
                    });
                },
            });
        }
    };

#if defined(LIGHTWEIGHT_CXX26_REFLECTION)
    constexpr auto ctx = std::meta::access_context::current();

    Reflection::template_for<0, nonstatic_data_members_of(^^Record, ctx).size()>([&callback, &record]<auto I>() {
        constexpr auto localctx = std::meta::access_context::current();
        constexpr auto members = define_static_array(nonstatic_data_members_of(^^Record, localctx));
        using FieldType = typename[:std::meta::type_of(members[I]):];
        callback.template operator()<I, FieldType>(record.[:members[I]:]);
    });
#else
    EnumerateRecordMembers(record, callback);
#endif
}

template <typename T>
std::optional<T> DataMapper::Execute(std::string_view sqlQueryString)
{
    ZoneScopedN("DataMapper::Execute(string)");
    ZoneTextObject(sqlQueryString);
    return _stmt.ExecuteDirectScalar<T>(sqlQueryString);
}

} // namespace Lightweight

#include "../Async/DataMapperAsync.hpp"
