// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Core.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace Lightweight
{

/// @brief Query builder for building UPDATE ... queries.
///
/// @ingroup QueryBuilder
class [[nodiscard]] SqlUpdateQueryBuilder final: public SqlWhereClauseBuilder<SqlUpdateQueryBuilder>
{
  public:
    /// Constructs a new SqlUpdateQueryBuilder object.
    ///
    /// @param formatter The SQL query formatter to use. One of SqlServerQueryFormatter, PostgreSqlFormatter
    /// @param table The name of the table to update.
    /// @param tableAlias The alias of the table to update.
    /// @param inputBindings The input bindings to use for the query.
    SqlUpdateQueryBuilder(SqlQueryFormatter const& formatter,
                          std::string table,
                          std::string tableAlias,
                          std::vector<SqlVariant>* inputBindings) noexcept:
        SqlWhereClauseBuilder<SqlUpdateQueryBuilder> {},
        m_formatter { formatter }
    {
        m_searchCondition.tableName = std::move(table);
        m_searchCondition.tableAlias = std::move(tableAlias);
        m_searchCondition.BindInto(inputBindings);
    }

    /// Returns the search condition for the query.
    SqlSearchCondition& SearchCondition() noexcept
    {
        return m_searchCondition;
    }

    /// Returns the SQL query formatter.
    [[nodiscard]] SqlQueryFormatter const& Formatter() const noexcept
    {
        return m_formatter;
    }

    /// Adds a single column to the SET clause.
    template <typename ColumnValue>
    SqlUpdateQueryBuilder& Set(std::string_view columnName, ColumnValue const& value);

    /// Adds a single column to the SET clause with the value being a string literal.
    template <std::size_t N>
    SqlUpdateQueryBuilder& Set(std::string_view columnName, char const (&value)[N]);

    /// Finalizes building the query as UPDATE ... query.
    /// @return The SQL text.
    /// @throws std::logic_error A join was added, which an UPDATE does not support: use a sub-select in WhereIn().
    [[nodiscard]] std::string ToSql() const;

  private:
    SqlQueryFormatter const& m_formatter;
    std::string m_values;
    SqlSearchCondition m_searchCondition;
};

template <typename ColumnValue>
SqlUpdateQueryBuilder& SqlUpdateQueryBuilder::Set(std::string_view columnName, ColumnValue const& value)
{
    using namespace std::string_view_literals;

    if (!m_values.empty())
        m_values += ", "sv;

    SqlQueryFormatter::AppendQuotedIdentifier(m_values, columnName);
    m_values += " = "sv;

    // A NULL known only at run time becomes the SQL literal NULL rather than a bound parameter -- see
    // SqlInsertQueryBuilder::Set (Insert.hpp) for why a bound NULL cannot be typed reliably on MS SQL Server.
    if constexpr (detail::OneOf<ColumnValue,
                                SqlNullType,
                                std::nullopt_t,
                                SqlWildcardType,
                                SqlQualifiedTableColumnName,
                                detail::RawSqlCondition>)
        detail::AppendLiteralValueInto(value, m_values, m_formatter);
    else if (detail::IsNullAtRuntime(value))
        m_values += "NULL"sv;
    else if (m_searchCondition.inputBindings)
    {
        m_values += '?';
        m_searchCondition.BindSetValue(SqlVariant { value });
    }
    else
        detail::AppendLiteralValueInto(value, m_values, m_formatter);

    return *this;
}

template <std::size_t N>
SqlUpdateQueryBuilder& SqlUpdateQueryBuilder::Set(std::string_view columnName, char const (&value)[N])
{
    return Set(columnName, detail::TextOfArray(value));
}

inline LIGHTWEIGHT_FORCE_INLINE std::string SqlUpdateQueryBuilder::ToSql() const
{
    // No formatter writes a joined UPDATE; without the join the statement would change rows it was to leave alone.
    if (!m_searchCondition.tableJoins.empty())
        throw std::logic_error { "An UPDATE query cannot have a join. Restrict it with a sub-select in WhereIn() instead." };

    return m_formatter.Update(
        m_searchCondition.tableName, m_searchCondition.tableAlias, m_values, m_searchCondition.condition);
}

} // namespace Lightweight
