// SPDX-License-Identifier: Apache-2.0

#pragma once

// See SqlOdbcPrelude.hpp's header comment for why this replaces a direct <Windows.h> include.
#include "Api.hpp"
#include "DataBinder/Core.hpp"
#include "DataBinder/SqlDate.hpp"
#include "DataBinder/SqlDateTime.hpp"
#include "DataBinder/SqlDynamicNumeric.hpp"
#include "DataBinder/SqlFixedString.hpp"
#include "DataBinder/SqlGuid.hpp"
#include "DataBinder/SqlNumeric.hpp"
#include "DataBinder/StringInterface.hpp"
#include "DataBinder/UnicodeConverter.hpp"
#include "DataMapper/Record.hpp"
#include "SqlConnection.hpp"
#include "SqlOdbcPrelude.hpp"
#include "SqlPreparedStatementCache.hpp"
#include "SqlQuery.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlServerType.hpp"
#include "SqlStatistics.hpp"
#include "TracyProfiler.hpp"
#include "Utils.hpp"

#include <reflection-cpp/reflection.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <functional>
#include <limits>
#include <optional>
#include <ranges>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <sql.h>
#include <sqlext.h>
#include <sqlspi.h>
#include <sqltypes.h>

namespace Lightweight
{

struct SqlRawColumn;

/// @brief Represents an SQL query object, that provides a ToSql() method.
template <typename QueryObject>
concept SqlQueryObject = requires(QueryObject const& queryObject) {
    { queryObject.ToSql() } -> std::convertible_to<std::string>;
};

/// @brief Represents a query object that also knows the name of each column it projects.
///
/// Satisfied by the SELECT query builder's composed query, which records the caller-given name of every
/// projected column as the projection is assembled. Statements executed from such a query object can
/// resolve result columns by name — see the name-taking @c GetColumn overload of @c SqlResultCursor.
template <typename QueryObject>
concept SqlNamedProjectionQueryObject = SqlQueryObject<QueryObject> && requires(QueryObject const& queryObject) {
    { queryObject.ProjectedFieldNames() } -> std::convertible_to<std::span<std::string const>>;
    { queryObject.ProjectionHasWildcard() } -> std::convertible_to<bool>;
};

class SqlResultCursor;
class SqlVariantRowCursor;
class RowArrayCursor;
template <typename T>
class SqlRowIterator;

/// @brief High level API for (prepared) raw SQL statements
///
/// @ingroup CoreApi
/// SQL prepared statement lifecycle:
/// 1. Prepare the statement
/// 2. Optionally bind output columns to local variables
/// 3. Execute the statement (optionally with input parameters)
/// 4. Fetch rows (if any)
/// 5. Repeat steps 3 and 4 as needed
class [[nodiscard]] SqlStatement final: public SqlDataBinderCallback
{
  public:
    /// Construct a new SqlStatement object, using a new connection, and connect to the default database.
    LIGHTWEIGHT_API SqlStatement();

    /// Move constructor.
    LIGHTWEIGHT_API SqlStatement(SqlStatement&& other) noexcept;
    /// Move assignment operator.
    LIGHTWEIGHT_API SqlStatement& operator=(SqlStatement&& other) noexcept;

    SqlStatement(SqlStatement const&) noexcept = delete;
    SqlStatement& operator=(SqlStatement const&) noexcept = delete;

    /// Construct a new SqlStatement object, using the given connection.
    LIGHTWEIGHT_API explicit SqlStatement(SqlConnection& relatedConnection);

    /// Construct a new empty SqlStatement object. No SqlConnection is associated with this statement.
    LIGHTWEIGHT_API explicit SqlStatement(std::nullopt_t /*nullopt*/);

    LIGHTWEIGHT_API ~SqlStatement() noexcept final;

    /// Checks whether the statement's connection is alive and the statement handle is valid.
    [[nodiscard]] LIGHTWEIGHT_API bool IsAlive() const noexcept;

    /// Checks whether the statement has been prepared.
    [[nodiscard]] LIGHTWEIGHT_API bool IsPrepared() const noexcept;

    /// Retrieves the connection associated with this statement.
    [[nodiscard]] LIGHTWEIGHT_API SqlConnection& Connection() noexcept;

    /// Retrieves the connection associated with this statement.
    [[nodiscard]] LIGHTWEIGHT_API SqlConnection const& Connection() const noexcept;

    /// Retrieves the last error information with respect to this SQL statement handle.
    [[nodiscard]] LIGHTWEIGHT_API SqlErrorInfo LastError() const;

    /// Creates a new query builder for the given table, compatible with the SQL server being connected.
    LIGHTWEIGHT_API SqlQueryBuilder Query(std::string_view const& table = {}) const;

    /// Creates a new query builder for the given table with an alias, compatible with the SQL server being connected.
    [[nodiscard]] LIGHTWEIGHT_API SqlQueryBuilder QueryAs(std::string_view const& table,
                                                          std::string_view const& tableAlias) const;

    /// Retrieves the native handle of the statement.
    [[nodiscard]] LIGHTWEIGHT_API SQLHSTMT NativeHandle() const noexcept;

    /// Prepares the statement for execution.
    ///
    /// @note When preparing a new SQL statement the previously executed statement, yielding a result set,
    ///       must have been closed.
    LIGHTWEIGHT_API void Prepare(std::string_view query) &;

    /// Prepares the statement for execution on an rvalue reference and returns the statement.
    LIGHTWEIGHT_API SqlStatement Prepare(std::string_view query) &&;

    /// Prepares the statement for execution.
    ///
    /// @note When preparing a new SQL statement the previously executed statement, yielding a result set,
    ///       must have been closed.
    void Prepare(SqlQueryObject auto const& queryObject) &;

    /// Prepares the statement from a query object on an rvalue reference and returns the statement.
    SqlStatement Prepare(SqlQueryObject auto const& queryObject) &&;

    /// Retrieves the last prepared query string.
    [[nodiscard]] std::string const& PreparedQuery() const noexcept;

    /// @brief Whether this statement takes part in its connection's prepared-statement cache.
    /// @return The configured participation mode (@c SqlPreparedStatementCaching::Enabled by default).
    [[nodiscard]] SqlPreparedStatementCaching PreparedStatementCaching() const noexcept;

    /// @brief Opts this statement in or out of its connection's prepared-statement cache.
    ///
    /// Only has an effect while the connection has a non-zero cache capacity (see
    /// @c SqlConnection::SetPreparedStatementCacheCapacity). Opt out for a statement whose query plan
    /// must be re-derived — for instance because it runs across a schema change.
    ///
    /// The handle this statement currently holds is unaffected; from the next @c Prepare() on it is
    /// simply neither taken from nor given back to the pool.
    ///
    /// @param caching Whether pooled handles may be reused by, and published from, this statement.
    LIGHTWEIGHT_API void SetPreparedStatementCaching(SqlPreparedStatementCaching caching) noexcept;

    /// @brief Bounds how long each later execution of this statement may run, where the driver supports it.
    ///
    /// The timeout belongs to this statement: it stays in effect across @c Prepare() and @c ExecuteDirect(),
    /// also when the prepared-statement cache gives the statement another ODBC handle, and it never reaches
    /// another statement of the connection, not even one that takes over this statement's pooled handle.
    /// It bounds a single execution rather than a sequence of them, and neither a @c DataMapper nor a
    /// lazily loaded relation uses it.
    ///
    /// What the driver does with it (see docs/usage.md):
    /// - MS SQL Server fails the execution with SQLSTATE @c HYT00.
    /// - PostgreSQL fails it with SQLSTATE @c 57014.
    /// - SQLite ignores it: the query runs to completion, and @ref QueryTimeout() reads @c 0.
    ///
    /// @c IsQueryTimeoutError recognises both failures. @ref SqlRetryPolicy treats SQL Server's @c HYT00 as
    /// transient, so running such a statement under a retry policy spends the timeout once per attempt.
    ///
    /// @param timeout The bound in whole seconds; @c 0 lifts it.
    /// @throws std::invalid_argument If @p timeout is negative.
    /// @throws SqlException If the driver rejects the value.
    LIGHTWEIGHT_API void SetQueryTimeout(std::chrono::seconds timeout);

    /// @brief Reads the query timeout from the driver.
    ///
    /// A driver that ignores the timeout reports @c 0 here whatever was set, so this tells whether
    /// @ref SetQueryTimeout() can have any effect.
    ///
    /// @return The timeout currently in effect on the statement handle; @c 0 means none.
    /// @throws SqlException If the driver cannot report it.
    [[nodiscard]] LIGHTWEIGHT_API std::chrono::seconds QueryTimeout() const;

    /// Binds an input parameter to the prepared statement at the given column index.
    ///
    /// The value is bound by address: the driver reads it at every @c Execute() until the parameter is
    /// bound again or another query is prepared, so @p arg must stay alive as long as it is executed.
    /// Temporaries are therefore rejected at compile time. A copy the binder made of @p arg (e.g. a
    /// converted string) is kept by the statement for as long as the binding.
    ///
    /// Some binders bind a copy, made when binding, rather than @p arg itself: @c SqlGuid, @c SqlDynamicNumeric,
    /// text that is converted (UTF-8 and UTF-32 strings everywhere, narrow strings on PostgreSQL or under the
    /// SQLite driver's code-page option), @c SqlDateTime on the legacy SQL Server driver, and on SQLite
    /// @c int8_t and @c uint32_t. For those, a change to @p arg after binding is not seen by the next
    /// @c Execute(): bind the value again (or pass it to @c Execute()) after changing it.
    ///
    /// The indicator and staging storage a bind takes belongs to its parameter and is reused by that
    /// parameter's binding after next, so binding by hand and executing in a loop, prepared or direct, holds at
    /// most two bindings' storage per parameter; it is freed with the statement. A copy a binder made is released
    /// when its parameter is bound again after an execution, so it does not accumulate either.
    ///
    /// The values an execute with arguments or a batch bound need not outlive that call, so the first bind by hand
    /// after it resets those bindings: bind every parameter again before the next @c Execute(), or it fails with
    /// the driver's "parameter not bound" error.
    ///
    /// @param columnIndex The 1-based parameter index.
    /// @param arg The value to bind; it must outlive every @c Execute() of this binding.
    template <SqlInputParameterBinder Arg>
    void BindInputParameter(SQLSMALLINT columnIndex, Arg const& arg);

    /// Binds an input parameter to the prepared statement at the given column index with a column name hint.
    ///
    /// @param columnIndex The 1-based parameter index.
    /// @param arg The value to bind; it must outlive every @c Execute() of this binding.
    /// @param columnNameHint The column name, reported to the SQL logger.
    template <SqlInputParameterBinder Arg, typename ColumnName>
    void BindInputParameter(SQLSMALLINT columnIndex, Arg const& arg, ColumnName&& columnNameHint);

    /// Deleted: a temporary would be destroyed before the driver reads it at @c Execute() time.
    template <SqlInputParameterBinder Arg>
    void BindInputParameter(SQLSMALLINT columnIndex, Arg const&& arg) = delete;

    /// Deleted: a temporary would be destroyed before the driver reads it at @c Execute() time.
    template <SqlInputParameterBinder Arg, typename ColumnName>
    void BindInputParameter(SQLSMALLINT columnIndex, Arg const&& arg, ColumnName&& columnNameHint) = delete;

    /// Binds the given arguments to the prepared statement and executes it.
    ///
    /// A parameter bound by hand afterwards first resets the bindings this call made, so every parameter must
    /// then be bound again: an @c Execute() with one left unbound fails (07002 on SQL Server, HY000 on SQLite and
    /// PostgreSQL).
    template <SqlInputParameterBinder... Args>
    [[nodiscard]] SqlResultCursor Execute(Args const&... args);

    /// Binds the given arguments to the prepared statement and executes it.
    ///
    /// A parameter bound by hand afterwards first resets the bindings this call made, so every parameter must
    /// then be bound again: an @c Execute() with one left unbound fails (07002 on SQL Server, HY000 on SQLite and
    /// PostgreSQL).
    [[nodiscard]] LIGHTWEIGHT_API SqlResultCursor ExecuteWithVariants(std::vector<SqlVariant> const& args);

    /// Executes the prepared statement on a batch of data.
    ///
    /// Each parameter represents a column, to be bound as input parameter.
    /// The element types of each column container must be explicitly supported.
    ///
    /// In order to support column value types, their underlying storage must be contiguous.
    /// Also the input range itself must be contiguous.
    /// If any of these conditions are not met, the function will not compile - use ExecuteBatch() instead.
    ///
    /// A parameter bound by hand afterwards first resets the bindings this call made, so every parameter must
    /// then be bound again: an @c Execute() with one left unbound fails (07002 on SQL Server, HY000 on SQLite and
    /// PostgreSQL).
    template <SqlInputParameterBatchBinder FirstColumnBatch, std::ranges::contiguous_range... MoreColumnBatches>
    [[nodiscard]] SqlResultCursor ExecuteBatchNative(FirstColumnBatch const& firstColumnBatch,
                                                     MoreColumnBatches const&... moreColumnBatches);

    /// Executes the prepared statement on a batch of data.
    ///
    /// Each parameter represents a column, to be bound as input parameter,
    /// and the number of elements in these bound column containers will
    /// mandate how many executions will happen.
    ///
    /// This function will bind and execute each row separately,
    /// which is less efficient than ExecuteBatchNative(), but works non-contiguous input ranges.
    ///
    /// A parameter bound by hand afterwards first resets the bindings this call made, so every parameter must
    /// then be bound again: an @c Execute() with one left unbound fails (07002 on SQL Server, HY000 on SQLite and
    /// PostgreSQL).
    template <SqlInputParameterBatchBinder FirstColumnBatch, std::ranges::range... MoreColumnBatches>
    [[nodiscard]] SqlResultCursor ExecuteBatchSoft(FirstColumnBatch const& firstColumnBatch,
                                                   MoreColumnBatches const&... moreColumnBatches);

    /// Executes the prepared statement on a batch of data.
    ///
    /// Each parameter represents a column, to be bound as input parameter,
    /// and the number of elements in these bound column containers will
    /// mandate how many executions will happen.
    ///
    /// A parameter bound by hand afterwards first resets the bindings this call made, so every parameter must
    /// then be bound again: an @c Execute() with one left unbound fails (07002 on SQL Server, HY000 on SQLite and
    /// PostgreSQL).
    template <SqlInputParameterBatchBinder FirstColumnBatch, std::ranges::range... MoreColumnBatches>
    [[nodiscard]] SqlResultCursor ExecuteBatch(FirstColumnBatch const& firstColumnBatch,
                                               MoreColumnBatches const&... moreColumnBatches);

    /// Executes the prepared statement on a batch of SqlRawColumn-prepared data.
    ///
    /// A parameter bound by hand afterwards first resets the bindings this call made, so every parameter must
    /// then be bound again: an @c Execute() with one left unbound fails (07002 on SQL Server, HY000 on SQLite and
    /// PostgreSQL).
    ///
    /// @param columns The columns to bind as input parameters.
    /// @param rowCount The number of rows to execute.
    [[nodiscard]] LIGHTWEIGHT_API SqlResultCursor ExecuteBatch(std::span<SqlRawColumn const> columns, size_t rowCount);

    /// Executes the prepared statement on a batch of SqlRawColumn-prepared data, reporting the
    /// outcome of each row (parameter set).
    ///
    /// Unlike the overload without a status array, this one does not accept a partial success: a
    /// driver that continues past a failing parameter set (SQL Server does) returns
    /// `SQL_SUCCESS_WITH_INFO`, which only the status array tells apart from a full success.
    /// The status and processed pointers are bound for this execution only, and reset on every exit.
    ///
    /// A parameter bound by hand afterwards first resets the bindings this call made, so every parameter must
    /// then be bound again: an @c Execute() with one left unbound fails (07002 on SQL Server, HY000 on SQLite and
    /// PostgreSQL).
    ///
    /// @param columns The columns to bind as input parameters.
    /// @param rowCount The number of rows to execute.
    /// @param paramStatus Receives one status per row (`SQL_PARAM_SUCCESS`, `SQL_PARAM_ERROR`, ...);
    ///        at least @p rowCount entries. Entries the driver does not fill read `SQL_PARAM_UNUSED`;
    ///        a driver that stops at the first failing row leaves the rows after it that way.
    /// @param paramsProcessed Receives the number of rows the driver processed; @p rowCount if the
    ///        driver does not report it.
    /// @return The cursor of the execution.
    /// @throws SqlException if the execution fails, if any row reports `SQL_PARAM_ERROR` (carrying
    ///         the first diagnostic record), or if the driver processed fewer than @p rowCount rows.
    ///         @p paramStatus and @p paramsProcessed hold what the driver reported either way.
    /// @throws std::invalid_argument if the column count does not match the prepared statement or
    ///         @p paramStatus holds fewer than @p rowCount entries.
    [[nodiscard]] LIGHTWEIGHT_API SqlResultCursor ExecuteBatch(std::span<SqlRawColumn const> columns,
                                                               std::size_t rowCount,
                                                               std::span<SQLUSMALLINT> paramStatus,
                                                               SQLULEN& paramsProcessed);

    /// Executes the prepared statement once per row of a *row-major* batch, preferring native ODBC
    /// row-wise array binding (a single zero-copy @c SQLExecute) and transparently falling back to a
    /// prepare-once + per-row execute when native binding is not possible.
    ///
    /// Unlike the column-major @c ExecuteBatch overloads, the data here is laid out as an array of row
    /// structs (e.g. records). Each @p accessors invocable maps a row to one bound column's value,
    /// returning a reference into the row (so the native path binds the value in place):
    /// @code
    /// stmt.ExecuteBatch(std::span { records }, [](Record const& r) -> auto const& { return r.id.Value(); }, ...);
    /// @endcode
    ///
    /// The native row-wise path is taken when every column value type is row-bindable
    /// (@c SqlNativeRowBindableValue, or @c std::optional of such a non-numeric type), every accessor
    /// returns an lvalue reference, the row stride satisfies the indicator-alignment requirement, and the
    /// driver advertises parameter-array support (@ref SqlConnection::SupportsNativeRowBatch). A
    /// per-row runtime stride check guards against accessors that are not constant-offset subobjects.
    /// Otherwise the soft path is used, which correctly binds every supported type (strings, binary,
    /// variant, @c std::optional of any type, …) one row at a time. An accessor may also return its value
    /// by value (a computed or converted value): the soft path keeps that value alive until its row has
    /// executed. An accessor may be called more than once per row (a check of every row's values runs
    /// before the first row is bound), and the accessors of one row are called in an unspecified order, so
    /// they should be free of side effects.
    ///
    /// A parameter bound by hand afterwards first resets the bindings this call made, so every parameter must
    /// then be bound again: an @c Execute() with one left unbound fails (07002 on SQL Server, HY000 on SQLite and
    /// PostgreSQL).
    ///
    /// @param rows Contiguous range of row structs (e.g. @c std::span<Record const>).
    /// @param accessors One invocable per bound column; @c accessor(row) yields that column's value.
    /// @return A result cursor for the executed batch (empty when @p rows is empty).
    template <std::ranges::contiguous_range Rows, typename... ColumnAccessors>
        requires(sizeof...(ColumnAccessors) >= 1
                 && (std::invocable<ColumnAccessors const&, std::ranges::range_value_t<Rows> const&> && ...))
    [[nodiscard]] SqlResultCursor ExecuteBatch(Rows const& rows, ColumnAccessors const&... accessors);

    /// Executes the given query directly.
    [[nodiscard]] LIGHTWEIGHT_API SqlResultCursor
    ExecuteDirect(std::string_view const& query, std::source_location location = std::source_location::current());

    /// Executes the given query directly.
    [[nodiscard]] SqlResultCursor ExecuteDirect(SqlQueryObject auto const& query,
                                                std::source_location location = std::source_location::current());

    /// Executes @p query and prepares bulk row-array fetching with up to @p arrayDepth rows per
    /// SQLFetchScroll round-trip.
    ///
    /// This is a fast-path alternative to the per-cell SQLGetData loop used by the regular result
    /// cursor: it binds one contiguous buffer per result column and materializes whole row blocks
    /// per ODBC round-trip. Only fixed-stride column types are supported (integers, floating point,
    /// and bounded character columns). LOB / unbounded columns (varchar(max)/text/varbinary(max))
    /// are rejected by the returned cursor's construction.
    ///
    /// @param query The SQL query to execute.
    /// @param arrayDepth Maximum number of rows materialized per SQLFetchScroll call (must be > 0).
    /// @return A RowArrayCursor bound to this statement's result set.
    [[nodiscard]] LIGHTWEIGHT_API RowArrayCursor ExecuteBatchFetch(std::string_view query, std::size_t arrayDepth);

    /// Executes an SQL migration query, as created b the callback.
    template <typename Callable>
        requires std::invocable<Callable, SqlMigrationQueryBuilder&>
    void MigrateDirect(Callable const& callable, std::source_location location = std::source_location::current());

    /// Executes the given query, assuming that only one result row and column is affected, that one will be
    /// returned.
    ///
    /// @return The first column of the first row, or @c std::nullopt when that value is NULL or the query
    ///         returned no row.
    template <typename T>
        requires(!std::same_as<T, SqlVariant>)
    [[nodiscard]] std::optional<T> ExecuteDirectScalar(std::string_view const& query,
                                                       std::source_location location = std::source_location::current());

