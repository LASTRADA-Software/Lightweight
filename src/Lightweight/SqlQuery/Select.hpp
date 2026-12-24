// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "../DataMapper/Record.hpp"
#include "../SqlQueryFormatter.hpp"
#include "../Utils.hpp"
#include "Core.hpp"

#include <reflection-cpp/reflection.hpp>

#include <span>
#include <utility>

namespace Lightweight
{

namespace Aggregate
{

    inline SqlFieldExpression Count(std::string_view field = "*") noexcept
    {
        if (field == "*")
            return SqlFieldExpression { .expression = "COUNT(*)" };
        return SqlFieldExpression { .expression = std::format("COUNT({})", SqlQueryFormatter::QuoteIdentifier(field)) };
    }

    /// Counts the rows in which @p field is not NULL.
    /// @param field The column.
    /// @return The expression.
    /// @throws std::invalid_argument @p field is the wildcard of a table: only PostgreSQL has `COUNT("T".*)`. Count
    ///         a column of the table that is never NULL, such as its primary key, instead.
    inline SqlFieldExpression Count(SqlQualifiedTableColumnName const& field)
    {
        if (field.columnName == "*")
            throw std::invalid_argument {
                "The rows of one table cannot be counted by its wildcard; count its primary key."
            };
        return SqlFieldExpression { .expression = std::format("COUNT({}.{})",
                                                              SqlQueryFormatter::QuoteIdentifier(field.tableName),
                                                              SqlQueryFormatter::QuoteIdentifier(field.columnName)) };
    }

    inline SqlFieldExpression Sum(std::string_view field) noexcept
    {
        return SqlFieldExpression { .expression = std::format("SUM({})", SqlQueryFormatter::QuoteIdentifier(field)) };
    }

    inline SqlFieldExpression Sum(SqlQualifiedTableColumnName const& field) noexcept
    {
        return SqlFieldExpression { .expression = std::format("SUM({}.{})",
                                                              SqlQueryFormatter::QuoteIdentifier(field.tableName),
                                                              SqlQueryFormatter::QuoteIdentifier(field.columnName)) };
    }

    inline SqlFieldExpression Avg(std::string_view field) noexcept
    {
        return SqlFieldExpression { .expression = std::format("AVG({})", SqlQueryFormatter::QuoteIdentifier(field)) };
    }

    inline SqlFieldExpression Avg(SqlQualifiedTableColumnName const& field) noexcept
    {
        return SqlFieldExpression { .expression = std::format("AVG({}.{})",
                                                              SqlQueryFormatter::QuoteIdentifier(field.tableName),
                                                              SqlQueryFormatter::QuoteIdentifier(field.columnName)) };
    }

    inline SqlFieldExpression Min(std::string_view field) noexcept
    {
        return SqlFieldExpression { .expression = std::format("MIN({})", SqlQueryFormatter::QuoteIdentifier(field)) };
    }

    inline SqlFieldExpression Min(SqlQualifiedTableColumnName const& field) noexcept
    {
        return SqlFieldExpression { .expression = std::format("MIN({}.{})",
                                                              SqlQueryFormatter::QuoteIdentifier(field.tableName),
                                                              SqlQueryFormatter::QuoteIdentifier(field.columnName)) };
    }

    inline SqlFieldExpression Max(std::string_view field) noexcept
    {
        return SqlFieldExpression { .expression = std::format("MAX({})", SqlQueryFormatter::QuoteIdentifier(field)) };
    }

    inline SqlFieldExpression Max(SqlQualifiedTableColumnName const& field) noexcept
    {
        return SqlFieldExpression { .expression = std::format("MAX({}.{})",
                                                              SqlQueryFormatter::QuoteIdentifier(field.tableName),
                                                              SqlQueryFormatter::QuoteIdentifier(field.columnName)) };
    }

} // namespace Aggregate

/// @brief Query builder for building SELECT ... queries.
///
/// Not constructed directly by user code; obtained by adding a projection
/// (`Field` / `Fields` / `FieldAs` / `Build`) to a @ref SqlSelectQueryStarter — the
/// type returned by `SqlQueryBuilder::Select()`. The starter intentionally hides
/// the finalizers @ref All, @ref First, and @ref Range so that an empty
/// `Select().All()` (which would emit malformed `SELECT  FROM "T"` SQL) fails at
/// compile time; the gate is in the starter, not here.
///
/// @see SqlQueryBuilder
/// @see SqlSelectQueryStarter
class [[nodiscard]] SqlSelectQueryBuilder: public SqlBasicSelectQueryBuilder<SqlSelectQueryBuilder>
{
  public:
    /// The select query type alias.
    using SelectType = detail::SelectType;

