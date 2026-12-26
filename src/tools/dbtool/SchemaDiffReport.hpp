// SPDX-License-Identifier: Apache-2.0
//
// What `dbtool diff` prints.

#pragma once

#include <Lightweight/SqlMigration.hpp>

#include <ostream>

namespace Lightweight::Tools
{

/// Writes the result of `diff` to @p out: the differences by table, a summary line, and what the comparison leaves out.
///
/// `+` marks what only the database has, `-` what only the migrations declare, and `~` what both define differently.
/// Tables are written as `<table>`, or as `<schema>.<table>` when the differences span several schemas.
///
/// @param out        The stream to write to.
/// @param comparison The result of `MigrationManager::CompareWithDatabase`.
void PrintSchemaDiff(std::ostream& out, SqlMigration::MigrationManager::SchemaComparison const& comparison);

} // namespace Lightweight::Tools