    /// Executes the given query and returns the single result as an SqlVariant.
    ///
    /// @return The first column of the first row; a NULL value as @c SqlNullValue.
    /// @throws SqlException (SQLSTATE 02000) when the query returned no row.
    template <typename T>
        requires(std::same_as<T, SqlVariant>)
    [[nodiscard]] T ExecuteDirectScalar(std::string_view const& query,
                                        std::source_location location = std::source_location::current());

    /// Executes the given query, assuming that only one result row and column is affected, that one will be
    /// returned.
    ///
    /// @return The first column of the first row, or @c std::nullopt when that value is NULL or the query
    ///         returned no row.
    template <typename T>
        requires(!std::same_as<T, SqlVariant>)
    [[nodiscard]] std::optional<T> ExecuteDirectScalar(SqlQueryObject auto const& query,
                                                       std::source_location location = std::source_location::current());

    /// Executes the given query object and returns the single result as an SqlVariant.
    ///
    /// @return The first column of the first row; a NULL value as @c SqlNullValue.
    /// @throws SqlException (SQLSTATE 02000) when the query returned no row.
    template <typename T>
        requires(std::same_as<T, SqlVariant>)
    [[nodiscard]] T ExecuteDirectScalar(SqlQueryObject auto const& query,
                                        std::source_location location = std::source_location::current());

    /// Retrieves the last insert ID of the given table.
    [[nodiscard]] LIGHTWEIGHT_API size_t LastInsertId(std::string_view tableName);

    /// @brief Steps through every result the last execution still has pending and throws for the
    /// first one that failed.
    ///
    /// A batch of several statements can report an error of a later statement only when its
    /// result is reached (on SQL Server, every statement that produces a row count is a result of
    /// its own). Closing the cursor discards those results without looking, because it must not
    /// throw. Call this after executing a batch whose failure must not go unnoticed.
    ///
    /// @param location The caller's source location, reported with the error.
    /// @throws SqlException A pending result reports an error; 08003 when the statement's connection session
    ///         ended (see SqlConnection::SessionId()).
    LIGHTWEIGHT_API void ConsumePendingResults(std::source_location location = std::source_location::current());

  private:
    friend class SqlResultCursor;
    friend class RowArrayCursor;
    friend class SqlVariantRowIterator;
    template <typename T>
    friend class SqlRowIterator;

    /// @return The number of rows the last query affected.
    /// @throws SqlException 08003 when the statement's connection session ended.
    [[nodiscard]] LIGHTWEIGHT_API size_t NumRowsAffected() const;
    /// @return The number of columns of the last query's result set.
    /// @throws SqlException 08003 when the statement's connection session ended.
    [[nodiscard]] LIGHTWEIGHT_API size_t NumColumnsAffected() const;
    [[nodiscard]] LIGHTWEIGHT_API bool FetchRow();
    [[nodiscard]] LIGHTWEIGHT_API std::expected<bool, SqlErrorInfo> TryFetchRow(
        std::source_location location = std::source_location::current()) noexcept;
    void CloseCursor() noexcept;

    /// @brief Binds the given output column variables to the result columns of this statement.
    ///
    /// The binding outlives the result set and the cursor: executing the prepared statement again
    /// fetches into the same variables. Preparing or directly executing another query drops it.
    /// @tparam Args ODBC-bindable output column types.
    /// @param args Pointers to caller-owned storage for each result column, in order.
    template <SqlOutputColumnBinder... Args>
    void BindOutputColumns(Args*... args);

    /// @brief Binds the members of @p records to the result columns of this statement
    /// in declaration order, via reflection.
    /// @tparam Records Aggregate record types whose members map to result columns.
    /// @param records Pointers to caller-owned record instances.
    template <typename... Records>
        requires(((std::is_class_v<Records> && std::is_aggregate_v<Records>) && ...))
    void BindOutputColumnsToRecord(Records*... records);

    /// @brief Binds a single output column variable to the result column at @p columnIndex.
    /// @tparam T An ODBC-bindable output column type.
    /// @param columnIndex 1-based result column index.
    /// @param arg Pointer to caller-owned storage for the column value.
    template <SqlOutputColumnBinder T>
    void BindOutputColumn(SQLUSMALLINT columnIndex, T* arg);

    /// @brief Reads column @p column of the current row into @p result.
    /// @param column 1-based result column index.
    /// @param result Receives the value; on NULL its empty value (@c std::nullopt, a NULL @c SqlVariant,
    ///               @c T {}), on the per-row and the block-prefetched path alike.
    /// @return @c false if the value is NULL.
    template <SqlGetColumnNativeType T>
    [[nodiscard]] bool GetColumn(SQLUSMALLINT column, T* result) const;

    /// @brief Reads column @p column of the current row.
    /// @param column 1-based result column index.
    /// @return The value. A NULL cell reads as @c std::nullopt or a NULL @c SqlVariant for those two
    ///         types; for any other @p T it throws @c std::runtime_error, on the per-row and the
    ///         block-prefetched path alike.
    template <SqlGetColumnNativeType T>
    [[nodiscard]] T GetColumn(SQLUSMALLINT column) const;

    /// @brief Native row-wise batch execution: binds each column in place over @p rows and submits the
    /// whole batch in a single @c SQLExecute. Precondition: every column is row-bindable.
    template <std::ranges::contiguous_range Rows, typename... ColumnAccessors>
    [[nodiscard]] SqlResultCursor ExecuteBatchNativeRowWise(Rows const& rows, ColumnAccessors const&... accessors);

    /// @brief Soft row-major batch execution: binds and executes each row individually. Works for every
    /// supported column type and is the fallback when native row-wise binding does not apply.
    template <std::ranges::contiguous_range Rows, typename... ColumnAccessors>
    [[nodiscard]] SqlResultCursor ExecuteBatchSoftRowMajor(Rows const& rows, ColumnAccessors const&... accessors);

    /// @brief Native row-wise array fetch: materializes the already-executed result set into @p out by
    /// binding every result column row-wise over a contiguous block of @p out's records and pulling whole
    /// blocks per @c SQLFetchScroll round-trip. The read-side mirror of @c ExecuteBatchNativeRowWise.
    ///
    /// Each @p accessors invocable maps a record to one bound column's mutable value reference (the same
    /// declaration-order column set the per-row path binds), so the driver writes results in place — no
    /// per-cell @c SQLGetData and no intermediate copy. @p out is grown a block at a time and trimmed to
    /// the exact row count on the final partial block.
    ///
    /// A result set with an @c int8_t or @c uint32_t column is read per row where the driver does not convert
    /// those C types over their full range (SQLite, see @c SqlQueryFormatter::ConvertsNarrowIntegerCTypes).
    ///
    /// @pre Every accessor's value type satisfies @c SqlRowWiseFetchableColumn and
    ///      @c sizeof(Record) % alignof(SQLLEN) == 0 (so the row-strided indicator slots stay aligned).
    ///      The caller (DataMapper) guarantees both before selecting this path.
    /// @param out Destination vector; results are appended to its current contents.
    /// @param arrayDepth Requested maximum rows per @c SQLFetchScroll (clamped to a memory budget).
    /// @param accessors One invocable per result column; @c accessor(record) yields its mutable value.
    /// @throws SqlException when a fetch fails, a row of a block comes back with an error (the first diagnostic
    ///         that is not a warning), or a fetched @c bool stands for neither @c false nor @c true (22003).
    ///         @p out then holds what it held before plus the rows of the blocks fetched in full before the failing
    ///         one; the failing block's rows are removed.
    template <typename Record, typename... ColumnAccessors>
    void FetchAllRowWise(std::vector<Record>& out, std::size_t arrayDepth, ColumnAccessors const&... accessors);

    /// @brief Row-wise array-binds one output column over a record block; returns the row-strided
    /// indicator buffer to feed @c FinalizeRowWiseOutputColumn. For optional columns every row's
    /// optional is pre-engaged so the contained storage is valid to bind into.
    template <typename ValueType>
    [[nodiscard]] SQLLEN* BindRowWiseOutputColumn(SQLUSMALLINT column,
                                                  void* base0,
                                                  std::size_t rowStride,
                                                  std::size_t depth);

    /// @brief Issues the row-wise @c SQLBindCol for one non-optional value type @p Value at @p base0 (the
    /// value slot in record 0; the driver strides it by the active @c SQL_ATTR_ROW_BIND_TYPE). Fixed-
    /// capacity char strings bind their inline buffer as @c SQL_C_CHAR (length fixed up per row
    /// afterwards); all other types bind in place via their @c SqlDataBinder::OutputColumn.
    template <typename Value>
    void BindRowWiseValue(SQLUSMALLINT column, void* base0, SQLLEN* indicators);

    /// @brief Post-fetch fixup for one row-wise output column: resets each NULL row's @c std::optional to
    /// @c std::nullopt (no-op for non-optional columns, whose value is materialized in place), and checks each
    /// @c bool the driver wrote in place (see @ref CheckRowWiseBool).
    /// @param booleanTrueMayBeMinusOne Whether the byte 0xFF is the dialect's form of a boolean true.
    /// @throws SqlException 22003 for a @c bool byte that stands for neither @c false nor @c true.
    template <typename ValueType>
    static void FinalizeRowWiseOutputColumn(void* base0,
                                            std::size_t rowStride,
                                            std::size_t rowCount,
                                            SQLLEN const* indicators,
                                            SQLUSMALLINT column,
                                            bool booleanTrueMayBeMinusOne);

    /// @brief Checks the byte the driver wrote in place into a row-wise fetched @c bool: 0 and 1 stay, 0xFF (a
    /// boolean true reported as -1) becomes 1 where @p booleanTrueMayBeMinusOne, and anything else (the PostgreSQL
    /// driver writes a number's low byte) is set to 0, so the record holds a valid @c bool, and fails the fetch
    /// with SQLSTATE 22003, as the per-row read of that @c bool does.
    /// @param value The record's @c bool, read and written only as its byte.
    /// @param column The 1-based column index, for the error.
    /// @param booleanTrueMayBeMinusOne Whether the byte 0xFF is the dialect's form of a boolean true.
    static void CheckRowWiseBool(bool* value, SQLUSMALLINT column, bool booleanTrueMayBeMinusOne);

    template <SqlGetColumnNativeType T>
    [[nodiscard]] std::optional<T> GetNullableColumn(SQLUSMALLINT column) const;

    template <SqlGetColumnNativeType T>
    [[nodiscard]] T GetColumnOr(SQLUSMALLINT column, T&& defaultValue) const;

    /// @brief Resolves a projected column name to its 1-based result column index.
    ///
    /// The mapping comes from the query builder that composed the statement's query, not from the
    /// driver: result-set metadata cannot report table names portably (the SQL Server driver leaves
    /// them empty under the default forward-only cursor), so a builder-recorded mapping is the only
    /// one that behaves identically on every supported database.
    ///
    /// @param name The column name exactly as spelled in the query builder.
    /// @return The 1-based result column index of @p name.
    /// @throws std::invalid_argument If the statement carries no name mapping (raw SQL, or a
    ///         projection containing a wildcard), if @p name was never projected, or if @p name was
    ///         projected more than once and is therefore ambiguous.
    [[nodiscard]] LIGHTWEIGHT_API SQLUSMALLINT ResolveColumnName(std::string_view name) const;

    /// @brief Renders the projected column names for a diagnostic message.
    [[nodiscard]] LIGHTWEIGHT_API std::string DescribeProjectedFieldNames() const;

    LIGHTWEIGHT_API void RequireSuccess(SQLRETURN error,
                                        std::source_location sourceLocation = std::source_location::current()) const;
    LIGHTWEIGHT_API void PlanPostExecuteCallback(std::function<void()>&& cb) override;
    LIGHTWEIGHT_API void KeepInputParameterAlive(SQLUSMALLINT column, std::shared_ptr<void const> buffer) override;
    LIGHTWEIGHT_API void PlanPostProcessOutputColumn(std::function<void()>&& cb) override;
    LIGHTWEIGHT_API void PlanPreFetchOutputColumn(SqlOutputColumnPreFetch const& step) override;
    [[nodiscard]] LIGHTWEIGHT_API std::size_t MinimumOutputColumnSize(SQLUSMALLINT column,
                                                                      SqlOutputColumnLength length) override;
    /// @brief Starts binding output column @p column: drops the column's previously planned pre-fetch
    /// and post-process callbacks and attributes the ones planned next to it, so re-binding a column
    /// replaces its callbacks instead of accumulating them.
    LIGHTWEIGHT_API void BeginOutputColumnBinding(SQLUSMALLINT column) noexcept;
    /// @brief Binds @p arg as output column @p column with @c SqlDataBinder<T>::OutputColumn right away.
    /// @tparam T The bound variable's type.
    /// @param column The 1-based column index.
    /// @param arg The variable the column is fetched into.
    template <SqlOutputColumnBinder T>
    void BindOutputColumnNow(SQLUSMALLINT column, T* arg);
    /// @brief Resets a bound output variable to its default value; see @ref PlanNullReset.
    using NullResetFunction = void (*)(void* target) noexcept;
    /// @brief Plans that output column @p column's bound variable @p target is reset by @p reset after every
    /// fetch whose row is NULL there, as @p indicator tells; replaces an earlier plan for the column.
    /// @param column The 1-based column index.
    /// @param indicator The column's length indicator.
    /// @param target The value to reset.
    /// @param reset Resets @p target.
    LIGHTWEIGHT_API void PlanNullReset(SQLUSMALLINT column, SQLLEN const* indicator, void* target, NullResetFunction reset);
    /// @brief Drops the pre-fetch and post-process callbacks of every bound output column.
    LIGHTWEIGHT_API void ResetOutputColumnCallbacks() noexcept;
    /// @brief Drops the pre-fetch and post-process callbacks planned for output column @p column.
    LIGHTWEIGHT_API void DropOutputColumnCallbacks(SQLUSMALLINT column) noexcept;
    /// @brief Forgets every output column binding: the recorded prefetch bindings and the binders'
    /// callbacks. Called right where the columns are unbound with @c SQL_UNBIND, and only there: closing
    /// a cursor keeps the bindings for the next execution of the prepared statement.
    LIGHTWEIGHT_API void DropOutputColumnBindings() noexcept;
    /// @brief Notes that an output column was bound with @c SQLBindCol rather than recorded, so a
    /// later result set of this binding keeps the per-row path that fills it.
    LIGHTWEIGHT_API void NoteOutputColumnBoundDirectly() noexcept;
    [[nodiscard]] LIGHTWEIGHT_API SqlServerType ServerType() const noexcept override;
    [[nodiscard]] LIGHTWEIGHT_API std::string const& DriverName() const noexcept override;
    [[nodiscard]] LIGHTWEIGHT_API detail::NarrowTextBinding NarrowTextBindingMode() const noexcept override;
    /// @copydoc SqlDataBinderCallback::ConvertsNarrowIntegerCTypes
    [[nodiscard]] LIGHTWEIGHT_API bool ConvertsNarrowIntegerCTypes() const noexcept override;
    /// @copydoc SqlDataBinderCallback::ProvideOutputColumnStaging
    [[nodiscard]] LIGHTWEIGHT_API SqlOutputColumnStaging* ProvideOutputColumnStaging(SQLUSMALLINT column) override;
    /// @copydoc SqlDataBinderCallback::BooleanTrueMayBeMinusOne
    [[nodiscard]] LIGHTWEIGHT_API bool BooleanTrueMayBeMinusOne() const noexcept override;
    LIGHTWEIGHT_API void ProcessPostExecuteCallbacks();

    LIGHTWEIGHT_API SQLLEN* ProvideInputIndicator() override;
    LIGHTWEIGHT_API SQLLEN* ProvideInputIndicators(size_t rowCount) override;
    LIGHTWEIGHT_API std::byte* ProvideBatchStagingBuffer(std::size_t byteCount) override;
    /// Resolves the declared SQL type of a parameter of the prepared query. All parameters are
    /// described on first use and remembered until a different query is prepared.
    /// @param column The 1-based parameter index.
    /// @return The declared SQL type, or @c std::nullopt when the driver cannot describe it.
    [[nodiscard]] LIGHTWEIGHT_API std::optional<SQLSMALLINT> DescribeInputParameterType(
        SQLUSMALLINT column) noexcept override;
    /// @copydoc SqlDataBinderCallback::DescribeResultColumnType
    [[nodiscard]] LIGHTWEIGHT_API std::optional<SQLSMALLINT> DescribeResultColumnType(
        SQLUSMALLINT column) const noexcept override;
    /// Records a binder's refusal, which the next failed RequireSuccess() raises instead of the handle's
    /// (absent) diagnostic.
    /// @param error The SQLSTATE and message to raise.
    LIGHTWEIGHT_API void ReportInputParameterError(SqlErrorInfo const& error) noexcept override;
    LIGHTWEIGHT_API void ClearBatchIndicators();
    /// @brief Releases the buffers the binders handed over with @ref KeepInputParameterAlive().
    /// Called wherever the parameter bindings they serve are dropped or their batch has executed.
    LIGHTWEIGHT_API void DropInputParameterKeepAlives() noexcept;
    /// Provides the row-strided indicator storage of one column of a row-wise fetch, apart from the
    /// parameter slots: parameters bound by hand stay bound across the fetch and must keep theirs.
    /// @param byteCount The number of bytes to provide.
    /// @return A pointer to the first byte, aligned to at least @c alignof(std::max_align_t).
    LIGHTWEIGHT_API std::byte* ProvideRowWiseFetchIndicators(std::size_t byteCount);
    /// Frees the storage of @ref ProvideRowWiseFetchIndicators, once the columns are unbound.
    LIGHTWEIGHT_API void ReleaseRowWiseFetchIndicators() noexcept;
    /// How a bind uses the indicator and staging slots of its parameter (see @ref BindParameterValue()).
    enum class ParameterSlotReuse : std::uint8_t
    {
        /// A bind by hand: it fills the parameter's other bank of slots, and the bank its binding reads becomes
        /// free only once the bind has succeeded, so a failed bind leaves the binding intact.
        NextBinding,
        /// A round that binds every parameter anew: the bind reuses, and may resize, the slots its parameter's
        /// binding reads. Safe only because such a round's bindings are never executed again unless every
        /// parameter was bound anew: Execute() without arguments refuses a round's parameter count, and a bind
        /// by hand first resets the round's bindings. A failed bind of the round leaves its parameter reading
        /// slots it changed, so neither guard may be relaxed without binding such rounds by hand instead.
        InPlace,
    };
    /// Binds @p value as input parameter @p column, the binder taking its indicator and staging slots from
    /// that parameter's own slots, so a parameter bound again and again holds at most two bindings' slots. A bind
    /// that takes no slot touches no slot storage.
    /// @param column The 1-based parameter index.
    /// @param value The value to bind.
    /// @param reuse How the bind uses the parameter's slots.
    /// @return The binder's result.
    template <typename T>
    SQLRETURN BindParameterValue(SQLUSMALLINT column, T const& value, ParameterSlotReuse reuse)
    {
        m_parameterBeingBound = column;
        m_slotReuseBeingBound = reuse;
        m_parameterTookSlots = false;
        // Ended on every exit, a throwing binder's too: a slot asked for outside a bind is a batch's.
        auto const endBind = detail::Finally([this] { m_parameterBeingBound = 0; });
        auto const result = SqlDataBinder<T>::InputParameter(m_hStmt, column, value, *this);
        if (m_parameterTookSlots && reuse == ParameterSlotReuse::NextBinding && SQL_SUCCEEDED(result))
            AdoptParameterSlots();
        return result;
    }
    /// Makes the slots the successful bind by hand in progress filled the ones its parameter's binding reads.
    LIGHTWEIGHT_API void AdoptParameterSlots() noexcept;
    /// Resets the parameter bindings an execute with arguments or a batch made, and releases the copies kept for
    /// them, before a parameter is bound by hand: their values may have been temporaries of that call.
    LIGHTWEIGHT_API void DropRoundBindings();
    /// Starts a raw-column batch: refuses @p columns unless they match the prepared parameter count, and marks the
    /// parameters as bound by a round. Called before any guard that releases parameters' copies is installed, so a
    /// refused batch leaves the parameters bound by hand, and their copies, as they were.
    /// @param columns The columns the batch binds.
    /// @throws std::invalid_argument if the column count does not match the prepared statement.
    LIGHTWEIGHT_API void StartRawBatchRound(std::span<SqlRawColumn const> columns);
    /// Sets up column-wise array binding of @p rowCount rows and binds @p columns as input parameters, once
    /// @ref StartRawBatchRound() accepted them.
    /// @param columns The columns to bind.
    /// @param rowCount The number of rows (parameter sets).
    /// @param sourceLocation The caller, which every check reports as its location.
    LIGHTWEIGHT_API void BindRawBatchColumns(std::span<SqlRawColumn const> columns,
                                             std::size_t rowCount,
                                             std::source_location sourceLocation);
    /// Restores single-row, column-bound parameter binding (the ODBC default) and unbinds the parameter
    /// status and processed-count pointers. @c noexcept so it can run from a scope guard on the
    /// native-batch exception path.
    LIGHTWEIGHT_API void ResetParameterArrayBinding() noexcept;
    /// Throws unless @p result is a success code or @c SQL_NO_DATA (a searched UPDATE/DELETE that matched
    /// no rows). Mirrors @c Execute() so the batch execute paths tolerate zero-row updates.
    LIGHTWEIGHT_API void RequireExecuteSucceededOrNoData(
        SQLRETURN result, std::source_location sourceLocation = std::source_location::current()) const;
    /// Native-batch execute check: tolerates @c SQL_NO_DATA and, on success, verifies the driver
    /// processed all @p expectedCount parameter sets (guards against silent partial array execution).
    LIGHTWEIGHT_API void RequireSuccessfulBatchExecute(
        SQLRETURN result,
        SQLULEN processedCount,
        SQLULEN expectedCount,
        std::source_location sourceLocation = std::source_location::current()) const;
    /// @brief Re-issues @c SQLPrepare after a reused prepared statement went stale, for one retry.
    ///
    /// @c Prepare() skips @c SQLPrepare when the statement handle already holds exactly this query
    /// text. A prepared statement can nevertheless stop being executable - most visibly on PostgreSQL,
    /// where a DDL change between two executions makes the server reject the cached plan with
    /// @c 0A000 - so an execute that fails with one of those SQLSTATEs re-prepares once and runs again.
    /// Parameter bindings live on the handle and survive @c SQLPrepare, so the caller's already-bound
    /// arguments stay valid for the retry.
    ///
    /// @note Retrying re-executes the whole statement. That is safe for the conditions listed above
    ///       because they are all raised while resolving or planning the statement, before it has had
    ///       any effect - a constraint violation or any other runtime rejection is deliberately not
    ///       retried.
    ///
    /// @param result The @c SQLRETURN of the execute that just failed.
    /// @return @c true if the statement was re-prepared and the execute should be retried.
    [[nodiscard]] LIGHTWEIGHT_API bool RetryStalePreparedStatement(SQLRETURN result);