    /// Constructs a SELECT query builder.
    ///
    /// @param formatter     Dialect the query is written in.
    /// @param table         Table to select from.
    /// @param tableAlias    Alias for that table, empty for none.
    /// @param inputBindings Receives the WHERE values as bound parameters instead of having them
    ///                      written into the query text; null keeps them inline. Values are
    ///                      appended, never cleared. Execute the result with
    ///                      SqlStatement::ExecuteWithVariants(), not ExecuteDirect(), which would
    ///                      leave the markers unbound. Both the vector and anything a stored
    ///                      std::string_view / std::u16string_view points at must outlive the
    ///                      execution, because the binder hands the driver that pointer directly.
    /// @note An explicit SqlWildcard emits its marker without recording a value here, and a
    ///       WhereIn() set larger than SqlMaxBoundSetSize falls back to inline literals; either
    ///       makes the marker count differ from the vector size. A finalizer (All(), First(),
    ///       Count(), Range()) moves the query out of the builder, so keep building only until the
    ///       first one: a Where() issued afterwards still appends here while its marker is gone.
    explicit SqlSelectQueryBuilder(SqlQueryFormatter const& formatter,
                                   std::string table,
                                   std::string tableAlias,
                                   std::vector<SqlVariant>* inputBindings = nullptr) noexcept:
        SqlBasicSelectQueryBuilder<SqlSelectQueryBuilder> {},
        _formatter { formatter }
    {
        _query.formatter = &formatter;
        _query.searchCondition.tableName = std::move(table);
        _query.searchCondition.tableAlias = std::move(tableAlias);
        _query.searchCondition.BindInto(inputBindings);
        _query.fields.reserve(256);
    }

    /// Adds a sequence of columns to the SELECT clause.
    template <typename... MoreFields>
    SqlSelectQueryBuilder& Fields(std::string_view const& firstField, MoreFields const&... moreFields);

    /// Adds a single column to the SELECT clause.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& Field(std::string_view const& fieldName);

    /// @copydoc Field(std::string_view const&)
    /// Const overload: delegates via const_cast — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API SqlSelectQueryBuilder const& Field(std::string_view const& fieldName) const;

    /// Adds a single column to the SELECT clause.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& Field(SqlQualifiedTableColumnName const& fieldName);

    /// @copydoc Field(SqlQualifiedTableColumnName const&)
    /// Const overload: delegates via const_cast — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API SqlSelectQueryBuilder const& Field(SqlQualifiedTableColumnName const& fieldName) const;

    /// Adds an aggregate function call to the SELECT clause.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& Field(SqlFieldExpression const& fieldExpression);

    /// @copydoc Field(SqlFieldExpression const&)
    /// Const overload: delegates via const_cast — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API SqlSelectQueryBuilder const& Field(SqlFieldExpression const& fieldExpression) const;

    /// Aliases the last added field (a column or an aggregate call) in the SELECT clause.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& As(std::string_view alias);

    /// @copydoc As
    /// Const overload: delegates via const_cast — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API SqlSelectQueryBuilder const& As(std::string_view alias) const;

    /// Adds a sequence of columns to the SELECT clause.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& Fields(std::vector<std::string_view> const& fieldNames);

    /// @copydoc Fields(std::vector<std::string_view> const&)
    /// Const overload: delegates via const_cast — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API SqlSelectQueryBuilder const& Fields(std::vector<std::string_view> const& fieldNames) const;

    /// Adds a sequence of columns from the given table to the SELECT clause.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& Fields(std::vector<std::string_view> const& fieldNames,
                                                  std::string_view tableName);

