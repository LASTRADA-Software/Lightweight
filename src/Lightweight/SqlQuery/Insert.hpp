// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Core.hpp"

#include <cassert>
#include <string>
#include <string_view>
#include <vector>

namespace Lightweight
{

/// @brief Query builder for building INSERT INTO ... queries.
///
/// @see SqlQueryBuilder
/// @ingroup QueryBuilder
class [[nodiscard]] SqlInsertQueryBuilder final
{
  public:
    /// Constructs an INSERT query builder.
    explicit SqlInsertQueryBuilder(SqlQueryFormatter const& formatter,
                                   std::string tableName,
                                   std::vector<SqlVariant>* inputBindings) noexcept;

    /// Adds a single column to the INSERT query.
    template <typename ColumnValue>
    SqlInsertQueryBuilder& Set(std::string_view columnName, ColumnValue const& value);

    /// Adds a single column to the INSERT query with the value being a string literal.
    template <std::size_t N>
    inline SqlInsertQueryBuilder& Set(std::string_view columnName, char const (&value)[N]);

    /// Finalizes building the query as INSERT INTO ... query.
    [[nodiscard]] inline std::string ToSql() const;

  private:
    SqlQueryFormatter const& m_formatter;
    std::string m_tableName;
    std::string m_fields;
    std::string m_values;
    std::vector<SqlVariant>* m_inputBindings;
};

inline LIGHTWEIGHT_FORCE_INLINE SqlInsertQueryBuilder::SqlInsertQueryBuilder(SqlQueryFormatter const& formatter,
                                                                             std::string tableName,
                                                                             std::vector<SqlVariant>* inputBindings) noexcept
    :
    m_formatter { formatter },
    m_tableName { std::move(tableName) },
    m_inputBindings { inputBindings }
{
}

template <typename ColumnValue>
SqlInsertQueryBuilder& SqlInsertQueryBuilder::Set(std::string_view columnName, ColumnValue const& value)
{
    using namespace std::string_view_literals;

    if (!m_fields.empty())
        m_fields += ", "sv;

    SqlQueryFormatter::AppendQuotedIdentifier(m_fields, columnName);

    if (!m_values.empty())
        m_values += ", "sv;

    // A NULL known only at run time (an empty optional, a NULL variant) becomes the SQL literal NULL rather than a
    // bound parameter. A bound NULL has no type of its own, so the driver must be told one; the SqlNullType binder
    // discovers it lazily with SQLDescribeParam while binding. But parameters are bound in order, and by the time a
    // NULL is reached earlier parameters are already bound -- and the MS SQL Server driver rejects SQLDescribeParam
    // once any parameter has been bound, with SQLSTATE 07009 ("Invalid Descriptor Index"). The NULL then falls back
    // to a char-typed parameter, which the server refuses to assign to a binary column. A literal carries no type to
    // resolve, so it needs no describe at all.
    if (detail::IsNullAtRuntime(value))
        m_values += "NULL"sv;
    else
        detail::AppendConditionValue(value, m_values, m_inputBindings, 0, m_formatter);

    return *this;
}

template <std::size_t N>
inline SqlInsertQueryBuilder& SqlInsertQueryBuilder::Set(std::string_view columnName, char const (&value)[N])
{
    return Set(columnName, detail::TextOfArray(value));
}

inline std::string SqlInsertQueryBuilder::ToSql() const
{
    return m_formatter.Insert(m_tableName, m_fields, m_values);
}

} // namespace Lightweight