    LIGHTWEIGHT_API void RequireIndicators();
    LIGHTWEIGHT_API SQLLEN* GetIndicatorForColumn(SQLUSMALLINT column) noexcept;

    // --- Transparent block-prefetch: backs the classic per-row fetch loops (FetchRow + GetColumn,
    // bound output columns, SqlRowIterator, SqlVariantRowCursor) with the existing RowArrayCursor so a
    // whole block of rows is materialized per SQLFetchScroll round-trip instead of one SQLFetch per row.
    // Out-of-line accessors because the prefetch state lives in the opaque Data struct.

    /// @return The effective prefetch depth: the connection default gated by the driver's row-array
    /// capability (1 — i.e. disabled — when unsupported or the connection default is <= 1).
    [[nodiscard]] std::size_t EffectivePrefetchDepth() const noexcept;
    /// @brief Arms (or disables) block-prefetch on the first fetch of a result set; idempotent.
    void ArmPrefetchOnFirstFetch() noexcept;
    /// @brief Issues the deferred SQLBindCol calls of a bound-column loop, once per per-row result set.
    [[nodiscard]] std::expected<void, SqlErrorInfo> IssueDeferredBinds(std::source_location location) noexcept;
    /// @brief Runs the binders' pre-fetch steps, which restore the bound buffers before the next fetch.
    [[nodiscard]] std::expected<void, SqlErrorInfo> RunPreFetchSteps(std::source_location location) noexcept;
    /// @brief Runs the binders' post-process callbacks on the row just fetched.
    [[nodiscard]] std::expected<void, SqlErrorInfo> RunPostProcessCallbacks(std::source_location location) noexcept;
    /// @brief Fetches the next logical row from the block buffer, refilling the block and running the
    /// recorded bound-column scatters as needed. @return true if a row is available.
    [[nodiscard]] std::expected<bool, SqlErrorInfo> FetchRowPrefetched() noexcept;
    /// @return Whether block-prefetch is currently materializing this result set.
    [[nodiscard]] LIGHTWEIGHT_API bool IsPrefetchActive() const noexcept;
    /// @return The active block-prefetch cursor (precondition: @ref IsPrefetchActive).
    [[nodiscard]] LIGHTWEIGHT_API RowArrayCursor const& PrefetchCursorRef() const noexcept;
    /// @return The 0-based offset of the current logical row within the last fetched block.
    [[nodiscard]] LIGHTWEIGHT_API std::size_t PrefetchRowInBlock() const noexcept;
    /// @return Whether @ref BindOutputColumns should record scatter/deferred-bind closures (prefetch is
    /// enabled and not yet disabled) instead of issuing @c SQLBindCol immediately.
    [[nodiscard]] LIGHTWEIGHT_API bool ShouldRecordPrefetchBinding() const noexcept;
    /// @brief Drops any previously recorded scatter/deferred-bind closures (for idempotent re-binding).
    LIGHTWEIGHT_API void ResetPrefetchBindings() noexcept;
    /// @brief Flags that a bound output column's target type cannot be served from the block buffer, so
    /// arming must decline prefetch for this result set and keep the per-row path.
    LIGHTWEIGHT_API void MarkPrefetchBindingUnsupported() noexcept;
    /// @brief Keeps the result set about to be read into SqlVariant values on the per-row path where the
    /// driver reports a cell its column type cannot convert as NULL (see
    /// SqlQueryFormatter::ReportsUnconvertibleCellsAsNull()): only the per-row read can read it again as text.
    LIGHTWEIGHT_API void KeepVariantReadsPerRow() noexcept;
    /// @brief The class of C++ type a bound output column reads into. The block buffer serves a column
    /// only when its SQL type is one this class reads the same way on the per-row path; for any other
    /// pairing (e.g. an INTEGER column bound to a SqlDateTime) the per-row conversion is driver-specific,
    /// so arming keeps the per-row path for the result set.
    enum class PrefetchTarget : std::uint8_t
    {
        Any,      //!< SqlVariant: takes whatever the column holds
        Numeric,  //!< arithmetic, enum and SqlNumeric targets: numeric columns
        Temporal, //!< SqlDate and SqlDateTime: DATE and TIMESTAMP columns
        Guid,     //!< SqlGuid: GUID columns
        Text,     //!< string targets: numeric columns (temporal and GUID text is the driver's to format)
        Exact,    //!< SqlDynamicNumeric: integer columns (a floating-point value is the driver's to render)
    };
    /// @return The PrefetchTarget class of the bound destination type @p T (an optional's value type).
    template <typename T>
    [[nodiscard]] static constexpr PrefetchTarget PrefetchTargetOf() noexcept;
    /// @brief Records, for one output column, the per-row scatter closure (copies the current block cell
    /// into the bound destination) and the real @c SQLBindCol thunk used if the result set turns out
    /// prefetch-ineligible. Indexed by @p column so re-binding the same column overwrites rather than
    /// appends — keeping the bound-column loop, the optional rebind idiom, and the DataMapper's per-row
    /// re-binding all bounded.
    /// @param column 1-based output column index.
    /// @param target The class of the bound destination; arming declines prefetch when the column's SQL
    ///               type is one the per-row path would read differently into it (see PrefetchTarget).
    /// @param scatter Copies the current block cell into the bound destination.
    /// @param deferredBind Issues the real @c SQLBindCol when the fast path is declined.
    LIGHTWEIGHT_API void RecordPrefetchColumn(SQLUSMALLINT column,
                                              PrefetchTarget target,
                                              std::function<void()> scatter,
                                              std::function<void()> deferredBind);
    /// @brief Records only the class of the destination an output column is read into, for a reader that
    /// reads the columns with @c GetColumn instead of binding them (@ref SqlRowIterator): arming then keeps
    /// the per-row path when the column's SQL type is one the per-row path reads differently into it.
    /// @param column 1-based output column index.
    /// @param target The class of the destination the column is read into.
    LIGHTWEIGHT_API void RecordPrefetchColumnTarget(SQLUSMALLINT column, PrefetchTarget target);
    /// @brief Tears down all block-prefetch state, restoring the handle to single-row fetching.
    LIGHTWEIGHT_API void ResetPrefetchState() noexcept;
    /// @brief Builds an @c SqlVariant cell from the block buffer, mirroring @c SqlDataBinder<SqlVariant>.
    [[nodiscard]] LIGHTWEIGHT_API SqlVariant MakePrefetchVariantCell(RowArrayCursor const& cursor,
                                                                     std::size_t row,
                                                                     SQLUSMALLINT column) const;
    /// @brief Converts a materialized block cell to the requested native type @p T.
    template <typename T>
    [[nodiscard]] T ConvertCell(RowArrayCursor const& cursor, std::size_t row, SQLUSMALLINT column) const;
    /// @brief The precision and scale result column @p column declares, asked of the driver once per result set
    /// and column, so a block-prefetched SqlDynamicNumeric read costs no driver call per cell.
    /// @param column The 1-based column index.
    /// @return The declared digits, as SqlDataBinder<SqlDynamicNumeric>::ColumnDigits() reports them.
    [[nodiscard]] LIGHTWEIGHT_API SqlDataBinder<SqlDynamicNumeric>::DeclaredDigits DeclaredDynamicNumericDigits(
        SQLUSMALLINT column) const;

    /// @brief Validates a 1-based column index against the active prefetch cursor, throwing
    /// @c std::invalid_argument for an out-of-range index — matching the per-row path's behaviour for
    /// an invalid descriptor index (ODBC SQLSTATE 07009).
    LIGHTWEIGHT_API void RequirePrefetchColumnInRange(RowArrayCursor const& cursor, SQLUSMALLINT column) const;

    /// @brief Records the scatter + deferred-bind closures for one bound output column @p arg of type
    /// @p T (used instead of an immediate @c SQLBindCol while prefetch is pending/active).
    template <SqlOutputColumnBinder T>
    void RecordPrefetchOutputColumn(SQLUSMALLINT column, T* arg);

    /// @brief Adopts the column-name mapping of @p queryObject, replacing any previously held mapping.
    ///
    /// An implementation detail of the query-object @c Prepare / @c ExecuteDirect overloads: it is the
    /// only way the mapping is ever populated, so it is not part of the public surface.
    template <SqlQueryObject QueryObject>
    void AdoptProjectedFieldNames(QueryObject const& queryObject);
    // --- Prepared-statement cache: takes the statement handle from (and hands it back to) the pool
    // owned by the connection, so re-preparing a query text that is already prepared skips SQLPrepare.

    /// @return The connection's prepared-statement cache if this statement may use it, else nullptr.
    [[nodiscard]] SqlPreparedStatementCache* UsablePreparedStatementCache() const noexcept;

    /// @brief Parks the currently prepared handle in the pool and takes back one already prepared for
    /// @p query, allocating a fresh handle when the pool has none.
    ///
    /// Parking first is what makes a repeated @c Prepare() of the same text free: the handle just
    /// released is the one the immediately following lookup finds.
    ///
    /// @param cache The cache to park in and take from, already known to be usable.
    /// @param query The SQL text about to be prepared.
    /// @return true if @c m_hStmt is already prepared for @p query, so @c SQLPrepare can be skipped.
    [[nodiscard]] bool AcquirePreparedHandle(SqlPreparedStatementCache& cache, std::string_view query);

    /// @brief Prepares @p queryText on the handle and, once that succeeded, records it and its
    /// parameter count as what the handle holds.
    ///
    /// On failure it forgets @c m_preparedQuery before rethrowing, so that no later @c Prepare() of
    /// the same text mistakes the handle for one that holds it.
    /// @param queryText The SQL text to prepare.
    /// @throws SqlException The driver rejected the prepare, or could not report the parameter count.
    void PrepareOnHandle(std::string queryText);

    /// @brief Executes @p query directly on the handle, through the entry point the driver takes query
    /// text on (see SqlConnection::AcceptsWideQueryText()).
    /// @param query The SQL text to execute, UTF-8.
    /// @return The SQLExecDirect return code.
    [[nodiscard]] SQLRETURN ExecDirectOnHandle(std::string_view query);

    /// @brief Records a freshly allocated handle: the connection session it belongs to, the handle with
    /// the connection (which frees it on Close()) and, for a connection to an ANSI-only driver, that its
    /// diagnostics are read through the ANSI entry points (see detail::RegisterAnsiOnlyHandle()).
    void RegisterHandleTextEntry();
    /// @brief Fails with SQLSTATE 08003 when the statement's handle belongs to a connection session that has
    /// ended (Close(), a re-connect): the handle is gone, and with it what was prepared on it. One session
    /// compare per execution.
    LIGHTWEIGHT_API void RequireCurrentSession();
    /// @brief Fails with SQLSTATE 08003 like RequireCurrentSession(), without forgetting the handle of an
    /// ended session: for the const queries of the current result, which must not hand that handle to the
    /// driver either.
    void RequireLiveHandle() const;
    /// @brief Whether the statement's handle belongs to the connection's current session (always true for a
    /// moved-from statement, which has nothing to check against).
    [[nodiscard]] bool HasLiveHandle() const noexcept;

    /// @brief Gives up the statement handle this statement holds: hands it back to the connection's
    /// prepared-statement cache, or frees it. Used by the destructor and by move assignment.
    void ReleaseHandle() noexcept;

    /// @brief Forgets the statement handle when it died with an earlier session of the connection
    /// (see SqlConnection::SessionId()), without freeing or pooling it.
    LIGHTWEIGHT_API void ForgetHandleOfEndedSession() noexcept;

    /// @brief Describes every parameter of the prepared query.
    ///
    /// The MS SQL Server driver refuses @c SQLDescribeParam() (07009) once any parameter of the
    /// handle is bound, so the parameters are described on this handle only while none is; otherwise
    /// on a second statement that prepares the same text and binds nothing.
    /// @return One declared SQL type per parameter, @c SQL_UNKNOWN_TYPE where the driver could not say.
    [[nodiscard]] std::vector<SQLSMALLINT> DescribeInputParameterTypes() noexcept;

    /// @brief Hands @c m_hStmt to the pool if it carries a prepared query and caching is in effect.
    /// @return true if the handle was pooled (and must therefore not be freed by the caller).
    bool ReleasePreparedHandle() noexcept;

    /// @copydoc ReleasePreparedHandle()
    /// @param cache The cache to park in, already known to be usable.
    bool ReleasePreparedHandle(SqlPreparedStatementCache& cache) noexcept;

    /// @brief Parks the prepared handle before a direct execution, which would discard what the handle
    /// was prepared for, and gives this statement a fresh handle to execute on.
    void ReleasePreparedHandleForDirectExecution();

    /// Allocates a statement handle if this statement currently has none.
    void EnsureStatementHandle();

    /// Puts the timeout set through @ref SetQueryTimeout() on a handle this statement just took over.
    void ApplyQueryTimeoutToNewHandle();

    // private data members
    struct Data;
    std::unique_ptr<Data, void (*)(Data*)> m_data; // The private data of the statement
    SqlConnection* m_connection {};                // Pointer to the connection object
    SQLHSTMT m_hStmt {};                           // The native oDBC statement handle
    uint64_t m_sessionId {};     // The connection session m_hStmt was allocated in (see SqlConnection::SessionId())
    std::string m_preparedQuery; // The last prepared query
    std::optional<SQLSMALLINT> m_numColumns; // The number of columns in the result set, if known
    // Column names of the last prepared/executed query object, in result-column order, for named
    // column access. Empty when the query carried no mapping (raw SQL, or a wildcard projection).
    std::vector<std::string> m_projectedFieldNames;
    bool m_projectionHasWildcard = false;
    /// The parameter a binder is binding through BindParameterValue(), or 0 outside a bind (a batch's slots).
    SQLUSMALLINT m_parameterBeingBound = 0;
    /// How the bind in progress uses its parameter's slots.
    ParameterSlotReuse m_slotReuseBeingBound = ParameterSlotReuse::NextBinding;
    /// Whether the bind in progress asked for a slot, and so has a bank chosen.
    bool m_parameterTookSlots = false;
    /// The executes attempted so far, failed ones included: a parameter bound after one of them replaces the copies
    /// its previous bind handed over (see KeepInputParameterAlive()), whatever that execute's outcome.
    std::uint64_t m_executeAttempts = 0;
    /// Whether the parameters are bound by an execute with arguments or a batch, whose values need not outlive the
    /// call that bound them: the next BindInputParameter() resets those bindings first (see DropRoundBindings()).
    bool m_parameterRoundBound = false;
    SQLSMALLINT m_expectedParameterCount {}; // The number of parameters expected by the query
    // The parameter count SQLNumParams() reported for m_preparedQuery. m_expectedParameterCount is
    // deliberately overwritten by BindInputParameter() (with SQLSMALLINT max, meaning "bound by hand"),
    // so a Prepare() that reuses the handle's statement - and therefore skips SQLNumParams() - has to
    // restore the real count from here instead.
    SQLSMALLINT m_preparedParameterCount {};
    bool m_reusedPreparedQuery { false }; // Whether the last Prepare() reused the handle's statement
    SqlPreparedStatementCaching m_preparedStatementCaching {
        SqlPreparedStatementCaching::Enabled
    }; // Whether this statement may use the connection's prepared-statement cache
};

inline SqlPreparedStatementCaching SqlStatement::PreparedStatementCaching() const noexcept
{
    return m_preparedStatementCaching;
}

/// @ingroup CoreApi
/// API for reading an SQL query result set.
class [[nodiscard]] SqlResultCursor
{
    friend class SqlVariantRowIterator;

  public:
    /// Constructs a result cursor for the given SQL statement.
    explicit LIGHTWEIGHT_FORCE_INLINE SqlResultCursor(SqlStatement& stmt) noexcept:
        m_stmt { &stmt }
    {
    }

    SqlResultCursor() = delete;
    SqlResultCursor(SqlResultCursor const&) = delete;
    SqlResultCursor& operator=(SqlResultCursor const&) = delete;

    /// Move constructor.
    constexpr SqlResultCursor(SqlResultCursor&& other) noexcept:
        m_stmt { other.m_stmt }
    {
        other.m_stmt = nullptr;
    }

    /// Move assignment operator.
    constexpr SqlResultCursor& operator=(SqlResultCursor&& other) noexcept
    {
        if (this != &other)
        {
            m_stmt = other.m_stmt;
            other.m_stmt = nullptr;
        }
        return *this;
    }

    LIGHTWEIGHT_FORCE_INLINE ~SqlResultCursor()
    {
        if (m_stmt)
        {
            m_stmt->CloseCursor();
            m_stmt = nullptr;
        }
    }

    /// Retrieves the number of rows affected by the last query.
    /// @throws SqlException 08003 when the cursor's connection session ended.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE size_t NumRowsAffected() const
    {
        return m_stmt->NumRowsAffected();
    }

    /// Retrieves the number of columns affected by the last query.
    /// @throws SqlException 08003 when the cursor's connection session ended.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE size_t NumColumnsAffected() const
    {
        return m_stmt->NumColumnsAffected();
    }

    /// @return How the narrow (@c char) string binders exchange text with this cursor's driver.
    [[nodiscard]] detail::NarrowTextBinding NarrowTextBindingMode() const noexcept
    {
        return m_stmt->NarrowTextBindingMode();
    }

    /// @brief The SQL data type the driver reports for a result column (the @c SQL_* value from
    /// @c SQLDescribeCol), like @ref RowArrayCursor::ColumnSqlType.
    /// @param column 1-based result column index.
    /// @return The reported @c SQL_* type code, or the error (`07009` for a column the result set does
    ///         not have) if the column cannot be described.
    [[nodiscard]] LIGHTWEIGHT_API std::expected<SQLSMALLINT, SqlErrorInfo> ColumnSqlType(SQLUSMALLINT column) const;

    /// @copydoc SqlStatement::ConsumePendingResults
    LIGHTWEIGHT_FORCE_INLINE void ConsumePendingResults(std::source_location location = std::source_location::current())
    {
        m_stmt->ConsumePendingResults(location);
    }

    /// Binds the given arguments to the prepared statement to store the fetched data to.
    ///
    /// The statement must be prepared before calling this function.
    template <SqlOutputColumnBinder... Args>
    LIGHTWEIGHT_FORCE_INLINE void BindOutputColumns(Args*... args)
    {
        m_stmt->BindOutputColumns(args...);
    }

    /// Binds a single output column at the given index to store fetched data.
    template <SqlOutputColumnBinder T>
    LIGHTWEIGHT_FORCE_INLINE void BindOutputColumn(SQLUSMALLINT columnIndex, T* arg)
    {
        m_stmt->BindOutputColumn(columnIndex, arg);
    }

    /// Fetches the next row of the result set.
    ///
    /// A cursor does not outlive its connection's session: once the connection is closed (or connected
    /// again), FetchRow() fails with SQLSTATE 08003, so the usual @c while (cursor.FetchRow()) loop stops
    /// there. Reading a column of the current row after the connection was closed is not allowed.
    /// @return @c true for a row, @c false at the end of the result set.
    /// @throws SqlException 08003 when the connection's session ended; the driver's error otherwise.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE bool FetchRow()
    {
        return m_stmt->FetchRow();
    }

    /// Attempts to fetch the next row, returning an error info on failure instead of throwing.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::expected<bool, SqlErrorInfo> TryFetchRow(
        std::source_location location = std::source_location::current()) noexcept
    {
        return m_stmt->TryFetchRow(location);
    }

    /// Binds the given records to the prepared statement to store the fetched data to.
    template <typename... Records>
        requires(((std::is_class_v<Records> && std::is_aggregate_v<Records>) && ...))
    LIGHTWEIGHT_FORCE_INLINE void BindOutputColumnsToRecord(Records*... records)
    {
        m_stmt->BindOutputColumnsToRecord(records...);
    }

