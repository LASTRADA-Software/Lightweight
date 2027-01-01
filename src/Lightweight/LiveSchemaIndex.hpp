// SPDX-License-Identifier: Apache-2.0
//
// Where the names migrations declare meet the tables a database has. Internal to the library.

#pragma once

#include "AsciiCase.hpp"
#include "SqlColumnTypeDefinitions.hpp"
#include "SqlMigration.hpp"
#include "SqlSchema.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Lightweight::detail
{

/// @brief The live tables and the declared (folded) tables, looked up by name: the one place
/// where declared names meet live ones. Where the dialect's identifiers are case-insensitive,
/// names match ignoring ASCII letter case, and an exact spelling wins among such matches.
///
/// The live tables may span several schemas. A declared table resolves to one live table: in
/// the schema its migration names; else, among the schemas holding the name, in the first one
/// the connection resolves unqualified names through; else in the only schema holding it.
class LiveSchemaIndex
{
  public:
    /// @brief Where a declared name leads: one live table, or the holders when no rule picks one.
    struct Resolution
    {
        /// The live table, or `nullptr` when there is none or when the name is ambiguous.
        SqlSchema::Table const* table = nullptr;
        /// The tables of the same name in several schemas, none of them a resolution schema.
        std::vector<SqlSchema::Table const*> ambiguous;
    };

    /// @param liveTables The tables of every schema of the database.
    /// @param fold The declared tables.
    /// @param caseInsensitiveIdentifiers Whether names that differ only in case are one.
    /// @param resolutionSchemas The schemas an unqualified name resolves through, in order.
    LiveSchemaIndex(std::vector<SqlSchema::Table> const& liveTables,
                    SqlMigration::MigrationManager::PlanFoldingResult const& fold,
                    bool caseInsensitiveIdentifiers,
                    std::vector<std::string> resolutionSchemas):
        _fold { fold },
        _caseInsensitive { caseInsensitiveIdentifiers }
    {
        for (auto& schema: resolutionSchemas)
            if (std::ranges::none_of(_resolutionSchemas, [&](auto const& seen) { return Key(seen) == Key(schema); }))
                _resolutionSchemas.push_back(std::move(schema));
        for (auto const& table: liveTables)
        {
            _liveTablesByName[Key(table.name)].push_back(&table);
            _liveTablesBySchema.emplace(std::pair { table.schema, table.name }, &table);
            _liveTablesBySchemaKey.emplace(std::pair { Key(table.schema), Key(table.name) }, &table);
        }
        for (auto const& declared: fold.creationOrder)
        {
            _declaredTables.emplace(declared.table, &declared);
            _declaredTablesByKey.emplace(Key(declared.table), &declared);
        }
    }

    /// @brief The schemas an unqualified name resolves through, in order.
    [[nodiscard]] std::vector<std::string> const& ResolutionSchemas() const noexcept
    {
        return _resolutionSchemas;
    }

    /// @brief Resolves @p schema.@p name; an empty @p schema resolves the bare name.
    [[nodiscard]] Resolution Resolve(std::string const& schema, std::string_view name) const
    {
        if (!schema.empty())
        {
            if (auto const it = _liveTablesBySchema.find(std::pair { schema, std::string { name } });
                it != _liveTablesBySchema.end())
                return { .table = it->second, .ambiguous = {} };
            auto const it = _liveTablesBySchemaKey.find(std::pair { Key(schema), Key(name) });
            return { .table = it == _liveTablesBySchemaKey.end() ? nullptr : it->second, .ambiguous = {} };
        }
        auto const it = _liveTablesByName.find(Key(name));
        if (it == _liveTablesByName.end())
            return {};
        auto const& candidates = it->second;
        for (auto const& resolutionSchema: _resolutionSchemas)
            if (auto const* table = BestIn(candidates, Key(resolutionSchema), name))
                return { .table = table, .ambiguous = {} };
        if (std::ranges::all_of(candidates,
                                [&](auto const* table) { return Key(table->schema) == Key(candidates.front()->schema); }))
            return { .table = BestIn(candidates, Key(candidates.front()->schema), name), .ambiguous = {} };
        return { .table = nullptr, .ambiguous = candidates };
    }

    /// @brief The live table @p schema.@p name resolves to, or `nullptr` (also when ambiguous).
    [[nodiscard]] SqlSchema::Table const* LiveTable(std::string const& schema, std::string const& name) const
    {
        return Resolve(schema, name).table;
    }

    /// @brief Like LiveTable(), but an empty @p schema leads to the resolution schemas only: a table of that name in
    /// any other schema is somebody else's.
    [[nodiscard]] SqlSchema::Table const* OwnLiveTable(std::string const& schema, std::string const& name) const
    {
        if (!schema.empty())
            return LiveTable(schema, name);
        for (auto const& resolutionSchema: _resolutionSchemas)
            if (auto const* const table = LiveTable(resolutionSchema, name))
                return table;
        return nullptr;
    }

    /// @brief Explains why the declared @p name cannot be resolved among @p holders.
    [[nodiscard]] std::string AmbiguityMessage(std::string_view name,
                                               std::vector<SqlSchema::Table const*> const& holders) const
    {
        auto schemas = std::string {};
        for (auto const* table: holders)
            schemas += std::format("{}{}", schemas.empty() ? "" : ", ", table->schema);
        auto path = std::string {};
        for (auto const& schema: _resolutionSchemas)
            path += std::format("{}{}", path.empty() ? "" : ", ", schema);
        return std::format("cannot tell which table '{}' the migrations declare: the schemas {} each hold one, and "
                           "unqualified names resolve through {} only; connect as a user whose default schema (on "
                           "PostgreSQL: whose search path, e.g. --schema) holds the intended table, or declare its "
                           "schema with WithSchema",
                           name,
                           schemas,
                           path.empty() ? std::string { "no schema" } : path);
    }

    /// @brief The column named @p name of the live @p table, or `nullptr`.
    [[nodiscard]] SqlSchema::Column const* LiveColumn(SqlSchema::Table const& table, std::string_view name) const
    {
        return FindColumn(table.columns, name);
    }

    /// @brief The declared type of the live @p table's @p column, or `nullopt` when no migration
    /// declares it. A declaration counts only for the live table its name resolves to.
    [[nodiscard]] std::optional<SqlColumnTypeDefinition> DeclaredType(SqlSchema::Table const& table,
                                                                      std::string_view column) const
    {
        auto const* declared = DeclaredTable(table.name);
        if (!declared)
            return std::nullopt;
        auto const resolution = Resolve(declared->schema, declared->table);
        if (resolution.table != &table && !std::ranges::contains(resolution.ambiguous, &table))
            return std::nullopt;
        auto const* declaredColumn = FindColumn(_fold.tables.at(*declared).columns, column);
        return declaredColumn ? std::optional { declaredColumn->type } : std::nullopt;
    }

    /// The name under which @p name is matched: itself, or ASCII-folded where case does not count.
    [[nodiscard]] std::string Key(std::string_view name) const
    {
        auto key = std::string { name };
        if (_caseInsensitive)
            return ToAsciiUpper(key);
        return key;
    }

  private:
    /// The candidate in the schema keyed @p schemaKey, preferring the exact spelling @p name.
    [[nodiscard]] SqlSchema::Table const* BestIn(std::vector<SqlSchema::Table const*> const& candidates,
                                                 std::string const& schemaKey,
                                                 std::string_view name) const
    {
        SqlSchema::Table const* found = nullptr;
        for (auto const* table: candidates)
        {
            if (Key(table->schema) != schemaKey)
                continue;
            if (table->name == name)
                return table;
            if (!found)
                found = table;
        }
        return found;
    }

    /// @brief The declared table named @p name, or `nullptr` when no migration declares it.
    [[nodiscard]] SqlSchema::FullyQualifiedTableName const* DeclaredTable(std::string_view name) const
    {
        if (auto const it = _declaredTables.find(name); it != _declaredTables.end())
            return it->second;
        if (!_caseInsensitive)
            return nullptr;
        auto const it = _declaredTablesByKey.find(Key(name));
        return it == _declaredTablesByKey.end() ? nullptr : it->second;
    }

    template <typename Column>
    [[nodiscard]] Column const* FindColumn(std::vector<Column> const& columns, std::string_view name) const
    {
        if (auto const it = std::ranges::find(columns, name, &Column::name); it != columns.end())
            return &*it;
        if (!_caseInsensitive)
            return nullptr;
        auto const key = Key(name);
        auto const it = std::ranges::find_if(columns, [&](Column const& column) { return Key(column.name) == key; });
        return it == columns.end() ? nullptr : &*it;
    }

    SqlMigration::MigrationManager::PlanFoldingResult const& _fold;
    bool _caseInsensitive;
    std::vector<std::string> _resolutionSchemas;
    std::map<std::string, std::vector<SqlSchema::Table const*>> _liveTablesByName;
    std::map<std::pair<std::string, std::string>, SqlSchema::Table const*> _liveTablesBySchema;
    std::map<std::pair<std::string, std::string>, SqlSchema::Table const*> _liveTablesBySchemaKey;
    std::map<std::string, SqlSchema::FullyQualifiedTableName const*, std::less<>> _declaredTables;
    std::map<std::string, SqlSchema::FullyQualifiedTableName const*> _declaredTablesByKey;
};

} // namespace Lightweight::detail
