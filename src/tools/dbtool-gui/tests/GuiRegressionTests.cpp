// SPDX-License-Identifier: Apache-2.0

// Regression tests for the dbtool-gui findings of the bug review (#732). The number in a test's comment is the
// finding's.

#include "../AppController.hpp"
#include "../BackupRunner.hpp"
#include "../ManagedBackupController.hpp"
#include "../ManagedBackupCore.hpp"
#include "../MigrationRunner.hpp"
#include "../Models/BackupStatusListModel.hpp"
#include "../Models/SqlResultModel.hpp"
#include "../SqlQueryRunner.hpp"
#include "ControllerTestSupport.hpp"
#include "MigrationRunnerTestSupport.hpp"
#include "SqliteDriver.hpp"

#include <Lightweight/SqlBackup.hpp>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>

#include <QtCore/QCoreApplication>
#include <QtCore/QTemporaryDir>
#include <QtTest/QSignalSpy>

using namespace DbtoolGui;
using DbtoolGui::Tests::ConnectAndWait;
using DbtoolGui::Tests::NoOpMigration;
using DbtoolGui::Tests::ScopedSettingRestore;
using DbtoolGui::Tests::ScratchDatabase;
using DbtoolGui::Tests::SqliteDriver;
using DbtoolGui::Tests::WaitFor;
using DbtoolGui::Tests::WaitForIdle;
using Lightweight::SqlMigration::MigrationManager;

namespace
{

[[nodiscard]] QString ConnectionStringTo(std::filesystem::path const& database)
{
    return QString::fromStdString("Driver={" + std::string { SqliteDriver } + "};Database=" + database.generic_string());
}

} // namespace

// Finding 43
TEST_CASE("A target that is no timestamp is refused, not taken for no limit", "[dbtool-gui][regression]")
{
    auto const database = ScratchDatabase {};
    auto const migration = NoOpMigration { 20990101000001 };
    auto manager = MigrationManager {};
    manager.AddMigration(&migration);
    auto runner = MigrationRunner {};
    runner.SetManager(&manager);
    auto done = QSignalSpy { &runner, &MigrationRunner::finished };

    runner.applyUpTo(QStringLiteral("v1.2.3"));
    REQUIRE(WaitFor(done));
    CHECK_FALSE(done.first().at(0).toBool());
    CHECK(runner.phase() == MigrationRunner::Phase::Idle);
}

// Finding 64
TEST_CASE("A dry run is told apart from a run that applies", "[dbtool-gui][regression]")
{
    auto const database = ScratchDatabase {};
    auto manager = MigrationManager {};
    auto runner = MigrationRunner {};
    runner.SetManager(&manager);

    auto dryDone = QSignalSpy { &runner, &MigrationRunner::finished };
    runner.dryRunUpTo(QString {});
    CHECK(runner.runKind() == MigrationRunner::RunKind::DryRun);
    REQUIRE(WaitFor(dryDone));

    auto applyDone = QSignalSpy { &runner, &MigrationRunner::finished };
    runner.applyUpTo(QString {});
    CHECK(runner.runKind() == MigrationRunner::RunKind::Apply);
    REQUIRE(WaitFor(applyDone));
}

// Findings 44, 79
TEST_CASE("Editing the input during a reconnect shows no other database", "[dbtool-gui][AppController][regression]")
{
    auto const restoreMode = ScopedSettingRestore { QStringLiteral("connection/mode") };
    auto const restoreString = ScopedSettingRestore { QStringLiteral("connection/overrideString") };
    auto const directory = QTemporaryDir {};
    auto const root = std::filesystem::path { directory.path().toStdString() };

    auto controller = AppController {};
    REQUIRE(WaitForIdle(controller));
    controller.setConnectionMode(QStringLiteral("custom"));
    controller.setConnectionStringOverride(ConnectionStringTo(root / "a.db"));
    REQUIRE(ConnectAndWait(controller));

    // What is typed after the connect is not what "Save as profile" offers.
    controller.setConnectionStringOverride(ConnectionStringTo(root / "b.db"));
    if (controller.connected())
        CHECK(controller.connectionDraft().value(QStringLiteral("connectionString")).toString().contains("a.db"));

    REQUIRE(controller.connectToProfile());
    controller.setConnectionStringOverride(ConnectionStringTo(root / "c.db"));
    REQUIRE(WaitForIdle(controller));
    REQUIRE(controller.runner()->Worker().WaitForDone(std::chrono::seconds { 30 }));
    QCoreApplication::processEvents();
    CHECK_FALSE(controller.connected());
}