    /// @brief Fast bulk retrieval: materializes this result set into @p out via native ODBC row-wise
    /// array fetch. Forwards to @c SqlStatement::FetchAllRowWise; see its contract (eligibility and
    /// alignment preconditions are the caller's responsibility).
    /// @param out Destination vector; results are appended.
    /// @param arrayDepth Requested maximum rows per @c SQLFetchScroll round-trip.
    /// @param accessors One invocable per result column; @c accessor(record) yields its mutable value.
    template <typename Record, typename... ColumnAccessors>
    LIGHTWEIGHT_FORCE_INLINE void FetchAllRowWise(std::vector<Record>& out,
                                                  std::size_t arrayDepth,
                                                  ColumnAccessors const&... accessors)
    {
        m_stmt->FetchAllRowWise(out, arrayDepth, accessors...);
    }

    /// Retrieves the value of the column at the given index for the currently selected row.
    ///
    /// @param column 1-based result column index.
    /// @param result Receives the value. On NULL it receives its empty value instead (@c std::nullopt, a
    ///               NULL @c SqlVariant, @c T {}), whatever it held before, on the per-row and the
    ///               block-prefetched path alike.
    /// @return @c true if the value is not NULL, @c false otherwise.
    template <SqlGetColumnNativeType T>
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE bool GetColumn(SQLUSMALLINT column, T* result) const
    {
        return m_stmt->GetColumn<T>(column, result);
    }

    /// Retrieves the value of the column at the given index for the currently selected row.
    ///
    /// @param column 1-based result column index.
    /// @return The value. A NULL cell reads as @c std::nullopt or a NULL @c SqlVariant for those two
    ///         types; for any other @p T it throws @c std::runtime_error, on the per-row and the
    ///         block-prefetched path alike (use @c GetNullableColumn or @c GetColumnOr for a column that
    ///         may be NULL).
    template <SqlGetColumnNativeType T>
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE T GetColumn(SQLUSMALLINT column) const
    {
        return m_stmt->GetColumn<T>(column);
    }

    /// Retrieves the value of the column at the given index for the currently selected row.
    ///
    /// If the value is NULL, std::nullopt is returned.
    template <SqlGetColumnNativeType T>
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<T> GetNullableColumn(SQLUSMALLINT column) const
    {
        return m_stmt->GetNullableColumn<T>(column);
    }

    /// Retrieves the value of the column at the given index for the currently selected row.
    ///
    /// If the value is NULL, the given @p defaultValue is returned.
    template <SqlGetColumnNativeType T>
    [[nodiscard]] T GetColumnOr(SQLUSMALLINT column, T&& defaultValue) const
    {
        return m_stmt->GetColumnOr(column, std::forward<T>(defaultValue));
    }

    /// @brief Retrieves the value of the named column for the currently selected row.
    ///
    /// The name is the one spelled in the query builder that composed this query — a bare column name
    /// for @c Field("x"), the qualified @c "table.column" for @c Field({"table", "x"}), or the alias for
    /// an aliased projection. Only builder-composed queries carry a mapping.
    ///
    /// @note Reads must still ascend in column order: the SQL Server driver rejects out-of-order
    ///       @c SQLGetData with SQLSTATE 07009, and addressing columns by name makes it easy to
    ///       reorder them inadvertently.
    ///
    /// @param name The column name as spelled in the query builder.
    /// @return The column value converted to @p T.
    /// @throws std::invalid_argument If no mapping is available, or @p name is unknown or ambiguous.
    template <SqlGetColumnNativeType T>
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE T GetColumn(std::string_view name) const
    {
        return m_stmt->GetColumn<T>(m_stmt->ResolveColumnName(name));
    }

    /// @brief Retrieves the value of the named column, or @c std::nullopt if it is NULL.
    ///
    /// The name is the one spelled in the query builder that composed this query; only builder-composed
    /// queries carry a mapping. Reads must ascend in column order — see the name-taking @c GetColumn.
    ///
    /// @param name The column name as spelled in the query builder.
    /// @return The column value converted to @p T, or @c std::nullopt if the column is NULL.
    /// @throws std::invalid_argument If no mapping is available, or @p name is unknown or ambiguous.
    template <SqlGetColumnNativeType T>
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE std::optional<T> GetNullableColumn(std::string_view name) const
    {
        return m_stmt->GetNullableColumn<T>(m_stmt->ResolveColumnName(name));
    }

    /// @brief Retrieves the value of the named column, or @p defaultValue if it is NULL.
    ///
    /// The name is the one spelled in the query builder that composed this query; only builder-composed
    /// queries carry a mapping. Reads must ascend in column order — see the name-taking @c GetColumn.
    ///
    /// @param name The column name as spelled in the query builder.
    /// @param defaultValue The value to return when the column is NULL.
    /// @return The column value converted to @p T, or @p defaultValue if the column is NULL.
    /// @throws std::invalid_argument If no mapping is available, or @p name is unknown or ambiguous.
    template <SqlGetColumnNativeType T>
    [[nodiscard]] T GetColumnOr(std::string_view name, T&& defaultValue) const
    {
        return m_stmt->GetColumnOr(m_stmt->ResolveColumnName(name), std::forward<T>(defaultValue));
    }

  private:
    SqlStatement* m_stmt;
};

/// @brief Thrown by RowArrayCursor's constructor when the executed result set cannot be fixed-stride
/// array-bound.
///
/// Raised for an unbounded/LOB or over-wide character column (e.g. a column the driver reports
/// as SQL_LONGVARCHAR with no size, common for SQLite's dynamically-typed columns), or a query that
/// produced no result columns. It is a precondition signal, not a database error, so callers that
/// use bulk array-fetch purely as an optimization should catch it and fall back to the single-row
/// path. Distinct from SqlException so transient-error retry logic does not mistake it for one.
class RowArrayCursorUnsupported: public std::runtime_error
{
  public:
    using std::runtime_error::runtime_error;
};

/// @brief A cursor that fetches result rows in bulk (ODBC row-array binding) for fast column reads.
///
/// Created via @ref SqlStatement::ExecuteBatchFetch. Instead of issuing one SQLGetData per cell,
/// this cursor binds a contiguous buffer per result column and lets the driver materialize whole
/// blocks of rows per SQLFetchScroll round-trip — eliminating per-cell driver round-trips.
///
/// Supported (fixed-stride) column types, decided per column from SQLDescribeCol:
///  - integer SQL types (SQL_BIT, SQL_TINYINT, SQL_SMALLINT, SQL_INTEGER, SQL_BIGINT)
///    are bound as SQL_C_SBIGINT (an int64 buffer);
///  - floating SQL types (SQL_REAL, SQL_FLOAT, SQL_DOUBLE) are bound as SQL_C_DOUBLE;
///  - all other types (char/varchar/decimal/date/time/timestamp/numeric/...) are bound as
///    SQL_C_CHAR with a per-column buffer sized from the reported column size (plus a margin,
///    capped at @ref RowArrayCursor::MaxCharColumnBytes).
///
/// LOB / unbounded columns (the driver reports column size 0 or an absurdly large size) are
/// rejected: constructing the cursor throws std::runtime_error. Such columns must use the
/// single-row SQLGetData fallback instead.
///
/// The cursor is non-copyable and non-movable: it owns the ODBC statement's array-binding state for
/// its entire lifetime. The constructor binds raw pointers into its own members
/// (SQL_ATTR_ROWS_FETCHED_PTR, SQL_ATTR_ROW_STATUS_PTR) and SQLBindCol into its per-column buffers,
/// so the object must not be relocated after construction — a move would leave the statement handle
/// pointing at the moved-from storage (use-after-free). It is constructed in place via
/// @ref SqlStatement::ExecuteBatchFetch (guaranteed copy elision) and used as a local. The bound
/// buffers must outlive the SQLBindCol binding until fetching completes. Cell indices are 1-based to
/// match SqlResultCursor::GetColumn.
class [[nodiscard]] RowArrayCursor
{
  public:
    /// Maximum byte width allocated for a single bound character column (per row). Columns whose
    /// reported size exceeds this are treated as unbounded/LOB and rejected.
    static constexpr std::size_t MaxCharColumnBytes = 8192;

    /// Per-cursor byte budget for the bound column buffers. The effective array depth is
    /// clamp(budget / row-byte-width, MinArrayDepth, requested depth), so wide tables (many or
    /// large character columns) bind fewer rows per round-trip instead of exhausting memory —
    /// the footprint otherwise multiplies across workers x columns x depth on real schemas.
    static constexpr std::size_t MemoryBudgetBytes = 4 * 1024 * 1024;

    /// Lower bound for the budget-adapted array depth, so bulk fetch always makes progress even
    /// on extremely wide rows (never reduced below this unless the caller requested less).
    static constexpr std::size_t MinArrayDepth = 16;

    RowArrayCursor() = delete;
    RowArrayCursor(RowArrayCursor const&) = delete;
    RowArrayCursor& operator=(RowArrayCursor const&) = delete;
    RowArrayCursor(RowArrayCursor&&) = delete;
    RowArrayCursor& operator=(RowArrayCursor&&) = delete;

    /// @brief Constructs the cursor on a statement whose query has already been executed.
    /// Inspects the result columns via SQLDescribeCol, allocates per-column buffers, and binds
    /// them with the row-array statement attributes.
    /// @param stmt The executed statement (must outlive the cursor).
    /// @param arrayDepth Maximum number of rows materialized per FetchArray() (must be > 0). The
    ///                   effective depth may be reduced to fit MemoryBudgetBytes (see ArrayDepth()).
    LIGHTWEIGHT_API RowArrayCursor(SqlStatement& stmt, std::size_t arrayDepth);

    /// @brief Resets the statement's row-array attributes and unbinds the columns so the handle
    /// can be safely reused.
    LIGHTWEIGHT_API ~RowArrayCursor() noexcept;

    /// @brief Fetches the next block of rows into the bound buffers.
    /// @return The number of rows materialized (0 at end of result set).
    [[nodiscard]] LIGHTWEIGHT_API std::size_t FetchArray();

    /// @brief The number of result columns.
    [[nodiscard]] LIGHTWEIGHT_API std::size_t ColumnCount() const noexcept;

    /// @brief The effective maximum number of rows per FetchArray() — the requested depth, possibly
    /// reduced so the bound buffers fit MemoryBudgetBytes (never below MinArrayDepth unless the
    /// caller requested less).
    [[nodiscard]] LIGHTWEIGHT_API std::size_t ArrayDepth() const noexcept;

    /// @brief Reads an integer cell from the last fetched block.
    /// @param rowInBatch 0-based row offset within the block returned by the last FetchArray().
    /// @param column 1-based result column index.
    /// @return The value, or std::nullopt if the cell is NULL.
    [[nodiscard]] LIGHTWEIGHT_API std::optional<std::int64_t> GetI64(std::size_t rowInBatch, SQLUSMALLINT column) const;

    /// @brief Reads a floating-point cell from the last fetched block.
    /// @param rowInBatch 0-based row offset within the block returned by the last FetchArray().
    /// @param column 1-based result column index.
    /// @return The value, or std::nullopt if the cell is NULL.
    [[nodiscard]] LIGHTWEIGHT_API std::optional<double> GetF64(std::size_t rowInBatch, SQLUSMALLINT column) const;

    /// @brief Reads a text cell from the last fetched block, however the driver bound it.
    ///
    /// Narrow-bound cells (SQL_C_CHAR) are returned verbatim — identical bytes to a single-row
    /// SQL_C_CHAR read. Wide-bound cells (the driver reported SQL_WCHAR/SQL_WVARCHAR, e.g. MSSQL
    /// NVARCHAR, or SQLite which reports all text as wide) are converted UTF-16 -> UTF-8; for
    /// valid UTF-8 source data that round-trip is byte-lossless, so the result again matches the
    /// single-row read of the same cell.
    ///
    /// @param rowInBatch 0-based row offset within the block returned by the last FetchArray().
    /// @param column 1-based result column index.
    /// @return The UTF-8 value, or std::nullopt if the cell is NULL.
    [[nodiscard]] LIGHTWEIGHT_API std::optional<std::string> GetString(std::size_t rowInBatch, SQLUSMALLINT column) const;

    /// @brief Reads a DATE cell from the last fetched block. Valid only for Date-bound columns.
    /// @param rowInBatch 0-based row offset within the block returned by the last FetchArray().
    /// @param column 1-based result column index.
    /// @return The value, or std::nullopt if the cell is NULL.
    [[nodiscard]] LIGHTWEIGHT_API std::optional<SqlDate> GetDate(std::size_t rowInBatch, SQLUSMALLINT column) const;

    /// @brief Reads a TIMESTAMP/DATETIME cell from the last fetched block. Valid only for
    /// Timestamp-bound columns.
    /// @param rowInBatch 0-based row offset within the block returned by the last FetchArray().
    /// @param column 1-based result column index.
    /// @return The value, or std::nullopt if the cell is NULL.
    [[nodiscard]] LIGHTWEIGHT_API std::optional<SqlDateTime> GetTimestamp(std::size_t rowInBatch, SQLUSMALLINT column) const;

    /// @brief Reads a GUID cell from the last fetched block. Valid only for Guid-bound columns
    /// (drivers that report SQL_GUID, i.e. MSSQL uniqueidentifier / PostgreSQL uuid).
    /// @param rowInBatch 0-based row offset within the block returned by the last FetchArray().
    /// @param column 1-based result column index.
    /// @return The value, or std::nullopt if the cell is NULL.
    [[nodiscard]] LIGHTWEIGHT_API std::optional<SqlGuid> GetGuid(std::size_t rowInBatch, SQLUSMALLINT column) const;

    /// @brief How a result column is bound for bulk fetch (the canonical fixed-stride C representation
    /// chosen from the column's SQL type). Public so a transparent prefetch layer can dispatch a generic
    /// cell read to the matching @c Get* accessor.
    enum class BoundType : std::uint8_t
    {
        Int64,     //!< bound as SQL_C_SBIGINT into an int64 buffer
        Double,    //!< bound as SQL_C_DOUBLE into a double buffer
        Char,      //!< bound as SQL_C_CHAR into a per-column byte buffer
        WChar,     //!< bound as SQL_C_WCHAR (UTF-16) into a per-column byte buffer
        Date,      //!< bound as SQL_C_TYPE_DATE into a SQL_DATE_STRUCT buffer
        Timestamp, //!< bound as SQL_C_TYPE_TIMESTAMP into a SQL_TIMESTAMP_STRUCT buffer
        Guid,      //!< bound as SQL_C_GUID into a 16-byte GUID buffer
    };

    /// @brief The bound representation chosen for a result column.
    /// @param column 1-based result column index.
    /// @return The @ref BoundType the column was bound as.
    [[nodiscard]] LIGHTWEIGHT_API BoundType ColumnBoundType(SQLUSMALLINT column) const;

    /// @brief The raw SQL data type the driver reported for a result column (the @c SQL_* value from
    /// @c SQLDescribeCol), letting callers gate on the exact source type rather than the coarser
    /// @ref BoundType (which collapses e.g. textual TIME/NUMERIC into @c Char).
    /// @param column 1-based result column index.
    /// @return The reported @c SQL_* type code.
    [[nodiscard]] LIGHTWEIGHT_API SQLSMALLINT ColumnSqlType(SQLUSMALLINT column) const;

    /// @brief Whether a cell in the last fetched block is SQL NULL.
    /// @param rowInBatch 0-based row offset within the block returned by the last @ref FetchArray.
    /// @param column 1-based result column index.
    /// @return @c true if the cell's length indicator is @c SQL_NULL_DATA.
    [[nodiscard]] LIGHTWEIGHT_API bool IsCellNull(std::size_t rowInBatch, SQLUSMALLINT column) const;

  private:
    /// Per-column binding metadata + owning buffers.
    struct BoundColumn
    {
        BoundType type {};              //!< how this column is bound
        SQLSMALLINT sqlType {};         //!< raw SQL_* type reported by SQLDescribeCol
        std::size_t elementWidth {};    //!< byte stride of one row's value in the buffer
        std::vector<char> buffer;       //!< arrayDepth * elementWidth contiguous bytes
        std::vector<SQLLEN> indicators; //!< arrayDepth length indicators (SQL_NULL_DATA etc.)
    };

    void ResetStatementState() noexcept;

    /// Shared accessor prelude: bounds-checks @p rowInBatch against the last fetched block,
    /// verifies the column is bound as @p expected, and returns the cell's buffer address —
    /// or nullptr when the cell is SQL NULL.
    [[nodiscard]] char const* CheckedCell(std::size_t rowInBatch,
                                          SQLUSMALLINT column,
                                          BoundType expected,
                                          char const* accessorName) const;

    SqlStatement* m_stmt;
    std::size_t m_arrayDepth;
    std::size_t m_lastFetched = 0;
    std::vector<BoundColumn> m_columns;
    SQLULEN m_rowsFetched = 0;
    std::vector<SQLUSMALLINT> m_rowStatus;
};

struct [[nodiscard]] SqlSentinelIterator
{
};

class [[nodiscard]] SqlVariantRowIterator
{
  public:
    explicit SqlVariantRowIterator(SqlSentinelIterator /*sentinel*/) noexcept:
        _cursor { nullptr }
    {
    }

    /// @throws SqlException Fetching the first row failed.
    explicit SqlVariantRowIterator(SqlResultCursor& cursor):
        _numResultColumns { static_cast<SQLUSMALLINT>(cursor.NumColumnsAffected()) },
        _cursor { &cursor }
    {
        _row.reserve(_numResultColumns);
        cursor.m_stmt->KeepVariantReadsPerRow(); // before the first fetch decides on block prefetch
        ++(*this);
    }

    SqlVariantRow& operator*() noexcept
    {
        return _row;
    }

    SqlVariantRow const& operator*() const noexcept
    {
        return _row;
    }

    /// @throws SqlException Fetching or reading the next row failed.
    SqlVariantRowIterator& operator++()
    {
        _end = !_cursor->FetchRow();
        if (!_end)
        {
            _row.clear();
            for (auto const i: std::views::iota(SQLUSMALLINT(1), SQLUSMALLINT(_numResultColumns + 1)))
                _row.emplace_back(_cursor->GetColumn<SqlVariant>(i));
        }
        return *this;
    }

    bool operator!=(SqlSentinelIterator /*sentinel*/) const noexcept
    {
        return !_end;
    }

    bool operator!=(SqlVariantRowIterator const& /*rhs*/) const noexcept
    {
        return !_end;
    }

  private:
    bool _end = false;
    SQLUSMALLINT _numResultColumns = 0;
    SqlResultCursor* _cursor;
    SqlVariantRow _row;
};

class [[nodiscard]] SqlVariantRowCursor
{
  public:
    explicit SqlVariantRowCursor(SqlResultCursor&& cursor):
        _resultCursor { std::move(cursor) }
    {
    }

    /// @throws SqlException Fetching the first row failed.
    SqlVariantRowIterator begin()
    {
        return SqlVariantRowIterator { _resultCursor };
    }

    static SqlSentinelIterator end() noexcept
    {
        return SqlSentinelIterator {};
    }

  private:
    SqlResultCursor _resultCursor;
};

/// @brief SQL query result row iterator
///
/// Can be used to iterate over rows of the database and fetch them into a record type.
/// @tparam T The record type to fetch the rows into.
/// @code
///
/// struct MyRecord
/// {
///    Field<SqlGuid, PrimaryKey::AutoAssign> field1;
///    Field<int> field2;
///    Field<double> field3;
/// };
///
/// for (auto const& row : SqlRowIterator<MyRecord>(conn))
/// {
///    // row is of type MyRecord
///    // row.field1, row.field2, row.field3 are accessible
/// }
/// @endcode
///
/// Pass a second argument to iterate over a subset of the table only. The callable receives the
/// underlying @ref SqlSelectQueryBuilder with the projection for @c T already applied, so the full
/// WHERE / ORDER BY / LIMIT surface of the query builder is available:
/// @code
///
/// for (auto const& row : SqlRowIterator<MyRecord>(conn, [](auto& query) {
///          return query.Where("field2", 10).OrWhere([](auto& query) {
///              return query.Where("field2", 20).Where("field3", 3.14);
///          });
///      }))
/// {
///    // only the rows matching the condition above are fetched
/// }
/// @endcode
template <typename T>
class SqlRowIterator
{
  public:
    /// Callable refining the SELECT query before it is executed.
    ///
    /// It is invoked with the query builder that already carries the projection for @c T. Any value
    /// the callable returns is ignored, so the builder's chaining methods can be returned directly.
    using QueryCustomizer = std::function<void(SqlSelectQueryBuilder&)>;

    /// Constructs a row iterator over all rows of the record's table, using the given SQL connection.
    explicit SqlRowIterator(SqlConnection& conn):
        _connection { &conn }
    {
    }

    /// Constructs a row iterator over the subset of rows selected by @p queryCustomizer.
    ///
    /// @param conn The SQL connection to run the query on.
    /// @param queryCustomizer Callable refining the SELECT query, e.g. by adding WHERE conditions.
    SqlRowIterator(SqlConnection& conn, QueryCustomizer queryCustomizer):
        _connection { &conn },
        _queryCustomizer { std::move(queryCustomizer) }
    {
    }

    class iterator
    {
      public:
        using difference_type = bool;
        using value_type = T;

        iterator& operator++()
        {
            if (_cursor)
            {
                _is_end = !_cursor->FetchRow();
                return *this;
            }
            _is_end = true;
            return *this;
        }

