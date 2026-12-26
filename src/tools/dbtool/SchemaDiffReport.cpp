// SPDX-License-Identifier: Apache-2.0

#include "SchemaDiffReport.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <vector>

namespace Lightweight::Tools
{

namespace
{
    using SqlMigration::MigrationManager;
    using Difference = MigrationManager::SchemaDifference;

    /// Indexed by `SchemaDifference::Part`.
    constexpr auto PartNames = std::array<std::string_view, 5> { "table", "column", "primary key", "index", "foreign key" };

    std::string PartLabel(Difference const& difference)
    {
        auto const name = PartNames.at(static_cast<std::size_t>(difference.part));
        return difference.column.empty() ? std::string { name } : std::format("{} {}", name, difference.column);
    }

    void PrintTableDifference(std::ostream& out, std::string_view tableName, Difference const& difference)
    {
        if (difference.kind == Difference::Kind::OnlyInDatabase)
            std::println(out, "+ table {} (only in the database)", tableName);
        else
            std::println(out, "- table {} (only in the migrations)", tableName);
    }

    void PrintPartDifference(std::ostream& out, Difference const& difference)
    {
        auto const label = PartLabel(difference);
        switch (difference.kind)
        {
            case Difference::Kind::OnlyInDatabase:
                std::println(out, "  + {}: {}", label, difference.existing);
                break;
            case Difference::Kind::OnlyInMigrations:
                std::println(out, "  - {}: {}", label, difference.declared);
                break;
            case Difference::Kind::Changed:
                std::println(out, "  ~ {}:", label);
                std::println(out, "      migrations: {}", difference.declared);
                std::println(out, "      database:   {}", difference.existing);
                break;
        }
    }

    void PrintTimestamps(std::ostream& out,
                         std::string_view heading,
                         std::vector<SqlMigration::MigrationTimestamp> const& timestamps)
    {
        if (timestamps.empty())
            return;
        std::println(out, "{} ({}):", heading, timestamps.size());
        for (auto const& timestamp: timestamps)
            std::println(out, "  {}", timestamp.value);
    }

    void PrintLines(std::ostream& out, std::string_view heading, std::vector<std::string> const& lines)
    {
        if (lines.empty())
            return;
        std::println(out, "{} ({}):", heading, lines.size());
        for (auto const& line: lines)
            std::println(out, "  {}", line);
    }
} // namespace

void PrintSchemaDiff(std::ostream& out, MigrationManager::SchemaComparison const& comparison)
{
    auto const& differences = comparison.differences;
    auto const spansSchemas = std::ranges::any_of(differences, [&](Difference const& difference) {
        return difference.table.schema != differences.front().table.schema;
    });

    SqlSchema::FullyQualifiedTableName const* currentTable = nullptr;
    for (auto const& difference: differences)
    {
        auto const& table = difference.table;
        auto const tableName =
            spansSchemas && !table.schema.empty() ? std::format("{}.{}", table.schema, table.table) : table.table;
        if (difference.part == Difference::Part::Table)
        {
            PrintTableDifference(out, tableName, difference);
            continue;
        }
        if (currentTable == nullptr || *currentTable != table)
            std::println(out, "~ table {}", tableName);
        currentTable = &table;
        PrintPartDifference(out, difference);
    }

    if (differences.empty())
        std::println(
            out, "No differences: the database matches the {} applied migration(s).", comparison.comparedMigrationCount);
    else
        std::println(out,
                     "\n{} difference(s) between the {} applied migration(s) and the database.",
                     differences.size(),
                     comparison.comparedMigrationCount);

    PrintTimestamps(out, "Pending migrations, not compared", comparison.pendingMigrations);
    PrintTimestamps(
        out, "Applied migrations that are not registered, so their effect is unknown", comparison.unregisteredMigrations);
    PrintTimestamps(out, "Migrations with raw SQL, whose effect is unknown", comparison.rawSqlMigrations);
    PrintLines(out, "Schemas no migration uses, not compared", comparison.ignoredSchemas);
    PrintLines(out, "Not compared", comparison.notCompared);
}

} // namespace Lightweight::Tools
