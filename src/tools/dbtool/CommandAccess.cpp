// SPDX-License-Identifier: Apache-2.0

#include "CommandAccess.hpp"

#include <algorithm>
#include <array>

namespace Lightweight::Tools
{

namespace
{

    /// Commands that only read the database. `backup` and `generate` write a file, not the database.
    constexpr auto ReadOnlyCommands = std::array<std::string_view, 7> {
        "list-pending", "list-applied", "status", "releases", "diff", "generate", "backup",
    };

    /// Commands whose `--dry-run` previews without writing.
    constexpr auto DryRunReadOnlyCommands = std::array<std::string_view, 6> {
        "migrate", "migrate-to-release", "rewrite-checksums", "hard-reset", "unicode-upgrade-tables", "restore",
    };

    /// Commands that change a database or a file and have no preview.
    constexpr auto CommandsWithoutDryRun = std::array<std::string_view, 9> {
        "apply",       "rollback",      "rollback-to", "rollback-to-release", "mark-applied", "exec",
        "add-profile", "new-migration", "generate",
    };

    /// Connecting commands that never build the migration manager.
    constexpr auto CommandsWithoutPlugins = std::array<std::string_view, 3> { "backup", "restore", "exec" };

} // namespace

bool CommandLoadsPlugins(std::string_view command) noexcept
{
    return !std::ranges::contains(CommandsWithoutPlugins, command);
}

bool CommandRefusesDryRun(std::string_view command) noexcept
{
    return std::ranges::contains(CommandsWithoutDryRun, command);
}

bool CommandWritesToDatabase(std::string_view command, bool dryRun) noexcept
{
    if (std::ranges::contains(ReadOnlyCommands, command))
        return false;
    return !(dryRun && std::ranges::contains(DryRunReadOnlyCommands, command));
}

} // namespace Lightweight::Tools