        /// @throws SqlException Reading a column of the current row failed.
        LIGHTWEIGHT_FORCE_INLINE value_type operator*()
        {
            auto res = detail::MakeUninitialized<T>();

            // begin() projects the record via Select().Fields<T>(), which emits one column per
            // RecordColumnMember. Enumerate by column position rather than by member position, so that
            // relation members (HasMany, HasManyThrough, HasOneThrough, ...) neither need a column nor
            // shift the ones that follow them.
            SQLUSMALLINT columnIndex = 0;
            EnumerateRecordMembers(res, [this, &columnIndex]<size_t I, typename FieldType>(FieldType& value) {
                if constexpr (RecordColumnMember<FieldType>)
                {
                    ++columnIndex;
                    if constexpr (FieldWithStorage<FieldType>)
                        value = _cursor->GetColumn<typename FieldType::ValueType>(columnIndex);
                    else
                        value = _cursor->GetColumn<FieldType>(columnIndex);
                }
            });

            return res;
        }

        LIGHTWEIGHT_FORCE_INLINE constexpr bool operator!=(iterator const& other) const noexcept
        {
            return _is_end != other._is_end;
        }

        constexpr iterator(std::default_sentinel_t /*sentinel*/) noexcept:
            _is_end { true },
            _cursor { std::nullopt }
        {
        }

        explicit iterator(SqlConnection& conn):
            _stmt { std::make_unique<SqlStatement>(conn) },
            _cursor { std::nullopt }
        {
        }

        LIGHTWEIGHT_FORCE_INLINE SqlStatement& Statement() noexcept
        {
            return *_stmt;
        }

        void SetCursor(SqlResultCursor cursor) noexcept
        {
            _cursor.emplace(std::move(cursor));
        }

      private:
        bool _is_end = false;
        std::unique_ptr<SqlStatement> _stmt;
        std::optional<SqlResultCursor> _cursor;
    };

    /// Returns an iterator to the first row of the result set.
    iterator begin()
    {
        auto it = iterator { *_connection };
        auto& stmt = it.Statement();
        stmt.Prepare(it.Statement().Query(RecordTableName<T>).Select().template Fields<T>().Build(_queryCustomizer).All());
        it.SetCursor(stmt.Execute());
        // The rows are read with GetColumn, so the column types are known before the first fetch: a member
        // type the block buffer cannot rebuild keeps the result set on the per-row path, as in
        // ExecuteDirectScalar, instead of failing the read; so does a member whose column has an SQL type
        // the per-row path reads differently into it (e.g. a SqlDateTime member over an INTEGER column),
        // which arming checks against the recorded member classes.
        if constexpr (ColumnsArePrefetchConvertible())
            RecordColumnPrefetchTargets(stmt);
        else
            stmt.MarkPrefetchBindingUnsupported();
        ++it;
        return it;
    }

    /// Returns a sentinel iterator representing the end of the result set.
    iterator end() noexcept
    {
        return iterator { std::default_sentinel };
    }

  private:
    /// @return Whether the block buffer can serve every column member of @c T to @c GetColumn.
    static constexpr bool ColumnsArePrefetchConvertible() noexcept;

    /// Records the class of each column member of @c T on @p stmt, so arming the block prefetch can check
    /// each column's SQL type against the member it is read into.
    /// @param stmt The statement the rows are read from, executed and not yet fetched.
    static void RecordColumnPrefetchTargets(SqlStatement& stmt);

    SqlConnection* _connection;
    QueryCustomizer _queryCustomizer = [](SqlSelectQueryBuilder& /*query*/) {
    };
};

// {{{ inline implementation
inline LIGHTWEIGHT_FORCE_INLINE bool SqlStatement::IsAlive() const noexcept
{
    return m_connection && m_connection->IsAlive() && m_hStmt != nullptr;
}

inline LIGHTWEIGHT_FORCE_INLINE bool SqlStatement::IsPrepared() const noexcept
{
    return !m_preparedQuery.empty();
}

inline LIGHTWEIGHT_FORCE_INLINE SqlConnection& SqlStatement::Connection() noexcept
{
    return *m_connection;
}

inline LIGHTWEIGHT_FORCE_INLINE SqlConnection const& SqlStatement::Connection() const noexcept
{
    return *m_connection;
}

inline LIGHTWEIGHT_FORCE_INLINE SQLHSTMT SqlStatement::NativeHandle() const noexcept
{
    return m_hStmt;
}

template <SqlQueryObject QueryObject>
inline void SqlStatement::AdoptProjectedFieldNames(QueryObject const& queryObject)
{
    if constexpr (SqlNamedProjectionQueryObject<QueryObject>)
    {
        auto const names = queryObject.ProjectedFieldNames();
        m_projectedFieldNames.assign(names.begin(), names.end());
        m_projectionHasWildcard = queryObject.ProjectionHasWildcard();
    }
    else
    {
        // A statement is reusable, so a query object without a mapping must drop the previous one
        // rather than let stale names resolve against unrelated result columns.
        m_projectedFieldNames.clear();
        m_projectionHasWildcard = false;
    }
}

inline LIGHTWEIGHT_FORCE_INLINE void SqlStatement::Prepare(SqlQueryObject auto const& queryObject) &
{
    Prepare(queryObject.ToSql());
    // After the raw overload, which drops any previously held mapping.
    AdoptProjectedFieldNames(queryObject);
}

inline LIGHTWEIGHT_FORCE_INLINE SqlStatement SqlStatement::Prepare(SqlQueryObject auto const& queryObject) &&
{
    auto preparedStatement = std::move(*this).Prepare(queryObject.ToSql());
    preparedStatement.AdoptProjectedFieldNames(queryObject);
    return preparedStatement;
}

inline LIGHTWEIGHT_FORCE_INLINE std::string const& SqlStatement::PreparedQuery() const noexcept
{
    return m_preparedQuery;
}

/// @brief Out-of-line definition of `SqlStatement::BindOutputColumns`.
template <SqlOutputColumnBinder... Args>
inline LIGHTWEIGHT_FORCE_INLINE void SqlStatement::BindOutputColumns(Args*... args)
{
    if (ShouldRecordPrefetchBinding())
    {
        // Prefetch is pending/active: defer the SQLBindCol and instead record per-column scatters that
        // copy each block cell into the caller's storage. ResetPrefetchBindings makes the optional
        // rebind idiom (re-calling BindOutputColumns each row) idempotent rather than accumulating.
        ResetPrefetchBindings();
        SQLUSMALLINT i = 0;
        ((++i, RecordPrefetchOutputColumn<Args>(i, args)), ...);
        return;
    }

    // One compare per call, however many columns it binds; 08003 once the session ended. A binding recorded for
    // the block prefetch above reaches the driver at the fetch, which checks the session itself.
    RequireCurrentSession();
    RequireIndicators();
    NoteOutputColumnBoundDirectly();

    SQLUSMALLINT i = 0;
    ((++i, BindOutputColumnNow<Args>(i, args)), ...);
}

namespace detail
{
    /// @brief Whether a bound output variable of type @p T is a fixed-size value the driver may write in
    /// place, so that the statement resets it to @c T{} on a NULL row: SQL Server's and PostgreSQL's drivers
    /// leave such a buffer untouched on NULL, which would keep the previous row's value. A @c std::optional
    /// resets itself, and a fixed-capacity string's binder empties it.
    template <typename T>
    concept ResetsBoundValueOnNull = std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>
                                     && std::is_assignable_v<T&, T> && !SqlIsStdOptional<T> && !IsSqlFixedString<T>;

    /// @brief The value a NULL row resets in the bound variable @p value: the variable itself, or the value a
    /// wrapper that binds through its @c MutableValue() (a @c Field, a @c BelongsTo) holds, so the wrapper's own
    /// state (whether it is modified) is the same after a NULL row as after any other.
    /// @param value The bound variable.
    /// @return The value to reset.
    template <typename T>
    [[nodiscard]] constexpr auto& BoundNullResetTarget(T& value) noexcept
    {
        if constexpr (requires { requires std::is_lvalue_reference_v<decltype(value.MutableValue())>; })
            return BoundNullResetTarget(value.MutableValue());
        else
            return value;
    }
} // namespace detail

/// @brief Out-of-line definition of `SqlStatement::BindOutputColumnNow`: binds @p arg as output column
/// @p column with @c SqlDataBinder<T>::OutputColumn right away, replacing the column's planned callbacks.
/// @tparam T The bound variable's type.
/// @param column The 1-based column index.
/// @param arg The variable the column is fetched into.
template <SqlOutputColumnBinder T>
inline LIGHTWEIGHT_FORCE_INLINE void SqlStatement::BindOutputColumnNow(SQLUSMALLINT column, T* arg)
{
    BeginOutputColumnBinding(column);
    auto* const indicator = GetIndicatorForColumn(column);
    auto const sqlReturn = SqlDataBinder<T>::OutputColumn(m_hStmt, column, arg, indicator, *this);
    // A binder can have planned callbacks before it failed; the column is not bound, so they must not
    // run on the following fetches (the diagnostics stay on the handle for RequireSuccess).
    if (!SQL_SUCCEEDED(sqlReturn))
        DropOutputColumnCallbacks(column);
    RequireSuccess(sqlReturn);

    // A NULL row reads as T{}, on every driver and as under block prefetch; run after the binders' own steps.
    // A plain entry per column rather than a planned callback: no std::function, and the column is not added
    // to the ones the pre-fetch steps visit.
    auto& target = detail::BoundNullResetTarget(*arg);
    using Target = std::remove_cvref_t<decltype(target)>;
    if constexpr (detail::ResetsBoundValueOnNull<Target>)
        PlanNullReset(column, indicator, std::addressof(target), [](void* value) noexcept {
            *static_cast<Target*>(value) = Target {};
        });
}

template <typename... Records>
    requires(((std::is_class_v<Records> && std::is_aggregate_v<Records>) && ...))
void SqlStatement::BindOutputColumnsToRecord(Records*... records)
{
    if (ShouldRecordPrefetchBinding())
    {
        ResetPrefetchBindings();
        SQLUSMALLINT i = 0;
        ((EnumerateRecordMembers(*records,
                                 [this, &i]<size_t I, typename FieldType>(FieldType& value) {
                                     // Only members mapping onto a column occupy a result set index.
                                     if constexpr (RecordColumnMember<FieldType>)
                                     {
                                         ++i;
                                         this->RecordPrefetchOutputColumn<FieldType>(i, &value);
                                     }
                                 })),
         ...);
        return;
    }

    // One compare per call, however many records and columns it binds; 08003 once the session ended. A binding
    // recorded for the block prefetch above reaches the driver at the fetch, which checks the session itself.
    RequireCurrentSession();
    RequireIndicators();
    NoteOutputColumnBoundDirectly();

    SQLUSMALLINT i = 0;
    ((EnumerateRecordMembers(*records,
                             [this, &i]<size_t I, typename FieldType>(FieldType& value) {
                                 // Only members mapping onto a column occupy a result set index.
                                 if constexpr (RecordColumnMember<FieldType>)
                                 {
                                     ++i;
                                     this->BindOutputColumnNow<FieldType>(i, &value);
                                 }
                             })),
     ...);
}

/// @brief Out-of-line definition of `SqlStatement::BindOutputColumn`.
template <SqlOutputColumnBinder T>
inline LIGHTWEIGHT_FORCE_INLINE void SqlStatement::BindOutputColumn(SQLUSMALLINT columnIndex, T* arg)
{
    // Singular bind: no ResetPrefetchBindings (callers — e.g. the DataMapper — set columns one at a
    // time); RecordPrefetchColumn overwrites the column's slot so per-row re-binding stays bounded.
    if (ShouldRecordPrefetchBinding())
    {
        RecordPrefetchOutputColumn<T>(columnIndex, arg);
        return;
    }

    RequireIndicators();
    NoteOutputColumnBoundDirectly();

    BindOutputColumnNow<T>(columnIndex, arg);
}

/// @copydoc SqlStatement::BindInputParameter(SQLSMALLINT, Arg const&)
template <SqlInputParameterBinder Arg>
inline LIGHTWEIGHT_FORCE_INLINE void SqlStatement::BindInputParameter(SQLSMALLINT columnIndex, Arg const& arg)
{
    RequireCurrentSession(); // one compare per bind call; 08003 once the session ended
    if (m_parameterRoundBound)
        DropRoundBindings();
    // tell Execute() that we don't know the expected count
    m_expectedParameterCount = (std::numeric_limits<decltype(m_expectedParameterCount)>::max)();
    RequireSuccess(BindParameterValue(static_cast<SQLUSMALLINT>(columnIndex), arg, ParameterSlotReuse::NextBinding));
}

/// @copydoc SqlStatement::BindInputParameter(SQLSMALLINT, Arg const&, ColumnName&&)
template <SqlInputParameterBinder Arg, typename ColumnName>
inline LIGHTWEIGHT_FORCE_INLINE void SqlStatement::BindInputParameter(SQLSMALLINT columnIndex,
                                                                      Arg const& arg,
                                                                      ColumnName&& columnNameHint)
{
    SqlLogger::GetLogger().OnBindInputParameter(std::forward<ColumnName>(columnNameHint), arg);
    BindInputParameter(columnIndex, arg);
}

template <SqlInputParameterBinder... Args>
SqlResultCursor SqlStatement::Execute(Args const&... args)
{
    // Each input parameter must have an address,
    // such that we can call SQLBindParameter() without needing to copy it.
    // The memory region behind the input parameter must exist until the SQLExecute() call.

    ZoneScopedN("SqlStatement::Execute");
    ZoneTextObject(m_preparedQuery);
    RequireCurrentSession();
    SqlLogger::GetLogger().OnExecute(m_preparedQuery);

    if (!(m_expectedParameterCount == (std::numeric_limits<decltype(m_expectedParameterCount)>::max)()
          && sizeof...(args) == 0)
        && !(m_expectedParameterCount == sizeof...(args)))
        throw std::invalid_argument { "Invalid argument count" };

    // Every parameter is bound below, each reusing its slots in place; without arguments, those bound by hand stay
    // bound.
    if constexpr (sizeof...(Args) > 0)
        m_parameterRoundBound = true;

    SQLUSMALLINT i = 0;
    ((++i,
      SqlLogger::GetLogger().OnBindInputParameter({}, args),
      RequireSuccess(BindParameterValue(i, args, ParameterSlotReuse::InPlace))),
     ...);

    LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::Execute);
    ++m_executeAttempts;
    auto result = SQLExecute(m_hStmt);

    // A prepared statement Prepare() reused rather than re-issued can have gone stale server-side.
    if (RetryStalePreparedStatement(result))
        result = SQLExecute(m_hStmt);

    if (result != SQL_NO_DATA && result != SQL_SUCCESS && result != SQL_SUCCESS_WITH_INFO)
        throw SqlException(SqlErrorInfo::FromStatementHandle(m_hStmt), std::source_location::current());

    ProcessPostExecuteCallbacks();
    return SqlResultCursor { *this };
}

// A column-wise parameter array strides a fixed-length C type by the C type's size, not by the element's,
// so only types whose bound C type is exactly sizeof(T) qualify. SqlTime does not: it stores the 12-byte
// TIME2 layout but binds SQL_C_TYPE_TIME (6 bytes), so its column-major batches take the soft path. (The
// row-wise path strides by the row size and still binds SqlTime natively.) A type also needs a column-wise
// SqlDataBinder<T>::BatchInputParameter; one without (wchar_t, the UTF-16 fixed strings) takes the soft path.
// clang-format off
template <typename T>
concept SqlNativeContiguousValueConcept =
    (      std::same_as<T, bool>
        || std::same_as<T, char>
        || std::same_as<T, unsigned char>
        || std::same_as<T, std::int16_t>
        || std::same_as<T, std::uint16_t>
        || std::same_as<T, std::int32_t>
        || std::same_as<T, std::uint32_t>
        || std::same_as<T, std::int64_t>
        || std::same_as<T, std::uint64_t>
        || std::same_as<T, float>
        || std::same_as<T, double>
        || std::same_as<T, SqlDate>
        || std::same_as<T, SqlDateTime>
        || std::same_as<T, SqlFixedString<T::Capacity, typename T::value_type, T::PostRetrieveOperation>>)
    && requires(SQLHSTMT stmt, SQLUSMALLINT column, T const* values, std::size_t rowCount, SqlDataBinderCallback& cb) {
        { SqlDataBinder<T>::BatchInputParameter(stmt, column, values, rowCount, cb) } -> std::same_as<SQLRETURN>;
    };

template <typename FirstColumnBatch, typename... MoreColumnBatches>
concept SqlNativeBatchable =
        std::ranges::contiguous_range<FirstColumnBatch>
    && (std::ranges::contiguous_range<MoreColumnBatches> && ...)
    &&  SqlNativeContiguousValueConcept<std::ranges::range_value_t<FirstColumnBatch>>
    && (SqlNativeContiguousValueConcept<std::ranges::range_value_t<MoreColumnBatches>> && ...);

// clang-format on

/// @brief A value type that can be bound in a native ODBC row-wise parameter array (fixed-width,
/// inline, indicator-free, bound identically across backends). Backed by the data-driven
/// @c SqlIsNativeRowBindableValue trait that each eligible binder header opts into.
template <typename V>
concept SqlNativeRowBindableValue = SqlIsNativeRowBindableValue<V>;

/// @brief A @c std::optional column that can be bound zero-copy in a native row-wise batch: the
/// contained type is row-bindable and non-numeric (numeric optionals are not bound at a uniform
/// offset/representation across backends and therefore use the soft path).
template <typename V>
concept SqlOptionalRowBindable =
    SqlIsStdOptional<V> && SqlNativeRowBindableValue<typename V::value_type> && !SqlIsNumericValue<typename V::value_type>;

/// @brief A column value type usable on the native row-wise batch path — either a row-bindable fixed
/// value or a row-bindable optional of one.
template <typename V>
concept SqlRowBindableColumn = SqlNativeRowBindableValue<V> || SqlOptionalRowBindable<V>;

/// @brief A column usable on the native row-wise array-FETCH fast path. Intentionally identical to the
/// write-side @c SqlRowBindableColumn — the set of types we can bind row-wise into a record block on
/// fetch matches the set we can bind row-wise as a parameter array on execute: fixed-width primitives,
/// date/time/datetime, numeric, char-based fixed-capacity strings, and non-numeric optionals of those.
///
/// Char fixed strings are materialized by a dedicated SQL_C_CHAR bind plus a per-row length/trim fixup
/// (see @c BindRowWiseOutputColumn / @c FinalizeRowWiseOutputColumn); on PostgreSQL, whose driver
/// transcodes SQL_C_CHAR through the client codepage, records carrying one fall back to the per-row
/// (wide) path instead — see @c SqlConnection::RoundTripsNarrowTextByteExact. Growable strings/binary,
/// GUID and variant are not row-bindable and make the whole record fall back to the per-row fetch path.
template <typename V>
concept SqlRowWiseFetchableColumn = SqlRowBindableColumn<V>;

/// @brief Whether @p V (or the value type of a @c std::optional @p V) binds through a staging copy on a
/// driver that does not convert its C type over the type's full range (see @c SqlStagedIntegerDataBinder).
///
/// A row-wise array bind strides the bound address through the caller's rows, so it cannot stage: on such
/// a driver a row-wise batch carrying one takes the per-row path, and the row-wise fetch binds it in place.
/// @return @c true for @c int8_t and @c uint32_t (and optionals of them).
template <typename V>
constexpr bool SqlColumnMayStage() noexcept
{
    if constexpr (SqlIsStdOptional<V>)
        return SqlColumnMayStage<typename V::value_type>();
    else
        return requires { &SqlDataBinder<V>::OutputColumnInPlace; };
}

/// @brief Whether @p V's binder provides a row-wise batch entry point (@c BatchRowWiseInputParameter).
///
/// Such types (e.g. @c std::optional of a fixed type, or inline fixed-capacity strings) need a
/// temporary row-strided NULL/length indicator buffer, which in turn requires the row stride to keep
/// @c SQLLEN indicator slots aligned. Plain indicator-free fixed values bind via @c InputParameter and
/// do not satisfy this concept.
template <typename V>
concept SqlHasRowWiseBatchBinder =
    requires(SQLHSTMT stmt, SQLUSMALLINT column, V const* elem0, std::size_t n, SqlDataBinderCallback& cb) {
        { SqlDataBinder<V>::BatchRowWiseInputParameter(stmt, column, elem0, n, n, cb) } -> std::same_as<SQLRETURN>;
    };

namespace detail
{
    template <typename V>
    struct IsNarrowFixedStringColumn: std::false_type
    {
    };

    template <std::size_t N, SqlFixedStringMode Mode>
    struct IsNarrowFixedStringColumn<SqlFixedString<N, char, Mode>>: std::true_type
    {
    };

    template <std::size_t N, SqlFixedStringMode Mode>
    struct IsNarrowFixedStringColumn<std::optional<SqlFixedString<N, char, Mode>>>: std::true_type
    {
    };

    /// @brief Refuses a batch of which a value cannot be written, before any of it is bound or executed.
    ///
    /// Checks the value @p project yields of every element of @p values through
    /// @c SqlDataBinder<Value>::UnwritableYear (see SqlBinderChecksYear); a value type without that check
    /// costs nothing.
    /// @param values The rows (or the values of one column) of the batch.
    /// @param project Yields the value to check from an element of @p values.
    /// @throws SqlException SQLSTATE 22008 for the first value whose year cannot be written.
    template <std::ranges::range Values, typename Project>
    void RequireWritableYears(Values const& values, Project const& project)
    {
        using Value =
            std::remove_cvref_t<std::invoke_result_t<Project const&, std::ranges::range_reference_t<Values const>>>;
        if constexpr (SqlBinderChecksYear<Value>)
            for (auto const& element: values)
                if (auto const year = SqlDataBinder<Value>::UnwritableYear(std::invoke(project, element)))
                    throw SqlException(UnwritableYearError(*year));
    }
} // namespace detail

