// SPDX-License-Identifier: Apache-2.0
//
// The comparison behind `MigrationManager::CompareWithDatabase`. Internal to the library.

#pragma once

#include "Api.hpp"
#include "LiveSchemaIndex.hpp"
#include "SqlMigration.hpp"
#include "SqlQueryFormatter.hpp"
#include "SqlSchema.hpp"

namespace Lightweight::detail
{

/// Compares the tables migrations declare with those a database has, and plans the steps from the ones to the others.
///
/// Of the comparison, fills the differences, the ignored schemas and what cannot be compared; the members about
/// migrations stay empty.
/// @param fold The declared tables.
/// @param liveTables The tables of the database, without Lightweight's own.
/// @param schema The index over @p fold and @p liveTables.
/// @param formatter The formatter of the database.
/// @return The comparison and the steps.
/// @throws std::runtime_error when a declared name leads to tables in several schemas.
[[nodiscard]] LIGHTWEIGHT_API SqlMigration::MigrationManager::DatabaseChanges PlanSchemaChanges(
    SqlMigration::MigrationManager::PlanFoldingResult const& fold,
    SqlSchema::TableList const& liveTables,
    LiveSchemaIndex const& schema,
    SqlQueryFormatter const& formatter);

} // namespace Lightweight::detail
