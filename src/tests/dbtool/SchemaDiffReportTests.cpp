// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for what `dbtool diff` prints.

#include "../../tools/dbtool/SchemaDiffReport.hpp"

#include <catch2/catch_test_macros.hpp>

#include <sstream>
#include <string>
#include <utility>

using Lightweight::SqlMigration::MigrationManager;
using Lightweight::SqlMigration::MigrationTimestamp;
using Lightweight::Tools::PrintSchemaDiff;

namespace
{

using Difference = MigrationManager::SchemaDifference;

std::string Printed(MigrationManager::SchemaComparison const& comparison)
{
    auto out = std::ostringstream {};
    PrintSchemaDiff(out, comparison);
    return out.str();
}

Difference TableDifference(Difference::Kind kind, std::string schema, std::string table)
{
    return Difference { .kind = kind,
                        .part = Difference::Part::Table,
                        .table = { .catalog = {}, .schema = std::move(schema), .table = std::move(table) } };
}

} // namespace

TEST_CASE("PrintSchemaDiff: groups the differences by table", "[dbtool][diff]")
{
    auto const users = Lightweight::SqlSchema::FullyQualifiedTableName { .catalog = {}, .schema = "dbo", .table = "users" };
    auto comparison = MigrationManager::SchemaComparison {};
    comparison.comparedMigrationCount = 3;
    comparison.differences = {
        { .kind = Difference::Kind::Changed,
          .part = Difference::Part::Column,
          .table = users,
          .column = "name",
          .declared = "VARCHAR(50)",
          .existing = "VARCHAR(80) NOT NULL" },
        { .kind = Difference::Kind::OnlyInMigrations,
          .part = Difference::Part::Index,
          .table = users,
          .declared = "(name)" },
        { .kind = Difference::Kind::OnlyInDatabase,
          .part = Difference::Part::ForeignKey,
          .table = users,
          .existing = "(g) -> groups(id)" },
        TableDifference(Difference::Kind::OnlyInMigrations, "dbo", "logs"),
        TableDifference(Difference::Kind::OnlyInDatabase, "dbo", "extra"),
    };
    CHECK(Printed(comparison)
          == "~ table users\n"
             "  ~ column name:\n"
             "      migrations: VARCHAR(50)\n"
             "      database:   VARCHAR(80) NOT NULL\n"
             "  - index: (name)\n"
             "  + foreign key: (g) -> groups(id)\n"
             "- table logs (only in the migrations)\n"
             "+ table extra (only in the database)\n"
             "\n5 difference(s) between the 3 applied migration(s) and the database.\n");
}

TEST_CASE("PrintSchemaDiff: names the schemas when the differences span several", "[dbtool][diff]")
{
    auto comparison = MigrationManager::SchemaComparison {};
    comparison.differences = { TableDifference(Difference::Kind::OnlyInDatabase, "dbo", "a"),
                               TableDifference(Difference::Kind::OnlyInDatabase, "sales", "b") };
    auto const text = Printed(comparison);
    CHECK(text.contains("+ table dbo.a "));
    CHECK(text.contains("+ table sales.b "));
}

TEST_CASE("PrintSchemaDiff: tells what was not compared", "[dbtool][diff]")
{
    auto comparison = MigrationManager::SchemaComparison {};
    comparison.comparedMigrationCount = 2;
    comparison.pendingMigrations = { MigrationTimestamp { 20260101000003 } };
    comparison.unregisteredMigrations = { MigrationTimestamp { 20260101000000 } };
    comparison.rawSqlMigrations = { MigrationTimestamp { 20260101000001 } };
    comparison.ignoredSchemas = { "audit" };
    comparison.notCompared = { "users: the column \"total\" is computed from others" };
    CHECK(Printed(comparison)
          == "No differences: the database matches the 2 applied migration(s).\n"
             "Pending migrations, not compared (1):\n  20260101000003\n"
             "Applied migrations that are not registered, so their effect is unknown (1):\n  20260101000000\n"
             "Migrations with raw SQL, whose effect is unknown (1):\n  20260101000001\n"
             "Schemas no migration uses, not compared (1):\n  audit\n"
             "Not compared (1):\n  users: the column \"total\" is computed from others\n");
}