/// @brief Whether @p V is a char fixed-capacity string, or a @c std::optional of one. The row-wise batch binds
/// such a column as @c SQL_C_CHAR in place, without the narrow-text conversion the single-row binder applies.
template <typename V>
constexpr bool SqlIsNarrowFixedStringColumn = detail::IsNarrowFixedStringColumn<V>::value;

template <SqlInputParameterBatchBinder FirstColumnBatch, std::ranges::contiguous_range... MoreColumnBatches>
SqlResultCursor SqlStatement::ExecuteBatchNative(FirstColumnBatch const& firstColumnBatch,
                                                 MoreColumnBatches const&... moreColumnBatches)
{
    static_assert(SqlNativeBatchable<FirstColumnBatch, MoreColumnBatches...>,
                  "Must be a supported native contiguous element type.");

    ZoneScopedN("SqlStatement::ExecuteBatchNative");
    ZoneTextObject(m_preparedQuery);
    RequireCurrentSession();

    if (m_expectedParameterCount != 1 + sizeof...(moreColumnBatches))
        throw std::invalid_argument { "Invalid number of columns" };

    auto const rowCount = std::ranges::size(firstColumnBatch);
    ZoneValue(rowCount);
    if (!((std::size(moreColumnBatches) == rowCount) && ...))
        throw std::invalid_argument { "Uneven number of rows" };
    m_parameterRoundBound = true;

    size_t rowStart = 0;

    // Restore single-row parameter binding on every exit, as ExecuteBatchNativeRowWise does: the
    // parameter-set size and the bind-offset pointer (to the local above) must not outlive this call,
    // or a later Execute() without re-Prepare() re-runs N parameter sets through a dangling offset.
    auto const restoreParameterBinding = detail::Finally([this] {
        ResetParameterArrayBinding();
        ClearBatchIndicators();
        DropInputParameterKeepAlives();
    });

    // clang-format off
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER) rowCount, 0));
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_BIND_OFFSET_PTR, &rowStart, 0));
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_BIND_TYPE, SQL_PARAM_BIND_BY_COLUMN, 0));
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_OPERATION_PTR, SQL_PARAM_PROCEED, 0));
    ClearBatchIndicators();
    RequireSuccess(SqlDataBinder<std::remove_cvref_t<decltype(*std::ranges::data(firstColumnBatch))>>::
                       BatchInputParameter(m_hStmt, 1, std::ranges::data(firstColumnBatch), rowCount, *this));
    SQLUSMALLINT column = 1;
    (RequireSuccess(SqlDataBinder<std::remove_cvref_t<decltype(*std::ranges::data(moreColumnBatches))>>::
                        BatchInputParameter(m_hStmt, ++column, std::ranges::data(moreColumnBatches), rowCount, *this)),
     ...);
    {
        LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::ExecuteBatch);
        ++m_executeAttempts;
        RequireSuccess(SQLExecute(m_hStmt));
    }
    ProcessPostExecuteCallbacks();
    // clang-format on
    return SqlResultCursor { *this };
}

/// @copydoc SqlStatement::ExecuteBatch
template <SqlInputParameterBatchBinder FirstColumnBatch, std::ranges::range... MoreColumnBatches>
inline LIGHTWEIGHT_FORCE_INLINE SqlResultCursor SqlStatement::ExecuteBatch(FirstColumnBatch const& firstColumnBatch,
                                                                           MoreColumnBatches const&... moreColumnBatches)
{
    // If the input ranges are contiguous and their element types are contiguous and supported as well,
    // we can use the native batch execution.
    if constexpr (SqlNativeBatchable<FirstColumnBatch, MoreColumnBatches...>)
        return ExecuteBatchNative(firstColumnBatch, moreColumnBatches...);
    else
        return ExecuteBatchSoft(firstColumnBatch, moreColumnBatches...);
}

template <SqlInputParameterBatchBinder FirstColumnBatch, std::ranges::range... MoreColumnBatches>
SqlResultCursor SqlStatement::ExecuteBatchSoft(FirstColumnBatch const& firstColumnBatch,
                                               MoreColumnBatches const&... moreColumnBatches)
{
    ZoneScopedN("SqlStatement::ExecuteBatchSoft");
    ZoneTextObject(m_preparedQuery);
    RequireCurrentSession();

    if (m_expectedParameterCount != 1 + sizeof...(moreColumnBatches))
        throw std::invalid_argument { "Invalid number of columns" };

    auto const rowCount = std::ranges::size(firstColumnBatch);
    ZoneValue(rowCount);
    if (!((std::size(moreColumnBatches) == rowCount) && ...))
        throw std::invalid_argument { "Uneven number of rows" };
    m_parameterRoundBound = true;

    // Rows execute one by one: a value that cannot be written is refused before the first one is stored.
    detail::RequireWritableYears(firstColumnBatch, std::identity {});
    (detail::RequireWritableYears(moreColumnBatches, std::identity {}), ...);

    for (auto const rowIndex: std::views::iota(size_t { 0 }, rowCount))
    {
        std::apply(
            [&]<SqlInputParameterBinder... ColumnValues>(ColumnValues const&... columnsInRow) {
                SQLUSMALLINT column = 0;
                ((++column, RequireSuccess(BindParameterValue(column, columnsInRow, ParameterSlotReuse::InPlace))), ...);
                {
                    LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::ExecuteBatch);
                    ++m_executeAttempts;
                    RequireSuccess(SQLExecute(m_hStmt));
                }
                ProcessPostExecuteCallbacks();
            },
            std::make_tuple(
                std::ref(*std::ranges::next(std::ranges::begin(firstColumnBatch), static_cast<std::ptrdiff_t>(rowIndex))),
                std::ref(
                    *std::ranges::next(std::ranges::begin(moreColumnBatches), static_cast<std::ptrdiff_t>(rowIndex)))...));
    }
    return SqlResultCursor { *this };
}

template <std::ranges::contiguous_range Rows, typename... ColumnAccessors>
    requires(sizeof...(ColumnAccessors) >= 1
             && (std::invocable<ColumnAccessors const&, std::ranges::range_value_t<Rows> const&> && ...))
SqlResultCursor SqlStatement::ExecuteBatch(Rows const& rows, ColumnAccessors const&... accessors)
{
    ZoneScopedN("SqlStatement::ExecuteBatch(row-major)");
    ZoneTextObject(m_preparedQuery);
    RequireCurrentSession();

    using RowElem = std::ranges::range_value_t<Rows>;

    auto const rowCount = std::ranges::size(rows);
    if (rowCount == 0)
        return SqlResultCursor { *this };

    if (m_expectedParameterCount != static_cast<SQLSMALLINT>(sizeof...(accessors)))
        throw std::invalid_argument { "Invalid number of columns" };

    // Compile-time eligibility for the native row-wise path: every column must be row-bindable, every
    // accessor must return an lvalue reference (so the bound address is a stable subobject), and — when
    // any column needs a row-strided indicator (optionals, inline fixed-capacity strings) — the row
    // stride must keep SQLLEN indicator slots aligned and non-overlapping.
    constexpr bool allColumnsRowBindable =
        (SqlRowBindableColumn<std::remove_cvref_t<std::invoke_result_t<ColumnAccessors const&, RowElem const&>>> && ...);
    constexpr bool allAccessorsReturnReference =
        (std::is_reference_v<std::invoke_result_t<ColumnAccessors const&, RowElem const&>> && ...);
    constexpr bool anyStridedIndicatorColumn =
        (SqlHasRowWiseBatchBinder<std::remove_cvref_t<std::invoke_result_t<ColumnAccessors const&, RowElem const&>>> || ...);
    constexpr bool indicatorAlignmentSatisfied = (sizeof(RowElem) % alignof(SQLLEN)) == 0;
    constexpr bool anyNarrowFixedStringColumn =
        (SqlIsNarrowFixedStringColumn<std::remove_cvref_t<std::invoke_result_t<ColumnAccessors const&, RowElem const&>>>
         || ...);

    if constexpr (allColumnsRowBindable && allAccessorsReturnReference
                  && (!anyStridedIndicatorColumn || indicatorAlignmentSatisfied))
    {
        auto const* rowData = std::ranges::data(rows);

        // Runtime guard: confirm each accessor yields a constant-offset subobject (stride == sizeof row),
        // so binding row 0's address and striding by sizeof(RowElem) addresses every row correctly.
        auto const accessorStrideMatchesRow = [&](auto const& accessor) noexcept -> bool {
            auto const* first = reinterpret_cast<std::byte const*>(std::addressof(accessor(rowData[0])));
            auto const* second = reinterpret_cast<std::byte const*>(std::addressof(accessor(rowData[1])));
            return static_cast<std::size_t>(second - first) == sizeof(RowElem);
        };
        bool const rowStrideOk = rowCount < 2 || (accessorStrideMatchesRow(accessors) && ...);

        // A narrow fixed string cannot be converted in place, so a connection that converts narrow text with
        // the process code page takes the per-row path. PostgreSQL keeps the narrow bind.
        bool const narrowColumnsBindInPlace =
            !anyNarrowFixedStringColumn || NarrowTextBindingMode() != detail::NarrowTextBinding::WideFromProcessCodePage;

        // A column whose binder stages its value on this driver cannot be array-bound in the caller's rows.
        constexpr bool anyColumnMayStage =
            (SqlColumnMayStage<std::remove_cvref_t<std::invoke_result_t<ColumnAccessors const&, RowElem const&>>>() || ...);
        bool const bindsInPlace = !anyColumnMayStage || detail::ConvertsNarrowIntegerCTypes(m_connection->ServerType());

        if (m_connection->SupportsNativeRowBatch() && rowStrideOk && narrowColumnsBindInPlace && bindsInPlace)
            return ExecuteBatchNativeRowWise(rows, accessors...);
    }

    return ExecuteBatchSoftRowMajor(rows, accessors...);
}

template <std::ranges::contiguous_range Rows, typename... ColumnAccessors>
SqlResultCursor SqlStatement::ExecuteBatchNativeRowWise(Rows const& rows, ColumnAccessors const&... accessors)
{
    ZoneScopedN("SqlStatement::ExecuteBatchNativeRowWise");
    ZoneTextObject(m_preparedQuery);
    m_parameterRoundBound = true;

    using RowElem = std::ranges::range_value_t<Rows>;
    auto const rowCount = std::ranges::size(rows);
    ZoneValue(rowCount);
    auto const* rowData = std::ranges::data(rows);

    // Optimistic init: a driver that ignores SQL_ATTR_PARAMS_PROCESSED_PTR leaves this == rowCount, so the
    // post-execute completeness check never false-trips on such a driver.
    SQLULEN processedCount = rowCount;

    // Restore single-row binding and release scratch buffers on EVERY exit — success or exception — so a
    // throwing bind/execute can never leave the handle in a stale multi-paramset/row-wise state for a
    // later reuse (e.g. a single Execute() without re-Prepare). Installed before the attributes are set,
    // so a failure mid-setup is unwound too.
    auto const restoreParameterBinding = detail::Finally([this] {
        ResetParameterArrayBinding();
        ClearBatchIndicators();
        DropInputParameterKeepAlives();
    });

    // Row-wise array binding: the driver strides every bound value and indicator pointer by sizeof(RowElem).
    // clang-format off
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAMSET_SIZE, (SQLPOINTER) rowCount, 0));
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_BIND_TYPE, (SQLPOINTER) sizeof(RowElem), 0));
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_BIND_OFFSET_PTR, nullptr, 0));
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAM_OPERATION_PTR, SQL_PARAM_PROCEED, 0));
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_PARAMS_PROCESSED_PTR, &processedCount, 0));
    // clang-format on

    SQLUSMALLINT column = 0;
    auto const bindColumn = [&](auto const& accessor) {
        ++column;
        using ValueType = std::remove_cvref_t<decltype(accessor(rowData[0]))>;
        // Types needing a per-row indicator (optionals, inline fixed-capacity strings) provide a
        // row-wise batch binder; indicator-free fixed values bind directly via InputParameter.
        // A date's binder sees only row 0 here: every row's year must be one that can be written.
        detail::RequireWritableYears(std::span { rowData, rowCount }, accessor);
        if constexpr (SqlHasRowWiseBatchBinder<ValueType>)
            RequireSuccess(SqlDataBinder<ValueType>::BatchRowWiseInputParameter(
                m_hStmt, column, std::addressof(accessor(rowData[0])), sizeof(RowElem), rowCount, *this));
        else
            RequireSuccess(BindParameterValue(column, accessor(rowData[0]), ParameterSlotReuse::InPlace));
    };
    (bindColumn(accessors), ...);

    SqlLogger::GetLogger().OnExecuteNativeBatch(m_preparedQuery);
    // Capture the result before reading processedCount: SQLExecute updates it via the bound pointer, and
    // function-argument evaluation order is unspecified.
    LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::ExecuteBatch);
    ++m_executeAttempts;
    auto const executeResult = SQLExecute(m_hStmt);
    RequireSuccessfulBatchExecute(executeResult, processedCount, static_cast<SQLULEN>(rowCount));
    ProcessPostExecuteCallbacks();

    return SqlResultCursor { *this };
}

template <std::ranges::contiguous_range Rows, typename... ColumnAccessors>
SqlResultCursor SqlStatement::ExecuteBatchSoftRowMajor(Rows const& rows, ColumnAccessors const&... accessors)
{
    ZoneScopedN("SqlStatement::ExecuteBatchSoftRowMajor");
    ZoneTextObject(m_preparedQuery);
    m_parameterRoundBound = true;

    auto const* rowData = std::ranges::data(rows);
    auto const rowCount = std::ranges::size(rows);
    ZoneValue(rowCount);

    // Rows execute one by one: a value that cannot be written is refused before the first one is stored.
    (detail::RequireWritableYears(std::span { rowData, rowCount }, accessors), ...);

    // The binders keep pointers into the values they bind, so each value must live until its row has executed.
    // The values are the arguments of one call: a value an accessor returns by value is a temporary that lives
    // until that call returns, and one it returns by reference is bound where it is, without a copy.
    auto const bindAndExecuteRow = [this](auto const&... values) {
        SQLUSMALLINT column = 0;
        ((++column, RequireSuccess(BindParameterValue(column, values, ParameterSlotReuse::InPlace))), ...);
        SqlLogger::GetLogger().OnExecute(m_preparedQuery);
        {
            LIGHTWEIGHT_STATS_SCOPE(::Lightweight::SqlStatisticsOperation::Execute);
            ++m_executeAttempts;
            RequireExecuteSucceededOrNoData(SQLExecute(m_hStmt));
        }
        ProcessPostExecuteCallbacks();
    };
    for (auto const rowIndex: std::views::iota(std::size_t { 0 }, rowCount))
        bindAndExecuteRow(accessors(rowData[rowIndex])...);

    return SqlResultCursor { *this };
}

template <typename Value>
void SqlStatement::BindRowWiseValue(SQLUSMALLINT column, void* base0, SQLLEN* indicators)
{
    if constexpr (IsSqlFixedString<Value>)
    {
        // Char fixed-capacity strings are stored inline, so each row's character buffer is reached at
        // Data(row0) + i*rowStride. Bind it as SQL_C_CHAR with the Capacity(+NUL) buffer length (matching
        // the non-PostgreSQL single-row OutputColumn); FinalizeRowWiseOutputColumn sets each row's length
        // from its indicator and applies the trailing-whitespace/NUL trim. PostgreSQL never reaches here:
        // such records take the per-row (wide) path (see SqlConnection::RoundTripsNarrowTextByteExact).
        RequireSuccess(SQLBindCol(m_hStmt,
                                  column,
                                  SQL_C_CHAR,
                                  (SQLPOINTER) SqlBasicStringOperations<Value>::Data(static_cast<Value*>(base0)),
                                  static_cast<SQLLEN>(Value::Capacity) + 1,
                                  indicators));
    }
    else if constexpr (std::same_as<Value, bool>)
    {
        // The row array strides through the records, so no staging byte: bound in place, and each row's byte is
        // checked before the record is read (FinalizeRowWiseOutputColumn).
        BeginOutputColumnBinding(column);
        RequireSuccess(SQLBindCol(m_hStmt, column, SQL_C_BIT, base0, 0, indicators));
    }
    else if constexpr (SqlColumnMayStage<Value>())
    {
        // The row array strides through the records, so no staging copy: bound in place as its own C type.
        // Only reached where the driver converts that C type over the full range: elsewhere (SQLite)
        // FetchAllRowWise reads such a result set per row.
        BeginOutputColumnBinding(column);
        RequireSuccess(SqlDataBinder<Value>::OutputColumnInPlace(m_hStmt, column, static_cast<Value*>(base0), indicators));
    }
    else
    {
        // Fixed-width value (primitive, date/time/datetime, numeric): a plain, callback-free SQLBindCol
        // straight into the record field; the driver strides by rowStride.
        BeginOutputColumnBinding(column);
        RequireSuccess(SqlDataBinder<Value>::OutputColumn(m_hStmt, column, static_cast<Value*>(base0), indicators, *this));
    }
}

template <typename ValueType>
SQLLEN* SqlStatement::BindRowWiseOutputColumn(SQLUSMALLINT column, void* base0, std::size_t rowStride, std::size_t depth)
{
    // Row-wise binding strides the indicator pointer by SQL_ATTR_ROW_BIND_TYPE (== rowStride), the same
    // as the value pointer; there is no separate indicator stride. So the indicator array over-allocates
    // to rowStride per row (only sizeof(SQLLEN) of each slot is used) — intrinsic to ODBC row-wise
    // binding, identical to the write side (see SqlDataBinderCallback::ProvideBatchStagingBuffer).
    auto* const indicatorBytes = ProvideRowWiseFetchIndicators(((depth - 1) * rowStride) + sizeof(SQLLEN));
    auto* const indicators = reinterpret_cast<SQLLEN*>(indicatorBytes);

    if constexpr (SqlIsStdOptional<ValueType>)
    {
        using Inner = ValueType::value_type;
        auto* const optBytes = static_cast<std::byte*>(base0);
        // Pre-engage every row's optional so its contained storage is valid to bind into; rows that come
        // back NULL are reset to std::nullopt in FinalizeRowWiseOutputColumn.
        for (auto const i: std::views::iota(std::size_t { 0 }, depth))
            reinterpret_cast<ValueType*>(optBytes + (i * rowStride))->emplace();
        // The contained value of row 0 (constant offset within every optional); the driver strides it by
        // rowStride to reach each row's contained storage in place.
        auto* const contained0 = reinterpret_cast<Inner*>(optBytes + detail::OptionalValueOffset<Inner>());
        BindRowWiseValue<Inner>(column, contained0, indicators);
    }
    else
    {
        BindRowWiseValue<ValueType>(column, base0, indicators);
    }
    return indicators;
}

template <typename ValueType>
void SqlStatement::FinalizeRowWiseOutputColumn(void* base0,
                                               std::size_t rowStride,
                                               std::size_t rowCount,
                                               SQLLEN const* indicators,
                                               SQLUSMALLINT column,
                                               bool booleanTrueMayBeMinusOne)
{
    auto const indicatorAt = [&](std::size_t i) noexcept {
        return *reinterpret_cast<SQLLEN const*>(reinterpret_cast<std::byte const*>(indicators) + (i * rowStride));
    };

    if constexpr (SqlIsStdOptional<ValueType>)
    {
        using Inner = ValueType::value_type;
        auto* const optBytes = static_cast<std::byte*>(base0);
        for (auto const i: std::views::iota(std::size_t { 0 }, rowCount))
        {
            auto* const optional = reinterpret_cast<ValueType*>(optBytes + (i * rowStride));
            if (indicatorAt(i) == SQL_NULL_DATA)
                optional->reset();
            else if constexpr (IsSqlFixedString<Inner>)
            {
                // Engaged char fixed string: set its length and trim, matching the single-row binder.
                // BindRowWiseOutputColumn pre-engages every row and only the NULL branch above ever
                // disengages one, so this holds unconditionally — tested anyway to keep the access
                // provably safe rather than invariant-dependent.
                if (optional->has_value())
                    SqlBasicStringOperations<Inner>::PostProcessOutputColumn(std::addressof(**optional), indicatorAt(i));
            }
            else if constexpr (std::same_as<Inner, bool>)
            {
                if (optional->has_value())
                    CheckRowWiseBool(std::addressof(**optional), column, booleanTrueMayBeMinusOne);
            }
            // Engaged fixed-width inner: already materialized in place, nothing more to do.
        }
    }
    else if constexpr (std::same_as<ValueType, bool>)
    {
        auto* const base = static_cast<std::byte*>(base0);
        for (auto const i: std::views::iota(std::size_t { 0 }, rowCount))
            if (indicatorAt(i) != SQL_NULL_DATA)
                CheckRowWiseBool(reinterpret_cast<bool*>(base + (i * rowStride)), column, booleanTrueMayBeMinusOne);
    }
    else if constexpr (IsSqlFixedString<ValueType>)
    {
        auto* const base = static_cast<std::byte*>(base0);
        for (auto const i: std::views::iota(std::size_t { 0 }, rowCount))
            SqlBasicStringOperations<ValueType>::PostProcessOutputColumn(
                reinterpret_cast<ValueType*>(base + (i * rowStride)), indicatorAt(i));
    }
    // Plain fixed-width non-optional columns: the value is materialized in place; a NULL leaves the
    // default-constructed value untouched, matching the single-row bound-output path.
}