    /// @copydoc Fields(std::vector<std::string_view> const&, std::string_view)
    /// Const overload: delegates via const_cast — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API SqlSelectQueryBuilder const& Fields(std::vector<std::string_view> const& fieldNames,
                                                                      std::string_view tableName) const;

    /// Adds a sequence of columns from the given table to the SELECT clause.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& Fields(std::initializer_list<std::string_view> const& fieldNames,
                                                  std::string_view tableName);

    /// @copydoc Fields(std::initializer_list<std::string_view> const&, std::string_view)
    /// Const overload: delegates via const_cast — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API SqlSelectQueryBuilder const& Fields(
        std::initializer_list<std::string_view> const& fieldNames, std::string_view tableName) const;

    /// Adds a sequence of qualified table column names to the SELECT clause.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& Fields(std::span<SqlQualifiedTableColumnName const> fieldNames);

    /// @copydoc Fields(std::span<SqlQualifiedTableColumnName const>)
    /// Const overload: delegates via const_cast — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API SqlSelectQueryBuilder const& Fields(
        std::span<SqlQualifiedTableColumnName const> fieldNames) const;

    /// Adds a sequence of qualified table column names to the SELECT clause.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& Fields(std::initializer_list<SqlQualifiedTableColumnName const> fieldNames);

    /// @copydoc Fields(std::initializer_list<SqlQualifiedTableColumnName const>)
    /// Const overload: delegates via const_cast — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API SqlSelectQueryBuilder const& Fields(
        std::initializer_list<SqlQualifiedTableColumnName const> fieldNames) const;

    /// Adds a sequence of columns from the given tables to the SELECT clause.
    template <typename FirstRecord, typename... MoreRecords>
    SqlSelectQueryBuilder& Fields();

    /// Adds a single column with an alias to the SELECT clause.
    [[deprecated("Use Field(...).As(\"alias\") instead.")]]
    LIGHTWEIGHT_API SqlSelectQueryBuilder& FieldAs(std::string_view const& fieldName, std::string_view const& alias);

    /// Adds a single column with an alias to the SELECT clause.
    [[deprecated("Use Field(...).As(\"alias\") instead.")]]
    LIGHTWEIGHT_API SqlSelectQueryBuilder& FieldAs(SqlQualifiedTableColumnName const& fieldName,
                                                   std::string_view const& alias);

    /// Builds the query using a callable.
    template <typename Callable>
    SqlSelectQueryBuilder& Build(Callable const& callable);

    /// Asks for a dirty read of every table the statement reads, where the dialect has a per-table hint
    /// for it (SQL Server: `WITH (READUNCOMMITTED)`); other dialects render the statement unchanged.
    ///
    /// The hint follows the FROM table (and its alias) and each joined table (and its alias), in every
    /// finalizer (All(), First(), Range(), Count()). Only this statement is affected: the connection's
    /// transaction isolation level is left alone, so it also works inside an open transaction.
    ///
    /// @note Call it before any join. A join renders its table reference as it is attached, so a join
    ///       added earlier is read without the hint.
    /// @note A sub-select is a builder of its own and opts in separately.
    /// @return This builder, for chaining.
    LIGHTWEIGHT_API SqlSelectQueryBuilder& ReadUncommitted() noexcept;

    /// Finalizes building the query as SELECT COUNT(*) ... query.
    ///
    /// A preceding @c GroupBy is honored: the query then counts the rows of each group and
    /// yields one row per group, rather than a single total over the whole result set.
    LIGHTWEIGHT_API ComposedQuery Count();

    /// @copydoc Count
    /// Const overload: doesn't mutate @c *this — returns a snapshot ComposedQuery
    /// so the finalizer can be reached through a `const SqlSelectQueryBuilder`.
    [[nodiscard]] LIGHTWEIGHT_API ComposedQuery Count() const;

    /// Finalizes building the query as SELECT field names FROM ... query.
    LIGHTWEIGHT_API ComposedQuery All();

    /// @copydoc All
    /// Const overload: doesn't mutate @c *this — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API ComposedQuery All() const;

    /// Finalizes building the query as SELECT TOP n field names FROM ... query.
    LIGHTWEIGHT_API ComposedQuery First(size_t count = 1);

    /// @copydoc First
    /// Const overload: doesn't mutate @c *this — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API ComposedQuery First(size_t count = 1) const;

    /// Finalizes building the query as SELECT field names FROM ... query with a range.
    LIGHTWEIGHT_API ComposedQuery Range(std::size_t offset, std::size_t limit);

    /// @copydoc Range
    /// Const overload: doesn't mutate @c *this — see @ref Count() const.
    [[nodiscard]] LIGHTWEIGHT_API ComposedQuery Range(std::size_t offset, std::size_t limit) const;

    /// Returns the search condition for the query.
    LIGHTWEIGHT_FORCE_INLINE SqlSearchCondition& SearchCondition() noexcept
    {
        return _query.searchCondition;
    }

    /// Returns the SQL query formatter.
    [[nodiscard]] LIGHTWEIGHT_FORCE_INLINE SqlQueryFormatter const& Formatter() const noexcept
    {
        return _formatter;
    }

  private:
    /// @brief Records @p name as the caller-given name of the projection just appended.
    ///
    /// Pass an empty @p name for a projection the caller did not name (an un-aliased aggregate); the
    /// slot still holds its position so later entries stay aligned with their result columns.
    /// @param name The column name exactly as the caller spelled it, or empty for an unnamed projection.
    LIGHTWEIGHT_API void RecordProjectedFieldName(std::string name) const;

    /// @brief Replaces the name of the most recently recorded projection, backing @c As().
    /// @param alias The alias the caller gave the projection.
    LIGHTWEIGHT_API void RenameLastProjectedFieldName(std::string_view alias) const;

    /// @brief Marks the projection as containing a wildcard, disabling named column access.
    LIGHTWEIGHT_API void RecordProjectionWildcard() const;

    SqlQueryFormatter const& _formatter;
    // mutable: see the note on _query in SqlBasicSelectQueryBuilder — the alias
    // flag is part of the projection accumulator, so it follows _query's policy.
    // Marked mutable so the const-qualified Field/Fields/As overloads above can
    // delegate to their non-const counterparts via const_cast.
    mutable bool _aliasAllowed = false;
};

