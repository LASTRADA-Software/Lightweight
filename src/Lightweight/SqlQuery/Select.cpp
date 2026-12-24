// SPDX-License-Identifier: Apache-2.0

#include "Select.hpp"

#include <format>

namespace Lightweight
{

void SqlSelectQueryBuilder::RecordProjectedFieldName(std::string name) const
{
    // A wildcard expands to an unknown number of columns, so nothing projected after it has a
    // predictable position. Recording those names would misalign them with their result columns.
    if (_query.projectionHasWildcard)
        return;

    _query.projectedFieldNames.emplace_back(std::move(name));
}

void SqlSelectQueryBuilder::RenameLastProjectedFieldName(std::string_view alias) const
{
    if (!_query.projectedFieldNames.empty())
        _query.projectedFieldNames.back() = std::string(alias);
}

void SqlSelectQueryBuilder::RecordProjectionWildcard() const
{
    _query.projectionHasWildcard = true;
    _query.projectedFieldNames.clear();
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::Field(std::string_view const& fieldName)
{
    if (!_query.fields.empty())
        _query.fields += ", ";

    if (fieldName == "*")
    {
        _query.fields += fieldName;
        RecordProjectionWildcard();
    }
    else
    {
        SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, fieldName);
        _aliasAllowed = true;
        RecordProjectedFieldName(std::string(fieldName));
    }

    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::Field(SqlQualifiedTableColumnName const& fieldName)
{
    if (!_query.fields.empty())
        _query.fields += ", ";

    SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, fieldName.tableName);
    if (fieldName.columnName == "*")
    {
        _query.fields += ".*";
        RecordProjectionWildcard();
    }
    else
    {
        _query.fields += '.';
        SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, fieldName.columnName);
        _aliasAllowed = true;
        RecordProjectedFieldName(std::format("{}.{}", fieldName.tableName, fieldName.columnName));
    }

    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::Field(SqlFieldExpression const& fieldExpression)
{
    if (!_query.fields.empty())
        _query.fields += ", ";

    _query.fields += fieldExpression.expression;
    _aliasAllowed = true;

    // An aggregate carries no caller-given name until As() supplies one; the empty slot keeps the
    // following entries aligned with their result columns.
    RecordProjectedFieldName({});

    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::As(std::string_view alias)
{
    assert(_aliasAllowed);

    _aliasAllowed = false;
    _query.fields += " AS ";
    SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, alias);
    RenameLastProjectedFieldName(alias);

    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::FieldAs(std::string_view const& fieldName, std::string_view const& alias)
{
    if (!_query.fields.empty())
        _query.fields += ", ";

    SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, fieldName);
    _query.fields += " AS ";
    SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, alias);
    RecordProjectedFieldName(std::string(alias));

    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::FieldAs(SqlQualifiedTableColumnName const& fieldName,
                                                      std::string_view const& alias)
{
    if (!_query.fields.empty())
        _query.fields += ", ";

    SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, fieldName.tableName);
    _query.fields += '.';
    SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, fieldName.columnName);
    _query.fields += " AS ";
    SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, alias);
    RecordProjectedFieldName(std::string(alias));

    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::Fields(std::vector<std::string_view> const& fieldNames)
{
    for (auto const& fieldName: fieldNames)
    {
        if (!_query.fields.empty())
            _query.fields += ", ";

        SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, fieldName);
        RecordProjectedFieldName(std::string(fieldName));
    }
    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::Fields(std::vector<std::string_view> const& fieldNames,
                                                     std::string_view tableName)
{
    for (auto const& fieldName: fieldNames)
    {
        if (!_query.fields.empty())
            _query.fields += ", ";

        SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, tableName);
        _query.fields += '.';
        SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, fieldName);
        RecordProjectedFieldName(std::format("{}.{}", tableName, fieldName));
    }
    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::Fields(std::initializer_list<std::string_view> const& fieldNames,
                                                     std::string_view tableName)
{
    for (auto const& fieldName: fieldNames)
    {
        if (!_query.fields.empty())
            _query.fields += ", ";

        SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, tableName);
        _query.fields += '.';
        SqlQueryFormatter::AppendQuotedIdentifier(_query.fields, fieldName);
        RecordProjectedFieldName(std::format("{}.{}", tableName, fieldName));
    }
    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::Fields(std::initializer_list<SqlQualifiedTableColumnName const> fieldNames)
{
    for (auto const& fieldName: fieldNames)
        Field(fieldName);
    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::Fields(std::span<SqlQualifiedTableColumnName const> fieldNames)
{
    for (auto const& fieldName: fieldNames)
        Field(fieldName);
    return *this;
}

SqlSelectQueryBuilder& SqlSelectQueryBuilder::ReadUncommitted() noexcept
{
    _query.searchCondition.tableHint = _formatter.ReadUncommittedTableHint();
    return *this;
}

SqlSelectQueryBuilder::ComposedQuery SqlSelectQueryBuilder::Count()
{
    // The Count finalizer discards the projection in favour of COUNT(*), so any recorded names
    // would no longer describe the result columns. The wildcard flag goes with them: the discarded
    // projection is no longer the reason named access is unavailable, and leaving it set would make
    // the diagnostic blame a wildcard that no longer appears in the query.
    _query.projectedFieldNames.clear();
    _query.projectionHasWildcard = false;
    _query.selectType = SelectType::Count;
    return std::move(_query);
}

SqlSelectQueryBuilder::ComposedQuery SqlSelectQueryBuilder::All()
{
    _query.selectType = SelectType::All;
    return std::move(_query);
}

SqlSelectQueryBuilder::ComposedQuery SqlSelectQueryBuilder::First(size_t count)
{
    _query.selectType = SelectType::First;
    _query.limit = count;
    return std::move(_query);
}

SqlSelectQueryBuilder::ComposedQuery SqlSelectQueryBuilder::Range(std::size_t offset, std::size_t limit)
{
    _query.selectType = SelectType::Range;
    _query.offset = offset;
    _query.limit = limit;
    return std::move(_query);
}

// ---- const overloads ---------------------------------------------------------
// Delegate to the non-const overloads via const_cast. Well-defined here because
// the only state these overloads touch (_query in the base, _aliasAllowed
// here) is marked `mutable` — mutable members are exempt from the const
// constraint, so writes through a const-cast handle have defined behavior even
// for a truly-const object. This lets callers chain through a `const`-bound
// builder reference (e.g. `auto const second = first.Field("x");`).

SqlSelectQueryBuilder const& SqlSelectQueryBuilder::Field(std::string_view const& fieldName) const
{
    return const_cast<SqlSelectQueryBuilder*>(this)->Field(fieldName);
}

SqlSelectQueryBuilder const& SqlSelectQueryBuilder::Field(SqlQualifiedTableColumnName const& fieldName) const
{
    return const_cast<SqlSelectQueryBuilder*>(this)->Field(fieldName);
}

SqlSelectQueryBuilder const& SqlSelectQueryBuilder::Field(SqlFieldExpression const& fieldExpression) const
{
    return const_cast<SqlSelectQueryBuilder*>(this)->Field(fieldExpression);
}

SqlSelectQueryBuilder const& SqlSelectQueryBuilder::As(std::string_view alias) const
{
    return const_cast<SqlSelectQueryBuilder*>(this)->As(alias);
}

SqlSelectQueryBuilder const& SqlSelectQueryBuilder::Fields(std::vector<std::string_view> const& fieldNames) const
{
    return const_cast<SqlSelectQueryBuilder*>(this)->Fields(fieldNames);
}

SqlSelectQueryBuilder const& SqlSelectQueryBuilder::Fields(std::vector<std::string_view> const& fieldNames,
                                                           std::string_view tableName) const
{
    return const_cast<SqlSelectQueryBuilder*>(this)->Fields(fieldNames, tableName);
}

SqlSelectQueryBuilder const& SqlSelectQueryBuilder::Fields(std::initializer_list<std::string_view> const& fieldNames,
                                                           std::string_view tableName) const
{
    return const_cast<SqlSelectQueryBuilder*>(this)->Fields(fieldNames, tableName);
}

SqlSelectQueryBuilder const& SqlSelectQueryBuilder::Fields(std::span<SqlQualifiedTableColumnName const> fieldNames) const
{
    return const_cast<SqlSelectQueryBuilder*>(this)->Fields(fieldNames);
}

SqlSelectQueryBuilder const& SqlSelectQueryBuilder::Fields(
    std::initializer_list<SqlQualifiedTableColumnName const> fieldNames) const
{
    return const_cast<SqlSelectQueryBuilder*>(this)->Fields(fieldNames);
}

// The const finalizers compose from a copy, so that the builder they are called on stays as it is.

SqlSelectQueryBuilder::ComposedQuery SqlSelectQueryBuilder::Count() const
{
    return SqlSelectQueryBuilder { *this }.Count();
}

SqlSelectQueryBuilder::ComposedQuery SqlSelectQueryBuilder::All() const
{
    return SqlSelectQueryBuilder { *this }.All();
}

SqlSelectQueryBuilder::ComposedQuery SqlSelectQueryBuilder::First(size_t count) const
{
    return SqlSelectQueryBuilder { *this }.First(count);
}

SqlSelectQueryBuilder::ComposedQuery SqlSelectQueryBuilder::Range(std::size_t offset, std::size_t limit) const
{
    return SqlSelectQueryBuilder { *this }.Range(offset, limit);
}

} // namespace Lightweight