inline void SqlStatement::CheckRowWiseBool(bool* value, SQLUSMALLINT column, bool booleanTrueMayBeMinusOne)
{
    auto written = static_cast<unsigned char>(0);
    std::memcpy(&written, value, 1);
    if (written <= 1)
        return;
    auto const minusOne = written == std::numeric_limits<unsigned char>::max() && booleanTrueMayBeMinusOne;
    auto const valid = static_cast<unsigned char>(minusOne ? 1 : 0);
    std::memcpy(value, &valid, 1);
    if (!minusOne)
        detail::ThrowNumericValueOutOfRange(column, static_cast<unsigned>(written), 0U, 1U);
}

template <typename Record, typename... ColumnAccessors>
void SqlStatement::FetchAllRowWise(std::vector<Record>& out, std::size_t arrayDepth, ColumnAccessors const&... accessors)
{
    ZoneScopedN("SqlStatement::FetchAllRowWise");
    ZoneTextObject(m_preparedQuery);
    RequireCurrentSession(); // before the guard below touches the handle: 08003 once the session ended

    static_assert(sizeof...(ColumnAccessors) >= 1, "FetchAllRowWise requires at least one column accessor");
    constexpr std::size_t columnCount = sizeof...(ColumnAccessors);

    // A column whose binder stages its value where the driver does not convert its C type over the full range
    // (int8_t, uint32_t on SQLite) cannot be array-bound in the records: such a result set is read per row.
    constexpr bool anyColumnMayStage =
        (SqlColumnMayStage<std::remove_cvref_t<std::invoke_result_t<ColumnAccessors const&, Record&>>>() || ...);
    if constexpr (anyColumnMayStage)
    {
        if (!detail::ConvertsNarrowIntegerCTypes(m_connection->ServerType()))
        {
            while (FetchRow())
            {
                auto& record = detail::EmplaceBackUninitialized(out);
                try
                {
                    SQLUSMALLINT column = 0;
                    ((++column, (void) GetColumn(column, std::addressof(accessors(record)))), ...);
                }
                catch (...)
                {
                    out.pop_back(); // keep only the rows read in full
                    throw;
                }
            }
            return;
        }
    }

    // Adapt the depth to the per-cursor memory budget. The row-strided indicator staging over-allocates
    // to sizeof(Record) per row per column, so the per-row footprint is sizeof(Record) * (1 + columns)
    // (data block + one indicator buffer per column). Clamp like RowArrayCursor so wide rows bind fewer
    // rows per round-trip instead of exhausting memory.
    {
        auto const perRow = sizeof(Record) * (1 + columnCount);
        auto const budgetDepth = RowArrayCursor::MemoryBudgetBytes / std::max<std::size_t>(perRow, 1);
        auto const minDepth = std::min(RowArrayCursor::MinArrayDepth, arrayDepth); // never raise above the request
        arrayDepth = std::clamp(budgetDepth, minDepth, arrayDepth);
    }

    std::vector<SQLUSMALLINT> rowStatus(arrayDepth);
    SQLULEN rowsFetched = 0;

    // Restore single-row, column-bound fetch state and release staging buffers on EVERY exit — success or
    // exception — so a throwing bind/fetch can never leave the handle in a stale row-array state for a
    // later reuse. Mirrors ExecuteBatchNativeRowWise's restoreParameterBinding guard.
    auto const restoreFetchState = detail::Finally([this] {
        SQLFreeStmt(m_hStmt, SQL_UNBIND);
        // clang-format off
        // NOLINTNEXTLINE(performance-no-int-to-ptr)
        SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROW_ARRAY_SIZE, (SQLPOINTER) 1, 0);
        SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROW_BIND_TYPE, SQL_BIND_BY_COLUMN, 0);
        SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROW_STATUS_PTR, nullptr, 0);
        SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROWS_FETCHED_PTR, nullptr, 0);
        // clang-format on
        DropOutputColumnBindings();
        ReleaseRowWiseFetchIndicators();
    });

    // clang-format off
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROW_BIND_TYPE, (SQLPOINTER) sizeof(Record), 0));
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROW_ARRAY_SIZE, (SQLPOINTER) arrayDepth, 0));
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROW_STATUS_PTR, rowStatus.data(), 0));
    RequireSuccess(SQLSetStmtAttr(m_hStmt, SQL_ATTR_ROWS_FETCHED_PTR, &rowsFetched, 0));
    // clang-format on

    auto const booleanTrueMayBeMinusOne = BooleanTrueMayBeMinusOne();
    for (;;)
    {
        std::size_t const base = out.size();
        detail::ResizeUninitialized(out, base + arrayDepth);
        // A failing block leaves @p out with the rows of the earlier blocks only.
        try
        {
            Record* const row0 = out.data() + base;

            // Rebind each column into this block's records (the value pointer follows out's storage across a
            // reallocation) and refresh the per-column row-strided indicator buffers.
            ReleaseRowWiseFetchIndicators();
            std::array<SQLLEN*, columnCount> indicators {};
            SQLUSMALLINT column = 0;
            std::size_t bindIndex = 0;
            ((indicators[bindIndex++] = BindRowWiseOutputColumn<std::remove_cvref_t<decltype(accessors(*row0))>>(
                  ++column, std::addressof(accessors(*row0)), sizeof(Record), arrayDepth)),
             ...);

            rowsFetched = 0;
            auto const fetchResult = SQLFetchScroll(m_hStmt, SQL_FETCH_NEXT, 0);
            if (fetchResult == SQL_NO_DATA)
            {
                detail::ResizeUninitialized(out, base);
                break;
            }
            // SQL_SUCCESS_WITH_INFO is acceptable: rowsFetched stays valid. The fixed-width eligibility gate
            // keeps the bound columns from truncating, so it should not occur for these columns in practice.
            if (!SQL_SUCCEEDED(fetchResult))
                RequireSuccess(fetchResult);

            auto const fetched = static_cast<std::size_t>(rowsFetched);
            // A row the driver could not convert (SQL Server: a number other than 0 or 1 into a bool, 22003) comes
            // back as SQL_ROW_ERROR within a successful block: raise its diagnostic rather than keep the row. The
            // diagnostics are ordered by row, so a warning of an earlier row (01S07) may come before it.
            if (fetchResult == SQL_SUCCESS_WITH_INFO
                && std::ranges::contains(rowStatus | std::views::take(fetched), SQLUSMALLINT { SQL_ROW_ERROR }))
                throw SqlException(SqlErrorInfo::FirstErrorFromStatementHandle(m_hStmt));
            SqlLogger::GetLogger().OnFetchRow(); // one block-fetch round-trip (vs. one per row on the slow path)
            LIGHTWEIGHT_STATS_ROWS(fetched, true);

            SQLUSMALLINT finalizeColumn = 0;
            ((++finalizeColumn,
              FinalizeRowWiseOutputColumn<std::remove_cvref_t<decltype(accessors(*row0))>>(std::addressof(accessors(*row0)),
                                                                                           sizeof(Record),
                                                                                           fetched,
                                                                                           indicators[finalizeColumn - 1],
                                                                                           finalizeColumn,
                                                                                           booleanTrueMayBeMinusOne)),
             ...);

            detail::ResizeUninitialized(out, base + fetched);
            if (fetched < arrayDepth)
                break;
        }
        catch (...)
        {
            detail::ResizeUninitialized(out, base);
            throw;
        }
    }

    SqlLogger::GetLogger().OnFetchEnd();
}

template <SqlGetColumnNativeType T>
inline bool SqlStatement::GetColumn(SQLUSMALLINT column, T* result) const
{
    if (IsPrefetchActive())
    {
        auto const& cursor = PrefetchCursorRef();
        auto const row = PrefetchRowInBlock();
        RequirePrefetchColumnInRange(cursor, column);
        if (cursor.IsCellNull(row, column))
        {
            // As on the per-row path below: a NULL leaves the target holding its empty value (nullopt,
            // a NULL SqlVariant), whatever it held before.
            if constexpr (std::default_initializable<T>)
                *result = T {};
            return false;
        }
        *result = ConvertCell<T>(cursor, row, column);
        return true;
    }
    SQLLEN indicator {};
    RequireSuccess(SqlDataBinder<T>::GetColumn(m_hStmt, column, result, &indicator, *this));
    if (indicator != SQL_NULL_DATA)
        return true;
    // The binders reset a nullable target on NULL; what a driver leaves in another one differs (SQLite
    // zeroes an int, a string keeps the binder's initial buffer), so it is made the empty value here.
    if constexpr (std::default_initializable<T>)
        *result = T {};
    return false;
}

namespace detail
{

    template <typename T>
    concept SqlNullableType = (std::same_as<T, SqlVariant> || IsSpecializationOf<std::optional, T>);

    /// Detects @c SqlFixedString<N, Char, Mode> specializations (the inline fixed-capacity strings).
    template <typename T>
    struct IsSqlFixedStringSpec: std::false_type
    {
    };
    template <std::size_t N, typename Char, SqlFixedStringMode Mode>
    struct IsSqlFixedStringSpec<SqlFixedString<N, Char, Mode>>: std::true_type
    {
    };
    template <typename T>
    concept SqlFixedStringCell = IsSqlFixedStringSpec<std::remove_cvref_t<T>>::value;

    /// The plain standard string flavours the block-prefetch reader converts to from UTF-8 bytes.
    template <typename T>
    concept PlainStringCell =
        std::same_as<T, std::string> || std::same_as<T, std::u8string> || std::same_as<T, std::u16string>
        || std::same_as<T, std::u32string> || std::same_as<T, std::wstring>;

    /// Detects @c SqlNumeric<Precision, Scale> specializations.
    template <typename T>
    struct IsSqlNumericSpec: std::false_type
    {
    };
    template <std::size_t Precision, std::size_t Scale>
    struct IsSqlNumericSpec<SqlNumeric<Precision, Scale>>: std::true_type
    {
    };
    template <typename T>
    concept SqlNumericCell = IsSqlNumericSpec<std::remove_cvref_t<T>>::value;

    /// Views a UTF-8 @c std::string (opaque byte container) as a @c std::u8string_view for conversion.
    [[nodiscard]] inline std::u8string_view AsU8View(std::string const& utf8) noexcept
    {
        return std::u8string_view { reinterpret_cast<char8_t const*>(utf8.data()), utf8.size() };
    }

    /// @brief Trims the trailing bytes of a fetched fixed-string value to match
    /// @c SqlFixedString::PostProcessOutputColumn (which the single-row @c GetColumn path applies), so a
    /// prefetched value is byte-identical to a per-row read. Every mode strips trailing NULs;
    /// @c FIXED_SIZE_RIGHT_TRIMMED additionally strips trailing ASCII whitespace (e.g. @c CHAR(N) space
    /// padding). Operates on the raw UTF-8 bytes before any wide conversion — ASCII whitespace/NUL are
    /// single bytes that map one-to-one to their wide code units, so the result matches a trim applied
    /// after conversion.
    /// @tparam Mode The fixed string's @c SqlFixedStringMode (its @c PostRetrieveOperation).
    /// @param bytes The fetched UTF-8 bytes, trimmed in place.
    template <SqlFixedStringMode Mode>
    inline void TrimFixedStringBytes(std::string& bytes) noexcept
    {
        auto const isTrailingTrimmable = [](char c) noexcept {
            if (c == '\0')
                return true;
            if constexpr (Mode == SqlFixedStringMode::FIXED_SIZE_RIGHT_TRIMMED)
                return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
            else
                return false;
        };
        while (!bytes.empty() && isTrailingTrimmable(bytes.back()))
            bytes.pop_back();
    }

    /// @brief Decodes the fetched UTF-8 bytes into a @c std::basic_string of the target character type
    /// @p Char, reusing the project's UnicodeConverter. The block-prefetch reader stores text as UTF-8
    /// (RowArrayCursor::GetString); this re-encodes it to the string target's element type.
    /// @tparam Char The target character type (@c char / @c char8_t / @c char16_t / @c char32_t / @c wchar_t).
    /// @param utf8 The fetched UTF-8 bytes.
    /// @return The decoded string in the target encoding.
    template <typename Char>
    [[nodiscard]] inline std::basic_string<Char> DecodeUtf8To(std::string const& utf8)
    {
        if constexpr (std::same_as<Char, char>)
            return utf8;
        else if constexpr (std::same_as<Char, char8_t>)
            return std::u8string { AsU8View(utf8) };
        else if constexpr (std::same_as<Char, char16_t>)
            return ToUtf16(AsU8View(utf8));
        else if constexpr (std::same_as<Char, char32_t>)
            return ToUtf32<std::u32string>(AsU8View(utf8));
        else
            return ToStdWideString(AsU8View(utf8));
    }

    /// @brief Any string-like target the block-prefetch reader reconstructs from UTF-8 bytes: the plain
    /// standard strings plus the Lightweight string wrappers (fixed- and dynamic-capacity). Each exposes a
    /// @c value_type and is constructible from a @c std::basic_string of that type.
    template <typename T>
    concept StringLikeCell = PlainStringCell<T> || SqlStringInterface<T>;

    /// A scalar target type the block-prefetch reader can reconstruct faithfully (mirrors the non-throwing
    /// branches of @c SqlStatement::ConvertCell). Excludes types whose faithful reconstruction needs the
    /// dedicated single-row binder (e.g. @c SqlNumeric, @c SqlTime, binary, user types), and @c char, whose
    /// binder reads the column as text although the type is integral.
    template <typename T>
    concept PrefetchConvertibleScalar =
        std::same_as<T, SqlVariant> || std::same_as<T, SqlDate> || std::same_as<T, SqlDateTime> || std::same_as<T, SqlGuid>
        || std::same_as<T, SqlDateTime::native_type> || std::same_as<T, SqlDynamicNumeric> || StringLikeCell<T>
        || std::is_floating_point_v<T> || (std::is_integral_v<T> && !std::same_as<T, char>) || std::is_enum_v<T>;

    template <typename T>
    struct PrefetchConvertibleOptional: std::false_type
    {
    };
    template <typename U>
    struct PrefetchConvertibleOptional<std::optional<U>>: std::bool_constant<PrefetchConvertibleScalar<U>>
    {
    };

    /// A bound output target the prefetch scatter can serve: a convertible scalar or an optional of one.
    template <typename T>
    concept PrefetchConvertible = PrefetchConvertibleScalar<T> || PrefetchConvertibleOptional<T>::value;

    /// @brief Names a block-buffer representation for a diagnostic.
    [[nodiscard]] constexpr std::string_view BoundTypeName(RowArrayCursor::BoundType boundType) noexcept
    {
        constexpr auto Names = std::array<std::string_view, 7> {
            "BIGINT", "DOUBLE", "CHAR", "WCHAR", "DATE", "TIMESTAMP", "GUID",
        };
        return Names.at(static_cast<std::size_t>(boundType));
    }