template <typename... MoreFields>
SqlSelectQueryBuilder& SqlSelectQueryBuilder::Fields(std::string_view const& firstField, MoreFields const&... moreFields)
{
    using namespace std::string_view_literals;

    std::ostringstream fragment;

    if (!_query.fields.empty())
        fragment << ", "sv;

    fragment << SqlQueryFormatter::QuoteIdentifier(firstField);
    RecordProjectedFieldName(std::string(firstField));

    if constexpr (sizeof...(MoreFields) > 0)
        (((fragment << ", "sv << SqlQueryFormatter::QuoteIdentifier(std::string_view(moreFields))),
          RecordProjectedFieldName(std::string(std::string_view(moreFields)))),
         ...);

    _query.fields += fragment.str();
    return *this;
}

/// Builds the query using a callable.
template <typename Callable>
inline LIGHTWEIGHT_FORCE_INLINE SqlSelectQueryBuilder& SqlSelectQueryBuilder::Build(Callable const& callable)
{
    callable(*this);
    return *this;
}

/// Adds fields from one or more record types to the SELECT clause.
template <typename FirstRecord, typename... MoreRecords>
inline LIGHTWEIGHT_FORCE_INLINE SqlSelectQueryBuilder& SqlSelectQueryBuilder::Fields()
{
    // Relations (HasMany, HasManyThrough, HasOneThrough, ...) have no column of their own and
    // must not be projected into the SELECT clause.
    if constexpr (sizeof...(MoreRecords) == 0)
    {
        EnumerateRecordMembers<FirstRecord>([&]<size_t FieldIndex, typename FieldType>() {
            if constexpr (RecordColumnMember<FieldType>)
                Field(FieldNameAt<FieldIndex, FirstRecord>);
        });
    }
    else
    {
        EnumerateRecordMembers<FirstRecord>([&]<size_t FieldIndex, typename FieldType>() {
            if constexpr (RecordColumnMember<FieldType>)
                Field(SqlQualifiedTableColumnName {
                    .tableName = RecordTableName<FirstRecord>,
                    .columnName = FieldNameAt<FieldIndex, FirstRecord>,
                });
        });

        (EnumerateRecordMembers<MoreRecords>([&]<size_t FieldIndex, typename FieldType>() {
             if constexpr (RecordColumnMember<FieldType>)
                 Field(SqlQualifiedTableColumnName {
                     .tableName = RecordTableName<MoreRecords>,
                     .columnName = FieldNameAt<FieldIndex, MoreRecords>,
                 });
         }),
         ...);
    }
    return *this;
}

namespace detail
{
    /// Always-false helper that depends on a template parameter so that a
    /// @c static_assert in a function-template body only fires on instantiation
    /// (and stays portable across compilers that have not implemented P2593).
    template <typename...>
    inline constexpr bool dependent_false = false;
} // namespace detail

