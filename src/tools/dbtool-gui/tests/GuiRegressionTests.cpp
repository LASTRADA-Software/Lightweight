// SPDX-License-Identifier: Apache-2.0

// Regression tests for the dbtool-gui findings of the bug review (#732). The number in a test's comment is the
// finding's.

#include "../AppController.hpp"
#include "../BackupRunner.hpp"
#include "../ManagedBackupController.hpp"
#include "../ManagedBackupCore.hpp"
#include "../MigrationRunner.hpp"
#include "../Models/BackupStatusListModel.hpp"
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
