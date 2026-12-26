// SPDX-License-Identifier: Apache-2.0
//
// The text that migration checksums are computed from. Internal to the library.

#pragma once

#include "../Api.hpp"
#include "MigrationPlan.hpp"

#include <span>
#include <string>

namespace Lightweight::detail
{

/// Writes the steps of a migration as text that does not depend on the database: no SQL, only what the steps declare.
///
/// Two lists of steps have the same text exactly when they declare the same. The text is hashed and the hash is stored
/// in databases, so it must stay the same for the same steps in every later release. When a step gets a new member,
/// write it only when it does not hold its default, so the text of the existing migrations does not change.
/// @param steps The steps, in the order they run.
/// @return The text.
[[nodiscard]] LIGHTWEIGHT_API std::string DescribeMigrationSteps(std::span<SqlMigrationPlanElement const> steps);

} // namespace Lightweight::detail