/// @brief Compile-time gate for SELECT query construction.
///
/// Returned by `SqlQueryBuilder::Select()`. The starter inherits @em publicly
/// from `SqlSelectQueryBuilder` (so every projection / WHERE / JOIN method
/// resolves directly through inheritance), but defines its own @c All,
/// @c First, and @c Range as deducing-this member templates whose bodies are
/// ill-formed via @c static_assert. Those locals shadow the corresponding base
/// methods at name lookup, so:
///
///   - `Select().All()`, `Select().First()`, `Select().Range(...)` — and the
///     two-step variant `auto q = Select(); q.All();` — fail at compile time
///     with a diagnostic asking the user to add a projection first. Without a
///     projection these would emit malformed `SELECT  FROM "T"` SQL.
///   - `Select().Field(...).All()` compiles: `Field(...)` is inherited and
///     returns `SqlSelectQueryBuilder&`, so the subsequent `All()` resolves
///     against the base type (no shadowing) and reaches the real finalizer.
///   - @c Count is intentionally not overridden — `SELECT COUNT(*) FROM ...`
///     is well-formed without an explicit column list, so the inherited
///     @c Count remains directly callable.
///   - @c Distinct is overridden via deducing this so it returns @c Self&& and
///     the starter identity survives it. That keeps the gate intact for
///     `Select().Distinct().All()` while still allowing
///     `Select().Distinct().Fields(...).All()`.
///
/// Methods that conceptually follow the column list (@c Where, @c OrderBy,
/// @c GroupBy, @c InnerJoin, @c LeftOuterJoin, etc.) are reachable on the
/// starter through public inheritance and return `SqlSelectQueryBuilder&`,
/// which technically lets `Select().WhereNotNull("x").All()` compile (a known
/// gate leak the type primarily defends against the empty-`Select().All()`
/// typo, which is far more common).
///
/// For the imperative loop pattern, capture the first projection as a builder
/// reference and continue from there:
///
/// @code
/// auto starter = qb.Select();
/// auto& query  = starter.Field(columns[0].name);
/// for (size_t i = 1; i < columns.size(); ++i)
///     query.Field(columns[i].name);
/// return query.All();
/// @endcode
class [[nodiscard]] SqlSelectQueryStarter final: public SqlSelectQueryBuilder
{
  public:
    /// Constructs a SELECT query starter.
    ///
    /// Intentionally not @c explicit so the factory in @ref SqlQueryBuilder::Select
    /// can return via braced init.
    ///
    /// @copydetails SqlSelectQueryBuilder::SqlSelectQueryBuilder
    SqlSelectQueryStarter(SqlQueryFormatter const& formatter,
                          std::string table,
                          std::string tableAlias,
                          std::vector<SqlVariant>* inputBindings = nullptr) noexcept:
        SqlSelectQueryBuilder { formatter, std::move(table), std::move(tableAlias), inputBindings }
    {
    }

    /// Empty-projection guard for the @c All finalizer.
    ///
    /// Instantiating this template emits a @c static_assert telling the caller
    /// to add a projection first. Calling `All()` on a `SqlSelectQueryBuilder&`
    /// returned by `Field(...)` / `Fields(...)` bypasses the shadow and reaches
    /// the real `SqlSelectQueryBuilder::All()`.
    template <typename Self>
    auto All(this Self const& self) -> ComposedQuery
    {
        (void) self;
        static_assert(detail::dependent_false<Self>,
                      "SELECT requires a projection. Call .Field(...) or .Fields(...) "
                      "before .All() — an empty projection produces malformed "
                      "`SELECT  FROM \"T\"` SQL.");
        std::unreachable();
    }

    /// Empty-projection guard for the @c First finalizer — see @ref All.
    template <typename Self>
    auto First(this Self const& self, size_t count = 1) -> ComposedQuery
    {
        (void) self;
        (void) count;
        static_assert(detail::dependent_false<Self>,
                      "SELECT requires a projection. Call .Field(...) or .Fields(...) "
                      "before .First().");
        std::unreachable();
    }

    /// Empty-projection guard for the @c Range finalizer — see @ref All.
    template <typename Self>
    auto Range(this Self const& self, std::size_t offset, std::size_t limit) -> ComposedQuery
    {
        (void) self;
        (void) offset;
        (void) limit;
        static_assert(detail::dependent_false<Self>,
                      "SELECT requires a projection. Call .Field(...) or .Fields(...) "
                      "before .Range().");
        std::unreachable();
    }

    /// State-preserving override: returns @c Self&&, so the starter identity
    /// survives the call and the @c All / @c First / @c Range guards above
    /// keep their gate against `Select().Distinct().All()`.
    template <typename Self>
    LIGHTWEIGHT_FORCE_INLINE auto&& Distinct(this Self&& self) noexcept
    {
        self.SqlSelectQueryBuilder::Distinct();
        return std::forward<Self>(self);
    }

    /// State-preserving override of @ref SqlSelectQueryBuilder::ReadUncommitted(); returns @c Self&&
    /// so `Select().ReadUncommitted().All()` stays rejected like `Select().All()`.
    template <typename Self>
    LIGHTWEIGHT_FORCE_INLINE auto&& ReadUncommitted(this Self&& self) noexcept
    {
        self.SqlSelectQueryBuilder::ReadUncommitted();
        return std::forward<Self>(self);
    }
};

} // namespace Lightweight