// Finding 65
TEST_CASE("A custom backup and restore use the schema of the connection", "[dbtool-gui][backup-runner][regression]")
{
    auto runner = BackupRunner {};
    runner.setRecorder(
        { .captureStart = {},
          .verifyArchive =
              [](std::filesystem::path const&) { return std::optional<Lightweight::Tools::BackupRecordError> {}; },
          .record = {} });
    auto backedUp = std::string {};
    auto restored = std::string {};
    runner.setBackupOperation(
        [&](std::filesystem::path const&, std::string const&, std::string const& schema, auto&) { backedUp = schema; });
    runner.setRestoreOperation([&](std::filesystem::path const&, std::string const&, std::string const& schema, auto&) {
        restored = schema;
        return Lightweight::SqlBackup::RestoreReport {};
    });
    runner.setSchema("sales");

    auto done = QSignalSpy { &runner, &BackupRunner::finished };
    runner.runBackup(QStringLiteral("a.zip"));
    REQUIRE(WaitFor(done));
    done.clear();
    runner.runRestore(QStringLiteral("a.zip"));
    REQUIRE(WaitFor(done));
    CHECK(backedUp == "sales");
    CHECK(restored == "sales");
}

// Finding 67
TEST_CASE("Archive names that differ in case only collide", "[dbtool-gui][managed-backup][regression]")
{
    auto const plan = ManagedBackup::PlanArchiveNames({ "Prod", "prod" });
    REQUIRE(plan.size() == 2);
    CHECK_FALSE(plan[0].collision);
    CHECK(plan[1].collision);
}

// Finding 79
TEST_CASE("Reloading the same profiles keeps their run states", "[dbtool-gui][managed-backup][regression]")
{
    auto controller = ManagedBackupController {};
    auto const named = [](std::string name) {
        auto profile = Lightweight::Config::Profile {};
        profile.name = std::move(name);
        return profile;
    };
    controller.setProfiles({ named("a"), named("b") });
    auto* const model = controller.status();
    model->setRunState("a", "success");
    controller.setProfiles({ named("a"), named("b") });
    CHECK(model->data(model->index(0, 0), BackupStatusListModel::RunStateRole).toString() == "success");
    controller.setProfiles({ named("a") });
    CHECK(model->data(model->index(0, 0), BackupStatusListModel::RunStateRole).toString() != "success");
}

// ------------------------------------------------------------------------------------------------ issue #741

// Finding 31 of #741
TEST_CASE("The name of a result column may be longer than any buffer", "[dbtool-gui][regression]")
{
    auto const database = ScratchDatabase {};
    auto runner = SqlQueryRunner {};
    auto done = QSignalSpy { &runner, &SqlQueryRunner::finished };
    auto const name = QString(1000, QLatin1Char('n'));
    runner.execute(QStringLiteral("SELECT 1 AS \"%1\", 2 AS \"short\"").arg(name));
    REQUIRE(WaitFor(done));
    // The SQLite ODBC driver cuts a name to the first buffer it is given, without saying so.
    auto const header = runner.model()->columnHeader(0);
    CHECK(header.size() >= 255);
    CHECK(name.startsWith(header));
    CHECK(runner.model()->columnHeader(1) == QStringLiteral("short"));
}

// Finding 32 of #741
TEST_CASE("A query can be cancelled right after its start", "[dbtool-gui][regression]")
{
    auto const database = ScratchDatabase {};
    auto runner = SqlQueryRunner {};
    auto done = QSignalSpy { &runner, &SqlQueryRunner::finished };
    auto failed = QSignalSpy { &runner, &SqlQueryRunner::errorOccurred };
    // Counts for minutes unless it is stopped.
    runner.execute(QStringLiteral("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 3000000000) "
                                  "SELECT COUNT(*) FROM c"));
    runner.cancel();
    // SQLCancel() is asked again, because the first one may come before the driver runs the statement.
    for (auto attempt = 0; attempt < 100 && !runner.WaitForDone(std::chrono::milliseconds { 100 }); ++attempt)
        runner.cancel();
    REQUIRE(runner.WaitForDone(std::chrono::milliseconds { 0 }));
    QCoreApplication::processEvents();
    CHECK(done.count() + failed.count() == 1);
    CHECK_FALSE(runner.busy());
}

// Finding 33 of #741
TEST_CASE("Copied query results keep their cells apart", "[dbtool-gui][regression]")
{
    auto model = SqlResultModel {};
    model.resetRows({ QStringLiteral("id"), QStringLiteral("id"), QStringLiteral("a\tb") },
                    { { QStringLiteral("1"), QStringLiteral("two\nlines"), QStringLiteral("say \"x\"") },
                      { QStringLiteral("2"), QVariant {}, QStringLiteral("plain") } });
    CHECK(model.rowAsTsv(0) == QStringLiteral("1\t\"two\nlines\"\t\"say \"\"x\"\"\""));
    CHECK(model.rowAsTsv(1) == QStringLiteral("2\t\tplain"));
    CHECK(model.allAsTsv().startsWith(QStringLiteral("id\tid\t\"a\tb\"\n1\t")));
    CHECK(model.rowAsJson(1) == QStringLiteral(R"({"a\tb":"plain","id":"2","id_2":null})"));
}