    /// @brief Reports a cross-type read the ODBC conversion rules do not define (e.g. a DATE column read
    /// as @c double), with SQLSTATE 07006 ("Restricted data type attribute violation"), the error the
    /// per-row @c SQLGetData path raises for it on a driver that follows those rules.
    template <typename T>
    [[noreturn]] inline void ThrowRestrictedPrefetchConversion(RowArrayCursor const& cursor, SQLUSMALLINT column)
    {
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "07006",
            .message = std::format("Restricted data type attribute violation: column {} ({}) cannot be read as {}",
                                   column,
                                   BoundTypeName(cursor.ColumnBoundType(column)),
                                   Reflection::TypeNameOf<T>),
        });
    }

    /// @brief Reconstructs a temporal or GUID cell from the block buffer, applying the conversions the
    /// ODBC rules define between the bound representation and @p T: a TIMESTAMP read as a date keeps its
    /// date part, a DATE read as a timestamp is midnight of that day, and a GUID stored as text (SQLite)
    /// is parsed back. Any other cross-type read throws (see @ref ThrowRestrictedPrefetchConversion).
    template <typename T>
    [[nodiscard]] inline T ReadTemporalGuidCell(RowArrayCursor const& cursor, std::size_t row, SQLUSMALLINT column)
    {
        using BoundType = RowArrayCursor::BoundType;
        auto const boundType = cursor.ColumnBoundType(column);
        if constexpr (std::same_as<T, SqlDate>)
        {
            if (boundType == BoundType::Date)
                return cursor.GetDate(row, column).value_or(SqlDate {});
            if (boundType == BoundType::Timestamp)
            {
                auto const timestamp = cursor.GetTimestamp(row, column).value_or(SqlDateTime {}).sqlValue;
                auto date = SqlDate {};
                date.sqlValue = SQL_DATE_STRUCT { .year = timestamp.year, .month = timestamp.month, .day = timestamp.day };
                return date;
            }
        }
        else if constexpr (std::same_as<T, SqlDateTime>)
        {
            if (boundType == BoundType::Timestamp)
                return cursor.GetTimestamp(row, column).value_or(SqlDateTime {});
            if (boundType == BoundType::Date)
            {
                auto const date = cursor.GetDate(row, column).value_or(SqlDate {}).sqlValue;
                auto timestamp = SqlDateTime {};
                timestamp.sqlValue.year = date.year;
                timestamp.sqlValue.month = date.month;
                timestamp.sqlValue.day = date.day;
                return timestamp;
            }
        }
        else // SqlGuid
        {
            if (boundType == BoundType::Guid)
                return cursor.GetGuid(row, column).value_or(SqlGuid {});
            if (boundType == BoundType::Char || boundType == BoundType::WChar)
                return SqlGuid::TryParse(cursor.GetString(row, column).value_or(std::string {})).value_or(SqlGuid {});
        }
        ThrowRestrictedPrefetchConversion<T>(cursor, column);
    }

    /// @brief Reconstructs a @c SqlNumeric cell from the block buffer (driver-reported as a fixed-width
    /// numeric, bound @c Int64 or @c Double). Any other bound type throws (see
    /// @ref ThrowRestrictedPrefetchConversion).
    template <typename T>
    [[nodiscard]] inline T ReadNumericCell(RowArrayCursor const& cursor, std::size_t row, SQLUSMALLINT column)
    {
        using BoundType = RowArrayCursor::BoundType;
        switch (cursor.ColumnBoundType(column))
        {
            case BoundType::Double:
                return T { cursor.GetF64(row, column).value_or(0.0) };
            case BoundType::Int64:
                return T { static_cast<double>(cursor.GetI64(row, column).value_or(0)) };
            default:
                ThrowRestrictedPrefetchConversion<T>(cursor, column);
        }
    }

    /// @brief Reconstructs a @c SqlDynamicNumeric cell from the block buffer as the per-row read gives it, for the
    /// cells the block can give it for: an integer, through the binder's own reading of the column's declared
    /// precision and scale (see @c SqlDataBinder<SqlDynamicNumeric>::FromLiteral), so value, precision and
    /// scale equal the per-row read. A NULL cell is the zero value, as the binder leaves it.
    ///
    /// A floating-point cell is not reconstructed: the per-row read takes the driver's own text for it, which
    /// differs by driver (digits, exponent form, a trailing ".0"). ExecuteDirectScalar() knows the type before
    /// the first fetch and keeps such a result set on the per-row path (SqlDynamicNumeric binds no output column,
    /// so it is neither a bound column nor a record member); this, the raw read of an already-fetched block,
    /// throws 07006 and names the two ways out.
    /// @param cursor The block.
    /// @param row The cell's row in the block.
    /// @param column The 1-based column index.
    /// @param declaredDigitsOf Called with @p column for the column's declared precision and scale, only for an
    ///                         integer cell; the statement answers it once per result set and column.
    /// @return The cell's value.
    /// @throws SqlException 07006 for a floating-point or other non-integer cell; 22003 for an integer wider than
    ///         the declared precision admits, as the binder throws.
    template <typename DeclaredDigitsOf>
    [[nodiscard]] SqlDynamicNumeric ReadDynamicNumericCell(RowArrayCursor const& cursor,
                                                           std::size_t row,
                                                           SQLUSMALLINT column,
                                                           DeclaredDigitsOf const& declaredDigitsOf)
    {
        using BoundType = RowArrayCursor::BoundType;
        if (cursor.IsCellNull(row, column))
            return SqlDynamicNumeric {};
        switch (cursor.ColumnBoundType(column))
        {
            case BoundType::Int64:
                break;
            case BoundType::Double:
                throw SqlException(SqlErrorInfo {
                    .nativeErrorCode = 0,
                    .sqlState = "07006",
                    .message = std::format(
                        "Restricted data type attribute violation: column {} (DOUBLE) cannot be read as SqlDynamicNumeric "
                        "from a block-prefetched result set, since the value is the text the driver renders for it. "
                        "Read it as double or std::string, or disable block prefetch with "
                        "SqlConnection::SetDefaultPrefetchDepth(1) to read it as SqlDynamicNumeric.",
                        column),
                });
            default:
                ThrowRestrictedPrefetchConversion<SqlDynamicNumeric>(cursor, column);
        }
        auto text = std::array<char, 24> {};
        auto const* const end =
            std::to_chars(text.data(), text.data() + text.size(), cursor.GetI64(row, column).value_or(0)).ptr;
        auto const literal = std::string_view { text.data(), end };
        if (auto value = SqlDataBinder<SqlDynamicNumeric>::FromLiteral(literal, declaredDigitsOf(column)); value)
            return *value;
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "22003",
            .message = std::format("Column {} holds {}, which SqlDynamicNumeric cannot represent exactly: it carries more "
                                   "than {} significant digits. Read the column as an integer or std::string instead.",
                                   column,
                                   literal,
                                   SqlMaxDynamicNumericPrecision),
        });
    }

    /// @brief Renders a block-buffer cell to UTF-8 text. Character columns are returned verbatim;
    /// numeric, temporal and GUID columns are formatted to their text form. This mirrors the driver's
    /// @c SQL_C_CHAR conversion on the single-row @c GetColumn path so that reading a non-character column
    /// as a string (e.g. a generic "print every column as text" loop) yields the value rather than an
    /// empty string. Integer text is identical to the driver's; floating/temporal text uses the value
    /// type's @c std::formatter, which is backend-independent.
    [[nodiscard]] inline std::string RenderCellAsUtf8(RowArrayCursor const& cursor, std::size_t row, SQLUSMALLINT column)
    {
        switch (cursor.ColumnBoundType(column))
        {
            case RowArrayCursor::BoundType::Char:
            case RowArrayCursor::BoundType::WChar:
                return cursor.GetString(row, column).value_or(std::string {});
            case RowArrayCursor::BoundType::Int64:
                return std::format("{}", cursor.GetI64(row, column).value_or(0));
            case RowArrayCursor::BoundType::Double:
                return std::format("{}", cursor.GetF64(row, column).value_or(0.0));
            case RowArrayCursor::BoundType::Date:
                return std::format("{}", cursor.GetDate(row, column).value_or(SqlDate {}));
            case RowArrayCursor::BoundType::Timestamp:
                return std::format("{}", cursor.GetTimestamp(row, column).value_or(SqlDateTime {}));
            case RowArrayCursor::BoundType::Guid:
                return std::format("{}", cursor.GetGuid(row, column).value_or(SqlGuid {}));
        }
        return std::string {};
    }

    /// @brief Reconstructs a string-like cell (plain @c std::string flavours and the Lightweight string
    /// wrappers) from the block buffer, rendering any bound type to text via @ref RenderCellAsUtf8.
    /// Fixed-capacity strings get the same trailing trim the single-row @c GetColumn path applies via
    /// @c SqlFixedString::PostProcessOutputColumn; the UTF-8 bytes are then re-encoded to the target's
    /// element type.
    template <typename T>
    [[nodiscard]] inline T ReadStringLikeCell(RowArrayCursor const& cursor, std::size_t row, SQLUSMALLINT column)
    {
        auto utf8 = RenderCellAsUtf8(cursor, row, column);
        if constexpr (SqlFixedStringCell<T>)
            TrimFixedStringBytes<T::PostRetrieveOperation>(utf8);
        return T { DecodeUtf8To<typename T::value_type>(utf8) };
    }

    /// @brief An integer block cell as @p T. A value outside an integer @p T's range fails with SQLSTATE 22003, as
    /// the SQL Server driver fails the per-row read (the SQLite and PostgreSQL drivers wrap or clamp it per row
    /// instead). One compare, and only where @p T is narrower than the 64-bit cell: a 64-bit @p T takes the cell's
    /// bits, which is how a driver stores an unsigned 64-bit value (2^63 and above as negative). A @c bool takes 0 and
    /// 1 (and -1 where the driver reports a boolean true so, see @c BoolFromInteger) and fails with 22003 otherwise, as
    /// its per-row read does; enumerations take the value as before. Where the dialect stages @c int8_t and
    /// @c uint32_t (SQLite), those two take the decision of their per-row read, which accepts the form earlier
    /// versions stored as well (see @c SqlStagedIntegerDataBinder::NarrowStaged).
    /// @param value The cell's value.
    /// @param column The 1-based column index, for the error.
    /// @param cb The statement, which answers the two dialect questions.
    /// @return The value as @p T.
    template <typename T>
    [[nodiscard]] inline T IntegerCellAs(std::int64_t value, SQLUSMALLINT column, SqlDataBinderCallback const& cb)
    {
        if constexpr (SqlColumnMayStage<T>())
        {
            if (!cb.ConvertsNarrowIntegerCTypes())
                return SqlDataBinder<T>::NarrowStaged(value, column);
        }
        if constexpr (std::same_as<T, bool>)
            return BoolFromInteger(value, column, cb.BooleanTrueMayBeMinusOne());
        else
        {
            if constexpr (std::is_integral_v<T> && sizeof(T) < sizeof(std::int64_t))
            {
                if (!std::in_range<T>(value))
                    ThrowNumericValueOutOfRange(column, value, std::numeric_limits<T>::min(), std::numeric_limits<T>::max());
            }
            return static_cast<T>(value);
        }
    }

    /// @brief A floating-point block cell as @p T. Read into an integer @p T, a value whose integral part is outside
    /// @p T's range (or NaN), which has no defined conversion, fails with SQLSTATE 22003, as the drivers fail it. A
    /// @c bool takes the integral part of a value in [0, 2), as ODBC converts a number to @c SQL_C_BIT.
    /// @param value The cell's value.
    /// @param column The 1-based column index, for the error.
    /// @return The value as @p T, the fraction truncated for an integer @p T.
    template <typename T>
    [[nodiscard]] inline T FloatingPointCellAs(double value, SQLUSMALLINT column)
    {
        if constexpr (std::same_as<T, bool>)
            return BoolFromFloatingPoint(value, column);
        else
        {
            if constexpr (std::is_integral_v<T>)
            {
                // The conversion truncates toward zero. The lowest value (0 or -2^digits) and highest + 1
                // (2^digits, at most 2^64) are powers of two, so both bounds are exact doubles; the highest + 1 is
                // built from 2^(digits - 1), which a 64-bit unsigned integer holds for every target.
                constexpr auto lowest = static_cast<double>(std::numeric_limits<T>::min());
                constexpr auto beyond =
                    static_cast<double>(std::uint64_t { 1 } << (std::numeric_limits<T>::digits - 1)) * 2.0;
                auto const truncated = std::trunc(value);
                if (!(truncated >= lowest && truncated < beyond))
                    ThrowNumericValueOutOfRange(column, value, std::numeric_limits<T>::min(), std::numeric_limits<T>::max());
            }
            return static_cast<T>(value);
        }
    }

    /// @brief Reconstructs an arithmetic or enum cell from the block buffer, coercing whichever fixed-width
    /// representation the column was bound as (@c Int64 or @c Double) to @p T. Any other bound type throws
    /// (see @ref ThrowRestrictedPrefetchConversion).
    /// @param cb The statement, which answers the dialect questions of @ref IntegerCellAs.
    template <typename T>
    [[nodiscard]] inline T ReadArithmeticCell(RowArrayCursor const& cursor,
                                              std::size_t row,
                                              SQLUSMALLINT column,
                                              SqlDataBinderCallback const& cb)
    {
        using BoundType = RowArrayCursor::BoundType;
        switch (cursor.ColumnBoundType(column))
        {
            case BoundType::Int64:
                return IntegerCellAs<T>(cursor.GetI64(row, column).value_or(0), column, cb);
            case BoundType::Double:
                return FloatingPointCellAs<T>(cursor.GetF64(row, column).value_or(0.0), column);
            default:
                ThrowRestrictedPrefetchConversion<T>(cursor, column);
        }
    }

} // end namespace detail

template <typename T>
constexpr bool SqlRowIterator<T>::ColumnsArePrefetchConvertible() noexcept
{
    auto convertible = true;
    EnumerateRecordMembers<T>([&convertible]<size_t I, typename FieldType>() {
        if constexpr (RecordColumnMember<FieldType>)
        {
            if constexpr (FieldWithStorage<FieldType>)
                convertible = convertible && detail::PrefetchConvertible<typename FieldType::ValueType>;
            else
                convertible = convertible && detail::PrefetchConvertible<FieldType>;
        }
    });
    return convertible;
}

template <typename T>
void SqlRowIterator<T>::RecordColumnPrefetchTargets(SqlStatement& stmt)
{
    SQLUSMALLINT column = 0;
    EnumerateRecordMembers<T>([&stmt, &column]<size_t I, typename FieldType>() {
        if constexpr (RecordColumnMember<FieldType>)
        {
            ++column;
            if constexpr (FieldWithStorage<FieldType>)
                stmt.RecordPrefetchColumnTarget(column, SqlStatement::PrefetchTargetOf<typename FieldType::ValueType>());
            else
                stmt.RecordPrefetchColumnTarget(column, SqlStatement::PrefetchTargetOf<FieldType>());
        }
    });
}

template <typename T>
inline T SqlStatement::ConvertCell(RowArrayCursor const& cursor, std::size_t row, SQLUSMALLINT column) const
{
    // Dispatch the target type to the matching reconstruction helper. The arming allowlist keeps the
    // column's bound representation in step with the natural target type; for a cross-type raw GetColumn
    // read each helper applies the conversion the ODBC rules define, or throws where they define none.
    if constexpr (std::same_as<T, SqlVariant>)
        return MakePrefetchVariantCell(cursor, row, column);
    else if constexpr (IsSpecializationOf<std::optional, T>)
    {
        if (cursor.IsCellNull(row, column))
            return std::nullopt;
        return T { ConvertCell<typename T::value_type>(cursor, row, column) };
    }
    else if constexpr (std::same_as<T, SqlDate> || std::same_as<T, SqlDateTime> || std::same_as<T, SqlGuid>)
        return detail::ReadTemporalGuidCell<T>(cursor, row, column);
    else if constexpr (std::same_as<T, SqlDateTime::native_type>)
        // Its binder reads the timestamp struct and converts it; the block buffer holds that struct.
        return detail::ReadTemporalGuidCell<SqlDateTime>(cursor, row, column).value();
    else if constexpr (detail::SqlNumericCell<T>)
        return detail::ReadNumericCell<T>(cursor, row, column);
    else if constexpr (std::same_as<T, SqlDynamicNumeric>)
        return detail::ReadDynamicNumericCell(
            cursor, row, column, [this](SQLUSMALLINT index) { return DeclaredDynamicNumericDigits(index); });
    else if constexpr (detail::StringLikeCell<T>)
        return detail::ReadStringLikeCell<T>(cursor, row, column);
    else if constexpr (std::is_floating_point_v<T> || (std::is_integral_v<T> && !std::same_as<T, char>) || std::is_enum_v<T>)
        return detail::ReadArithmeticCell<T>(cursor, row, column, *this);
    else
        // A target type the block buffer cannot reconstruct (e.g. a user type with a custom binder). The
        // bound path and ExecuteDirectScalar decline prefetch for such targets (see PrefetchConvertible);
        // a raw GetColumn only learns the type once the block is fetched, too late to fall back.
        throw SqlException(SqlErrorInfo {
            .nativeErrorCode = 0,
            .sqlState = "HY000",
            .message =
                std::format("Column {} cannot be read as {} from a block-prefetched result set: the type's binder needs the "
                            "per-row fetch. Bind it with BindOutputColumns() before the first FetchRow(), or disable "
                            "block prefetch with SqlConnection::SetDefaultPrefetchDepth(1).",
                            column,
                            Reflection::TypeNameOf<T>),
        });
}

template <SqlOutputColumnBinder T>
inline void SqlStatement::RecordPrefetchOutputColumn(SQLUSMALLINT column, T* arg)
{
    auto deferredBind = [this, column, arg] {
        RequireIndicators();
        BindOutputColumnNow<T>(column, arg);
    };
    if constexpr (detail::PrefetchConvertible<T>)
    {
        RecordPrefetchColumn(
            column,
            PrefetchTargetOf<T>(),
            [this, column, arg] { *arg = ConvertCell<T>(PrefetchCursorRef(), PrefetchRowInBlock(), column); },
            std::move(deferredBind));
    }
    else
    {
        // The target type cannot be reconstructed from the block buffer; record only the real bind and
        // flag the set so arming declines prefetch and the deferred binds drive the per-row path.
        RecordPrefetchColumn(column, PrefetchTarget::Any, {}, std::move(deferredBind));
        MarkPrefetchBindingUnsupported();
    }
}

template <typename T>
constexpr SqlStatement::PrefetchTarget SqlStatement::PrefetchTargetOf() noexcept
{
    if constexpr (IsSpecializationOf<std::optional, T>)
        return PrefetchTargetOf<typename T::value_type>();
    else if constexpr (std::same_as<T, SqlVariant>)
        return PrefetchTarget::Any;
    else if constexpr (std::same_as<T, SqlDate> || std::same_as<T, SqlDateTime> || std::same_as<T, SqlDateTime::native_type>)
        return PrefetchTarget::Temporal;
    else if constexpr (std::same_as<T, SqlGuid>)
        return PrefetchTarget::Guid;
    else if constexpr (std::same_as<T, SqlDynamicNumeric>)
        return PrefetchTarget::Exact;
    else if constexpr (detail::StringLikeCell<T>)
        return PrefetchTarget::Text;
    else
        return PrefetchTarget::Numeric;
}

template <SqlGetColumnNativeType T>
inline T SqlStatement::GetColumn(SQLUSMALLINT column) const
{
    if (IsPrefetchActive())
    {
        auto const& cursor = PrefetchCursorRef();
        auto const row = PrefetchRowInBlock();
        RequirePrefetchColumnInRange(cursor, column);
        if constexpr (!detail::SqlNullableType<T>)
            if (cursor.IsCellNull(row, column))
                throw std::runtime_error { "Column value is NULL" };
        return ConvertCell<T>(cursor, row, column);
    }
    auto result = detail::MakeUninitialized<T>();
    SQLLEN indicator {};
    {
        // SQLGetData is where the ODBC driver materializes the column value (driver/network I/O).
        // Isolating it lets a profiler separate I/O-bound retrieval from CPU-bound value conversion
        // done by the caller — the key question for deciding what to parallelize.
        ZoneScopedN("SqlStatement::ColumnGetData");
        RequireSuccess(SqlDataBinder<T>::GetColumn(m_hStmt, column, &result, &indicator, *this));
    }
    if constexpr (!detail::SqlNullableType<T>)
        if (indicator == SQL_NULL_DATA)
            throw std::runtime_error { "Column value is NULL" };
    return result;
}

template <SqlGetColumnNativeType T>
inline std::optional<T> SqlStatement::GetNullableColumn(SQLUSMALLINT column) const
{
    if (IsPrefetchActive())
    {
        auto const& cursor = PrefetchCursorRef();
        auto const row = PrefetchRowInBlock();
        RequirePrefetchColumnInRange(cursor, column);
        if (cursor.IsCellNull(row, column))
            return std::nullopt;
        return ConvertCell<T>(cursor, row, column);
    }
    auto result = detail::MakeUninitialized<T>();
    SQLLEN indicator {}; // TODO: Handle NULL values if we find out that we need them for our use-cases.
    {
        ZoneScopedN("SqlStatement::ColumnGetData");
        RequireSuccess(SqlDataBinder<T>::GetColumn(m_hStmt, column, &result, &indicator, *this));
    }
    if (indicator == SQL_NULL_DATA)
        return std::nullopt;
    return { std::move(result) };
}

template <SqlGetColumnNativeType T>
T SqlStatement::GetColumnOr(SQLUSMALLINT column, T&& defaultValue) const
{
    return GetNullableColumn<T>(column).value_or(std::forward<T>(defaultValue));
}

inline LIGHTWEIGHT_FORCE_INLINE SqlResultCursor SqlStatement::ExecuteDirect(SqlQueryObject auto const& query,
                                                                            std::source_location location)
{
    auto cursor = ExecuteDirect(query.ToSql(), location);
    // After the raw overload, which drops any previously held mapping.
    AdoptProjectedFieldNames(query);
    return cursor;
}

template <typename Callable>
    requires std::invocable<Callable, SqlMigrationQueryBuilder&>
void SqlStatement::MigrateDirect(Callable const& callable, std::source_location location)
{
    ZoneScopedN("SqlStatement::MigrateDirect");
    auto migration = SqlMigrationQueryBuilder { Connection().QueryFormatter() };
    callable(migration);
    auto const queries = migration.GetPlan().ToSql();
    ZoneValue(queries.size());

    // A comment-only `-- LIGHTWEIGHT_SQLITE_GUARD:` script (e.g. ALTER COLUMN or a foreign-key change on
    // SQLite) carries no executable DDL: the schema change is performed by the migration executor's
    // table-rebuild path, which only runs via MigrationManager. Executing such a script directly here
    // would silently do nothing, so fail loudly and point at the supported entry point instead.
    auto const isCommentOnlyGuardScript = [](std::string_view script) {
        constexpr std::string_view marker = "-- LIGHTWEIGHT_SQLITE_GUARD:";
        if (!script.starts_with(marker))
            return false;
        auto const newline = script.find('\n');
        if (newline == std::string_view::npos)
            return true; // sentinel line only, nothing executable follows
        auto const body = script.substr(newline + 1);
        auto const bodyStart = body.find_first_not_of(" \t\r\n");
        return bodyStart == std::string_view::npos || body.substr(bodyStart).starts_with("--");
    };

    for (auto const& query: queries)
    {
        if (isCommentOnlyGuardScript(query))
            throw std::runtime_error(
                std::format("SqlStatement::MigrateDirect cannot apply this SQLite schema change directly because it "
                            "requires a table rebuild (e.g. ALTER COLUMN or a foreign-key change). Apply it through "
                            "MigrationManager::ApplyPendingMigrations, which runs the rebuild executor.\n  Script: {}",
                            query));
        ExecuteDirect(query, location).ConsumePendingResults(location);
    }

    // The plans of any pooled handle were derived from the schema we just changed.
    Connection().ClearPreparedStatementCache();
}

template <typename T>
    requires(!std::same_as<T, SqlVariant>)
inline std::optional<T> SqlStatement::ExecuteDirectScalar(std::string_view const& query, std::source_location location)
{
    auto cursor = ExecuteDirect(query, location);
    // The type is known before the first fetch: keep a type the block buffer cannot rebuild on the per-row path,
    // and a column whose SQL type the per-row path reads differently into it (see PrefetchTarget).
    if constexpr (!detail::PrefetchConvertible<T>)
        MarkPrefetchBindingUnsupported();
    else
        RecordPrefetchColumnTarget(1, PrefetchTargetOf<T>());
    // FetchRow() throws on a failure; false means an empty result set, which has no scalar.
    if (!FetchRow())
        return std::nullopt;
    return GetNullableColumn<T>(1);
}

template <typename T>
    requires(std::same_as<T, SqlVariant>)
inline T SqlStatement::ExecuteDirectScalar(std::string_view const& query, std::source_location location)
{
    auto cursor = ExecuteDirect(query, location);
    KeepVariantReadsPerRow();
    // FetchRow() throws on a failure; false means an empty result set, which has no value to report.
    if (!FetchRow())
        throw SqlException(SqlErrorInfo { .nativeErrorCode = 0,
                                          .sqlState = "02000",
                                          .message = std::format("The scalar query returned no row: {}", query) },
                           location);
    if (auto result = GetNullableColumn<T>(1); result.has_value())
        return *result;
    return SqlVariant { SqlNullValue };
}

template <typename T>
    requires(!std::same_as<T, SqlVariant>)
inline std::optional<T> SqlStatement::ExecuteDirectScalar(SqlQueryObject auto const& query, std::source_location location)
{
    return ExecuteDirectScalar<T>(query.ToSql(), location);
}

template <typename T>
    requires(std::same_as<T, SqlVariant>)
inline T SqlStatement::ExecuteDirectScalar(SqlQueryObject auto const& query, std::source_location location)
{
    return ExecuteDirectScalar<T>(query.ToSql(), location);
}

inline LIGHTWEIGHT_FORCE_INLINE void SqlStatement::CloseCursor() noexcept
{
    // Tear down any block-prefetch first: the RowArrayCursor destructor unbinds the columns and
    // restores SQL_ATTR_ROW_ARRAY_SIZE so the SQLFreeStmt(SQL_CLOSE) below — and the next query on this
    // statement — start from a clean single-row state. Resets the prefetch lifecycle to Unarmed.
    // The column bindings and their callbacks stay: SQLFreeStmt(SQL_CLOSE) does not unbind, and the next
    // execution of the prepared statement fetches into them again.
    // A cursor kept across its connection's Close() or re-connect holds a handle the driver freed: forget
    // it (one session compare per cursor) and touch nothing.
    ForgetHandleOfEndedSession();
    ResetPrefetchState();
    if (m_hStmt == SQL_NULL_HSTMT)
    {
        SqlLogger::GetLogger().OnFetchEnd();
        return;
    }

    // SQL Server batches and DML/DDL row-count tokens produce multiple result
    // sets per SQLExecDirect. SQLFreeStmt(SQL_CLOSE) only discards the current
    // cursor — remaining result sets stay pending on the *connection*, and
    // without MARS every subsequent statement on that connection fails with
    // HY000 "Connection is busy with results for another command". Drain via
    // SQLMoreResults until SQL_NO_DATA (or an error), then close. An error found here is dropped;
    // callers that must see it use ConsumePendingResults() first.
    //
    // SQLMoreResults is standard ODBC; SQLite and PostgreSQL drivers return
    // SQL_NO_DATA on the first call when nothing is pending, so the cost on
    // single-statement queries is one no-op driver call.
    while (true)
    {
        auto const rc = SQLMoreResults(m_hStmt);
        if (rc == SQL_NO_DATA || !SQL_SUCCEEDED(rc))
            break;
    }
    SQLFreeStmt(m_hStmt, SQL_CLOSE);
    SqlLogger::GetLogger().OnFetchEnd();
}

// }}}

} // namespace Lightweight
