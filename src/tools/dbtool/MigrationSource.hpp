// SPDX-License-Identifier: Apache-2.0
//
// Writes migration steps as the C++ code that declares them, for `dbtool generate`.

#pragma once

#include <Lightweight/SqlMigration.hpp>

#include <string>
#include <string_view>

namespace Lightweight::Tools
{

/// Escapes a text for use inside a C++ string literal.
/// @param text The text, in UTF-8.
/// @return The text with quotes, backslashes and control characters escaped.
[[nodiscard]] std::string EscapeForStringLiteral(std::string_view text);

/// Writes the body of the migration that makes the given changes, indented by four spaces.
///
/// What is to be written or checked by hand comes first, as comments. The code expects `SqlColumnTypeDefinitions` to be
/// in scope, and the parameter `plan` of `LIGHTWEIGHT_SQL_MIGRATION`.
/// @param changes The changes.
/// @return The lines between the braces of the migration.
/// @throws std::invalid_argument for a step that MigrationManager::PlanDatabaseChanges does not produce.
[[nodiscard]] std::string RenderMigrationBody(SqlMigration::MigrationManager::DatabaseChanges const& changes);

} // namespace Lightweight::Tools
